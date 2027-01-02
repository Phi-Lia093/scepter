/* ============================================================================
 * Per-network-namespace address, routing and policy-rule tables
 * ============================================================================ */
#include "net/route.h"
#include "kernel/netns.h"
#include "net/socket.h"
#include "lib/string.h"
#include "lib/printk.h"
#include "errno.h"

static net_route_entry_t g_routes[NET_MAX_ROUTES];
static net_rule_entry_t  g_rules[NET_MAX_RULES];
static uint8_t           g_sec_addrs[NET_MAX_ADDRS][16];
static uint8_t           g_sec_family[NET_MAX_ADDRS];
static uint8_t           g_sec_prefix[NET_MAX_ADDRS];
static uint8_t           g_sec_flags[NET_MAX_ADDRS];
static net_iface_t      *g_sec_iface[NET_MAX_ADDRS];

void net_route_init(void)
{
    memset(g_routes, 0, sizeof(g_routes));
    memset(g_rules, 0, sizeof(g_rules));
    memset(g_sec_addrs, 0, sizeof(g_sec_addrs));
    memset(g_sec_family, 0, sizeof(g_sec_family));
    memset(g_sec_prefix, 0, sizeof(g_sec_prefix));
    memset(g_sec_flags, 0, sizeof(g_sec_flags));
    memset(g_sec_iface, 0, sizeof(g_sec_iface));
}

static int prefix_match(const uint8_t *dst, const uint8_t *net, uint8_t len)
{
    if (len > 128) return 0;
    int full = len / 8, rem = len % 8;
    if (full && memcmp(dst, net, (size_t)full) != 0)
        return 0;
    if (rem) {
        uint8_t mask = (uint8_t)(0xffu << (8 - rem));
        if ((dst[full] & mask) != (net[full] & mask))
            return 0;
    }
    return 1;
}

static int mask_len4(const uint8_t m[4])
{
    int n = 0;
    for (int i = 0; i < 4; i++) {
        uint8_t b = m[i];
        while (b & 0x80) { n++; b <<= 1; }
    }
    return n;
}

static void mask_from_len4(uint8_t out[4], uint8_t prefix)
{
    uint32_t m = prefix >= 32 ? 0xffffffffu :
                 (prefix ? 0xffffffffu << (32 - prefix) : 0);
    out[0] = (uint8_t)(m >> 24); out[1] = (uint8_t)(m >> 16);
    out[2] = (uint8_t)(m >> 8); out[3] = (uint8_t)m;
}

static int primary4(const net_iface_t *iface, uint8_t addr[4], uint8_t *prefix)
{
    if (iface->ip[0] || iface->ip[1] || iface->ip[2] || iface->ip[3]) {
        memcpy(addr, iface->ip, 4);
        *prefix = (uint8_t)mask_len4(iface->netmask);
        return 1;
    }
    return 0;
}

static int primary6_ll(const net_iface_t *iface, uint8_t addr[16], uint8_t *prefix)
{
    if (iface->ip6[0] | iface->ip6[1] | iface->ip6[14] | iface->ip6[15]) {
        memcpy(addr, iface->ip6, 16);
        *prefix = 64;
        return 1;
    }
    return 0;
}

static int primary6_gl(const net_iface_t *iface, uint8_t addr[16], uint8_t *prefix)
{
    if (iface->ip6_global[0] | iface->ip6_global[1] |
        iface->ip6_global[14] | iface->ip6_global[15]) {
        memcpy(addr, iface->ip6_global, 16);
        *prefix = iface->ip6_prefix_len ? iface->ip6_prefix_len : 64;
        return 1;
    }
    return 0;
}

