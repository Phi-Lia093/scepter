/* ============================================================================
 * Scepter Kernel - networking core
 *
 * Interface registry, per-interface receive queues, static packet pool,
 * checksum helpers and timer dispatch.  Protocol code lives in sibling files.
 * ========================================================================= */

#include "net/net.h"
#include "net/socket.h"
#include "net/route.h"
#include "timer.h"
#include "lib/string.h"
#include "errno.h"
#include "lib/printk.h"
#include "kernel/netns.h"
#include "kernel/sched.h"
#include "mm/slab.h"

static net_iface_t *g_ifaces[NET_MAX_IFACES];
static int          g_iface_count = 0;
static uint32_t     g_rx_ns;
static uint32_t     next_net_ns_id = 0x54000001u;
static uint32_t     root_net_ns_id;

uint32_t net_ns_root_id(void)
{
    if (!root_net_ns_id) root_net_ns_id = next_net_ns_id++;
    return root_net_ns_id;
}

static uint32_t net_cur_ns(void)
{
    if (current && current->ns) return current->ns->net_ns;
    return net_ns_root_id();
}

uint32_t net_active_ns(void)
{
    return g_rx_ns ? g_rx_ns : net_cur_ns();
}

static int netns_lo_transmit(net_iface_t *iface, const uint8_t *data, uint32_t len)
{
    net_rx(iface, data, len);
    return 0;
}

uint32_t net_ns_create(uint32_t parent_ns)
{
    (void)parent_ns;
    uint32_t id = next_net_ns_id++;
    net_iface_t *lo = (net_iface_t *)kalloc(sizeof(net_iface_t));
    if (!lo) return net_ns_root_id();
    memset(lo, 0, sizeof(*lo));
    strcpy(lo->name, "lo");
    lo->type = NET_IFACE_LOOPBACK;
    lo->flags = NET_IF_UP | NET_IF_LOOPBACK;
    lo->mtu = NET_MTU_LOOPBACK;
    lo->ip[0] = 127; lo->ip[3] = 1;
    lo->ip6[15] = 1;
    lo->netmask[0] = 255;
    lo->transmit = netns_lo_transmit;
    lo->net_ns = id;
    init_waitqueue_head(&lo->rx_wq);
    if (g_iface_count < NET_MAX_IFACES)
        g_ifaces[g_iface_count++] = lo;
    return id;
}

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

static int net_dummy_transmit(net_iface_t *iface, const uint8_t *data,
                              uint32_t len)
{
    (void)iface; (void)data; (void)len;
    return 0;
}

static int net_veth_transmit(net_iface_t *iface, const uint8_t *data,
                             uint32_t len)
{
    if (!iface || !iface->peer || !(iface->peer->flags & NET_IF_UP))
        return -1;
    net_rx(iface->peer, data, len);
    return 0;
}

static void net_iface_seed_ip6(net_iface_t *iface)
{
    if (!iface) return;
    if (iface->ip6[0] | iface->ip6[1] | iface->ip6[14] | iface->ip6[15])
        return;
    iface->ip6[0] = 0xfe; iface->ip6[1] = 0x80;
    iface->ip6[8] = (uint8_t)(iface->mac[0] ^ 0x02);
    iface->ip6[9] = iface->mac[1];
    iface->ip6[10] = iface->mac[2];
    iface->ip6[11] = 0xff;
    iface->ip6[12] = 0xfe;
    iface->ip6[13] = iface->mac[3];
    iface->ip6[14] = iface->mac[4];
    iface->ip6[15] = iface->mac[5];
}

