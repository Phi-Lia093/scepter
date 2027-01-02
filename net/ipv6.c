/* ============================================================================
 * Scepter Kernel - IPv6 core (RFC 8200)
 *
 * Ethernet/loopback send with NDP neighbour resolution and pending queue,
 * extension-header walk (hop-by-hop/routing/destination/AH/fragment),
 * fragment reassembly, forwarding when ip_forward=1, ICMPv6/UDP/TCP dispatch.
 * ============================================================================ */
#include "net/net.h"
#include "net/socket.h"
#include "net/route.h"
#include "kernel/netns.h"
#include "lib/string.h"
#include "lib/printk.h"
#include "errno.h"
#include "mm/slab.h"

#define ETH_HDR_LEN    14
#define ETH_TYPE_IPV6  0x86DD
#define IPV6_HDR_LEN   40
#define IPV6_PROTO_ICMPV6 58
#define IPV6_PROTO_TCP    6
#define IPV6_PROTO_UDP    17

#define IP6_FRAG_SLOTS 4
#define IP6_FRAG_MAX   8192
#define IP6_PENDING_MAX 8
#define IP6_FRAG_TICKS (30 * 100)

typedef struct {
    int used;
    uint8_t src[16], dst[16];
    uint32_t id;
    uint8_t next;
    uint8_t have_next;
    uint32_t total_len;
    int have_last;
    uint8_t valid[IP6_FRAG_MAX];
    uint8_t data[IP6_FRAG_MAX];
    uint32_t expires;
} ip6_frag_t;

typedef struct {
    int used;
    net_iface_t *iface;
    uint8_t nexthop[16];
    uint16_t len;
    uint8_t frame[NET_MAX_FRAME];
    uint32_t expires;
} ip6_pending_t;

static ip6_frag_t g_frag[IP6_FRAG_SLOTS];
static ip6_pending_t g_pending[IP6_PENDING_MAX];
static uint32_t g_ip6_frag_id = 0x51a00001u;

static uint32_t csum6_add(uint32_t sum, const uint8_t *p, uint32_t len)
{
    while (len > 1) {
        sum += net_rd16(p);
        p += 2;
        len -= 2;
    }
    if (len)
        sum += (uint16_t)((uint16_t)p[0] << 8);
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return sum;
}

uint16_t net_checksum_pseudo6(const uint8_t src[16], const uint8_t dst[16],
                              uint8_t proto, const void *data, uint32_t len)
{
    uint32_t sum = 0;
    sum = csum6_add(sum, src, 16);
    sum = csum6_add(sum, dst, 16);
    sum += (len >> 16) & 0xffff;
    sum += len & 0xffff;
    sum += proto;
    sum = csum6_add(sum, (const uint8_t *)data, len);
    return (uint16_t)~sum;
}

static int is_unspecified6(const uint8_t a[16])
{
    for (int i = 0; i < 16; i++)
        if (a[i])
            return 0;
    return 1;
}

static int is_loopback6(const uint8_t a[16])
{
    for (int i = 0; i < 15; i++)
        if (a[i]) return 0;
    return a[15] == 1;
}

static int is_mcast6(const uint8_t a[16])
{
    return a[0] == 0xff;
}

int net_route6(const uint8_t dst[16], net_iface_t **out)
{
    if (!dst || !out)
        return -EINVAL;
    uint8_t gw[16];
    return net_route6_lookup(dst, out, gw);
}

static int ipv6_is_for_us(const net_iface_t *iface, const uint8_t dst[16])
{
    if (!iface) return 0;
    if (net_iface_has_addr(iface, AF_INET6, dst))
        return 1;
    if (iface->type == NET_IFACE_LOOPBACK && is_loopback6(dst))
        return 1;
    if (is_mcast6(dst))
        return 1;
    return 0;
}