int net_addr_add(net_iface_t *iface, uint8_t family, const uint8_t *addr,
                 uint8_t prefix, int replace)
{
    if (!iface || !addr) return -EINVAL;
    if (family == AF_INET && prefix > 32) return -EINVAL;
    if (family == AF_INET6 && prefix > 128) return -EINVAL;
    if (family == AF_INET) {
        if (memcmp(iface->ip, addr, 4) == 0) {
            mask_from_len4(iface->netmask, prefix);
            return 0;
        }
        if ((iface->ip[0] | iface->ip[1] | iface->ip[2] | iface->ip[3]) == 0) {
            memcpy(iface->ip, addr, 4);
            mask_from_len4(iface->netmask, prefix);
            return 0;
        }
    } else if (family == AF_INET6) {
        if (memcmp(iface->ip6_global, addr, 16) == 0) {
            iface->ip6_prefix_len = prefix;
            return 0;
        }
        if (addr[0] == 0xfe && addr[1] == 0x80 &&
            memcmp(iface->ip6, addr, 16) == 0)
            return 0;
        if ((iface->ip6_global[0] | iface->ip6_global[1] |
             iface->ip6_global[14] | iface->ip6_global[15]) == 0) {
            memcpy(iface->ip6_global, addr, 16);
            iface->ip6_prefix_len = prefix ? prefix : 64;
            net_dad_start(iface, addr);
            return 0;
        }
    } else {
        return -EAFNOSUPPORT;
    }
    for (int i = 0; i < NET_MAX_ADDRS; i++) {
        if (g_sec_iface[i] == iface && g_sec_family[i] == family &&
            memcmp(g_sec_addrs[i], addr, family == AF_INET ? 4 : 16) == 0) {
            g_sec_prefix[i] = prefix;
            return 0;
        }
        if (!g_sec_iface[i]) {
            g_sec_iface[i] = iface;
            g_sec_family[i] = family;
            memcpy(g_sec_addrs[i], addr, family == AF_INET ? 4 : 16);
            g_sec_prefix[i] = prefix;
            (void)replace;
            return 0;
        }
    }
    return -ENOSPC;
}

int net_addr_del(net_iface_t *iface, uint8_t family, const uint8_t *addr)
{
    if (!iface || !addr) return -EINVAL;
    if (family == AF_INET && memcmp(iface->ip, addr, 4) == 0) {
        memset(iface->ip, 0, 4);
        memset(iface->netmask, 0, 4);
        return 0;
    }
    if (family == AF_INET6 && memcmp(iface->ip6_global, addr, 16) == 0) {
        memset(iface->ip6_global, 0, 16);
        iface->ip6_prefix_len = 0;
        return 0;
    }
    for (int i = 0; i < NET_MAX_ADDRS; i++) {
        if (g_sec_iface[i] == iface && g_sec_family[i] == family &&
            memcmp(g_sec_addrs[i], addr, family == AF_INET ? 4 : 16) == 0) {
            g_sec_iface[i] = NULL;
            g_sec_family[i] = 0;
            memset(g_sec_addrs[i], 0, 16);
            return 0;
        }
    }
    return -EADDRNOTAVAIL;
}

int net_addr_count(net_iface_t *iface)
{
    if (!iface) return 0;
    int n = 0;
    uint8_t a[16], pfx;
    if (primary4(iface, a, &pfx)) n++;
    if (primary6_gl(iface, a, &pfx)) n++;
    if (primary6_ll(iface, a, &pfx)) n++;
    for (int i = 0; i < NET_MAX_ADDRS; i++)
        if (g_sec_iface[i] == iface) n++;
    return n;
}

int net_addr_get(net_iface_t *iface, int index, uint8_t *family,
                 uint8_t addr[16], uint8_t *prefix, uint8_t *is_primary)
{
    if (!iface || index < 0) return 0;
    uint8_t a[16], pfx = 0;
    memset(a, 0, sizeof(a));
    if (primary4(iface, a, &pfx)) {
        if (index-- == 0) {
            *family = AF_INET; memcpy(addr, a, 4); *prefix = pfx;
            if (is_primary) *is_primary = 1;
            return 1;
        }
    }
    if (primary6_gl(iface, a, &pfx)) {
        if (index-- == 0) {
            *family = AF_INET6; memcpy(addr, a, 16); *prefix = pfx;
            if (is_primary) *is_primary = 1;
            return 1;
        }
    }
    if (primary6_ll(iface, a, &pfx)) {
        if (index-- == 0) {
            *family = AF_INET6; memcpy(addr, a, 16); *prefix = pfx;
            if (is_primary) *is_primary = 0;
            return 1;
        }
    }
    for (int i = 0; i < NET_MAX_ADDRS; i++) {
        if (g_sec_iface[i] != iface) continue;
        if (index-- == 0) {
            *family = g_sec_family[i];
            memcpy(addr, g_sec_addrs[i], 16);
            *prefix = g_sec_prefix[i];
            if (is_primary) *is_primary = 0;
            return 1;
        }
    }
    return 0;
}