net_iface_t *net_iface_create_dummy(const char *name, uint32_t ns)
{
    if (!name || !*name || g_iface_count >= NET_MAX_IFACES)
        return NULL;
    for (int i = 0; i < g_iface_count; i++)
        if (g_ifaces[i]->net_ns == ns &&
            strcmp(g_ifaces[i]->name, name) == 0)
            return NULL;
    net_iface_t *dev = (net_iface_t *)kalloc(sizeof(net_iface_t));
    if (!dev) return NULL;
    memset(dev, 0, sizeof(*dev));
    strncpy(dev->name, name, NET_NAME_LEN - 1);
    dev->type = NET_IFACE_DUMMY;
    dev->mtu = NET_MTU_ETHERNET;
    dev->dynamic = 1;
    dev->transmit = net_dummy_transmit;
    dev->net_ns = ns;
    dev->mac[0] = 0x02;
    dev->mac[1] = 0x00;
    dev->mac[2] = 0x00;
    dev->mac[3] = 0x00;
    dev->mac[4] = 0x00;
    dev->mac[5] = (uint8_t)(g_iface_count + 1);
    net_iface_seed_ip6(dev);
    init_waitqueue_head(&dev->rx_wq);
    g_ifaces[g_iface_count++] = dev;
    return dev;
}

net_iface_t *net_iface_create_veth(const char *name, const char *peer_name,
                                   uint32_t ns)
{
    if (!name || !peer_name || !*name || !*peer_name ||
        strcmp(name, peer_name) == 0 || g_iface_count + 2 > NET_MAX_IFACES)
        return NULL;
    for (int i = 0; i < g_iface_count; i++)
        if (g_ifaces[i]->net_ns == ns &&
            (strcmp(g_ifaces[i]->name, name) == 0 ||
             strcmp(g_ifaces[i]->name, peer_name) == 0))
            return NULL;
    net_iface_t *a = (net_iface_t *)kalloc(sizeof(net_iface_t));
    net_iface_t *b = (net_iface_t *)kalloc(sizeof(net_iface_t));
    if (!a || !b) { if (a) kfree(a); if (b) kfree(b); return NULL; }
    memset(a, 0, sizeof(*a));
    memset(b, 0, sizeof(*b));
    strncpy(a->name, name, NET_NAME_LEN - 1);
    strncpy(b->name, peer_name, NET_NAME_LEN - 1);
    for (int k = 0; k < 2; k++) {
        net_iface_t *d = k ? b : a;
        d->type = NET_IFACE_VETH;
        d->mtu = NET_MTU_ETHERNET;
        d->dynamic = 1;
        d->transmit = net_veth_transmit;
        d->net_ns = ns;
        d->mac[0] = 0x02; d->mac[1] = 0x7a; d->mac[2] = 0x00;
        d->mac[3] = 0x00; d->mac[4] = 0x00;
        d->mac[5] = (uint8_t)(g_iface_count + k + 1);
        net_iface_seed_ip6(d);
        init_waitqueue_head(&d->rx_wq);
    }
    a->peer = b;
    b->peer = a;
    g_ifaces[g_iface_count++] = a;
    g_ifaces[g_iface_count++] = b;
    return a;
}

int net_iface_remove(net_iface_t *iface)
{
    if (!iface || !iface->dynamic) return -EINVAL;
    net_iface_t *peer = iface->peer;
    for (int i = 0; i < g_iface_count; i++) {
        if (g_ifaces[i] != iface && g_ifaces[i] != peer) continue;
        net_iface_t *victim = g_ifaces[i];
        for (int j = i; j + 1 < g_iface_count; j++)
            g_ifaces[j] = g_ifaces[j + 1];
        g_iface_count--;
        victim->peer = NULL;
        if (victim->rx_head) {
            while (victim->rx_head) {
                net_pkt_t *p = victim->rx_head;
                victim->rx_head = p->next;
                pool_put(p);
            }
        }
        kfree(victim);
        if (victim == iface) break;
        i--;
    }
    return 0;
}

int net_iface_rename(net_iface_t *iface, const char *name)
{
    if (!iface || !name || !*name) return -EINVAL;
    for (int i = 0; i < g_iface_count; i++)
        if (g_ifaces[i] != iface && g_ifaces[i]->net_ns == iface->net_ns &&
            strcmp(g_ifaces[i]->name, name) == 0)
            return -EEXIST;
    strncpy(iface->name, name, NET_NAME_LEN - 1);
    iface->name[NET_NAME_LEN - 1] = 0;
    return 0;
}

