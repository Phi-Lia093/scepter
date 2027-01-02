/* ============================================================================
 * Scepter Kernel - DHCPv6 client (stateful IA_NA Solicit/Advertise/Request/Reply)
 * ========================================================================= */

#include "net/net.h"
#include "net/socket.h"
#include "lib/string.h"
#include "lib/printk.h"
#include "errno.h"

#define DHCP6_STATE_IDLE 0
#define DHCP6_STATE_SOLICIT 1
#define DHCP6_STATE_REQUEST 2
#define DHCP6_STATE_BOUND 3

static net_iface_t *g_d6_iface;
static int g_d6_state;
static uint32_t g_d6_xid;
static uint32_t g_d6_at;
static int g_d6_tries;
static uint8_t g_d6_server[128];
static uint32_t g_d6_server_len;
static uint8_t g_d6_addr[16];

static uint32_t d6_opt(uint8_t *buf, uint32_t off, uint16_t code,
                       const uint8_t *val, uint32_t len)
{
    net_wr16(buf + off, code);
    net_wr16(buf + off + 2, (uint16_t)len);
    if (len)
        memcpy(buf + off + 4, val, len);
    return off + 4 + len;
}

static void d6_build_client_id(const net_iface_t *iface, uint8_t out[10])
{
    out[0] = 0; out[1] = 3;             /* DUID-LL */
    out[2] = 0; out[3] = 1;             /* Ethernet */
    memcpy(out + 4, iface->mac, 6);
}

static void d6_build_ia_na(uint8_t *out, uint32_t *outlen,
                           const uint8_t *addr)
{
    net_wr32(out, 1);                   /* IAID */
    net_wr32(out + 4, 0);               /* T1 */
    net_wr32(out + 8, 0);               /* T2 */
    uint32_t off = 12;
    if (addr) {
        net_wr16(out + off, 5);
        net_wr16(out + off + 2, 24);
        memset(out + off + 4, 0, 24);
        memcpy(out + off + 4, addr, 16);
        net_wr32(out + off + 20, 3600); /* preferred */
        net_wr32(out + off + 24, 7200); /* valid */
        off += 28;
    }
    *outlen = off;
}

static void d6_build_ia_pd(uint8_t *out, uint32_t *outlen)
{
    net_wr32(out, 2);                   /* IAID for prefix delegation */
    net_wr32(out + 4, 0);               /* T1 */
    net_wr32(out + 8, 0);               /* T2 */
    *outlen = 12;
}

static void d6_send(void)
{
    if (!g_d6_iface)
        return;
    uint8_t msg[384];
    memset(msg, 0, sizeof(msg));
    uint32_t off = 4;
    msg[0] = (g_d6_state == DHCP6_STATE_SOLICIT) ? 1 : 3; /* Solicit / Request */
    msg[1] = (uint8_t)(g_d6_xid >> 16);
    msg[2] = (uint8_t)(g_d6_xid >> 8);
    msg[3] = (uint8_t)g_d6_xid;

    uint8_t cid[10];
    d6_build_client_id(g_d6_iface, cid);
    off = d6_opt(msg, off, 1, cid, sizeof(cid));

    if (g_d6_state == DHCP6_STATE_REQUEST && g_d6_server_len) {
        off = d6_opt(msg, off, 2, g_d6_server, g_d6_server_len);
    }
    uint8_t ia[64];
    uint32_t ialen = 0;
    d6_build_ia_na(ia, &ialen,
                   g_d6_state == DHCP6_STATE_REQUEST ? g_d6_addr : NULL);
    off = d6_opt(msg, off, 3, ia, ialen);
    uint8_t ia_pd[32];
    uint32_t ia_pd_len = 0;
    d6_build_ia_pd(ia_pd, &ia_pd_len);
    off = d6_opt(msg, off, 25, ia_pd, ia_pd_len);   /* IA_PD */

    uint8_t oro[4] = { 0, 23, 0, 24 };
    off = d6_opt(msg, off, 6, oro, sizeof(oro));
    uint8_t elapsed[2] = {0, 0};
    off = d6_opt(msg, off, 8, elapsed, sizeof(elapsed));
    if (g_d6_state == DHCP6_STATE_SOLICIT)
        off = d6_opt(msg, off, 14, NULL, 0); /* Rapid Commit */

    uint8_t udp[8 + sizeof(msg)];
    memset(udp, 0, 8);
    net_wr16(udp + 0, 546);
    net_wr16(udp + 2, 547);
    net_wr16(udp + 4, (uint16_t)(8 + off));
    memcpy(udp + 8, msg, off);
    uint8_t dst[16];
    memset(dst, 0, sizeof(dst));
    dst[0] = 0xff; dst[1] = 0x02;
    dst[13] = 0x01; dst[14] = 0x00; dst[15] = 0x02; /* ff02::1:2 */
    uint16_t cs = net_checksum_pseudo6(g_d6_iface->ip6, dst, IPPROTO_UDP,
                                       udp, 8 + off);
    net_wr16(udp + 6, cs ? cs : 0xffff);
    net_ipv6_send_on(g_d6_iface, g_d6_iface->ip6, dst, IPPROTO_UDP,
                     udp, 8 + off);
    g_d6_at = net_now_ticks();
}

