/* ============================================================================
 * Scepter Kernel - rtnetlink provider (NETLINK_ROUTE)
 *
 * Per-network-namespace link/address/route/rule/neighbor/TC control plane.
 * Getters dump RTM_NEW* messages followed by NLMSG_DONE; setters ACK with
 * NLMSG_ERROR.  Supports primary and secondary addresses, static/default
 * routes, policy rules, neighbor add/delete, dummy/veth creation, link moves
 * between network namespaces and qdisc/class/filter objects (control plane).
 * ============================================================================ */
#include "net/net.h"
#include "kernel/netns.h"
#include "net/socket.h"
#include "net/route.h"
#include "lib/string.h"
#include "lib/printk.h"
#include "errno.h"

#define NL_ALIGN4(x) (((x) + 3u) & ~3u)
#define NL_MAX_QDISC 24

typedef struct {
    int used;
    uint32_t ns;
    int ifindex;
    uint32_t handle;
    uint32_t parent;
    char kind[16];
} nl_qdisc_t;

static nl_qdisc_t g_qdiscs[NL_MAX_QDISC];

static int nl_enqueue(socket_t *s, const uint8_t *data, uint32_t len)
{
    if (s->rxq_count >= SOCK_UDP_Q)
        return -ENOBUFS;
    sock_dgram_t *d = &s->rxq[s->rxq_tail];
    memset(d, 0, sizeof(*d));
    if (len > SOCK_DGRAM_MAX)
        len = SOCK_DGRAM_MAX;
    d->len = (uint16_t)len;
    memcpy(d->data, data, len);
    s->rxq_tail = (s->rxq_tail + 1) % SOCK_DGRAM_Q;
    s->rxq_count++;
    extern wait_queue_head_t select_wq;
    wake_up(&select_wq);
    return 0;
}

static void nl_attr(uint8_t *buf, uint32_t *off, uint16_t type,
                    const void *data, uint32_t len)
{
    struct rtattr *rta = (struct rtattr *)(buf + *off);
    rta->rta_type = type;
    rta->rta_len = (uint16_t)(sizeof(*rta) + len);
    if (len)
        memcpy(buf + *off + sizeof(*rta), data, len);
    uint32_t aligned = NL_ALIGN4((uint32_t)rta->rta_len);
    if (aligned > rta->rta_len)
        memset(buf + *off + rta->rta_len, 0, aligned - rta->rta_len);
    *off += aligned;
}

static void nl_finish(uint8_t *buf, uint32_t len, uint16_t type,
                      uint16_t flags, uint32_t seq, const socket_t *s)
{
    struct nlmsghdr *nh = (struct nlmsghdr *)buf;
    nh->nlmsg_len = len;
    nh->nlmsg_type = type;
    nh->nlmsg_flags = flags;
    nh->nlmsg_seq = seq;
    nh->nlmsg_pid = s->nl_pid;
}

static int nl_send_one(socket_t *s, uint8_t *buf, uint32_t len,
                       uint16_t type, uint16_t flags, uint32_t seq)
{
    nl_finish(buf, len, type, flags, seq, s);
    return nl_enqueue(s, buf, len);
}

static int nl_send_done(socket_t *s, uint32_t seq)
{
    uint8_t buf[20];
    memset(buf, 0, sizeof(buf));
    nl_finish(buf, sizeof(buf), NLMSG_DONE, NLM_F_MULTI, seq, s);
    return nl_enqueue(s, buf, sizeof(buf));
}

static int nl_send_error(socket_t *s, uint32_t seq, int err,
                         const struct nlmsghdr *req)
{
    uint8_t buf[64];
    memset(buf, 0, sizeof(buf));
    struct nlmsgerr *e = (struct nlmsgerr *)(buf + 16);
    e->error = err;
    if (req)
        e->msg = *req;
    nl_finish(buf, 16 + sizeof(*e), NLMSG_ERROR, 0, seq, s);
    return nl_enqueue(s, buf, 16 + sizeof(*e));
}

static int prefix_len4(const uint8_t mask[4])
{
    int n = 0;
    for (int i = 0; i < 4; i++) {
        uint8_t b = mask[i];
        while (b & 0x80) { n++; b <<= 1; }
    }
    return n;
}

static void mask4_from_len(uint8_t out[4], uint8_t pfx)
{
    uint32_t m = pfx >= 32 ? 0xffffffffu :
                 (pfx ? 0xffffffffu << (32 - pfx) : 0);
    out[0] = (uint8_t)(m >> 24); out[1] = (uint8_t)(m >> 16);
    out[2] = (uint8_t)(m >> 8); out[3] = (uint8_t)m;
}