int net_iface_has_addr(const net_iface_t *iface, uint8_t family,
                       const uint8_t *addr)
{
    if (!iface || !addr) return 0;
    if (family == AF_INET) {
        if (memcmp(iface->ip, addr, 4) == 0) return 1;
    } else if (family == AF_INET6) {
        if (memcmp(iface->ip6, addr, 16) == 0 ||
            memcmp(iface->ip6_global, addr, 16) == 0) return 1;
    }
    for (int i = 0; i < NET_MAX_ADDRS; i++)
        if (g_sec_iface[i] == iface && g_sec_family[i] == family &&
            memcmp(g_sec_addrs[i], addr, family == AF_INET ? 4 : 16) == 0)
            return 1;
    return 0;
}

int net_iface_has_subnet4(const net_iface_t *iface, const uint8_t dst[4],
                          uint8_t *prefix_out)
{
    if (!iface) return 0;
    {
        uint8_t a[4], pfx;
        if (primary4(iface, a, &pfx) && prefix_match(dst, a, pfx)) {
            if (prefix_out) *prefix_out = pfx;
            return 1;
        }
    }
    for (int i = 0; i < NET_MAX_ADDRS; i++) {
        if (g_sec_iface[i] == iface && g_sec_family[i] == AF_INET &&
            prefix_match(dst, g_sec_addrs[i], g_sec_prefix[i])) {
            if (prefix_out) *prefix_out = g_sec_prefix[i];
            return 1;
        }
    }
    return 0;
}

int net_iface_has_subnet6(const net_iface_t *iface, const uint8_t dst[16],
                          uint8_t *prefix_out)
{
    if (!iface) return 0;
    uint8_t a[16], pfx;
    if (primary6_gl(iface, a, &pfx) && prefix_match(dst, a, pfx)) {
        if (prefix_out) *prefix_out = pfx;
        return 1;
    }
    if (primary6_ll(iface, a, &pfx) && prefix_match(dst, a, pfx)) {
        if (prefix_out) *prefix_out = pfx;
        return 1;
    }
    for (int i = 0; i < NET_MAX_ADDRS; i++) {
        if (g_sec_iface[i] == iface && g_sec_family[i] == AF_INET6 &&
            prefix_match(dst, g_sec_addrs[i], g_sec_prefix[i])) {
            if (prefix_out) *prefix_out = g_sec_prefix[i];
            return 1;
        }
    }
    return 0;
}

static int route_lookup_table(uint32_t ns, uint8_t family, uint32_t table,
                              const uint8_t *dst, net_iface_t **out,
                              uint8_t gw[16])
{
    int best = -1, best_len = -1;
    uint32_t best_metric = 0xffffffffu;
    for (int i = 0; i < NET_MAX_ROUTES; i++) {
        net_route_entry_t *r = &g_routes[i];
        if (!r->used || r->net_ns != ns || r->family != family ||
            r->table != table)
            continue;
        if (r->dst_len > (family == AF_INET ? 32 : 128)) continue;
        if (!prefix_match(dst, r->dst, r->dst_len)) continue;
        if (r->dst_len > best_len ||
            (r->dst_len == best_len && r->metric < best_metric)) {
            best = i; best_len = r->dst_len; best_metric = r->metric;
        }
    }
    if (best >= 0) {
        net_route_entry_t *r = &g_routes[best];
        if (r->iface && (r->iface->flags & NET_IF_UP)) {
            *out = r->iface;
            if (gw) {
                memset(gw, 0, 16);
                if (r->has_gw)
                    memcpy(gw, r->gw, family == AF_INET ? 4 : 16);
                else
                    memcpy(gw, dst, family == AF_INET ? 4 : 16);
            }
            return 0;
        }
        if (r->has_gw && r->iface) {
            *out = r->iface;
            if (gw) memcpy(gw, r->gw, family == AF_INET ? 4 : 16);
            return 0;
        }
    }
    if (table == 255) {        /* local table: our own addresses */
        for (int i = 0; i < net_iface_count(); i++) {
            net_iface_t *iface = net_get_iface(i);
            if (iface && net_iface_has_addr(iface, family, dst)) {
                *out = iface;
                if (gw) memcpy(gw, dst, family == AF_INET ? 4 : 16);
                return 0;
            }
        }
        return -ENETUNREACH;
    }
    if (table == 254) {
        int cbest = -1, cbest_len = -1;
        for (int i = 0; i < net_iface_count(); i++) {
            net_iface_t *iface = net_get_iface(i);
            if (!iface || !(iface->flags & NET_IF_UP)) continue;
            if (iface->type == NET_IFACE_LOOPBACK) continue;
            uint8_t pfx = 0;
            int hit = family == AF_INET ?
                net_iface_has_subnet4(iface, dst, &pfx) :
                net_iface_has_subnet6(iface, dst, &pfx);
            if (hit && (int)pfx > cbest_len) {
                cbest = i; cbest_len = pfx;
            }
        }
        if (cbest >= 0) {
            *out = net_get_iface(cbest);
            if (gw) memcpy(gw, dst, family == AF_INET ? 4 : 16);
            return 0;
        }
        /* legacy default gateway stored on the interface (DHCP/SLAAC) */
        for (int i = 0; i < net_iface_count(); i++) {
            net_iface_t *iface = net_get_iface(i);
            if (!iface || !(iface->flags & NET_IF_UP) ||
                iface->type == NET_IFACE_LOOPBACK) continue;
            if (family == AF_INET &&
                (iface->gw[0] | iface->gw[1] | iface->gw[2] | iface->gw[3])) {
                *out = iface;
                if (gw) memcpy(gw, iface->gw, 4);
                return 0;
            }
            if (family == AF_INET6 && (iface->ip6_gw[0] | iface->ip6_gw[1] |
                                       iface->ip6_gw[14] | iface->ip6_gw[15])) {
                *out = iface;
                if (gw) memcpy(gw, iface->ip6_gw, 16);
                return 0;
            }
        }
    }
    return -ENETUNREACH;
}

