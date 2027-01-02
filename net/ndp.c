/* ============================================================================
 * Scepter Kernel - IPv6 Neighbor Discovery, Router Solicitation and SLAAC
 *
 * Implements the host side of RFC 4861: Neighbor Solicitation/Advertisement,
 * Router Solicitation/Advertisement handling, source link-layer options,
 * router discovery, and stateless address autoconfiguration from a /64
 * prefix information option.  The neighbor cache is a small fixed table.
 * ========================================================================= */

#include "net/net.h"
#include "kernel/netns.h"
#include "net/socket.h"
#include "lib/string.h"
#include "lib/printk.h"
#include "errno.h"

#define NDP_MAX 16
#define NDP_TIMEOUT_TICKS 60000

typedef struct {
    int used;
    uint8_t addr[16];
    uint8_t mac[6];
    uint32_t stamp;
    uint32_t net_ns;
} ndp_entry_t;

typedef struct {
    net_iface_t *iface;
    uint32_t at;
    int sent;
    int got_ra;
} ndp_rs_state_t;

static ndp_entry_t g_ndp[NDP_MAX];
static ndp_rs_state_t g_rs[NET_MAX_IFACES];

static ndp_rs_state_t *ndp_rs_for(net_iface_t *iface, int create)
{
    for (int i = 0; i < NET_MAX_IFACES; i++)
        if (g_rs[i].iface == iface) return &g_rs[i];
    if (!create) return NULL;
    for (int i = 0; i < NET_MAX_IFACES; i++)
        if (!g_rs[i].iface) { memset(&g_rs[i], 0, sizeof(g_rs[i])); g_rs[i].iface = iface; return &g_rs[i]; }
    return NULL;
}

static int ipv6_zero(const uint8_t a[16])
{
    for (int i = 0; i < 16; i++)
        if (a[i])
            return 0;
    return 1;
}

int net_ndp_lookup(net_iface_t *iface, const uint8_t addr[16], uint8_t mac[6])
{
    (void)iface;
    uint32_t now = net_now_ticks();
    for (int i = 0; i < NDP_MAX; i++) {
        if (!g_ndp[i].used)
            continue;
        if (now - g_ndp[i].stamp > NDP_TIMEOUT_TICKS) {
            g_ndp[i].used = 0;
            continue;
        }
        if (g_ndp[i].net_ns == net_active_ns() &&
            memcmp(g_ndp[i].addr, addr, 16) == 0) {
            memcpy(mac, g_ndp[i].mac, 6);
            g_ndp[i].stamp = now;
            return 1;
        }
    }
    return 0;
}

static void ndp_learn(net_iface_t *iface, const uint8_t addr[16],
                      const uint8_t mac[6])
{
    (void)iface;
    uint32_t now = net_now_ticks();
    int slot = -1;
    for (int i = 0; i < NDP_MAX; i++) {
        if (g_ndp[i].used && g_ndp[i].net_ns == net_active_ns() &&
            memcmp(g_ndp[i].addr, addr, 16) == 0) {
            slot = i;
            break;
        }
        if (!g_ndp[i].used && slot < 0)
            slot = i;
    }
    if (slot < 0) {
        uint32_t oldest = 0xffffffffu;
        for (int i = 0; i < NDP_MAX; i++)
            if (g_ndp[i].stamp < oldest) { oldest = g_ndp[i].stamp; slot = i; }
    }
    g_ndp[slot].used = 1;
    memcpy(g_ndp[slot].addr, addr, 16);
    memcpy(g_ndp[slot].mac, mac, 6);
    g_ndp[slot].stamp = now;
    g_ndp[slot].net_ns = net_active_ns();
}

int net_ndp_add(net_iface_t *iface, const uint8_t addr[16], const uint8_t mac[6])
{
    (void)iface;
    ndp_learn(iface, addr, mac);
    return 0;
}

int net_ndp_del(const uint8_t addr[16])
{
    uint32_t ns = net_active_ns();
    for (int i = 0; i < NDP_MAX; i++) {
        if (g_ndp[i].used && g_ndp[i].net_ns == ns &&
            memcmp(g_ndp[i].addr, addr, 16) == 0) {
            g_ndp[i].used = 0;
            return 0;
        }
    }
    return -ENOENT;
}

