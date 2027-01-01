/* ============================================================================
 * Scepter Kernel - IPv4 routing, receive demultiplexing and transmit
 * ========================================================================= */

#include "net/net.h"
#include "net/socket.h"
#include "lib/string.h"
#include "errno.h"
#include "bootinfo.h"

#define ETH_HDR_LEN     14
#define ETH_TYPE_IPV4   0x0800
#define IP_HDR_LEN      20
#define IP_PROTO_ICMP   1
#define IP_PROTO_TCP    6
#define IP_PROTO_UDP    17

static uint16_t g_ip_id = 0x2000;

static int ipv4_is_broadcast(const net_iface_t *iface, const uint8_t dst[4])
{
    if (dst[0] == 255 && dst[1] == 255 && dst[2] == 255 && dst[3] == 255)
        return 1;
    if (iface->ip[0] == 0 && iface->ip[1] == 0 &&
        iface->ip[2] == 0 && iface->ip[3] == 0)
        return 0;
    for (int i = 0; i < 4; i++) {
        uint8_t b = (uint8_t)(iface->ip[i] | (uint8_t)~iface->netmask[i]);
        if (dst[i] != b)
            return 0;
    }
    return 1;
}

static int ipv4_is_local(const net_iface_t *iface, const uint8_t dst[4])
{
    if (memcmp(dst, iface->ip, 4) == 0)
        return 1;
    if (iface->type == NET_IFACE_LOOPBACK && dst[0] == 127)
        return 1;
    return 0;
}

int net_route(const uint8_t dst[4], net_iface_t **out)
{
    if (!dst || !out)
        return -EINVAL;
    if (dst[0] == 127) {
        net_iface_t *lo = net_find_iface("lo");
        if (!lo || !(lo->flags & NET_IF_UP))
            return -ENETUNREACH;
        *out = lo;
        return 0;
    }

    /* Connected subnet first. */
    for (int i = 0; i < net_iface_count(); i++) {
        net_iface_t *iface = net_get_iface(i);
        if (!iface || iface->type == NET_IFACE_LOOPBACK ||
            !(iface->flags & NET_IF_UP))
            continue;
        if (iface->ip[0] == 0 && iface->ip[1] == 0 &&
            iface->ip[2] == 0 && iface->ip[3] == 0)
            continue;
        int same = 1;
        for (int b = 0; b < 4; b++)
            if ((dst[b] & iface->netmask[b]) !=
                (iface->ip[b] & iface->netmask[b]))
                same = 0;
        if (same) {
            *out = iface;
            return 0;
        }
    }

    /* Default route through the gateway of the first configured interface. */
    for (int i = 0; i < net_iface_count(); i++) {
        net_iface_t *iface = net_get_iface(i);
        if (!iface || iface->type == NET_IFACE_LOOPBACK ||
            !(iface->flags & NET_IF_UP))
            continue;
        if (iface->ip[0] == 0 && iface->ip[1] == 0 &&
            iface->ip[2] == 0 && iface->ip[3] == 0)
            continue;
        if (iface->gw[0] || iface->gw[1] || iface->gw[2] || iface->gw[3]) {
            *out = iface;
            return 0;
        }
    }
    return -ENETUNREACH;
}

