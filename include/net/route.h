#ifndef NET_ROUTE_H
#define NET_ROUTE_H

#include <stdint.h>
#include "net/net.h"

#define NET_MAX_ROUTES 96
#define NET_MAX_RULES  32
#define NET_MAX_ADDRS  64

typedef struct net_route_entry {
    int used;
    uint32_t net_ns;
    uint8_t family;          /* AF_INET / AF_INET6 */
    uint8_t dst[16];
    uint8_t dst_len;
    uint8_t gw[16];
    uint8_t has_gw;
    net_iface_t *iface;      /* NULL = unresolved */
    uint32_t table;
    uint32_t metric;
    uint8_t protocol;
    uint8_t scope;
    uint8_t type;
} net_route_entry_t;

typedef struct net_rule_entry {
    int used;
    uint32_t net_ns;
    uint32_t priority;
    uint32_t table;
    uint8_t family;
    uint8_t src_len;
    uint8_t src[16];
    uint8_t dst_len;
    uint8_t dst[16];
    uint8_t action;          /* RTN_UNICAST = lookup table */
} net_rule_entry_t;

void net_route_init(void);

/* Secondary/primary address table. */
int net_addr_add(net_iface_t *iface, uint8_t family, const uint8_t *addr,
                 uint8_t prefix, int replace);
int net_addr_del(net_iface_t *iface, uint8_t family, const uint8_t *addr);
int net_addr_count(net_iface_t *iface);
int net_addr_get(net_iface_t *iface, int index, uint8_t *family,
                 uint8_t addr[16], uint8_t *prefix, uint8_t *is_primary);
int net_iface_has_addr(const net_iface_t *iface, uint8_t family,
                       const uint8_t *addr);
int net_iface_has_subnet4(const net_iface_t *iface, const uint8_t dst[4],
                          uint8_t *prefix_out);
int net_iface_has_subnet6(const net_iface_t *iface, const uint8_t dst[16],
                          uint8_t *prefix_out);

/* Longest-prefix route lookup + default route operations. */
int net_route4_lookup(const uint8_t dst[4], net_iface_t **out, uint8_t gw[4]);
int net_route6_lookup(const uint8_t dst[16], net_iface_t **out, uint8_t gw[16]);
int net_route4_gateway(const net_iface_t *iface, const uint8_t dst[4],
                       uint8_t gw[4]);
int net_route6_gateway(const net_iface_t *iface, const uint8_t dst[16],
                       uint8_t gw[16]);

int net_route_entry_add(const net_route_entry_t *e);
int net_route_entry_del(uint8_t family, uint8_t dst_len, const uint8_t *dst,
                        const uint8_t *gw, net_iface_t *iface,
                        uint32_t table);
int net_route_entry_count(void);
int net_route_entry_get(int index, net_route_entry_t *out);

int net_rule_add(const net_rule_entry_t *e);
int net_rule_del(uint32_t priority, uint8_t family, uint8_t dst_len,
                 const uint8_t *dst, uint8_t src_len, const uint8_t *src);
int net_rule_count(void);
int net_rule_get(int index, net_rule_entry_t *out);
int net_rule_default_get(int index, net_rule_entry_t *out);
void net_route_ns_purge(uint32_t ns);
void net_iface_addrs_clear(net_iface_t *iface);

#endif