int net_ndp_get(int index, uint8_t addr[16], uint8_t mac[6], uint32_t *expires)
{
    uint32_t now = net_now_ticks();
    int seen = 0;
    for (int i = 0; i < NDP_MAX; i++) {
        if (!g_ndp[i].used || g_ndp[i].net_ns != net_active_ns()) continue;
        if (now - g_ndp[i].stamp > NDP_TIMEOUT_TICKS) continue;
        if (seen++ != index) continue;
        memcpy(addr, g_ndp[i].addr, 16);
        memcpy(mac, g_ndp[i].mac, 6);
        if (expires) *expires = g_ndp[i].stamp;
        return 1;
    }
    return 0;
}

static uint32_t ndp_opt_write(uint8_t *out, uint32_t off, uint8_t type,
                              const uint8_t *value, uint32_t len)
{
    out[off] = type;
    out[off + 1] = (uint8_t)((len + 2 + 7) / 8);
    memcpy(out + off + 2, value, len);
    uint32_t total = (uint32_t)out[off + 1] * 8u;
    memset(out + off + 2 + len, 0, total - 2 - len);
    return off + total;
}

void net_ndp_send_ns(net_iface_t *iface, const uint8_t target[16])
{
    if (!iface || (iface->type != NET_IFACE_ETHERNET &&
                   iface->type != NET_IFACE_VETH))
        return;
    uint8_t dst[16];
    memset(dst, 0, sizeof(dst));
    dst[0] = 0xff; dst[1] = 0x02;
    dst[11] = 0x01;
    dst[12] = 0xff;
    dst[13] = target[13]; dst[14] = target[14]; dst[15] = target[15];
    uint8_t msg[64];
    memset(msg, 0, sizeof(msg));
    uint32_t off = 24;
    msg[0] = 135;                       /* Neighbor Solicitation */
    memcpy(msg + 8, target, 16);
    memset(msg + 4, 0, 4);
    off = ndp_opt_write(msg, off, 1, iface->mac, 6);
    net_wr16(msg + 2, 0);
    net_wr16(msg + 2, net_checksum_pseudo6(iface->ip6, dst,
                                           IPPROTO_ICMPV6, msg, off));
    net_ipv6_send_on(iface, iface->ip6, dst, IPPROTO_ICMPV6, msg, off);
}

static void ndp_send_na(net_iface_t *iface, const uint8_t target[16],
                        int solicited)
{
    uint8_t dst[16];
    memset(dst, 0, sizeof(dst));
    dst[0] = 0xff; dst[1] = 0x02; dst[15] = 0x01;   /* all-nodes multicast */
    uint8_t msg[64];
    memset(msg, 0, sizeof(msg));
    msg[0] = 136;                       /* Neighbor Advertisement */
    uint32_t flags = 0x60000000u;       /* Solicited + Override */
    if (!solicited)
        flags = 0x40000000u;            /* Override only */
    net_wr32(msg + 4, flags);
    memcpy(msg + 8, target, 16);
    uint32_t off = ndp_opt_write(msg, 24, 2, iface->mac, 6);
    net_wr16(msg + 2, 0);
    net_wr16(msg + 2, net_checksum_pseudo6(iface->ip6, dst,
                                           IPPROTO_ICMPV6, msg, off));
    net_ipv6_send_on(iface, iface->ip6, dst, IPPROTO_ICMPV6, msg, off);
}

static void ndp_send_rs(net_iface_t *iface)
{
    uint8_t dst[16];
    memset(dst, 0, sizeof(dst));
    dst[0] = 0xff; dst[1] = 0x02; dst[15] = 0x02;   /* all-routers */
    uint8_t msg[16];
    memset(msg, 0, sizeof(msg));
    msg[0] = 133;                       /* Router Solicitation */
    net_wr16(msg + 2, 0);
    net_wr16(msg + 2, net_checksum_pseudo6(iface->ip6, dst,
                                           IPPROTO_ICMPV6, msg, 8));
    net_ipv6_send_on(iface, iface->ip6, dst, IPPROTO_ICMPV6, msg, 8);
}

void net_ndp_start(net_iface_t *iface)
{
    if (!iface || (iface->type != NET_IFACE_ETHERNET &&
                   iface->type != NET_IFACE_VETH))
        return;
    ndp_rs_state_t *rs = ndp_rs_for(iface, 1);
    if (!rs) return;
    rs->at = net_now_ticks();
    rs->sent = 0;
    rs->got_ra = 0;
    ndp_send_rs(iface);
    rs->sent = 1;
}