/* Iterate a rtattr list; returns 0 when exhausted. */
static int rta_next(const uint8_t *payload, uint32_t plen, uint32_t *off,
                    const struct rtattr **out)
{
    if (*off + 4 > plen) return 0;
    const struct rtattr *rta = (const struct rtattr *)(payload + *off);
    if (rta->rta_len < 4 || *off + rta->rta_len > plen) {
        *off = plen;
        return 0;
    }
    *out = rta;
    *off += NL_ALIGN4(rta->rta_len);
    return 1;
}

static uint8_t nl_iface_flags(const net_iface_t *iface)
{
    uint8_t f = IFF_BROADCAST | IFF_MULTICAST;
    if (iface->flags & NET_IF_UP) f |= IFF_UP | IFF_RUNNING;
    if (iface->type == NET_IFACE_LOOPBACK) f |= IFF_LOOPBACK;
    return f;
}

static void send_links(socket_t *s, uint32_t seq)
{
    for (int i = 0; i < net_iface_count(); i++) {
        net_iface_t *iface = net_get_iface(i);
        int idx = net_iface_index(iface);
        uint8_t buf[512];
        memset(buf, 0, sizeof(buf));
        struct ifinfomsg *ifi = (struct ifinfomsg *)(buf + 16);
        uint32_t off = 16 + sizeof(*ifi);
        ifi->ifi_family = 0;
        ifi->ifi_type = iface->type == NET_IFACE_LOOPBACK ? 772 : 1;
        ifi->ifi_index = idx;
        ifi->ifi_flags = nl_iface_flags(iface);
        ifi->ifi_change = 0xffffffffu;
        nl_attr(buf, &off, IFLA_IFNAME, iface->name, strlen(iface->name) + 1);
        uint32_t mtu = iface->mtu;
        nl_attr(buf, &off, IFLA_MTU, &mtu, sizeof(mtu));
        uint8_t zero_mac[6] = {0};
        nl_attr(buf, &off, IFLA_ADDRESS,
                iface->type == NET_IFACE_LOOPBACK ? zero_mac : iface->mac, 6);
        uint8_t bcast[6];
        memset(bcast, 0xff, sizeof(bcast));
        nl_attr(buf, &off, IFLA_BROADCAST,
                iface->type == NET_IFACE_LOOPBACK ? zero_mac : bcast, 6);
        uint32_t txqlen = 1000;
        nl_attr(buf, &off, IFLA_TXQLEN, &txqlen, sizeof(txqlen));
        uint8_t oper = (iface->flags & NET_IF_UP) ? 6 : 3;  /* UP/DOWN */
        nl_attr(buf, &off, IFLA_OPERSTATE, &oper, 1);
        uint8_t linkmode = 0;
        nl_attr(buf, &off, IFLA_LINKMODE, &linkmode, 1);
        const char *qdisc = "noqueue";
        nl_attr(buf, &off, IFLA_QDISC, qdisc, strlen(qdisc) + 1);
        nl_send_one(s, buf, off, RTM_NEWLINK, NLM_F_MULTI, seq);
    }
}

static void send_addrs(socket_t *s, uint32_t seq)
{
    for (int i = 0; i < net_iface_count(); i++) {
        net_iface_t *iface = net_get_iface(i);
        int idx = net_iface_index(iface);
        int n = net_addr_count(iface);
        for (int k = 0; k < n; k++) {
            uint8_t fam, addr[16], pfx, primary;
            memset(addr, 0, sizeof(addr));
            if (!net_addr_get(iface, k, &fam, addr, &pfx, &primary)) continue;
            uint8_t buf[512];
            memset(buf, 0, sizeof(buf));
            struct ifaddrmsg *ifa = (struct ifaddrmsg *)(buf + 16);
            uint32_t off = 16 + sizeof(*ifa);
            ifa->ifa_family = fam;
            ifa->ifa_prefixlen = pfx;
            ifa->ifa_flags = 0;
            if (ifa->ifa_family == AF_INET) {
                ifa->ifa_scope = iface->type == NET_IFACE_LOOPBACK ?
                                 RT_SCOPE_HOST : RT_SCOPE_UNIVERSE;
            } else {
                ifa->ifa_scope = (addr[0] == 0xfe && addr[1] == 0x80) ?
                                 RT_SCOPE_LINK : RT_SCOPE_UNIVERSE;
            }
            ifa->ifa_index = idx;
            nl_attr(buf, &off, IFA_ADDRESS, addr, fam == AF_INET ? 4 : 16);
            nl_attr(buf, &off, IFA_LOCAL, addr, fam == AF_INET ? 4 : 16);
            nl_attr(buf, &off, IFA_LABEL, iface->name,
                    strlen(iface->name) + 1);
            if (fam == AF_INET && pfx < 31) {
                uint8_t mask[4], bc[4];
                mask4_from_len(mask, pfx);
                for (int j = 0; j < 4; j++)
                    bc[j] = (uint8_t)(addr[j] | (uint8_t)~mask[j]);
                nl_attr(buf, &off, IFA_BROADCAST, bc, 4);
            }
            nl_send_one(s, buf, off, RTM_NEWADDR, NLM_F_MULTI, seq);
        }
    }
}