static int ipv6_send_raw(net_iface_t *iface, const uint8_t src[16],
                         const uint8_t dst[16], uint8_t nexthdr,
                         const uint8_t *payload, uint32_t len, uint8_t hop,
                         const uint8_t *dst_mac)
{
    if (!iface || !dst || (!payload && len))
        return -EINVAL;
    if (!(iface->flags & NET_IF_UP))
        return -ENETDOWN;
    uint32_t total = IPV6_HDR_LEN + len;
    if (total > NET_MAX_FRAME || total > 0xffffu)
        return -EMSGSIZE;
    uint8_t frame[NET_MAX_FRAME];
    uint8_t *ip;
    if (iface->type == NET_IFACE_LOOPBACK) {
        ip = frame;
    } else {
        memcpy(frame, dst_mac, 6);
        memcpy(frame + 6, iface->mac, 6);
        net_wr16(frame + 12, ETH_TYPE_IPV6);
        ip = frame + ETH_HDR_LEN;
    }
    memset(ip, 0, total);
    ip[0] = 0x60;
    net_wr16(ip + 4, (uint16_t)len);
    ip[6] = nexthdr;
    ip[7] = hop;
    uint8_t src_use[16];
    if (src)
        memcpy(src_use, src, 16);
    else if (iface->type == NET_IFACE_LOOPBACK) {
        memset(src_use, 0, 16); src_use[15] = 1;
    } else if (dst[0] == 0xfe && dst[1] == 0x80) {
        memcpy(src_use, iface->ip6, 16);
    } else if (iface->ip6_global[0] | iface->ip6_global[1] |
               iface->ip6_global[14] | iface->ip6_global[15]) {
        memcpy(src_use, iface->ip6_global, 16);
    } else {
        memcpy(src_use, iface->ip6, 16);
    }
    memcpy(ip + 8, src_use, 16);
    memcpy(ip + 24, dst, 16);
    if (len)
        memcpy(ip + IPV6_HDR_LEN, payload, len);
    if (iface->type == NET_IFACE_LOOPBACK)
        return net_transmit(iface, frame, total);
    return net_transmit(iface, frame, ETH_HDR_LEN + total);
}

void net_ipv6_ndp_resolved(net_iface_t *iface, const uint8_t addr[16],
                           const uint8_t mac[6])
{
    uint32_t now = net_now_ticks();
    for (int i = 0; i < IP6_PENDING_MAX; i++) {
        ip6_pending_t *p = &g_pending[i];
        if (!p->used || p->iface != iface) continue;
        if (memcmp(p->nexthop, addr, 16) != 0) continue;
        if ((int32_t)(now - p->expires) >= 0) { p->used = 0; continue; }
        memcpy(p->frame, mac, 6);
        net_transmit(iface, p->frame, p->len);
        p->used = 0;
    }
}

static int ipv6_queue_pending(net_iface_t *iface, const uint8_t nexthop[16],
                              const uint8_t *frame, uint32_t len)
{
    uint32_t now = net_now_ticks();
    for (int i = 0; i < IP6_PENDING_MAX; i++) {
        ip6_pending_t *p = &g_pending[i];
        if (p->used && (int32_t)(now - p->expires) < 0) continue;
        p->used = 1;
        p->iface = iface;
        memcpy(p->nexthop, nexthop, 16);
        p->len = (uint16_t)len;
        memcpy(p->frame, frame, len);
        p->expires = now + 300;
        return 0;
    }
    return -ENOBUFS;
}