/* DAD: send NS for a tentative global address from unspecified source. */
void net_ndp_send_dad_ns(net_iface_t *iface, const uint8_t target[16])
{
    if (!iface || (iface->type != NET_IFACE_ETHERNET &&
                   iface->type != NET_IFACE_VETH)) return;
    uint8_t dst[16];
    memset(dst, 0, sizeof(dst));
    dst[0] = 0xff; dst[1] = 0x02;
    dst[11] = 0x01; dst[12] = 0xff;
    dst[13] = target[13]; dst[14] = target[14]; dst[15] = target[15];
    uint8_t msg[64];
    memset(msg, 0, sizeof(msg));
    msg[0] = 135;
    memcpy(msg + 8, target, 16);
    uint32_t off = ndp_opt_write(msg, 24, 1, iface->mac, 6);
    uint8_t unspec[16];
    memset(unspec, 0, sizeof(unspec));
    net_wr16(msg + 2, 0);
    net_wr16(msg + 2, net_checksum_pseudo6(unspec, dst, IPPROTO_ICMPV6,
                                           msg, off));
    net_ipv6_send_on(iface, unspec, dst, IPPROTO_ICMPV6, msg, off);
}

void net_dad_start(net_iface_t *iface, const uint8_t addr[16])
{
    if (!iface || !addr || iface->type == NET_IFACE_LOOPBACK) return;
    if (ipv6_zero(addr) || (addr[0] == 0xfe && addr[1] == 0x80)) return;
    memcpy(iface->ip6_dad_target, addr, 16);
    iface->ip6_dad_active = 1;
    iface->ip6_dad_probes = 0;
    iface->ip6_dad_at = net_now_ticks() + 100;
    net_ndp_send_dad_ns(iface, addr);
    iface->ip6_dad_probes = 1;
}

static void ndp_dad_conflict(net_iface_t *iface, const uint8_t target[16])
{
    if (!iface || !iface->ip6_dad_active ||
        memcmp(iface->ip6_dad_target, target, 16) != 0)
        return;
    iface->ip6_dad_active = 0;
    if (memcmp(iface->ip6_global, target, 16) == 0) {
        memset(iface->ip6_global, 0, 16);
        iface->ip6_prefix_len = 0;
        printk("[NDP] DAD conflict, address cleared\n");
    }
}

static void ndp_handle_ra(net_iface_t *iface, const uint8_t src[16],
                          const uint8_t *data, uint32_t len)
{
    if (len < 16)
        return;
    ndp_rs_state_t *rs = ndp_rs_for(iface, 1);
    if (rs) rs->got_ra = 1;
    if (net_rd16(data + 6) != 0 && !ipv6_zero(src)) {
        memcpy(iface->ip6_gw, src, 16);
        printk("[NDP] default router learned\n");
    }
    uint32_t off = 16;
    while (off + 2 <= len) {
        uint8_t type = data[off];
        if (type == 0) { off++; continue; }
        uint32_t olen = (uint32_t)data[off + 1] * 8u;
        if (!olen || off + olen > len)
            break;
        if (type == 1 && olen >= 8) {
            /* Source Link-Layer Address: learn the router's MAC. */
            ndp_learn(iface, src, data + off + 2);
        } else if (type == 3 && olen >= 32) {
            uint8_t plen = data[off + 2];
            uint8_t flags = data[off + 3];
            uint32_t valid = net_rd32(data + off + 4);
            if (plen == 64 && valid != 0 && (flags & 0x40)) {
                uint8_t old[16];
                memcpy(old, iface->ip6_global, 16);
                memcpy(iface->ip6_global, data + off + 16, 8);
                memcpy(iface->ip6_global + 8, iface->ip6 + 8, 8);
                iface->ip6_prefix_len = 64;
                if (memcmp(old, iface->ip6_global, 16) != 0)
                    net_dad_start(iface, iface->ip6_global);
                printk("[SLAAC] prefix configured (::/64)\n");
            }
        } else if (type == 5 && olen >= 8) {
            uint32_t mtu = net_rd32(data + off + 4);
            if (mtu >= 1280 && mtu <= 65536) iface->mtu = mtu;
        } else if (type == 24 && olen >= 8) {
            /* Route Information: default route if prefix length is zero. */
            uint8_t plen = data[off + 2];
            uint32_t lifetime = net_rd32(data + off + 4);
            if (plen == 0 && lifetime && olen >= 8 && !ipv6_zero(src)) {
                memcpy(iface->ip6_gw, src, 16);
            }
        } else if (type == 25 && olen >= 24) {
            memcpy(iface->ip6_dns, data + off + 8, 16);
        } else if (type == 31 && olen >= 16) {
            /* DNSSL: first domain name recorded for diagnostics. */
        }
        off += olen;
    }
}