static void send_one_route(socket_t *s, uint32_t seq, uint8_t family,
                           uint8_t dst_len, const uint8_t *dst,
                           const uint8_t *gw, net_iface_t *iface,
                           uint32_t table, uint8_t proto, uint8_t scope,
                           uint8_t type, uint32_t metric,
                           const uint8_t *prefsrc)
{
    uint8_t buf[512];
    memset(buf, 0, sizeof(buf));
    struct rtmsg *rtm = (struct rtmsg *)(buf + 16);
    uint32_t off = 16 + sizeof(*rtm);
    rtm->rtm_family = family;
    rtm->rtm_dst_len = dst_len;
    rtm->rtm_table = table > 255 ? RT_TABLE_MAIN : (uint8_t)table;
    rtm->rtm_protocol = proto;
    rtm->rtm_scope = scope;
    rtm->rtm_type = type;
    if (dst && dst_len)
        nl_attr(buf, &off, RTA_DST, dst, family == AF_INET ? 4 : 16);
    if (gw)
        nl_attr(buf, &off, RTA_GATEWAY, gw, family == AF_INET ? 4 : 16);
    if (iface) {
        int oif = net_iface_index(iface);
        nl_attr(buf, &off, RTA_OIF, &oif, 4);
    }
    if (prefsrc)
        nl_attr(buf, &off, RTA_PREFSRC, prefsrc,
                family == AF_INET ? 4 : 16);
    if (table != RT_TABLE_MAIN)
        nl_attr(buf, &off, RTA_TABLE, &table, 4);
    if (metric)
        nl_attr(buf, &off, RTA_PRIORITY, &metric, 4);
    nl_send_one(s, buf, off, RTM_NEWROUTE, NLM_F_MULTI, seq);
}

static void send_routes(socket_t *s, uint32_t seq)
{
    int explicit_count = net_route_entry_count();
    for (int i = 0; i < explicit_count; i++) {
        net_route_entry_t e;
        if (!net_route_entry_get(i, &e)) continue;
        send_one_route(s, seq, e.family, e.dst_len, e.dst,
                       e.has_gw ? e.gw : NULL, e.iface, e.table,
                       e.protocol ? e.protocol : RTPROT_BOOT,
                       e.scope, e.type ? e.type : RTN_UNICAST, e.metric,
                       NULL);
    }
    /* Connected routes derived from primary/secondary addresses. */
    for (int i = 0; i < net_iface_count(); i++) {
        net_iface_t *iface = net_get_iface(i);
        if (!iface || iface->type == NET_IFACE_LOOPBACK) continue;
        int n = net_addr_count(iface);
        for (int k = 0; k < n; k++) {
            uint8_t fam, addr[16], pfx, primary;
            memset(addr, 0, sizeof(addr));
            if (!net_addr_get(iface, k, &fam, addr, &pfx, &primary)) continue;
            uint8_t net[16];
            memset(net, 0, sizeof(net));
            int bytes = fam == AF_INET ? 4 : 16;
            int full = pfx / 8, rem = pfx % 8;
            for (int j = 0; j < full && j < bytes; j++) net[j] = addr[j];
            if (rem && full < bytes)
                net[full] = (uint8_t)(addr[full] &
                           (uint8_t)(0xffu << (8 - rem)));
            send_one_route(s, seq, fam, pfx, net, NULL, iface,
                           RT_TABLE_MAIN, RTPROT_KERNEL, RT_SCOPE_LINK,
                           RTN_UNICAST, 0, addr);
        }
        if (iface->gw[0] | iface->gw[1] | iface->gw[2] | iface->gw[3])
            send_one_route(s, seq, AF_INET, 0, NULL, iface->gw, iface,
                           RT_TABLE_MAIN, RTPROT_BOOT, RT_SCOPE_UNIVERSE,
                           RTN_UNICAST, 0, iface->ip);
        if (iface->ip6_gw[0] | iface->ip6_gw[1] |
            iface->ip6_gw[14] | iface->ip6_gw[15])
            send_one_route(s, seq, AF_INET6, 0, NULL, iface->ip6_gw, iface,
                           RT_TABLE_MAIN, RTPROT_BOOT, RT_SCOPE_UNIVERSE,
                           RTN_UNICAST, 0, iface->ip6_global);
    }
}

static int first_nonloop_ifindex(void)
{
    for (int i = 0; i < net_iface_count(); i++) {
        net_iface_t *iface = net_get_iface(i);
        if (iface && iface->type != NET_IFACE_LOOPBACK)
            return net_iface_index(iface);
    }
    return 1;
}