static int ipv6_send_hop(net_iface_t *iface, const uint8_t src[16],
                         const uint8_t dst[16], uint8_t nexthdr,
                         const uint8_t *payload, uint32_t len, uint8_t hop)
{
    if (!iface || !dst || (!payload && len))
        return -EINVAL;
    if (!(iface->flags & NET_IF_UP))
        return -ENETDOWN;
    if (iface->mtu < IPV6_HDR_LEN + 8) return -EMSGSIZE;

    /* Fragment if the IPv6 packet exceeds the interface MTU. */
    if (IPV6_HDR_LEN + len > iface->mtu) {
        uint32_t chunk = (iface->mtu - IPV6_HDR_LEN - 8u) & ~7u;
        if (chunk < 8) return -EMSGSIZE;
        uint32_t id = g_ip6_frag_id++;
        for (uint32_t off = 0; off < len; off += chunk) {
            uint32_t n = len - off;
            if (n > chunk) n = chunk;
            int more = (off + n) < len;
            uint8_t frag[8 + NET_MAX_FRAME];
            if (n + 8 > sizeof(frag)) return -EMSGSIZE;
            frag[0] = nexthdr; frag[1] = 0;
            uint16_t oflags = (uint16_t)(off & 0xfff8u);
            if (more) oflags |= 1;
            net_wr16(frag + 2, oflags);
            net_wr32(frag + 4, id);
            memcpy(frag + 8, payload + off, n);
            uint8_t mac[6];
            memset(mac, 0, 6);
            if (iface->type == NET_IFACE_LOOPBACK) {
                int r = ipv6_send_raw(iface, src, dst, 44, frag, n + 8, hop, mac);
                if (r < 0) return r;
                continue;
            }
            if (is_mcast6(dst)) {
                mac[0] = 0x33; mac[1] = 0x33;
                mac[2] = dst[12]; mac[3] = dst[13];
                mac[4] = dst[14]; mac[5] = dst[15];
            } else {
                uint8_t nh[16];
                net_route6_gateway(iface, dst, nh);
                if (!net_ndp_lookup(iface, nh, mac)) {
                    net_ndp_send_ns(iface, nh);
                    return -EHOSTUNREACH;
                }
            }
            int r = ipv6_send_raw(iface, src, dst, 44, frag, n + 8, hop, mac);
            if (r < 0) return r;
        }
        return 0;
    }

    uint8_t mac[6];
    memset(mac, 0, 6);
    if (iface->type == NET_IFACE_LOOPBACK) {
        return ipv6_send_raw(iface, src, dst, nexthdr, payload, len, hop, mac);
    }
    if (is_mcast6(dst)) {
        mac[0] = 0x33; mac[1] = 0x33;
        mac[2] = dst[12]; mac[3] = dst[13];
        mac[4] = dst[14]; mac[5] = dst[15];
    } else {
        uint8_t nh[16];
        net_route6_gateway(iface, dst, nh);
        if (!net_ndp_lookup(iface, nh, mac)) {
            /* Build the Ethernet frame, queue it, and send NS. */
            uint8_t fr[NET_MAX_FRAME];
            uint32_t total = IPV6_HDR_LEN + len;
            if (total + ETH_HDR_LEN > sizeof(fr)) return -EMSGSIZE;
            memset(fr, 0, ETH_HDR_LEN);
            memcpy(fr + 6, iface->mac, 6);
            net_wr16(fr + 12, ETH_TYPE_IPV6);
            uint8_t *ip = fr + ETH_HDR_LEN;
            memset(ip, 0, total);
            ip[0] = 0x60;
            net_wr16(ip + 4, (uint16_t)len);
            ip[6] = nexthdr;
            ip[7] = hop;
            if (src) memcpy(ip + 8, src, 16);
            else if (iface->ip6_global[0] | iface->ip6_global[1] |
                     iface->ip6_global[14] | iface->ip6_global[15])
                memcpy(ip + 8, iface->ip6_global, 16);
            else memcpy(ip + 8, iface->ip6, 16);
            memcpy(ip + 24, dst, 16);
            if (len) memcpy(ip + 40, payload, len);
            int qr = ipv6_queue_pending(iface, nh, fr, ETH_HDR_LEN + total);
            net_ndp_send_ns(iface, nh);
            return qr < 0 ? -EHOSTUNREACH : 0;
        }
    }
    return ipv6_send_raw(iface, src, dst, nexthdr, payload, len, hop, mac);
}

int net_ipv6_send_on(net_iface_t *iface, const uint8_t src[16],
                     const uint8_t dst[16], uint8_t nexthdr,
                     const void *payload, uint32_t len)
{
    return ipv6_send_hop(iface, src, dst, nexthdr,
                         (const uint8_t *)payload, len, 64);
}

static void ipv6_deliver(net_iface_t *iface, const uint8_t src[16],
                         const uint8_t dst[16], uint8_t nh,
                         const uint8_t *payload, uint32_t len, uint8_t hop)
{
    if (ipv6_is_for_us(iface, dst)) {
        switch (nh) {
        case IPV6_PROTO_ICMPV6:
            net_icmp6_rx(iface, src, dst, payload, len);
            break;
        case IPV6_PROTO_UDP:
            net_udp6_rx(iface, src, dst, payload, len);
            break;
        case IPV6_PROTO_TCP:
            net_tcp6_rx(iface, src, dst, payload, len);
            break;
        default:
            break;
        }
        return;
    }
    /* Forwarding for transit traffic when ip_forward=1. */
    if (!net_ip_forward_enabled() || iface->type == NET_IFACE_LOOPBACK)
        return;
    if (hop <= 1) return;
    net_iface_t *out = NULL;
    uint8_t gw[16];
    if (net_route6_lookup(dst, &out, gw) < 0 || !out) return;
    if (out->type == NET_IFACE_LOOPBACK) return;
    (void)ipv6_send_hop(out, src, dst, nh, payload, len, (uint8_t)(hop - 1));
}

