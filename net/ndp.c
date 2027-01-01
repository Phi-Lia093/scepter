/* ============================================================================
 * Scepter Kernel - IPv6 Neighbor Discovery, Router Solicitation and SLAAC
 *
 * Implements the host side of RFC 4861: Neighbor Solicitation/Advertisement,
 * Router Solicitation/Advertisement handling, source link-layer options,
 * router discovery, and stateless address autoconfiguration from a /64
 * prefix information option.  The neighbor cache is a small fixed table.
 * ========================================================================= */

#include "net/net.h"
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
} ndp_entry_t;

static ndp_entry_t g_ndp[NDP_MAX];
static net_iface_t *g_rs_iface;
static uint32_t g_rs_at;
static int g_rs_sent;
static int g_got_ra;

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
        if (memcmp(g_ndp[i].addr, addr, 16) == 0) {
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
        if (g_ndp[i].used && memcmp(g_ndp[i].addr, addr, 16) == 0) {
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
    if (!iface || iface->type != NET_IFACE_ETHERNET)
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
    memset(msg + 16, 0, 8);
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
    g_rs_sent++;
}

void net_ndp_start(net_iface_t *iface)
{
    if (!iface || iface->type != NET_IFACE_ETHERNET)
        return;
    g_rs_iface = iface;
    g_rs_at = net_now_ticks();
    g_rs_sent = 0;
    g_got_ra = 0;
    ndp_send_rs(iface);
}

static void ndp_handle_ra(net_iface_t *iface, const uint8_t src[16],
                          const uint8_t *data, uint32_t len)
{
    if (len < 16)
        return;
    g_got_ra = 1;
    if (net_rd16(data + 6) != 0 && !ipv6_zero(src)) {
        memcpy(iface->ip6_gw, src, 16);
        printk("[NDP] default router learned\n");
    }
    uint32_t off = 16;
    while (off + 2 <= len) {
        uint8_t type = data[off];
        if (type == 0) { off++; continue; }
        if (off + 2 > len)
            break;
        uint32_t olen = (uint32_t)data[off + 1] * 8u;
        if (!olen || off + olen > len)
            break;
        if (type == 3 && olen >= 32) {
            uint8_t plen = data[off + 2];
            uint32_t valid = net_rd32(data + off + 4);
            if (plen == 64 && valid != 0) {
                memcpy(iface->ip6_global, data + off + 16, 8);
                memcpy(iface->ip6_global + 8, iface->ip6 + 8, 8);
                iface->ip6_prefix_len = 64;
                printk("[SLAAC] prefix configured (::/64)\n");
            }
        } else if (type == 25 && olen >= 24) {
            memcpy(iface->ip6_dns, data + off + 8, 16);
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
        if (iface->type != NET_IFACE_ETHERNET)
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
                ndp_learn(iface, target, data + off + 2);
                break;
            }
            off += olen;
        }
        return;
    }
}

void net_ndp_timer_tick(void)
{
    if (!g_rs_iface || g_got_ra || g_rs_sent >= 6)
        return;
    uint32_t now = net_now_ticks();
    if ((int32_t)(now - g_rs_at) >= 400) {
        g_rs_at = now;
        ndp_send_rs(g_rs_iface);
    }
}