static void send_neigh(socket_t *s, uint32_t seq)
{
    uint8_t ip[4], mac[6];
    int ifidx = first_nonloop_ifindex();
    for (int i = 0; net_arp_get(i, ip, mac, NULL); i++) {
        uint8_t buf[256];
        memset(buf, 0, sizeof(buf));
        struct ndmsg *n = (struct ndmsg *)(buf + 16);
        uint32_t off = 16 + sizeof(*n);
        n->ndm_family = AF_INET;
        n->ndm_ifindex = ifidx;
        n->ndm_state = 0x02;
        nl_attr(buf, &off, NDA_DST, ip, 4);
        nl_attr(buf, &off, NDA_LLADDR, mac, 6);
        nl_send_one(s, buf, off, RTM_NEWNEIGH, NLM_F_MULTI, seq);
    }
    uint8_t ip6[16];
    for (int i = 0; net_ndp_get(i, ip6, mac, NULL); i++) {
        uint8_t buf[256];
        memset(buf, 0, sizeof(buf));
        struct ndmsg *n = (struct ndmsg *)(buf + 16);
        uint32_t off = 16 + sizeof(*n);
        n->ndm_family = AF_INET6;
        n->ndm_ifindex = ifidx;
        n->ndm_state = 0x02;
        nl_attr(buf, &off, NDA_DST, ip6, 16);
        nl_attr(buf, &off, NDA_LLADDR, mac, 6);
        nl_send_one(s, buf, off, RTM_NEWNEIGH, NLM_F_MULTI, seq);
    }
}

static int nl_apply_addr(const struct nlmsghdr *nh, const uint8_t *payload,
                         uint32_t plen, int add)
{
    (void)nh;
    if (plen < sizeof(struct ifaddrmsg))
        return -EINVAL;
    const struct ifaddrmsg *ifa = (const struct ifaddrmsg *)payload;
    net_iface_t *iface = net_iface_by_index(net_active_ns(), (int)ifa->ifa_index);
    if (!iface)
        return -ENODEV;
    const uint8_t *addr = NULL;
    uint32_t alen = 0;
    uint32_t off = sizeof(struct ifaddrmsg);
    const struct rtattr *rta;
    while (rta_next(payload, plen, &off, &rta)) {
        if (rta->rta_type == IFA_LOCAL || rta->rta_type == IFA_ADDRESS) {
            addr = (const uint8_t *)rta + 4;
            alen = rta->rta_len - 4;
        }
    }
    if (!addr)
        return -EINVAL;
    if (ifa->ifa_family == AF_INET && alen >= 4)
        return add ? net_addr_add(iface, AF_INET, addr, ifa->ifa_prefixlen, 1)
                   : net_addr_del(iface, AF_INET, addr);
    if (ifa->ifa_family == AF_INET6 && alen >= 16)
        return add ? net_addr_add(iface, AF_INET6, addr, ifa->ifa_prefixlen, 1)
                   : net_addr_del(iface, AF_INET6, addr);
    return -EAFNOSUPPORT;
}

static int nl_parse_linkinfo(const uint8_t *payload, uint32_t plen,
                             char kind[16], char peer_name[16])
{
    kind[0] = 0;
    peer_name[0] = 0;
    uint32_t off = 0;
    const struct rtattr *rta;
    while (rta_next(payload, plen, &off, &rta)) {
        if (rta->rta_type != IFLA_LINKINFO) continue;
        const uint8_t *lp = (const uint8_t *)rta + 4;
        uint32_t ll = rta->rta_len - 4;
        uint32_t loff = 0;
        const struct rtattr *lr;
        while (rta_next(lp, ll, &loff, &lr)) {
            if (lr->rta_type == IFLA_INFO_KIND && lr->rta_len > 4) {
                uint32_t n = lr->rta_len - 4;
                if (n > 15) n = 15;
                memcpy(kind, (const uint8_t *)lr + 4, n);
                kind[n] = 0;
            } else if (lr->rta_type == IFLA_INFO_DATA) {
                const uint8_t *dp = (const uint8_t *)lr + 4;
                uint32_t dl = lr->rta_len - 4;
                uint32_t doff = 0;
                const struct rtattr *dr;
                while (rta_next(dp, dl, &doff, &dr)) {
                    if (dr->rta_type == VETH_INFO_PEER && dr->rta_len > 4) {
                        const uint8_t *pp = (const uint8_t *)dr + 4;
                        uint32_t pl = dr->rta_len - 4;
                        if (pl < sizeof(struct ifinfomsg)) continue;
                        const uint8_t *pattrs = pp + sizeof(struct ifinfomsg);
                        uint32_t pattrlen = pl - sizeof(struct ifinfomsg);
                        uint32_t poff = 0;
                        const struct rtattr *pr;
                        while (rta_next(pattrs, pattrlen, &poff, &pr)) {
                            if (pr->rta_type == IFLA_IFNAME && pr->rta_len > 4) {
                                uint32_t n = pr->rta_len - 4;
                                if (n > 15) n = 15;
                                memcpy(peer_name, (const uint8_t *)pr + 4, n);
                                peer_name[n] = 0;
                            }
                        }
                    }
                }
            }
        }
    }
    return 0;
}

