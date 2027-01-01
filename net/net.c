/* ============================================================================
 * Scepter Kernel - networking core
 *
 * Interface registry, per-interface receive queues, static packet pool,
 * checksum helpers and timer dispatch.  Protocol code lives in sibling files.
 * ========================================================================= */

#include "net/net.h"
#include "net/socket.h"
#include "timer.h"
#include "lib/string.h"
#include "lib/printk.h"

static net_iface_t *g_ifaces[NET_MAX_IFACES];
static int          g_iface_count = 0;

#define NET_POOL_SIZE 48
static net_pkt_t  g_pool[NET_POOL_SIZE];
static net_pkt_t *g_pool_free = NULL;

static void pool_init(void)
{
    for (int i = 0; i < NET_POOL_SIZE; i++) {
        g_pool[i].next = g_pool_free;
        g_pool_free = &g_pool[i];
    }
}

static net_pkt_t *pool_get(void)
{
    net_pkt_t *p = g_pool_free;
    if (p)
        g_pool_free = p->next;
    return p;
}

static void pool_put(net_pkt_t *p)
{
    p->next = g_pool_free;
    g_pool_free = p;
}

int net_register_iface(net_iface_t *iface)
{
    if (!iface || g_iface_count >= NET_MAX_IFACES)
        return -1;
    if (net_find_iface(iface->name))
        return -1;

    init_waitqueue_head(&iface->rx_wq);
    iface->rx_head = iface->rx_tail = NULL;
    iface->rx_count = 0;
    g_ifaces[g_iface_count++] = iface;
    return 0;
}

net_iface_t *net_find_iface(const char *name)
{
    if (!name)
        return NULL;
    for (int i = 0; i < g_iface_count; i++) {
        if (strcmp(g_ifaces[i]->name, name) == 0)
            return g_ifaces[i];
    }
    return NULL;
}

net_iface_t *net_get_iface(int index)
{
    if (index < 0 || index >= g_iface_count)
        return NULL;
    return g_ifaces[index];
}

int net_iface_count(void)
{
    return g_iface_count;
}

int net_transmit(net_iface_t *iface, const uint8_t *data, uint32_t len)
{
    if (!iface || !iface->transmit || !data)
        return -1;
    if (!(iface->flags & NET_IF_UP))
        return -1;
    if (len == 0 || len > NET_MAX_FRAME)
        return -1;

    int ret = iface->transmit(iface, data, len);
    if (ret == 0) {
        iface->stats.tx_packets++;
        iface->stats.tx_bytes += len;
    } else {
        iface->stats.tx_dropped++;
    }
    return ret;
}

void net_rx(net_iface_t *iface, const uint8_t *data, uint32_t len)
{
    if (!iface || !data || len == 0 || len > NET_MAX_FRAME)
        return;

    iface->stats.rx_packets++;
    iface->stats.rx_bytes += len;

    /* AF_PACKET taps see every Ethernet frame before protocol demux. */
    if (iface->type == NET_IFACE_ETHERNET)
        sock_packet_deliver(iface, data, len);

    /* ARP/IPv4/UDP/TCP/ICMP/DHCP are consumed by the stack.  Other frames
     * stay in the legacy raw queue for diagnostics. */
    if (net_proto_rx(iface, data, len))
        return;

    net_pkt_t *pkt = pool_get();
    if (!pkt) {
        iface->stats.rx_dropped++;
        return;
    }
    pkt->iface = iface;
    pkt->len = len;
    memcpy(pkt->data, data, len);
    pkt->next = NULL;
    if (iface->rx_tail) {
        iface->rx_tail->next = pkt;
        iface->rx_tail = pkt;
    } else {
        iface->rx_head = iface->rx_tail = pkt;
    }
    iface->rx_count++;
    wake_up(&iface->rx_wq);
}

int net_poll(net_iface_t *iface)
{
    return iface && iface->rx_head ? 1 : 0;
}

int net_recv(net_iface_t *iface, uint8_t *buf, uint32_t buflen)
{
    if (!iface || !buf)
        return 0;
    net_pkt_t *pkt = iface->rx_head;
    if (!pkt)
        return 0;
    iface->rx_head = pkt->next;
    if (!iface->rx_head)
        iface->rx_tail = NULL;
    iface->rx_count--;
    uint32_t n = (pkt->len < buflen) ? pkt->len : buflen;
    memcpy(buf, pkt->data, n);
    pool_put(pkt);
    return (int)n;
}

void net_set_ip(net_iface_t *iface, const uint8_t ip[4],
                const uint8_t netmask[4], const uint8_t gw[4])
{
    if (!iface)
        return;
    if (ip)      memcpy(iface->ip, ip, 4);
    if (netmask) memcpy(iface->netmask, netmask, 4);
    if (gw)      memcpy(iface->gw, gw, 4);
}

void net_set_dns(net_iface_t *iface, const uint8_t dns[4])
{
    if (iface && dns)
        memcpy(iface->dns, dns, 4);
}

void net_set_mac(net_iface_t *iface, const uint8_t mac[6])
{
    if (iface && mac)
        memcpy(iface->mac, mac, 6);
}

uint32_t net_now_ticks(void)
{
    return timer_get_ticks();
}

/* RFC 1071 one's-complement sum. */
static uint32_t csum_add(uint32_t sum, const uint8_t *p, uint32_t len)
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

uint16_t net_checksum(const void *data, uint32_t len)
{
    uint32_t sum = csum_add(0, (const uint8_t *)data, len);
    return (uint16_t)~sum;
}

uint16_t net_checksum_pseudo(const uint8_t src[4], const uint8_t dst[4],
                             uint8_t proto, const void *data, uint32_t len)
{
    uint32_t sum = 0;
    sum = csum_add(sum, src, 4);
    sum = csum_add(sum, dst, 4);
    sum += proto;
    sum += len;
    sum = csum_add(sum, (const uint8_t *)data, len);
    return (uint16_t)~sum;
}

void net_timer_tick(void)
{
    net_dhcp_timer_tick();
    net_ndp_timer_tick();
    net_dhcp6_timer_tick();
    net_tcp_timer_tick();
    sock_timer_tick();
}

void net_init(void)
{
    printk("[NET] Initializing networking core...\n");
    pool_init();
    sock_init();

    extern void loopback_init(void);
    loopback_init();

    printk("[NET] %d interface(s) registered\n", g_iface_count);
}