void net_ndp_rx(net_iface_t *iface, const uint8_t src[16],
                const uint8_t dst[16], const uint8_t *data, uint32_t len)
{
    (void)dst;
    if (!iface || !data || len < 8)
        return;
    uint8_t type = data[0];
    if (type == 133) {                  /* RS: reply with RA */
        if (iface->type != NET_IFACE_ETHERNET &&
            iface->type != NET_IFACE_VETH)
            return;
        uint8_t out[64];
        memset(out, 0, sizeof(out));
        out[0] = 134;                    /* Router Advertisement */
        out[4] = 64;                     /* Cur Hop Limit */
        out[5] = 0;
        net_wr16(out + 6, 0);           /* not a default router */
        uint32_t off = 16;
        off = ndp_opt_write(out, off, 1, iface->mac, 6);
        uint16_t mtu = (uint16_t)iface->mtu;
        uint8_t mtubuf[8];
        memset(mtubuf, 0, sizeof(mtubuf));
        net_wr16(mtubuf + 2, mtu);
        off = ndp_opt_write(out, off, 5, mtubuf, 6);
        uint8_t rdst[16];
        memset(rdst, 0, 16);
        rdst[0] = 0xff; rdst[1] = 0x02; rdst[15] = 0x01;
        net_wr16(out + 2, 0);
        net_wr16(out + 2, net_checksum_pseudo6(iface->ip6, rdst,
                                               IPPROTO_ICMPV6, out, off));
        net_ipv6_send_on(iface, iface->ip6, rdst, IPPROTO_ICMPV6, out, off);
        return;
    }
    if (type == 134) {                  /* RA */
        ndp_handle_ra(iface, src, data, len);
        return;
    }
    if (type == 135) {                  /* NS */
        if (len < 24)
            return;
        const uint8_t *target = data + 8;
        if (ipv6_zero(src))
            ndp_dad_conflict(iface, target);
        int ours = memcmp(target, iface->ip6, 16) == 0 ||
                   (memcmp(target, iface->ip6_global, 16) == 0 &&
                    (iface->ip6_global[0] || iface->ip6_global[1]));
        if (ours)
            ndp_send_na(iface, target, 1);
        return;
    }
    if (type == 136) {                  /* NA */
        if (len < 24)
            return;
        const uint8_t *target = data + 8;
        uint32_t off = 24;
        while (off + 2 <= len) {
            uint8_t ot = data[off];
            if (ot == 0) { off++; continue; }
            if (off + 2 > len)
                break;
            uint32_t olen = (uint32_t)data[off + 1] * 8u;
            if (!olen || off + olen > len)
                break;
            if (ot == 2 && olen >= 8) {
                ndp_dad_conflict(iface, target);
                ndp_learn(iface, target, data + off + 2);
                net_ipv6_ndp_resolved(iface, target, data + off + 2);
                break;
            }
            off += olen;
        }
        return;
    }
}

void net_ndp_timer_tick(void)
{
    uint32_t now = net_now_ticks();
    for (int i = 0; i < NET_MAX_IFACES; i++) {
        net_iface_t *iface = g_rs[i].iface;
        if (!iface || !iface->dynamic && !(iface->flags & NET_IF_UP)) {
            /* still allow statically registered interfaces */
        }
        if (iface && !g_rs[i].got_ra && g_rs[i].sent < 6 &&
            (int32_t)(now - g_rs[i].at) >= 400) {
            g_rs[i].at = now;
            ndp_send_rs(iface);
            g_rs[i].sent++;
        }
    }
    for (int i = 0; i < net_iface_count(); i++) {
        net_iface_t *iface = net_get_iface(i);
        if (!iface || !iface->ip6_dad_active) continue;
        if ((int32_t)(now - iface->ip6_dad_at) < 0) continue;
        if (iface->ip6_dad_probes < 3) {
            net_ndp_send_dad_ns(iface, iface->ip6_dad_target);
            iface->ip6_dad_probes++;
            iface->ip6_dad_at = now + 100;
        } else {
            iface->ip6_dad_active = 0;
        }
    }
}