static int nl_apply_link(const uint8_t *payload, uint32_t plen, int is_new,
                         int is_del)
{
    if (plen < sizeof(struct ifinfomsg))
        return -EINVAL;
    const struct ifinfomsg *ifi = (const struct ifinfomsg *)payload;
    if (is_new && ifi->ifi_index == 0) {
        char ifname[16], kind[16], peer[16];
        ifname[0] = kind[0] = peer[0] = 0;
        uint32_t off = sizeof(struct ifinfomsg);
        const struct rtattr *rta;
        while (rta_next(payload, plen, &off, &rta)) {
            if (rta->rta_type == IFLA_IFNAME && rta->rta_len > 4) {
                uint32_t n = rta->rta_len - 4;
                if (n > 15) n = 15;
                memcpy(ifname, (const uint8_t *)rta + 4, n);
                ifname[n] = 0;
            } else if (rta->rta_type == IFLA_LINKINFO) {
                nl_parse_linkinfo(payload + sizeof(struct ifinfomsg),
                                  plen - sizeof(struct ifinfomsg), kind, peer);
            }
        }
        if (!ifname[0]) return -EINVAL;
        if (!kind[0] || strcmp(kind, "dummy") == 0) {
            if (!net_iface_create_dummy(ifname, net_active_ns()))
                return -EEXIST;
        } else if (strcmp(kind, "veth") == 0) {
            if (!peer[0]) return -EINVAL;
            if (!net_iface_create_veth(ifname, peer, net_active_ns()))
                return -EEXIST;
        } else {
            return -EOPNOTSUPP;
        }
        return 0;
    }
    net_iface_t *iface = net_iface_by_index(net_active_ns(), ifi->ifi_index);
    if (!iface)
        return -ENODEV;
    if (is_del) {
        if (!iface->dynamic)
            return -EOPNOTSUPP;
        return net_iface_remove(iface);
    }
    if (ifi->ifi_change & IFF_UP || (ifi->ifi_flags & IFF_UP)) {
        if (ifi->ifi_flags & IFF_UP)
            iface->flags |= NET_IF_UP;
        else if (ifi->ifi_change & IFF_UP)
            iface->flags &= ~NET_IF_UP;
    }
    uint32_t off = sizeof(struct ifinfomsg);
    const struct rtattr *rta;
    while (rta_next(payload, plen, &off, &rta)) {
        if (rta->rta_type == IFLA_MTU && rta->rta_len >= 8) {
            uint32_t mtu = net_rd32((const uint8_t *)rta + 4);
            if (mtu >= 68 && mtu <= 65536)
                iface->mtu = mtu;
        } else if (rta->rta_type == IFLA_IFNAME && rta->rta_len > 4) {
            char name[16];
            uint32_t n = rta->rta_len - 4;
            if (n > 15) n = 15;
            memcpy(name, (const uint8_t *)rta + 4, n);
            name[n] = 0;
            int rr = net_iface_rename(iface, name);
            if (rr < 0) return rr;
        } else if (rta->rta_type == IFLA_NET_NS_PID && rta->rta_len >= 8) {
            uint32_t pid = net_rd32((const uint8_t *)rta + 4);
            uint32_t tns = net_ns_from_pid((int)pid);
            if (!tns) return -ESRCH;
            int mr = net_iface_move(iface, tns);
            if (mr < 0) return mr;
        } else if (rta->rta_type == IFLA_NET_NS_FD) {
            return -EOPNOTSUPP;
        }
    }
    return 0;
}