void net_dhcp6_start(net_iface_t *iface)
{
    if (!iface || iface->type != NET_IFACE_ETHERNET)
        return;
    g_d6_iface = iface;
    g_d6_state = DHCP6_STATE_SOLICIT;
    g_d6_xid = (net_now_ticks() * 2654435761u) & 0xffffffu;
    if (!g_d6_xid) g_d6_xid = 0x123456;
    g_d6_tries = 0;
    g_d6_server_len = 0;
    memset(g_d6_addr, 0, sizeof(g_d6_addr));
    d6_send();
    g_d6_tries = 1;
}

void net_dhcp6_timer_tick(void)
{
    if (!g_d6_iface ||
        (g_d6_state != DHCP6_STATE_SOLICIT &&
         g_d6_state != DHCP6_STATE_REQUEST) || g_d6_tries >= 5)
        return;
    if ((int32_t)(net_now_ticks() - g_d6_at) >= 200) {
        d6_send();
        g_d6_tries++;
    }
}

void net_dhcp6_rx(net_iface_t *iface, const uint8_t src[16],
                  const uint8_t *data, uint32_t len)
{
    (void)src;
    if (!g_d6_iface || iface != g_d6_iface || !data || len < 4)
        return;
    uint8_t type = data[0];
    if (type != 2 && type != 7)         /* Advertise / Reply */
        return;
    uint32_t xid = ((uint32_t)data[1] << 16) | ((uint32_t)data[2] << 8) |
                   data[3];
    if (xid != g_d6_xid)
        return;
    uint8_t server[128], addr[16], dns[16], pd_prefix[16];
    uint32_t server_len = 0, addr_len = 0;
    uint8_t pd_len = 0;
    uint32_t pd_valid = 0;
    int have_dns = 0, have_pd = 0;
    memset(server, 0, sizeof(server));
    memset(addr, 0, sizeof(addr));
    memset(dns, 0, sizeof(dns));
    memset(pd_prefix, 0, sizeof(pd_prefix));
    uint32_t off = 4;
    while (off + 4 <= len) {
        uint16_t code = net_rd16(data + off);
        uint32_t olen = net_rd16(data + off + 2);
        off += 4;
        if (off + olen > len)
            break;
        const uint8_t *v = data + off;
        if (code == 2 && olen <= sizeof(server)) {
            memcpy(server, v, olen);
            server_len = olen;
        } else if (code == 3 && olen >= 12) {
            uint32_t noff = 12;
            while (noff + 4 <= olen) {
                uint16_t nc = net_rd16(v + noff);
                uint32_t nl = net_rd16(v + noff + 2);
                noff += 4;
                if (noff + nl > olen)
                    break;
                if (nc == 5 && nl >= 24) {
                    memcpy(addr, v + noff, 16);
                    addr_len = 16;
                }
                noff += nl;
            }
        } else if (code == 23 && olen >= 16) {
            memcpy(dns, v, 16);
            have_dns = 1;
        } else if (code == 25 && olen >= 12) {
            /* IA_PD: nested IAPREFIX option (26). */
            uint32_t poff = 12;
            while (poff + 4 <= olen) {
                uint16_t pc = net_rd16(v + poff);
                uint32_t pl = net_rd16(v + poff + 2);
                poff += 4;
                if (poff + pl > olen) break;
                if (pc == 26 && pl >= 26) {
                    uint32_t valid = net_rd32(v + poff + 4);
                    uint8_t plen = v[poff + 8];
                    memcpy(pd_prefix, v + poff + 10, 16);
                    if (plen <= 128) {
                        pd_len = plen;
                        pd_valid = valid;
                        have_pd = 1;
                    }
                }
                poff += pl;
            }
        }
        off += olen;
    }
    if (type == 2 && g_d6_state == DHCP6_STATE_SOLICIT) {
        if (server_len) {
            memcpy(g_d6_server, server, server_len);
            g_d6_server_len = server_len;
        }
        if (addr_len)
            memcpy(g_d6_addr, addr, 16);
        g_d6_state = DHCP6_STATE_REQUEST;
        g_d6_tries = 0;
        d6_send();
        g_d6_tries = 1;
        return;
    }
    if (type == 7 && (addr_len || have_pd)) {
        if (addr_len) {
            memcpy(iface->ip6_global, addr, 16);
            iface->ip6_prefix_len = 64;
            net_dad_start(iface, addr);
        }
        if (have_dns)
            memcpy(iface->ip6_dns, dns, 16);
        if (have_pd) {
            memcpy(iface->ip6_pd_prefix, pd_prefix, 16);
            iface->ip6_pd_len = pd_len;
            iface->ip6_pd_valid = pd_valid;
            printk("[DHCP6] delegated prefix /%u\n", (unsigned)pd_len);
        }
        g_d6_state = DHCP6_STATE_BOUND;
        printk("[DHCP6] bound global IPv6 address (IA_NA/IA_PD)\n");
    }
}