static int ipv4_send_on_ttl(net_iface_t *iface, const uint8_t src[4],
                            const uint8_t dst[4], uint8_t proto,
                            const void *payload, uint32_t len, uint8_t ttl)
{
    if (!iface || !dst || (!payload && len) || len > 0xffffu - IP_HDR_LEN)
        return -EINVAL;
    if (!(iface->flags & NET_IF_UP))
        return -ENETDOWN;

    uint32_t total = IP_HDR_LEN + len;
    uint8_t frame[NET_MAX_FRAME];
    uint8_t *ip;
    uint32_t frame_len;

    if (iface->type == NET_IFACE_LOOPBACK) {
        if (total > NET_MAX_FRAME)
            return -EMSGSIZE;
        ip = frame;
        frame_len = total;
    } else {
        if (len > iface->mtu - IP_HDR_LEN)
            return -EMSGSIZE;
        memset(frame, 0, ETH_HDR_LEN);
        net_wr16(frame + 12, ETH_TYPE_IPV4);
        ip = frame + ETH_HDR_LEN;
        frame_len = ETH_HDR_LEN + total;
    }

    uint8_t src_use[4];
    if (src)
        memcpy(src_use, src, 4);
    else if (iface->type == NET_IFACE_LOOPBACK) {
        src_use[0] = 127; src_use[1] = 0; src_use[2] = 0; src_use[3] = 1;
    } else {
        memcpy(src_use, iface->ip, 4);
    }

    memset(ip, 0, IP_HDR_LEN);
    ip[0] = 0x45;
    ip[1] = 0;
    net_wr16(ip + 2, (uint16_t)total);
    net_wr16(ip + 4, ++g_ip_id);
    net_wr16(ip + 6, 0);
    ip[8] = ttl;
    ip[9] = proto;
    memcpy(ip + 12, src_use, 4);
    memcpy(ip + 16, dst, 4);
    net_wr16(ip + 10, 0);
    net_wr16(ip + 10, net_checksum(ip, IP_HDR_LEN));
    if (len)
        memcpy(ip + IP_HDR_LEN, payload, len);

    if (iface->type == NET_IFACE_LOOPBACK)
        return net_transmit(iface, ip, frame_len);

    /* Broadcast and multicast skip ARP. */
    uint8_t bcast[4] = {255, 255, 255, 255};
    if (ipv4_is_broadcast(iface, dst) || (dst[0] & 0xf0) == 0xe0) {
        memset(frame, 0xff, 6);
        memcpy(frame + 6, iface->mac, 6);
        return net_transmit(iface, frame, frame_len);
    }

    uint8_t next_hop[4];
    uint8_t *nh = next_hop;
    int same = 1;
    for (int i = 0; i < 4; i++)
        if ((dst[i] & iface->netmask[i]) != (iface->ip[i] & iface->netmask[i]))
            same = 0;
    if (same) {
        memcpy(next_hop, dst, 4);
    } else {
        memcpy(next_hop, iface->gw, 4);
        if (!(next_hop[0] | next_hop[1] | next_hop[2] | next_hop[3])) {
            /* Once ARP-triggered DHCP assignments are done, an interface
             * with no gateway can still reach on-link peers. */
            memcpy(next_hop, dst, 4);
        }
    }
    (void)bcast;
    return net_arp_send_frame(iface, nh, frame, frame_len);
}

int net_ipv4_send_on(net_iface_t *iface, const uint8_t src[4],
                     const uint8_t dst[4], uint8_t proto,
                     const void *payload, uint32_t len)
{
    return ipv4_send_on_ttl(iface, src, dst, proto, payload, len, 64);
}

int net_ipv4_send(const uint8_t src[4], const uint8_t dst[4],
                  uint8_t proto, const void *payload, uint32_t len)
{
    net_iface_t *iface = NULL;
    int r = net_route(dst, &iface);
    if (r < 0)
        return r;
    return net_ipv4_send_on(iface, src, dst, proto, payload, len);
}

static int g_forward_setting = -1;

static int ipv4_forward_enabled(void)
{
    if (g_forward_setting < 0) {
        g_forward_setting = 0;
        if (g_boot_info && g_boot_info->cmdline[0]) {
            const char *c = g_boot_info->cmdline;
            for (uint32_t i = 0; c[i]; i++) {
                if (strncmp(c + i, "ip_forward=1", 12) == 0 &&
                    (i == 0 || c[i - 1] == ' ' || c[i - 1] == '\t')) {
                    g_forward_setting = 1;
                    break;
                }
            }
        }
    }
    return g_forward_setting;
}

static void ipv4_forward(net_iface_t *iface, const uint8_t *ip,
                         uint32_t total, uint32_t ihl)
{
    if (!ipv4_forward_enabled() || iface->type == NET_IFACE_LOOPBACK)
        return;
    if (total < ihl || ip[8] <= 1)
        return;                  /* TTL exhausted: dropped (no ICMP error) */
    const uint8_t *src = ip + 12;
    const uint8_t *dst = ip + 16;
    const uint8_t *payload = ip + ihl;
    uint32_t plen = total - ihl;
    net_iface_t *out = NULL;
    if (net_route(dst, &out) < 0 || !out)
        return;
    if (out->type == NET_IFACE_LOOPBACK)
        return;
    if (total > out->mtu)
        return;                  /* no IPv4 fragmentation on forward */
    (void)ipv4_send_on_ttl(out, src, dst, ip[9], payload, plen,
                           (uint8_t)(ip[8] - 1));
}