static int nl_apply_route(const uint8_t *payload, uint32_t plen, int add,
                          const struct nlmsghdr *nh)
{
    (void)nh;
    if (plen < sizeof(struct rtmsg))
        return -EINVAL;
    const struct rtmsg *rtm = (const struct rtmsg *)payload;
    if (rtm->rtm_family != AF_INET && rtm->rtm_family != AF_INET6)
        return -EAFNOSUPPORT;
    uint32_t off = sizeof(struct rtmsg);
    const uint8_t *dst = NULL, *gw = NULL;
    uint32_t table = rtm->rtm_table ? rtm->rtm_table :
                     (rtm->rtm_dst_len == 0 ? RT_TABLE_MAIN : RT_TABLE_MAIN);
    uint32_t metric = 0;
    int oif = 0;
    const struct rtattr *rta;
    while (rta_next(payload, plen, &off, &rta)) {
        if (rta->rta_type == RTA_DST)
            dst = (const uint8_t *)rta + 4;
        else if (rta->rta_type == RTA_GATEWAY)
            gw = (const uint8_t *)rta + 4;
        else if (rta->rta_type == RTA_OIF && rta->rta_len >= 8)
            oif = (int)net_rd32((const uint8_t *)rta + 4);
        else if (rta->rta_type == RTA_TABLE && rta->rta_len >= 8)
            table = net_rd32((const uint8_t *)rta + 4);
        else if (rta->rta_type == RTA_PRIORITY && rta->rta_len >= 8)
            metric = net_rd32((const uint8_t *)rta + 4);
    }
    uint8_t family = rtm->rtm_family;
    net_iface_t *iface = NULL;
    if (oif > 0)
        iface = net_iface_by_index(net_active_ns(), oif);
    else if (gw) {
        /* choose interface matching the gateway subnet / first non-loopback */
        for (int i = 0; i < net_iface_count(); i++) {
            net_iface_t *cand = net_get_iface(i);
            if (!cand || cand->type == NET_IFACE_LOOPBACK) continue;
            if ((family == AF_INET && net_iface_has_subnet4(cand, gw, NULL)) ||
                (family == AF_INET6 && net_iface_has_subnet6(cand, gw, NULL))) {
                iface = cand;
                break;
            }
        }
    }
    if (!iface) return -ENODEV;
    if (!add) {
        int r = net_route_entry_del(family, rtm->rtm_dst_len,
                                    dst, gw, iface, table);
        if (r == 0) {
            if (family == AF_INET && rtm->rtm_dst_len == 0 && gw &&
                memcmp(iface->gw, gw, 4) == 0)
                memset(iface->gw, 0, 4);
            if (family == AF_INET6 && rtm->rtm_dst_len == 0 && gw &&
                memcmp(iface->ip6_gw, gw, 16) == 0)
                memset(iface->ip6_gw, 0, 16);
        }
        return r;
    }
    net_route_entry_t e;
    memset(&e, 0, sizeof(e));
    e.used = 1;
    e.net_ns = net_active_ns();
    e.family = family;
    e.dst_len = rtm->rtm_dst_len;
    if (e.dst_len > (family == AF_INET ? 32 : 128))
        return -EINVAL;
    if (dst)
        memcpy(e.dst, dst, family == AF_INET ? 4 : 16);
    if (gw) {
        e.has_gw = 1;
        memcpy(e.gw, gw, family == AF_INET ? 4 : 16);
    }
    e.iface = iface;
    e.table = table;
    e.metric = metric;
    e.protocol = rtm->rtm_protocol ? rtm->rtm_protocol : RTPROT_BOOT;
    e.scope = rtm->rtm_scope ? rtm->rtm_scope :
              (gw ? RT_SCOPE_UNIVERSE : RT_SCOPE_LINK);
    e.type = rtm->rtm_type ? rtm->rtm_type : RTN_UNICAST;
    int r = net_route_entry_add(&e);
    if (r == 0 && family == AF_INET && e.dst_len == 0 && gw &&
        table == RT_TABLE_MAIN)
        memcpy(iface->gw, gw, 4);
    if (r == 0 && family == AF_INET6 && e.dst_len == 0 && gw &&
        table == RT_TABLE_MAIN)
        memcpy(iface->ip6_gw, gw, 16);
    return r;
}

static int nl_apply_rule(const uint8_t *payload, uint32_t plen, int add)
{
    if (plen < sizeof(struct fib_rule_hdr))
        return -EINVAL;
    const struct fib_rule_hdr *fh = (const struct fib_rule_hdr *)payload;
    uint32_t off = sizeof(*fh);
    uint32_t priority = 0, table = fh->table;
    const uint8_t *src = NULL, *dst = NULL;
    const struct rtattr *rta;
    while (rta_next(payload, plen, &off, &rta)) {
        if (rta->rta_type == FRA_PRIORITY && rta->rta_len >= 8)
            priority = net_rd32((const uint8_t *)rta + 4);
        else if (rta->rta_type == FRA_TABLE && rta->rta_len >= 8)
            table = net_rd32((const uint8_t *)rta + 4);
        else if (rta->rta_type == FRA_SRC)
            src = (const uint8_t *)rta + 4;
        else if (rta->rta_type == FRA_DST)
            dst = (const uint8_t *)rta + 4;
    }
    if (!add)
        return net_rule_del(priority, fh->family, fh->dst_len, dst,
                            fh->src_len, src);
    net_rule_entry_t e;
    memset(&e, 0, sizeof(e));
    e.used = 1;
    e.net_ns = net_active_ns();
    e.priority = priority;
    e.table = table ? table : RT_TABLE_MAIN;
    e.family = fh->family;
    e.dst_len = fh->dst_len;
    e.src_len = fh->src_len;
    if (dst) memcpy(e.dst, dst, 16);
    if (src) memcpy(e.src, src, 16);
    e.action = fh->action ? fh->action : FIB_RULE_ACT_TO_TBL;
    return net_rule_add(&e);
}

