/* ============================================================================
 * Scepter Kernel - Ethernet ARP cache and pending-packet queue
 * ========================================================================= */

#include "net/net.h"
#include "kernel/netns.h"
#include "lib/string.h"
#include "errno.h"

#define ETH_HDR_LEN     14
#define ETH_TYPE_ARP    0x0806
#define ETH_TYPE_IPV4   0x0800
#define ARP_HRD_ETH     1
#define ARP_OP_REQUEST  1
#define ARP_OP_REPLY    2
#define ARP_PLEN        28

#define ARP_CACHE_SIZE  16
#define ARP_PENDING_MAX 16
#define ARP_FRAME_MAX   (14 + 1500)

typedef struct {
    int      used;
    uint8_t  ip[4];
    uint8_t  mac[6];
    uint32_t expires;
    uint32_t net_ns;
} arp_entry_t;

typedef struct {
    int          used;
    net_iface_t *iface;
    uint8_t      next_hop[4];
    uint32_t     len;
    uint32_t     expires;
    uint8_t      frame[ARP_FRAME_MAX];
} arp_pending_t;

static arp_entry_t  g_cache[ARP_CACHE_SIZE];
static arp_pending_t g_pending[ARP_PENDING_MAX];

static void put_eth(uint8_t *p, uint16_t type)
{
    net_wr16(p + 12, type);
}

static void send_arp_request(net_iface_t *iface, const uint8_t target[4])
{
    uint8_t frame[ETH_HDR_LEN + ARP_PLEN];
    memset(frame, 0, sizeof(frame));
    memset(frame, 0xff, 6);                       /* broadcast */
    memcpy(frame + 6, iface->mac, 6);
    put_eth(frame, ETH_TYPE_ARP);
    uint8_t *a = frame + ETH_HDR_LEN;
    net_wr16(a + 0, ARP_HRD_ETH);
    net_wr16(a + 2, ETH_TYPE_IPV4);
    a[4] = NET_MAC_LEN;
    a[5] = 4;
    net_wr16(a + 6, ARP_OP_REQUEST);
    memcpy(a + 8, iface->mac, 6);
    memcpy(a + 14, iface->ip, 4);
    /* tha is zero */
    memcpy(a + 24, target, 4);
    net_transmit(iface, frame, sizeof(frame));
}

static int arp_lookup(const uint8_t ip[4], uint8_t mac_out[6], uint32_t now)
{
    for (int i = 0; i < ARP_CACHE_SIZE; i++) {
        if (!g_cache[i].used)
            continue;
        if ((int32_t)(g_cache[i].expires - now) <= 0) {
            g_cache[i].used = 0;
            continue;
        }
        if (g_cache[i].net_ns == net_active_ns() &&
            memcmp(g_cache[i].ip, ip, 4) == 0) {
            memcpy(mac_out, g_cache[i].mac, 6);
            return 1;
        }
    }
    return 0;
}

static void arp_flush_pending(const uint8_t ip[4], const uint8_t mac[6])
{
    for (int i = 0; i < ARP_PENDING_MAX; i++) {
        arp_pending_t *p = &g_pending[i];
        if (!p->used || memcmp(p->next_hop, ip, 4) != 0 ||
            (p->iface && p->iface->net_ns != net_active_ns()))
            continue;
        if (p->len >= 14) {
            memcpy(p->frame, mac, 6);
            net_transmit(p->iface, p->frame, p->len);
        }
        p->used = 0;
    }
}

static void arp_learn(const uint8_t ip[4], const uint8_t mac[6], uint32_t now)
{
    if ((ip[0] == 0 && ip[1] == 0 && ip[2] == 0 && ip[3] == 0) ||
        (mac[0] & 1) || ip[0] >= 224)
        return;

    int slot = -1;
    for (int i = 0; i < ARP_CACHE_SIZE; i++) {
        if (g_cache[i].used && g_cache[i].net_ns == net_active_ns() &&
            memcmp(g_cache[i].ip, ip, 4) == 0) {
            slot = i;
            break;
        }
        if (!g_cache[i].used && slot < 0)
            slot = i;
    }
    if (slot < 0) {
        /* Replace the entry closest to expiry. */
        slot = 0;
        for (int i = 1; i < ARP_CACHE_SIZE; i++)
            if ((int32_t)(g_cache[i].expires - g_cache[slot].expires) < 0)
                slot = i;
    }
    g_cache[slot].used = 1;
    memcpy(g_cache[slot].ip, ip, 4);
    memcpy(g_cache[slot].mac, mac, 6);
    g_cache[slot].expires = now + NET_ARP_TTL_TICKS;
    g_cache[slot].net_ns = net_active_ns();
    arp_flush_pending(ip, mac);
}

int net_arp_get(int index, uint8_t ip[4], uint8_t mac[6], uint32_t *expires)
{
    uint32_t now = net_now_ticks();
    int seen = 0;
    for (int i = 0; i < ARP_CACHE_SIZE; i++) {
        if (!g_cache[i].used)
            continue;
        if ((int32_t)(g_cache[i].expires - now) <= 0) {
            g_cache[i].used = 0;
            continue;
        }
        if (g_cache[i].net_ns != net_active_ns())
            continue;
        if (seen != index) {
            seen++;
            continue;
        }
        memcpy(ip, g_cache[i].ip, 4);
        memcpy(mac, g_cache[i].mac, 6);
        if (expires)
            *expires = g_cache[i].expires;
        return 1;
    }
    return 0;
}

