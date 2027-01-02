#ifndef NET_NET_H
#define NET_NET_H

#include <stdint.h>
#include <stddef.h>
#include "kernel/sched.h"

/* =========================================================================
 * Scepter networking core
 *
 * Interface registry, packet receive queues, checksums, route selection and
 * the driver-facing transmit/receive API.  Protocol implementations live in
 * net/arp.c, ipv4.c, icmp.c, udp.c, tcp.c, dhcp.c and socket.c.
 * ========================================================================= */

#define NET_MAX_FRAME       2048
#define NET_MAC_LEN         6
#define NET_NAME_LEN        16
#define NET_MAX_IFACES      8

#define NET_IFACE_LOOPBACK  1
#define NET_IFACE_ETHERNET  2
#define NET_IFACE_DUMMY     3
#define NET_IFACE_VETH      4

#define NET_IF_UP           0x0001
#define NET_IF_LOOPBACK     0x0002

#define NET_MTU_ETHERNET    1500
#define NET_MTU_LOOPBACK    65536

#define NET_ARP_TTL_TICKS   (120 * 100)

typedef struct {
    uint32_t rx_packets;
    uint32_t tx_packets;
    uint32_t rx_bytes;
    uint32_t tx_bytes;
    uint32_t rx_dropped;
    uint32_t tx_dropped;
} net_stats_t;

struct net_iface;

typedef int (*net_transmit_fn)(struct net_iface *iface,
                               const uint8_t *data, uint32_t len);

typedef struct net_pkt {
    struct net_pkt *next;
    struct net_iface *iface;
    uint32_t        len;
    uint8_t         data[NET_MAX_FRAME];
} net_pkt_t;

typedef struct net_iface {
    char            name[NET_NAME_LEN];
    uint8_t         mac[NET_MAC_LEN];
    uint8_t         ip[4];
    uint8_t         netmask[4];
    uint8_t         gw[4];
    uint8_t         dns[4];
    uint8_t         ip6[16];      /* IPv6 link-local address (EUI-64 / ::1) */
    uint8_t         ip6_global[16]; /* SLAAC or DHCPv6 global address */
    uint8_t         ip6_gw[16];     /* IPv6 default router */
    uint8_t         ip6_dns[16];    /* DHCPv6 DNS server (first) */
    uint8_t         ip6_prefix_len; /* prefix length of ip6_global */
    uint8_t         ip6_dad_active;
    uint8_t         ip6_dad_probes;
    uint32_t        ip6_dad_at;
    uint8_t         ip6_dad_target[16];
    uint8_t         ip6_pd_prefix[16];
    uint8_t         ip6_pd_len;
    uint32_t        ip6_pd_valid;
    uint32_t        mtu;
    uint32_t        type;
    uint32_t        flags;
    uint32_t        net_ns;       /* network namespace owner */
    net_stats_t     stats;
    net_transmit_fn transmit;
    struct net_iface *peer;       /* veth pair endpoint */
    uint8_t         dynamic;      /* allocated by rtnetlink */
    net_pkt_t      *rx_head;
    net_pkt_t      *rx_tail;
    uint32_t        rx_count;
    wait_queue_head_t rx_wq;
} net_iface_t;

int net_arp_send_frame(net_iface_t *iface, const uint8_t next_hop[4],
                         const uint8_t *frame, uint32_t len);
void net_arp_timer_tick(void);
int net_arp_get(int index, uint8_t ip[4], uint8_t mac[6], uint32_t *expires);
int net_arp_add(net_iface_t *iface, const uint8_t ip[4], const uint8_t mac[6]);
int net_arp_del(const uint8_t ip[4]);


/* Raw-frame userspace ABI retained for compatibility; Linux AF_PACKET is a
 * separate future item. */
typedef struct net_ifconfig {
    char     name[NET_NAME_LEN];
    uint8_t  mac[NET_MAC_LEN];
    uint8_t  ip[4];
    uint8_t  netmask[4];
    uint8_t  gw[4];
    uint8_t  _pad[2];
    uint32_t mtu;
    uint32_t flags;
    uint32_t rx_packets;
    uint32_t tx_packets;
    uint32_t rx_bytes;
    uint32_t tx_bytes;
    uint32_t rx_dropped;
    uint32_t tx_dropped;
} net_ifconfig_t;

/* ---- core (net/net.c) ---- */
void net_init(void);
int  net_register_iface(net_iface_t *iface);
net_iface_t *net_find_iface(const char *name);
net_iface_t *net_get_iface(int index);
int  net_iface_count(void);
net_iface_t *net_iface_by_index(uint32_t ns, int index);
int  net_iface_index(const net_iface_t *iface);
uint32_t net_current_ns(void);
uint32_t net_ns_from_pid(int pid);
int  net_iface_move(net_iface_t *iface, uint32_t target_ns);
net_iface_t *net_iface_create_dummy(const char *name, uint32_t ns);
net_iface_t *net_iface_create_veth(const char *name, const char *peer_name,
                                   uint32_t ns);