static void send_rules(socket_t *s, uint32_t seq)
{
    int explicit_count = net_rule_count();
    for (int i = 0; i < explicit_count; i++) {
        net_rule_entry_t r;
        if (!net_rule_get(i, &r)) continue;
        uint8_t buf[256];
        memset(buf, 0, sizeof(buf));
        struct fib_rule_hdr *fh = (struct fib_rule_hdr *)(buf + 16);
        uint32_t off = 16 + sizeof(*fh);
        fh->family = r.family;
        fh->dst_len = r.dst_len;
        fh->src_len = r.src_len;
        fh->table = r.table > 255 ? RT_TABLE_MAIN : (uint8_t)r.table;
        fh->action = r.action;
        nl_attr(buf, &off, FRA_PRIORITY, &r.priority, 4);
        if (r.table != (fh->table))
            nl_attr(buf, &off, FRA_TABLE, &r.table, 4);
        if (r.dst_len) nl_attr(buf, &off, FRA_DST, r.dst, 16);
        if (r.src_len) nl_attr(buf, &off, FRA_SRC, r.src, 16);
        nl_send_one(s, buf, off, RTM_NEWRULE, NLM_F_MULTI, seq);
    }
    for (int i = 0; i < 3; i++) {
        net_rule_entry_t r;
        if (!net_rule_default_get(i, &r)) continue;
        uint8_t buf[128];
        memset(buf, 0, sizeof(buf));
        struct fib_rule_hdr *fh = (struct fib_rule_hdr *)(buf + 16);
        uint32_t off = 16 + sizeof(*fh);
        fh->family = AF_UNSPEC;
        fh->table = (uint8_t)r.table;
        fh->action = r.action;
        nl_attr(buf, &off, FRA_PRIORITY, &r.priority, 4);
        nl_attr(buf, &off, FRA_TABLE, &r.table, 4);
        nl_send_one(s, buf, off, RTM_NEWRULE, NLM_F_MULTI, seq);
    }
}

static int nl_apply_neigh(const uint8_t *payload, uint32_t plen, int add)
{
    if (plen < sizeof(struct ndmsg)) return -EINVAL;
    const struct ndmsg *nd = (const struct ndmsg *)payload;
    net_iface_t *iface = net_iface_by_index(net_active_ns(), nd->ndm_ifindex);
    if (!iface) return -ENODEV;
    uint32_t off = sizeof(struct ndmsg);
    const uint8_t *dst = NULL, *ll = NULL;
    const struct rtattr *rta;
    while (rta_next(payload, plen, &off, &rta)) {
        if (rta->rta_type == NDA_DST) dst = (const uint8_t *)rta + 4;
        else if (rta->rta_type == NDA_LLADDR) ll = (const uint8_t *)rta + 4;
    }
    if (!dst) return -EINVAL;
    if (nd->ndm_family == AF_INET) {
        if (add) {
            if (!ll) return -EINVAL;
            return net_arp_add(iface, dst, ll);
        }
        return net_arp_del(dst);
    }
    if (nd->ndm_family == AF_INET6) {
        if (add) {
            if (!ll) return -EINVAL;
            return net_ndp_add(iface, dst, ll);
        }
        return net_ndp_del(dst);
    }
    return -EAFNOSUPPORT;
}

static nl_qdisc_t *nl_qdisc_find(int ifindex, uint32_t handle, uint32_t parent)
{
    uint32_t ns = net_active_ns();
    for (int i = 0; i < NL_MAX_QDISC; i++) {
        nl_qdisc_t *q = &g_qdiscs[i];
        if (!q->used || q->ns != ns || q->ifindex != ifindex) continue;
        if (handle && q->handle == handle) return q;
        if (parent && q->parent == parent) return q;
    }
    return NULL;
}

static int nl_apply_tc(const struct nlmsghdr *nh, const uint8_t *payload,
                       uint32_t plen, int add)
{
    if (plen < sizeof(struct tcmsg)) return -EINVAL;
    const struct tcmsg *tc = (const struct tcmsg *)payload;
    if (!net_iface_by_index(net_active_ns(), tc->tcm_ifindex))
        return -ENODEV;
    if (!add) {
        nl_qdisc_t *q = nl_qdisc_find(tc->tcm_ifindex, tc->tcm_handle,
                                      tc->tcm_parent);
        if (q) { q->used = 0; return 0; }
        /* class/filter deletes succeed when no object exists */
        if (nh->nlmsg_type == RTM_DELQDISC) return -ENOENT;
        return 0;
    }
    if (nh->nlmsg_type == RTM_NEWQDISC) {
        uint32_t off = sizeof(*tc);
        const struct rtattr *rta;
        char kind[16] = "pfifo_fast";
        while (rta_next(payload, plen, &off, &rta)) {
            if (rta->rta_type == TCA_KIND && rta->rta_len > 4) {
                uint32_t n = rta->rta_len - 4;
                if (n > 15) n = 15;
                memcpy(kind, (const uint8_t *)rta + 4, n);
                kind[n] = 0;
            }
        }
        nl_qdisc_t *q = nl_qdisc_find(tc->tcm_ifindex, tc->tcm_handle,
                                      tc->tcm_parent);
        if (!q) {
            for (int i = 0; i < NL_MAX_QDISC; i++)
                if (!g_qdiscs[i].used) { q = &g_qdiscs[i]; break; }
        }
        if (!q) return -ENOSPC;
        memset(q, 0, sizeof(*q));
        q->used = 1;
        q->ns = net_active_ns();
        q->ifindex = tc->tcm_ifindex;
        q->handle = tc->tcm_handle ? tc->tcm_handle : 0x80010000u;
        q->parent = tc->tcm_parent;
        strncpy(q->kind, kind, sizeof(q->kind) - 1);
        return 0;
    }
    return 0;                 /* class/filter objects accepted */
}