int net_arp_add(net_iface_t *iface, const uint8_t ip[4], const uint8_t mac[6])
{
    uint32_t saved_ns = net_active_ns();
    (void)iface;
    arp_learn(ip, mac, net_now_ticks());
    (void)saved_ns;
    return 0;
}

int net_arp_del(const uint8_t ip[4])
{
    uint32_t ns = net_active_ns();
    for (int i = 0; i < ARP_CACHE_SIZE; i++) {
        if (g_cache[i].used && g_cache[i].net_ns == ns &&
            memcmp(g_cache[i].ip, ip, 4) == 0) {
            g_cache[i].used = 0;
            return 0;
        }
    }
    return -ENOENT;
}

void net_arp_timer_tick(void)
{
    uint32_t now = net_now_ticks();
    for (int i = 0; i < ARP_CACHE_SIZE; i++)
        if (g_cache[i].used && (int32_t)(g_cache[i].expires - now) <= 0)
            g_cache[i].used = 0;
    for (int i = 0; i < ARP_PENDING_MAX; i++)
        if (g_pending[i].used && (int32_t)(g_pending[i].expires - now) <= 0)
            g_pending[i].used = 0;
}

void net_arp_rx(net_iface_t *iface, const uint8_t *frame, uint32_t len)
{
    if ((iface->type != NET_IFACE_ETHERNET && iface->type != NET_IFACE_VETH) ||
        len < ETH_HDR_LEN + ARP_PLEN)
        return;
    if (net_rd16(frame + 12) != ETH_TYPE_ARP)
        return;
    const uint8_t *a = frame + ETH_HDR_LEN;
    if (net_rd16(a + 0) != ARP_HRD_ETH || net_rd16(a + 2) != ETH_TYPE_IPV4 ||
        a[4] != NET_MAC_LEN || a[5] != 4)
        return;

    uint16_t op = net_rd16(a + 6);
    const uint8_t *sha = a + 8;
    const uint8_t *spa = a + 14;
    uint32_t now = net_now_ticks();
    arp_learn(spa, sha, now);

    if (op != ARP_OP_REQUEST)
        return;
    if (memcmp(a + 24, iface->ip, 4) != 0)
        return;
    if (iface->ip[0] == 0 && iface->ip[1] == 0 &&
        iface->ip[2] == 0 && iface->ip[3] == 0)
        return;

    uint8_t reply[ETH_HDR_LEN + ARP_PLEN];
    memcpy(reply + 0, sha, 6);
    memcpy(reply + 6, iface->mac, 6);
    put_eth(reply, ETH_TYPE_ARP);
    uint8_t *r = reply + ETH_HDR_LEN;
    net_wr16(r + 0, ARP_HRD_ETH);
    net_wr16(r + 2, ETH_TYPE_IPV4);
    r[4] = NET_MAC_LEN;
    r[5] = 4;
    net_wr16(r + 6, ARP_OP_REPLY);
    memcpy(r + 8, iface->mac, 6);
    memcpy(r + 14, iface->ip, 4);
    memcpy(r + 18, sha, 6);
    memcpy(r + 24, spa, 4);
    net_transmit(iface, reply, sizeof(reply));
}

/* Send a complete Ethernet frame, resolving next_hop through ARP.  If the
 * mapping is unknown, the frame is queued and an ARP request is emitted. */
int net_arp_send_frame(net_iface_t *iface, const uint8_t next_hop[4],
                       const uint8_t *frame, uint32_t len)
{
    if (iface->type != NET_IFACE_ETHERNET)
        return net_transmit(iface, frame, len);
    if (len < ETH_HDR_LEN || len > ARP_FRAME_MAX)
        return -1;

    uint8_t mac[6];
    uint32_t now = net_now_ticks();
    if (arp_lookup(next_hop, mac, now)) {
        uint8_t tmp[ARP_FRAME_MAX];
        memcpy(tmp, frame, len);
        memcpy(tmp, mac, 6);
        return net_transmit(iface, tmp, len);
    }

    /* Broadcast destination (255.255.255.255) is never ARP resolved. */
    if (next_hop[0] == 255 && next_hop[1] == 255 &&
        next_hop[2] == 255 && next_hop[3] == 255) {
        uint8_t tmp[ARP_FRAME_MAX];
        memcpy(tmp, frame, len);
        memset(tmp, 0xff, 6);
        return net_transmit(iface, tmp, len);
    }

    arp_pending_t *slot = NULL;
    for (int i = 0; i < ARP_PENDING_MAX; i++) {
        if (!g_pending[i].used) {
            slot = &g_pending[i];
            break;
        }
    }
    if (!slot) {
        /* Drop the oldest pending frame to keep the queue moving. */
        slot = &g_pending[0];
        for (int i = 1; i < ARP_PENDING_MAX; i++)
            if ((int32_t)(g_pending[i].expires - slot->expires) < 0)
                slot = &g_pending[i];
    }
    slot->used = 1;
    slot->iface = iface;
    memcpy(slot->next_hop, next_hop, 4);
    slot->len = len;
    memcpy(slot->frame, frame, len);
    slot->expires = now + 3 * 100;   /* pending timeout: 3 s */
    send_arp_request(iface, next_hop);
    return 0;
}
