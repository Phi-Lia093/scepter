/* ============================================================================
 * Scepter Kernel - DHCPv4 client
 *
 * A small RFC 2131 client for the first Ethernet interface.  It broadcasts
 * DISCOVER, stores the offered address/options, sends REQUEST and applies the
 * ACK's address, netmask, router and DNS server to the interface.  The client
 * runs automatically after rtl8139_init() and retries from the timer tick.
 * ========================================================================= */

#include "net/net.h"
#include "net/socket.h"
#include "lib/string.h"
#include "lib/printk.h"

#define DHCP_CLIENT_PORT 68
#define DHCP_SERVER_PORT 67
#define DHCP_MIN_LEN     240
#define DHCP_MAGIC       0x63825363u

enum {
    DHCP_INIT = 0,
    DHCP_SELECTING,
    DHCP_REQUESTING,
    DHCP_BOUND,
};

static net_iface_t *g_iface;
static int g_state = DHCP_INIT;
static uint32_t g_xid;
static uint32_t g_retry_at;
static int g_attempts;
static uint8_t g_offer_ip[4];
static uint8_t g_server_ip[4];
static uint8_t g_offer_mask[4];
static uint8_t g_offer_gw[4];
static uint8_t g_offer_dns[4];
static uint32_t g_lease_seconds;

static uint32_t be32(const uint8_t *p)
{
    return net_rd32(p);
}

static void put32(uint8_t *p, uint32_t v)
{
    net_wr32(p, v);
}

static void print_ip(const char *label, const uint8_t ip[4])
{
    printk("%s%u.%u.%u.%u", label, ip[0], ip[1], ip[2], ip[3]);
}

static void dhcp_send(uint8_t msg_type)
{
    if (!g_iface)
        return;
    uint8_t body[300];
    memset(body, 0, sizeof(body));
    body[0] = 1;                 /* BOOTREQUEST */
    body[1] = 1;                 /* Ethernet */
    body[2] = 6;                 /* hardware address length */
    put32(body + 4, g_xid);
    net_wr16(body + 10, 0x8000); /* broadcast reply */
    memcpy(body + 28, g_iface->mac, 6);
    put32(body + 236, DHCP_MAGIC);

    uint8_t *o = body + 240;
    *o++ = 53; *o++ = 1; *o++ = msg_type;
    if (msg_type == 3) {         /* REQUEST */
        *o++ = 50; *o++ = 4; memcpy(o, g_offer_ip, 4); o += 4;
        *o++ = 54; *o++ = 4; memcpy(o, g_server_ip, 4); o += 4;
    }
    *o++ = 55; *o++ = 4; *o++ = 1; *o++ = 3; *o++ = 6; *o++ = 15;
    *o++ = 255;
    uint32_t body_len = (uint32_t)(o - body);

    uint8_t udp[8 + sizeof(body)];
    memset(udp, 0, 8);
    net_wr16(udp + 0, DHCP_CLIENT_PORT);
    net_wr16(udp + 2, DHCP_SERVER_PORT);
    net_wr16(udp + 4, (uint16_t)(8 + body_len));
    net_wr16(udp + 6, 0);        /* IPv4 UDP checksum zero is legal */
    memcpy(udp + 8, body, body_len);

    uint8_t zero[4] = {0, 0, 0, 0};
    uint8_t broadcast[4] = {255, 255, 255, 255};
    net_ipv4_send_on(g_iface, zero, broadcast, IPPROTO_UDP,
                     udp, 8 + body_len);
}

void net_dhcp_start(net_iface_t *iface)
{
    if (!iface || iface->type != NET_IFACE_ETHERNET)
        return;
    g_iface = iface;
    g_state = DHCP_SELECTING;
    g_attempts = 0;
    g_lease_seconds = 0;
    g_xid = 0x53435054u ^ ((uint32_t)iface->mac[2] << 24) ^
            ((uint32_t)iface->mac[3] << 16) ^
            ((uint32_t)iface->mac[4] << 8) ^ iface->mac[5];
    g_retry_at = net_now_ticks() + 100;
    printk("[DHCP] eth0: sending DISCOVER\n");
    dhcp_send(1);
}