static int rule_match(const net_rule_entry_t *r, uint8_t family,
                      const uint8_t *dst, const uint8_t *src)
{
    if (r->family != AF_UNSPEC && r->family != family) return 0;
    if (r->dst_len && !prefix_match(dst, r->dst, r->dst_len)) return 0;
    if (r->src_len) {
        if (!src || !prefix_match(src, r->src, r->src_len)) return 0;
    }
    return 1;
}

static int route_lookup(const uint8_t *dst, uint8_t family,
                        net_iface_t **out, uint8_t *gw)
{
    uint32_t ns = net_active_ns();
    if (family == AF_INET) {
        static const uint8_t lo[4] = {127, 0, 0, 1};
        if (dst[0] == 127) {
            net_iface_t *l = net_find_iface("lo");
            if (!l || !(l->flags & NET_IF_UP)) return -ENETUNREACH;
            *out = l;
            if (gw) memcpy(gw, dst, 4);
            return 0;
        }
        (void)lo;
    } else {
        int is_lo = 1;
        for (int i = 0; i < 15; i++) if (dst[i]) is_lo = 0;
        if (is_lo && dst[15] == 1) {
            net_iface_t *l = net_find_iface("lo");
            if (!l || !(l->flags & NET_IF_UP)) return -ENETUNREACH;
            *out = l;
            if (gw) memcpy(gw, dst, 16);
            return 0;
        }
    }

    /* Explicit policy rules in priority order.  Rules matching a source
     * prefix only apply when a source is supplied (currently dst-only
     * lookups skip them); dst/unspecified-source rules are honored. */
    {
        int visited[NET_MAX_RULES];
        memset(visited, 0, sizeof(visited));
        for (;;) {
            int sel = -1;
            uint32_t sp = 0xffffffffu;
            for (int i = 0; i < NET_MAX_RULES; i++) {
                net_rule_entry_t *r = &g_rules[i];
                if (!r->used || visited[i] || r->net_ns != ns) continue;
                if (!rule_match(r, family, dst, NULL)) continue;
                if (r->priority < sp) { sel = i; sp = r->priority; }
            }
            if (sel < 0) break;
            visited[sel] = 1;
            net_rule_entry_t *r = &g_rules[sel];
            if (r->action != RTN_UNICAST) return -ENETUNREACH;
            if (route_lookup_table(ns, family, r->table, dst, out, gw) == 0)
                return 0;
        }
    }
    /* implicit main table */
    return route_lookup_table(ns, family, 254, dst, out, gw);
}

int net_route4_lookup(const uint8_t dst[4], net_iface_t **out, uint8_t gw[4])
{
    uint8_t g[16];
    int r = route_lookup(dst, AF_INET, out, g);
    if (r == 0 && gw) memcpy(gw, g, 4);
    return r;
}