int  net_iface_remove(net_iface_t *iface);
int  net_iface_rename(net_iface_t *iface, const char *name);
int  net_transmit(net_iface_t *iface, const uint8_t *data, uint32_t len);
void net_rx(net_iface_t *iface, const uint8_t *data, uint32_t len);
int  net_poll(net_iface_t *iface);
int  net_recv(net_iface_t *iface, uint8_t *buf, uint32_t buflen);
void net_set_ip(net_iface_t *iface, const uint8_t ip[4],
                const uint8_t netmask[4], const uint8_t gw[4]);
void net_set_dns(net_iface_t *iface, const uint8_t dns[4]);
void net_set_mac(net_iface_t *iface, const uint8_t mac[6]);
uint32_t net_now_ticks(void);
void net_timer_tick(void);

/* ---- checksums and byte order helpers ---- */
uint16_t net_checksum(const void *data, uint32_t len);
uint16_t net_checksum_pseudo(const uint8_t src[4], const uint8_t dst[4],
                             uint8_t proto, const void *data, uint32_t len);
uint16_t net_checksum_pseudo6(const uint8_t src[16], const uint8_t dst[16],
                              uint8_t proto, const void *data, uint32_t len);

static inline uint16_t net_rd16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}
static inline uint32_t net_rd32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}
static inline void net_wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}
static inline void net_wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/* ---- IPv4 routing / transmit (net/ipv4.c) ---- */
int net_route(const uint8_t dst[4], net_iface_t **out);
int net_ipv4_send_on(net_iface_t *iface, const uint8_t src[4],
                     const uint8_t dst[4], uint8_t proto,
                     const void *payload, uint32_t len);
int net_ipv4_send(const uint8_t src[4], const uint8_t dst[4],
                  uint8_t proto, const void *payload, uint32_t len);

/* ---- IPv6 routing / transmit (net/ipv6.c) ---- */
int net_route6(const uint8_t dst[16], net_iface_t **out);
int net_ipv6_src_for(net_iface_t *iface, const uint8_t dst[16], uint8_t src[16]);
void net_ndp_start(net_iface_t *iface);
void net_ndp_rx(net_iface_t *iface, const uint8_t src[16],
                const uint8_t dst[16], const uint8_t *data, uint32_t len);
void net_ndp_timer_tick(void);
void net_dhcp6_start(net_iface_t *iface);
void net_dhcp6_rx(net_iface_t *iface, const uint8_t src[16],
                  const uint8_t *data, uint32_t len);
void net_dhcp6_timer_tick(void);
int net_ndp_lookup(net_iface_t *iface, const uint8_t addr[16], uint8_t mac[6]);
void net_ndp_send_ns(net_iface_t *iface, const uint8_t target[16]);
void net_ndp_send_dad_ns(net_iface_t *iface, const uint8_t target[16]);
void net_dad_start(net_iface_t *iface, const uint8_t addr[16]);
void net_ipv6_ndp_resolved(net_iface_t *iface, const uint8_t addr[16], const uint8_t mac[6]);
void net_ipv6_timer_tick(void);
int net_ip_forward_enabled(void);
int net_ndp_add(net_iface_t *iface, const uint8_t addr[16], const uint8_t mac[6]);
int net_ndp_del(const uint8_t addr[16]);
int net_ndp_get(int index, uint8_t addr[16], uint8_t mac[6], uint32_t *expires);
int net_ipv6_send_on(net_iface_t *iface, const uint8_t src[16],
                     const uint8_t dst[16], uint8_t nexthdr,
                     const void *payload, uint32_t len);

/* ---- protocol receive hooks ---- */
int net_proto_rx(net_iface_t *iface, const uint8_t *data, uint32_t len);
void net_arp_rx(net_iface_t *iface, const uint8_t *frame, uint32_t len);
void net_ipv4_rx(net_iface_t *iface, const uint8_t *ip, uint32_t len,
                 const uint8_t *src_mac);
void net_icmp_rx(net_iface_t *iface, const uint8_t src_ip[4],
                 const uint8_t dst_ip[4], const uint8_t *ip_packet,
                 uint32_t ip_len, uint32_t ihl);
void net_udp_rx(net_iface_t *iface, const uint8_t src_ip[4],
                const uint8_t dst_ip[4], const uint8_t *data, uint32_t len);
void net_tcp_rx(net_iface_t *iface, const uint8_t src_ip[4],
                const uint8_t dst_ip[4], const uint8_t *data, uint32_t len);
void net_ipv6_rx(net_iface_t *iface, const uint8_t *ip, uint32_t len);
void net_icmp6_rx(net_iface_t *iface, const uint8_t src[16],
                  const uint8_t dst[16], const uint8_t *data, uint32_t len);
void net_udp6_rx(net_iface_t *iface, const uint8_t src[16],
                 const uint8_t dst[16], const uint8_t *data, uint32_t len);
void net_tcp6_rx(net_iface_t *iface, const uint8_t src[16],
                 const uint8_t dst[16], const uint8_t *data, uint32_t len);
void net_dhcp_rx(net_iface_t *iface, const uint8_t *data, uint32_t len);
void net_dhcp_start(net_iface_t *iface);
void net_dhcp_timer_tick(void);
void net_tcp_timer_tick(void);

#endif /* NET_NET_H */