static void send_qdiscs(socket_t *s, uint32_t seq)
{
    uint32_t ns = net_active_ns();
    for (int i = 0; i < NL_MAX_QDISC; i++) {
        nl_qdisc_t *q = &g_qdiscs[i];
        if (!q->used || q->ns != ns) continue;
        uint8_t buf[256];
        memset(buf, 0, sizeof(buf));
        struct tcmsg *tc = (struct tcmsg *)(buf + 16);
        uint32_t off = 16 + sizeof(*tc);
        tc->tcm_family = AF_UNSPEC;
        tc->tcm_ifindex = q->ifindex;
        tc->tcm_handle = q->handle;
        tc->tcm_parent = q->parent;
        nl_attr(buf, &off, TCA_KIND, q->kind, strlen(q->kind) + 1);
        nl_send_one(s, buf, off, RTM_NEWQDISC, NLM_F_MULTI, seq);
    }
}

int sock_netlink_handle(socket_t *s, const uint8_t *data, uint32_t len)
{
    if (!s || s->kind != SOCK_KIND_NETLINK || !data || len < 16)
        return -EINVAL;
    uint32_t off = 0;
    while (off + 16 <= len) {
        const struct nlmsghdr *nh = (const struct nlmsghdr *)(data + off);
        if (nh->nlmsg_len < 16 || nh->nlmsg_len > len - off)
            return -EINVAL;
        uint32_t seq = nh->nlmsg_seq;
        uint16_t type = nh->nlmsg_type;
        uint16_t flags = nh->nlmsg_flags;
        const uint8_t *payload = (const uint8_t *)(nh + 1);
        uint32_t plen = nh->nlmsg_len - 16;
        int err = 0;
        int handled = 1;
        if (type == RTM_GETLINK) { send_links(s, seq); nl_send_done(s, seq); }
        else if (type == RTM_GETADDR) { send_addrs(s, seq); nl_send_done(s, seq); }
        else if (type == RTM_GETROUTE) { send_routes(s, seq); nl_send_done(s, seq); }
        else if (type == RTM_GETNEIGH) { send_neigh(s, seq); nl_send_done(s, seq); }
        else if (type == RTM_GETRULE) { send_rules(s, seq); nl_send_done(s, seq); }
        else if (type == RTM_GETQDISC) { send_qdiscs(s, seq); nl_send_done(s, seq); }
        else if (type == RTM_GETTCLASS || type == RTM_GETTFILTER) {
            nl_send_done(s, seq);
        } else if (type == RTM_NEWADDR || type == RTM_DELADDR) {
            err = nl_apply_addr(nh, payload, plen, type == RTM_NEWADDR);
        } else if (type == RTM_SETLINK || type == RTM_NEWLINK ||
                   type == RTM_DELLINK) {
            err = nl_apply_link(payload, plen, type == RTM_NEWLINK,
                                type == RTM_DELLINK);
        } else if (type == RTM_NEWROUTE || type == RTM_DELROUTE) {
            err = nl_apply_route(payload, plen, type == RTM_NEWROUTE, nh);
        } else if (type == RTM_NEWRULE || type == RTM_DELRULE) {
            err = nl_apply_rule(payload, plen, type == RTM_NEWRULE);
        } else if (type == RTM_NEWNEIGH || type == RTM_DELNEIGH) {
            err = nl_apply_neigh(payload, plen, type == RTM_NEWNEIGH);
        } else if (type == RTM_NEWQDISC || type == RTM_DELQDISC ||
                   type == RTM_NEWTCLASS || type == RTM_DELTCLASS ||
                   type == RTM_NEWTFILTER || type == RTM_DELTFILTER) {
            err = nl_apply_tc(nh, payload, plen,
                              type == RTM_NEWQDISC || type == RTM_NEWTCLASS ||
                              type == RTM_NEWTFILTER);
        } else {
            handled = 0;
        }
        if (!handled) {
            err = -EOPNOTSUPP;
        }
        if (!handled || err < 0 || (flags & NLM_F_ACK))
            nl_send_error(s, seq, err, nh);
        off += NL_ALIGN4(nh->nlmsg_len);
    }
    return 0;
}