static void ipv4_deliver(net_iface_t *iface, const uint8_t *ip,
                         uint32_t total, uint32_t ihl)
{
    const uint8_t *src = ip + 12;
    const uint8_t *dst = ip + 16;
    uint8_t bcast[4] = {255, 255, 255, 255};
    uint8_t proto = ip[9];
    const uint8_t *payload = ip + ihl;
    uint32_t plen = total - ihl;
    int for_us = ipv4_is_local(iface, dst) ||
                 memcmp(dst, bcast, 4) == 0 || ipv4_is_broadcast(iface, dst);
    /* DHCP servers may answer to the offered yiaddr before it is configured
     * on the interface.  Port 68 is owned by the kernel client. */
    if (proto == IP_PROTO_UDP && plen >= 8 && net_rd16(payload + 2) == 68)
        for_us = 1;
    if (!for_us) {
        ipv4_forward(iface, ip, total, ihl);
        return;
    }
    if (proto != IP_PROTO_ICMP)
        sock_raw_deliver(iface, src, dst, ip, total, proto);
    switch (proto) {
    case IP_PROTO_ICMP:
        net_icmp_rx(iface, src, dst, ip, total, ihl);
        break;
    case IP_PROTO_UDP:
        net_udp_rx(iface, src, dst, payload, plen);
        break;
    case IP_PROTO_TCP:
        net_tcp_rx(iface, src, dst, payload, plen);
        break;
    default:
        break;
    }
}

/* ---- IPv4 fragment reassembly (four concurrent datagrams, 30 s timeout) ---- */
#define IP_REASS_SLOTS 4
#define IP_REASS_TIMEOUT_TICKS 3000
#define IP_REASS_DATA_MAX 65535

typedef struct {
    int      used;
    uint8_t  src[4];
    uint8_t  dst[4];
    uint16_t id;
    uint8_t  proto;
    uint32_t start_tick;
    uint32_t total_len;          /* zero until the final fragment arrives */
    uint8_t  first_hdr[20];
    int      have_first;
    uint8_t  data[IP_REASS_DATA_MAX];
    uint8_t  got[IP_REASS_DATA_MAX / 8];
} ip_reass_t;

static ip_reass_t g_reass[IP_REASS_SLOTS];
static uint8_t g_reass_packet[IP_REASS_DATA_MAX];

static void got_set(ip_reass_t *r, uint32_t off, uint32_t n)
{
    for (uint32_t i = off; i < off + n; i++)
        r->got[i >> 3] |= (uint8_t)(1u << (i & 7));
}

static int got_all(const ip_reass_t *r, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++)
        if (!(r->got[i >> 3] & (1u << (i & 7))))
            return 0;
    return 1;
}

static void ipv4_reass_reap(void)
{
    uint32_t now = net_now_ticks();
    for (int i = 0; i < IP_REASS_SLOTS; i++)
        if (g_reass[i].used &&
            now - g_reass[i].start_tick > IP_REASS_TIMEOUT_TICKS)
            memset(&g_reass[i], 0, sizeof(g_reass[i]));
}