int net_route6_lookup(const uint8_t dst[16], net_iface_t **out, uint8_t gw[16])
{
    return route_lookup(dst, AF_INET6, out, gw);
}

static int gateway_for(const net_iface_t *iface, uint8_t family,
                       const uint8_t *dst, uint8_t *gw)
{
    if (!iface) return 0;
    uint32_t ns = iface->net_ns;
    int best = -1, best_len = -1;
    for (int i = 0; i < NET_MAX_ROUTES; i++) {
        net_route_entry_t *r = &g_routes[i];
        if (!r->used || r->net_ns != ns || r->family != family ||
            r->iface != iface || r->table != 254) continue;
        if (!prefix_match(dst, r->dst, r->dst_len)) continue;
        if ((int)r->dst_len > best_len) { best = i; best_len = r->dst_len; }
    }
    if (best >= 0 && g_routes[best].has_gw) {
        memcpy(gw, g_routes[best].gw, family == AF_INET ? 4 : 16);
        return 1;
    }
    uint8_t pfx = 0;
    int same = family == AF_INET ?
        net_iface_has_subnet4(iface, dst, &pfx) :
        net_iface_has_subnet6(iface, dst, &pfx);
    if (same) {
        memcpy(gw, dst, family == AF_INET ? 4 : 16);
        return 1;
    }
    if (family == AF_INET && (iface->gw[0] | iface->gw[1] |
                              iface->gw[2] | iface->gw[3])) {
        memcpy(gw, iface->gw, 4);
        return 1;
    }
    if (family == AF_INET6 && (iface->ip6_gw[0] | iface->ip6_gw[1] |
                               iface->ip6_gw[14] | iface->ip6_gw[15])) {
        memcpy(gw, iface->ip6_gw, 16);
        return 1;
    }
    memcpy(gw, dst, family == AF_INET ? 4 : 16);
    return 0;
}

int net_route4_gateway(const net_iface_t *iface, const uint8_t dst[4],
                       uint8_t gw[4])
{
    uint8_t g[16];
    int r = gateway_for(iface, AF_INET, dst, g);
    if (gw) memcpy(gw, g, 4);
    return r;
}

int net_route6_gateway(const net_iface_t *iface, const uint8_t dst[16],
                       uint8_t gw[16])
{
    return gateway_for(iface, AF_INET6, dst, gw);
}

int net_route_entry_add(const net_route_entry_t *e)
{
    if (!e || (e->family != AF_INET && e->family != AF_INET6))
        return -EINVAL;
    for (int i = 0; i < NET_MAX_ROUTES; i++) {
        net_route_entry_t *r = &g_routes[i];
        if (r->used && r->net_ns == e->net_ns && r->family == e->family &&
            r->table == e->table && r->dst_len == e->dst_len &&
            memcmp(r->dst, e->dst, e->family == AF_INET ? 4 : 16) == 0) {
            *r = *e;
            r->used = 1;
            return 0;
        }
    }
    for (int i = 0; i < NET_MAX_ROUTES; i++) {
        if (!g_routes[i].used) {
            g_routes[i] = *e;
            g_routes[i].used = 1;
            return 0;
        }
    }
    return -ENOSPC;
}

int net_route_entry_del(uint8_t family, uint8_t dst_len, const uint8_t *dst,
                        const uint8_t *gw, net_iface_t *iface, uint32_t table)
{
    uint32_t ns = net_active_ns();
    for (int i = 0; i < NET_MAX_ROUTES; i++) {
        net_route_entry_t *r = &g_routes[i];
        if (!r->used || r->net_ns != ns) continue;
        if (family && r->family != family) continue;
        if (r->dst_len != dst_len) continue;
        if (dst && memcmp(r->dst, dst, family == AF_INET ? 4 : 16) != 0)
            continue;
        if (table && r->table != table) continue;
        if (gw && (!r->has_gw ||
                   memcmp(r->gw, gw, family == AF_INET ? 4 : 16) != 0))
            continue;
        if (iface && r->iface != iface) continue;
        r->used = 0;
        return 0;
    }
    return -ESRCH;
}

int net_route_entry_count(void)
{
    uint32_t ns = net_active_ns();
    int n = 0;
    for (int i = 0; i < NET_MAX_ROUTES; i++)
        if (g_routes[i].used && g_routes[i].net_ns == ns) n++;
    return n;
}