void net_dhcp_rx(net_iface_t *iface, const uint8_t *data, uint32_t len)
{
    if (!g_iface || iface != g_iface || g_state == DHCP_INIT ||
        g_state == DHCP_BOUND)
        return;
    if (len < DHCP_MIN_LEN || data[0] != 2 || data[1] != 1 || data[2] != 6)
        return;
    if (be32(data + 4) != g_xid)
        return;
    if (memcmp(data + 28, g_iface->mac, 6) != 0)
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
        if (code == 0)
            continue;
        if (code == 255)
            break;
        if (p >= end)
            break;
        uint8_t olen = *p++;
        if ((uint32_t)(end - p) < olen)
            break;
        if (code == 53 && olen >= 1)
            msg_type = p[0];
        else if (code == 1 && olen == 4)
            mask = p;
        else if (code == 3 && olen >= 4)
            router = p;
        else if (code == 6 && olen >= 4)
            dns = p;
        else if (code == 54 && olen == 4)
            server = p;
        else if (code == 51 && olen == 4)
            g_lease_seconds = be32(p);
        p += olen;
    }

    if (msg_type == 2 && g_state == DHCP_SELECTING) {
        memcpy(g_offer_ip, offered, 4);
        if (server)
            memcpy(g_server_ip, server, 4);
        if (mask)
            memcpy(g_offer_mask, mask, 4);
        if (router)
            memcpy(g_offer_gw, router, 4);
        if (dns)
            memcpy(g_offer_dns, dns, 4);
        g_state = DHCP_REQUESTING;
        g_attempts = 0;
        g_retry_at = net_now_ticks() + 100;
        printk("[DHCP] received OFFER ");
        print_ip("ip=", g_offer_ip);
        print_ip(" server=", g_server_ip);
        printk("; sending REQUEST\n");
        dhcp_send(3);
        return;
    }

    if (msg_type == 6) {         /* NAK */
        g_state = DHCP_SELECTING;
        g_attempts = 0;
        g_retry_at = net_now_ticks() + 100;
        printk("[DHCP] received NAK; retrying DISCOVER\n");
        dhcp_send(1);
        return;
    }

    if (msg_type == 5 && g_state == DHCP_REQUESTING) {
        uint8_t ip[4], nm[4], gw[4], ns[4];
        memcpy(ip, offered, 4);
        /* ACK options are authoritative; retain offer values as fallback. */
        if (mask) memcpy(nm, mask, 4); else memcpy(nm, g_offer_mask, 4);
        if (router) memcpy(gw, router, 4); else memcpy(gw, g_offer_gw, 4);
        if (dns) memcpy(ns, dns, 4); else memcpy(ns, g_offer_dns, 4);
        if (!(nm[0] | nm[1] | nm[2] | nm[3])) {
            nm[0] = 255; nm[1] = 255; nm[2] = 255; nm[3] = 0;
        }
        net_set_ip(g_iface, ip, nm, gw);
        net_set_dns(g_iface, ns);
        g_state = DHCP_BOUND;
        printk("[DHCP] eth0 bound ");
        print_ip("ip=", ip);
        print_ip(" mask=", nm);
        print_ip(" gw=", gw);
        print_ip(" dns=", ns);
        printk(" lease=%us\n", g_lease_seconds);
        return;
    }
}

void net_dhcp_timer_tick(void)
{
    if (!g_iface || g_state == DHCP_INIT || g_state == DHCP_BOUND)
        return;
    uint32_t now = net_now_ticks();
    if ((int32_t)(now - g_retry_at) < 0)
        return;
    if (g_attempts >= 8 && g_state == DHCP_SELECTING) {
        /* Last-resort deterministic QEMU user-net fallback so the shell still
         * has a usable network if the DHCP server is missing. */
        uint8_t ip[4] = {10, 0, 2, 15};
        uint8_t nm[4] = {255, 255, 255, 0};
        uint8_t gw[4] = {10, 0, 2, 2};
        uint8_t ns[4] = {10, 0, 2, 3};
        net_set_ip(g_iface, ip, nm, gw);
        net_set_dns(g_iface, ns);
        g_state = DHCP_BOUND;
        printk("[DHCP] no reply; using QEMU SLIRP fallback 10.0.2.15/24\n");
        return;
    }
    g_attempts++;
    g_retry_at = now + 100;
    dhcp_send(g_state == DHCP_REQUESTING ? 3 : 1);
    printk("[DHCP] retry %d (%s)\n", g_attempts,
           g_state == DHCP_REQUESTING ? "REQUEST" : "DISCOVER");
}