static void ipv4_reassemble(net_iface_t *iface, const uint8_t *ip,
                            uint32_t total, uint32_t ihl, uint32_t off,
                            uint32_t plen, int more)
{
    ipv4_reass_reap();
    if (off + plen > IP_REASS_DATA_MAX)
        return;
    ip_reass_t *r = NULL;
    for (int i = 0; i < IP_REASS_SLOTS; i++) {
        ip_reass_t *e = &g_reass[i];
        if (!e->used)
            continue;
        if (e->id == net_rd16(ip + 4) && e->proto == ip[9] &&
            memcmp(e->src, ip + 12, 4) == 0 &&
            memcmp(e->dst, ip + 16, 4) == 0) {
            r = e;
            break;
        }
    }
    if (!r) {
        for (int i = 0; i < IP_REASS_SLOTS; i++)
            if (!g_reass[i].used) { r = &g_reass[i]; break; }
        if (!r)
            return;
        memset(r, 0, sizeof(*r));
        r->used = 1;
        r->id = net_rd16(ip + 4);
        r->proto = ip[9];
        memcpy(r->src, ip + 12, 4);
        memcpy(r->dst, ip + 16, 4);
        r->start_tick = net_now_ticks();
    }
    if (off == 0 && !r->have_first) {
        uint32_t copy = ihl < 20 ? ihl : 20;
        memcpy(r->first_hdr, ip, copy);
        r->have_first = 1;
    }
    memcpy(r->data + off, ip + ihl, plen);
    got_set(r, off, plen);
    if (!more)
        r->total_len = off + plen;
    if (!r->total_len || r->total_len < 20 || !r->have_first ||
        !got_all(r, r->total_len))
        return;

    if (r->total_len > IP_REASS_DATA_MAX)
        return;
    uint32_t out_len = r->total_len;
    memcpy(g_reass_packet, r->first_hdr, 20);
    g_reass_packet[0] = 0x45;          /* options stripped on reassembly */
    net_wr16(g_reass_packet + 2, (uint16_t)out_len);
    net_wr16(g_reass_packet + 6, 0);
    net_wr16(g_reass_packet + 10, 0);
    net_wr16(g_reass_packet + 10, net_checksum(g_reass_packet, 20));
    memcpy(g_reass_packet + 20, r->data, out_len - 20);
    memset(r, 0, sizeof(*r));
    ipv4_deliver(iface, g_reass_packet, out_len, 20);
}

void net_ipv4_rx(net_iface_t *iface, const uint8_t *ip, uint32_t len,
                 const uint8_t *src_mac)
{
    (void)src_mac;
    if (len < IP_HDR_LEN)
        return;
    if ((ip[0] >> 4) != 4)
        return;
    uint32_t ihl = (ip[0] & 0x0f) * 4u;
    if (ihl < IP_HDR_LEN || ihl > len)
        return;
    uint32_t total = net_rd16(ip + 2);
    if (total < ihl || total > len)
        return;
    if (net_checksum(ip, ihl) != 0)
        return;

    uint16_t frag = net_rd16(ip + 6);
    uint32_t off = (uint32_t)(frag & 0x1fff) * 8u;
    int more = (frag & 0x2000) != 0;
    if (off != 0 || more) {
        if (total - ihl == 0)
            return;
        ipv4_reassemble(iface, ip, total, ihl, off, total - ihl, more);
        return;
    }
    ipv4_deliver(iface, ip, total, ihl);
}

int net_proto_rx(net_iface_t *iface, const uint8_t *data, uint32_t len)
{
    if (!iface || !data)
        return 0;
    if (iface->type == NET_IFACE_LOOPBACK) {
        if (len >= 1 && (data[0] >> 4) == 4) {
            net_ipv4_rx(iface, data, len, NULL);
            return 1;
        }
        if (len >= 40 && (data[0] >> 4) == 6) {
            net_ipv6_rx(iface, data, len);
            return 1;
        }
        return 0;
    }
    if (iface->type == NET_IFACE_ETHERNET) {
        if (len < ETH_HDR_LEN)
            return 1;
        /* Accept frames addressed to us, broadcast, or multicast. */
        if (!(data[0] & 1) && memcmp(data, iface->mac, 6) != 0)
            return 1;
        uint16_t type = net_rd16(data + 12);
        if (type == 0x0806) {
            net_arp_rx(iface, data, len);
            return 1;
        }
        if (type == ETH_TYPE_IPV4) {
            net_ipv4_rx(iface, data + ETH_HDR_LEN, len - ETH_HDR_LEN,
                        data + 6);
            return 1;
        }
        if (type == 0x86DD) {
            net_ipv6_rx(iface, data + ETH_HDR_LEN, len - ETH_HDR_LEN);
            return 1;
        }
        return 0;
    }
    return 0;
}