int net_route_entry_get(int index, net_route_entry_t *out)
{
    uint32_t ns = net_active_ns();
    for (int i = 0; i < NET_MAX_ROUTES; i++) {
        if (!g_routes[i].used || g_routes[i].net_ns != ns) continue;
        if (index-- == 0) { *out = g_routes[i]; return 1; }
    }
    return 0;
}

int net_rule_add(const net_rule_entry_t *e)
{
    if (!e) return -EINVAL;
    for (int i = 0; i < NET_MAX_RULES; i++) {
        net_rule_entry_t *r = &g_rules[i];
        if (r->used && r->net_ns == e->net_ns &&
            r->priority == e->priority && r->table == e->table &&
            r->family == e->family && r->dst_len == e->dst_len &&
            r->src_len == e->src_len &&
            memcmp(r->dst, e->dst, 16) == 0 &&
            memcmp(r->src, e->src, 16) == 0) {
            *r = *e; r->used = 1; return 0;
        }
    }
    for (int i = 0; i < NET_MAX_RULES; i++) {
        if (!g_rules[i].used) { g_rules[i] = *e; g_rules[i].used = 1; return 0; }
    }
    return -ENOSPC;
}

int net_rule_del(uint32_t priority, uint8_t family, uint8_t dst_len,
                 const uint8_t *dst, uint8_t src_len, const uint8_t *src)
{
    uint32_t ns = net_active_ns();
    for (int i = 0; i < NET_MAX_RULES; i++) {
        net_rule_entry_t *r = &g_rules[i];
        if (!r->used || r->net_ns != ns) continue;
        if (priority && r->priority != priority) continue;
        if (family && r->family != family) continue;
        if (r->dst_len != dst_len || r->src_len != src_len) continue;
        if (dst && memcmp(r->dst, dst, 16) != 0) continue;
        if (src && memcmp(r->src, src, 16) != 0) continue;
        r->used = 0;
        return 0;
    }
    return -ESRCH;
}

int net_rule_count(void)
{
    uint32_t ns = net_active_ns();
    int n = 0;
    for (int i = 0; i < NET_MAX_RULES; i++)
        if (g_rules[i].used && g_rules[i].net_ns == ns) n++;
    return n;
}

int net_rule_get(int index, net_rule_entry_t *out)
{
    uint32_t ns = net_active_ns();
    int visited[NET_MAX_RULES];
    memset(visited, 0, sizeof(visited));
    for (int target = 0; target <= index; target++) {
        int sel = -1;
        uint32_t sp = 0xffffffffu;
        for (int i = 0; i < NET_MAX_RULES; i++) {
            if (!g_rules[i].used || g_rules[i].net_ns != ns || visited[i])
                continue;
            if (g_rules[i].priority < sp) { sel = i; sp = g_rules[i].priority; }
        }
        if (sel < 0) return 0;
        visited[sel] = 1;
        if (target == index) { *out = g_rules[sel]; return 1; }
    }
    return 0;
}

int net_rule_default_get(int index, net_rule_entry_t *out)
{
    if (!out || index < 0 || index > 2) return 0;
    memset(out, 0, sizeof(*out));
    out->used = 1;
    out->net_ns = net_active_ns();
    out->family = AF_UNSPEC;
    out->action = RTN_UNICAST;
    if (index == 0) { out->priority = 0; out->table = 255; }
    else if (index == 1) { out->priority = 32766; out->table = 254; }
    else { out->priority = 32767; out->table = 254; }
    return 1;
}

void net_route_ns_purge(uint32_t ns)
{
    for (int i = 0; i < NET_MAX_ROUTES; i++)
        if (g_routes[i].used && g_routes[i].net_ns == ns)
            g_routes[i].used = 0;
    for (int i = 0; i < NET_MAX_RULES; i++)
        if (g_rules[i].used && g_rules[i].net_ns == ns)
            g_rules[i].used = 0;
}

void net_iface_addrs_clear(net_iface_t *iface)
{
    if (!iface) return;
    memset(iface->ip, 0, 4);
    memset(iface->netmask, 0, 4);
    memset(iface->gw, 0, 4);
    memset(iface->ip6_global, 0, 16);
    iface->ip6_prefix_len = 0;
    memset(iface->ip6_gw, 0, 16);
    for (int i = 0; i < NET_MAX_ADDRS; i++)
        if (g_sec_iface[i] == iface) {
            g_sec_iface[i] = NULL;
            g_sec_family[i] = 0;
            memset(g_sec_addrs[i], 0, 16);
        }
}