static void ipv6_frag_input(net_iface_t *iface, const uint8_t src[16],
                            const uint8_t dst[16], const uint8_t *frag,
                            uint32_t len, uint8_t hop)
{
    if (len < 8) return;
    uint8_t nh = frag[0];
    uint16_t oflags = net_rd16(frag + 2);
    uint32_t off = (uint32_t)(oflags & 0xfff8u);
    int more = (oflags & 1) != 0;
    uint32_t id = net_rd32(frag + 4);
    const uint8_t *data = frag + 8;
    uint32_t dlen = len - 8;
    if (off + dlen > IP6_FRAG_MAX) return;
    ip6_frag_t *slot = NULL;
    for (int i = 0; i < IP6_FRAG_SLOTS; i++) {
        ip6_frag_t *f = &g_frag[i];
        if (f->used && f->id == id &&
            memcmp(f->src, src, 16) == 0 && memcmp(f->dst, dst, 16) == 0) {
            slot = f; break;
        }
    }
    if (!slot) {
        for (int i = 0; i < IP6_FRAG_SLOTS; i++)
            if (!g_frag[i].used) { slot = &g_frag[i]; break; }
        if (!slot) return;
        memset(slot, 0, sizeof(*slot));
        slot->used = 1;
        slot->id = id;
        memcpy(slot->src, src, 16);
        memcpy(slot->dst, dst, 16);
        slot->expires = net_now_ticks() + IP6_FRAG_TICKS;
    }
    if (off == 0) {
        slot->next = nh;
        slot->have_next = 1;
        slot->expires = net_now_ticks() + IP6_FRAG_TICKS;
    }
    if (dlen) {
        memcpy(slot->data + off, data, dlen);
        memset(slot->valid + off, 1, dlen);
    }
    if (!more) {
        slot->total_len = off + dlen;
        slot->have_last = 1;
    }
    if (!slot->have_last || !slot->have_next) return;
    if (slot->total_len < 8 || slot->total_len > IP6_FRAG_MAX) return;
    for (uint32_t i = 0; i < slot->total_len; i++)
        if (!slot->valid[i]) return;
    /* Complete: dispatch as if the fragments were one packet. */
    uint8_t next = slot->next;
    uint32_t total = slot->total_len;
    uint8_t *data_copy = (uint8_t *)kalloc(total ? total : 1);
    if (!data_copy) return;
    memcpy(data_copy, slot->data, total);
    slot->used = 0;
    uint8_t src_copy[16], dst_copy[16];
    memcpy(src_copy, src, 16);
    memcpy(dst_copy, dst, 16);
    ipv6_deliver(iface, src_copy, dst_copy, next, data_copy, total, hop);
    kfree(data_copy);
}

void net_ipv6_rx(net_iface_t *iface, const uint8_t *ip, uint32_t len)
{
    if (!iface || !ip || len < IPV6_HDR_LEN)
        return;
    if ((ip[0] >> 4) != 6)
        return;
    uint32_t plen = net_rd16(ip + 4);
    if (IPV6_HDR_LEN + plen > len)
        return;
    uint32_t total = IPV6_HDR_LEN + plen;
    const uint8_t *src = ip + 8;
    const uint8_t *dst = ip + 24;
    uint8_t nh = ip[6];
    uint8_t hop = ip[7];
    uint32_t off = IPV6_HDR_LEN;

    for (int depth = 0; depth < 8; depth++) {
        if (nh == 0 || nh == 43 || nh == 60) {
            if (off + 8 > total) return;
            uint32_t elen = ((uint32_t)ip[off + 1] + 1u) * 8u;
            if (off + elen > total) return;
            nh = ip[off];
            off += elen;
        } else if (nh == 51) {          /* Authentication Header */
            if (off + 8 > total) return;
            uint32_t elen = ((uint32_t)ip[off + 1] + 2u) * 4u;
            if (off + elen > total) return;
            nh = ip[off];
            off += elen;
        } else if (nh == 44) {          /* Fragment header */
            if (off + 8 > total) return;
            ipv6_frag_input(iface, src, dst, ip + off, total - off, hop);
            return;
        } else {
            break;
        }
    }
    ipv6_deliver(iface, src, dst, nh, ip + off, total - off, hop);
}

void net_ipv6_timer_tick(void)
{
    uint32_t now = net_now_ticks();
    for (int i = 0; i < IP6_FRAG_SLOTS; i++)
        if (g_frag[i].used && (int32_t)(now - g_frag[i].expires) >= 0)
            g_frag[i].used = 0;
    for (int i = 0; i < IP6_PENDING_MAX; i++)
        if (g_pending[i].used && (int32_t)(now - g_pending[i].expires) >= 0)
            g_pending[i].used = 0;
}
