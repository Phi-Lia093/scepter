/* ============================================================================
 * Scepter Kernel - DHCPv4 client (per-interface / per-namespace state)
 * ========================================================================= */
#include "net/net.h"
#include "net/socket.h"
#include "lib/string.h"
#include "lib/printk.h"

#define DHCP_CLIENT_PORT 68
#define DHCP_SERVER_PORT 67
#define DHCP_MIN_LEN     240
#define DHCP_MAGIC       0x63825363u

enum { DHCP_INIT = 0, DHCP_SELECTING, DHCP_REQUESTING, DHCP_BOUND };

typedef struct {
    net_iface_t *iface;
    int state;
    uint32_t xid;
    uint32_t retry_at;
    int attempts;
    uint8_t offer_ip[4];
    uint8_t server_ip[4];
    uint8_t offer_mask[4];
    uint8_t offer_gw[4];
    uint8_t offer_dns[4];
    uint32_t lease_seconds;
} dhcp_client_t;

static dhcp_client_t g_clients[NET_MAX_IFACES];

static dhcp_client_t *dhcp_for(net_iface_t *iface, int create)
{
    for (int i = 0; i < NET_MAX_IFACES; i++)
        if (g_clients[i].iface == iface) return &g_clients[i];
    if (!create) return NULL;
    for (int i = 0; i < NET_MAX_IFACES; i++) {
        if (!g_clients[i].iface) {
            memset(&g_clients[i], 0, sizeof(g_clients[i]));
            g_clients[i].iface = iface;
            return &g_clients[i];
        }
    }
    return NULL;
}

static uint32_t be32(const uint8_t *p) { return net_rd32(p); }
static void put32(uint8_t *p, uint32_t v) { net_wr32(p, v); }

static void dhcp_send(dhcp_client_t *c, uint8_t msg_type)
{
    if (!c || !c->iface) return;
    net_iface_t *iface = c->iface;
    uint8_t body[300];
    memset(body, 0, sizeof(body));
    body[0] = 1;
    body[1] = 1;
    body[2] = 6;
    put32(body + 4, c->xid);
    net_wr16(body + 10, 0x8000);
    memcpy(body + 28, iface->mac, 6);
    put32(body + 236, DHCP_MAGIC);
    uint8_t *o = body + 240;
    *o++ = 53; *o++ = 1; *o++ = msg_type;
    if (msg_type == 3) {
        *o++ = 50; *o++ = 4; memcpy(o, c->offer_ip, 4); o += 4;
        *o++ = 54; *o++ = 4; memcpy(o, c->server_ip, 4); o += 4;
    }
    *o++ = 55; *o++ = 4; *o++ = 1; *o++ = 3; *o++ = 6; *o++ = 15;
    *o++ = 255;
    uint32_t body_len = (uint32_t)(o - body);
    uint8_t udp[8 + sizeof(body)];
    memset(udp, 0, 8);
    net_wr16(udp + 0, DHCP_CLIENT_PORT);
    net_wr16(udp + 2, DHCP_SERVER_PORT);
    net_wr16(udp + 4, (uint16_t)(8 + body_len));
    memcpy(udp + 8, body, body_len);
    uint8_t zero[4] = {0, 0, 0, 0};
    uint8_t broadcast[4] = {255, 255, 255, 255};
    net_ipv4_send_on(iface, zero, broadcast, IPPROTO_UDP, udp, 8 + body_len);
}

void net_dhcp_start(net_iface_t *iface)
{
    if (!iface || (iface->type != NET_IFACE_ETHERNET &&
                   iface->type != NET_IFACE_VETH))
        return;
    dhcp_client_t *c = dhcp_for(iface, 1);
    if (!c) return;
    c->state = DHCP_SELECTING;
    c->attempts = 0;
    c->lease_seconds = 0;
    c->xid = 0x53435054u ^ ((uint32_t)iface->mac[2] << 24) ^
             ((uint32_t)iface->mac[3] << 16) ^
             ((uint32_t)iface->mac[4] << 8) ^ iface->mac[5];
    c->retry_at = net_now_ticks() + 100;
    printk("[DHCP] %s: sending DISCOVER\n", iface->name);
    dhcp_send(c, 1);
}