int net_register_iface(net_iface_t *iface)
{
    if (!iface || g_iface_count >= NET_MAX_IFACES)
        return -1;
    if (!iface->net_ns) iface->net_ns = net_cur_ns();
    for (int i = 0; i < g_iface_count; i++)
        if (g_ifaces[i]->net_ns == iface->net_ns &&
            strcmp(g_ifaces[i]->name, iface->name) == 0)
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
    uint32_t ns = net_cur_ns();
    for (int i = 0; i < g_iface_count; i++) {
        if (g_ifaces[i]->net_ns == ns && strcmp(g_ifaces[i]->name, name) == 0)
            return g_ifaces[i];
    }
    return NULL;
}

net_iface_t *net_get_iface(int index)
{
    uint32_t ns = net_cur_ns();
    for (int i = 0; i < g_iface_count; i++) {
        if (g_ifaces[i]->net_ns != ns) continue;
        if (index-- == 0) return g_ifaces[i];
    }
    return NULL;
}

int net_iface_index(const net_iface_t *iface)
{
    if (!iface) return 0;
    int idx = 1;
    for (int i = 0; i < g_iface_count; i++) {
        if (g_ifaces[i] == iface) return idx;
        if (g_ifaces[i]->net_ns == iface->net_ns) idx++;
    }
    return 0;
}

net_iface_t *net_iface_by_index(uint32_t ns, int index)
{
    if (index <= 0) return NULL;
    for (int i = 0; i < g_iface_count; i++) {
        if (g_ifaces[i]->net_ns != ns) continue;
        if (--index == 0) return g_ifaces[i];
    }
    return NULL;
}

uint32_t net_current_ns(void)
{
    return net_active_ns();
}

uint32_t net_ns_from_pid(int pid)
{
    if (pid <= 0) return 0;
    extern task_struct_t *find_task_by_pid(uint32_t pid);
    task_struct_t *t = find_task_by_pid((uint32_t)pid);
    if (!t || !t->ns) return 0;
    return t->ns->net_ns;
}

int net_iface_move(net_iface_t *iface, uint32_t target_ns)
{
    if (!iface || !target_ns) return -EINVAL;
    if (iface->net_ns == target_ns) return 0;
    iface->net_ns = target_ns;
    return 0;
}

int net_iface_count(void)
{
    uint32_t ns = net_cur_ns();
    int n = 0;
    for (int i = 0; i < g_iface_count; i++)
        if (g_ifaces[i]->net_ns == ns) n++;
    return n;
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
        if (iface->type == NET_IFACE_ETHERNET || iface->type == NET_IFACE_VETH)
            sock_packet_deliver_tx(iface, data, len);
    } else {
        iface->stats.tx_dropped++;
    }
    return ret;
}

void net_rx(net_iface_t *iface, const uint8_t *data, uint32_t len)
{
    if (!iface || !data || len == 0 || len > NET_MAX_FRAME)
        return;

    uint32_t prev_rx_ns = g_rx_ns;
    g_rx_ns = iface->net_ns;
    iface->stats.rx_packets++;
    iface->stats.rx_bytes += len;

    /* AF_PACKET taps see every Ethernet frame before protocol demux. */
    if (iface->type == NET_IFACE_ETHERNET || iface->type == NET_IFACE_VETH)
        sock_packet_deliver(iface, data, len);

    /* ARP/IPv4/UDP/TCP/ICMP/DHCP are consumed by the stack.  Other frames
     * stay in the legacy raw queue for diagnostics. */
    if (net_proto_rx(iface, data, len)) {
        g_rx_ns = prev_rx_ns;
        return;
    }
    g_rx_ns = prev_rx_ns;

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
    net_ipv6_timer_tick();
    net_tcp_timer_tick();
    sock_timer_tick();
}

void net_init(void)
{
    printk("[NET] Initializing networking core...\n");
    pool_init();
    sock_init();
    net_route_init();

    extern void loopback_init(void);
    loopback_init();

    printk("[NET] %d interface(s) registered\n", g_iface_count);
}