void net_dhcp_rx(net_iface_t *iface, const uint8_t *data, uint32_t len)
{
    dhcp_client_t *c = dhcp_for(iface, 0);
    if (!c || c->state == DHCP_INIT || c->state == DHCP_BOUND)
        return;
    if (len < DHCP_MIN_LEN || data[0] != 2 || data[1] != 1 || data[2] != 6)
        return;
    if (be32(data + 4) != c->xid)
        return;
    if (memcmp(data + 28, iface->mac, 6) != 0)
        return;
    if (be32(data + 236) != DHCP_MAGIC)
        return;
    uint8_t msg_type = 0;
    const uint8_t *mask = NULL, *router = NULL, *dns = NULL, *server = NULL;
    const uint8_t *offered = data + 16;
    const uint8_t *p = data + 240;
    const uint8_t *end = data + len;
    while (p < end) {
        uint8_t code = *p++;
        if (code == 0) continue;
        if (code == 255) break;
        if (p >= end) break;
        uint8_t olen = *p++;
        if ((uint32_t)(end - p) < olen) break;
        if (code == 53 && olen >= 1) msg_type = p[0];
        else if (code == 1 && olen == 4) mask = p;
        else if (code == 3 && olen >= 4) router = p;
        else if (code == 6 && olen >= 4) dns = p;
        else if (code == 54 && olen == 4) server = p;
        else if (code == 51 && olen == 4) c->lease_seconds = be32(p);
        p += olen;
    }
    if (msg_type == 2 && c->state == DHCP_SELECTING) {
        memcpy(c->offer_ip, offered, 4);
        if (server) memcpy(c->server_ip, server, 4);
        if (mask) memcpy(c->offer_mask, mask, 4);
        if (router) memcpy(c->offer_gw, router, 4);
        if (dns) memcpy(c->offer_dns, dns, 4);
        c->state = DHCP_REQUESTING;
        c->attempts = 0;
        c->retry_at = net_now_ticks() + 100;
        printk("[DHCP] %s OFFER; sending REQUEST\n", iface->name);
        dhcp_send(c, 3);
        return;
    }
    if (msg_type == 6) {
        c->state = DHCP_SELECTING;
        c->attempts = 0;
        c->retry_at = net_now_ticks() + 100;
        dhcp_send(c, 1);
        return;
    }
    if (msg_type == 5 && c->state == DHCP_REQUESTING) {
        uint8_t ip[4], nm[4], gw[4], ns[4];
        memcpy(ip, offered, 4);
        if (mask) memcpy(nm, mask, 4); else memcpy(nm, c->offer_mask, 4);
        if (router) memcpy(gw, router, 4); else memcpy(gw, c->offer_gw, 4);
        if (dns) memcpy(ns, dns, 4); else memcpy(ns, c->offer_dns, 4);
        if (!(nm[0] | nm[1] | nm[2] | nm[3])) {
            nm[0] = 255; nm[1] = 255; nm[2] = 255; nm[3] = 0;
        }
        net_set_ip(iface, ip, nm, gw);
        net_set_dns(iface, ns);
        c->state = DHCP_BOUND;
        printk("[DHCP] %s bound ip=%u.%u.%u.%u lease=%us\n", iface->name,
               ip[0], ip[1], ip[2], ip[3], c->lease_seconds);
        return;
    }
}

void net_dhcp_timer_tick(void)
{
    uint32_t now = net_now_ticks();
    for (int i = 0; i < NET_MAX_IFACES; i++) {
        dhcp_client_t *c = &g_clients[i];
        if (!c->iface || c->state == DHCP_INIT || c->state == DHCP_BOUND)
            continue;
        if ((int32_t)(now - c->retry_at) < 0)
            continue;
        if (c->attempts >= 8 && c->state == DHCP_SELECTING) {
            if (c->iface->type == NET_IFACE_ETHERNET) {
                uint8_t ip[4] = {10, 0, 2, 15};
                uint8_t nm[4] = {255, 255, 255, 0};
                uint8_t gw[4] = {10, 0, 2, 2};
                uint8_t ns[4] = {10, 0, 2, 3};
                net_set_ip(c->iface, ip, nm, gw);
                net_set_dns(c->iface, ns);
                c->state = DHCP_BOUND;
                printk("[DHCP] no reply; using QEMU SLIRP fallback 10.0.2.15/24\n");
            }
            continue;
        }
        c->attempts++;
        c->retry_at = now + 100;
        dhcp_send(c, c->state == DHCP_REQUESTING ? 3 : 1);
    }
}
