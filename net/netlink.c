/* ============================================================================
 * Scepter Kernel - rtnetlink provider (NETLINK_ROUTE)
 *
 * Implements link, address and route dumps for the Linux i386 rtnetlink ABI.
 * The provider is read-mostly: RTM_GETLINK/GETADDR/GETROUTE/GETNEIGH return
 * RTM_NEWLINK/NEWADDR/NEWROUTE/NEWNEIGH messages followed by NLMSG_DONE.
 * ========================================================================= */

#include "net/net.h"
#include "net/socket.h"
#include "lib/string.h"
#include "errno.h"

#define NL_ALIGN4(x) (((x) + 3u) & ~3u)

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

static void send_links(socket_t *s, uint32_t seq)
{
    for (int i = 0; i < net_iface_count(); i++) {
        net_iface_t *iface = net_get_iface(i);
        uint8_t buf[512];
        memset(buf, 0, sizeof(buf));
        struct ifinfomsg *ifi = (struct ifinfomsg *)(buf + 16);
        uint32_t off = 16 + sizeof(*ifi);
        ifi->ifi_family = 0;
        ifi->ifi_type = iface->type == NET_IFACE_LOOPBACK ? 772 : 1;
        ifi->ifi_index = i + 1;
        ifi->ifi_flags = IFF_UP | IFF_BROADCAST | IFF_RUNNING | IFF_MULTICAST;
        if (iface->type == NET_IFACE_LOOPBACK)
            ifi->ifi_flags |= IFF_LOOPBACK;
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
        uint8_t oper = 6;        /* IF_OPER_UP */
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
        if (iface->ip[0] == 0 && iface->ip[1] == 0 &&
            iface->ip[2] == 0 && iface->ip[3] == 0)
            continue;
        uint8_t buf[512];
        memset(buf, 0, sizeof(buf));
        struct ifaddrmsg *ifa = (struct ifaddrmsg *)(buf + 16);
        uint32_t off = 16 + sizeof(*ifa);
        ifa->ifa_family = AF_INET;
        ifa->ifa_prefixlen = (uint8_t)prefix_len4(iface->netmask);
        ifa->ifa_flags = 0;
        ifa->ifa_scope = iface->type == NET_IFACE_LOOPBACK ?
                         RT_SCOPE_HOST : RT_SCOPE_UNIVERSE;
        ifa->ifa_index = i + 1;
        nl_attr(buf, &off, IFA_ADDRESS, iface->ip, 4);
        nl_attr(buf, &off, IFA_LOCAL, iface->ip, 4);
        nl_attr(buf, &off, IFA_LABEL, iface->name, strlen(iface->name) + 1);
        uint8_t b[4];
        for (int k = 0; k < 4; k++)
            b[k] = (uint8_t)(iface->ip[k] | (uint8_t)~iface->netmask[k]);
        nl_attr(buf, &off, IFA_BROADCAST, b, 4);
        nl_send_one(s, buf, off, RTM_NEWADDR, NLM_F_MULTI, seq);
        if ((iface->ip6_global[0] || iface->ip6_global[1]) &&
            (memcmp(iface->ip6_global, iface->ip6, 16) != 0)) {
            memset(buf, 0, sizeof(buf));
            ifa = (struct ifaddrmsg *)(buf + 16);
            off = 16 + sizeof(*ifa);
            ifa->ifa_family = AF_INET6;
            ifa->ifa_prefixlen = iface->ip6_prefix_len ?
                                 iface->ip6_prefix_len : 64;
            ifa->ifa_flags = 0;
            ifa->ifa_scope = RT_SCOPE_UNIVERSE;
            ifa->ifa_index = i + 1;
            nl_attr(buf, &off, IFA_ADDRESS, iface->ip6_global, 16);
            nl_attr(buf, &off, IFA_LOCAL, iface->ip6_global, 16);
            nl_attr(buf, &off, IFA_LABEL, iface->name, strlen(iface->name) + 1);
            nl_send_one(s, buf, off, RTM_NEWADDR, NLM_F_MULTI, seq);
        }
        if (iface->ip6[0] || iface->ip6[1] || iface->ip6[14] || iface->ip6[15]) {
            memset(buf, 0, sizeof(buf));
            ifa = (struct ifaddrmsg *)(buf + 16);
            off = 16 + sizeof(*ifa);
            ifa->ifa_family = AF_INET6;
            ifa->ifa_prefixlen = (iface->type == NET_IFACE_LOOPBACK) ? 128 : 64;
            ifa->ifa_flags = iface->type == NET_IFACE_LOOPBACK ? 0 : 0x80;
            ifa->ifa_scope = iface->type == NET_IFACE_LOOPBACK ?
                             RT_SCOPE_HOST : RT_SCOPE_LINK;
            ifa->ifa_index = i + 1;
            nl_attr(buf, &off, IFA_ADDRESS, iface->ip6, 16);
            nl_attr(buf, &off, IFA_LOCAL, iface->ip6, 16);
            nl_attr(buf, &off, IFA_LABEL, iface->name, strlen(iface->name) + 1);
            nl_send_one(s, buf, off, RTM_NEWADDR, NLM_F_MULTI, seq);
        }
    }
}

static void send_routes(socket_t *s, uint32_t seq)
{
    for (int i = 0; i < net_iface_count(); i++) {
        net_iface_t *iface = net_get_iface(i);
        if (iface->type == NET_IFACE_LOOPBACK ||
            (iface->ip[0] == 0 && iface->ip[1] == 0 &&
             iface->ip[2] == 0 && iface->ip[3] == 0))
            continue;
        uint8_t net[4];
        for (int k = 0; k < 4; k++)
            net[k] = (uint8_t)(iface->ip[k] & iface->netmask[k]);

        uint8_t buf[512];
        memset(buf, 0, sizeof(buf));
        struct rtmsg *rtm = (struct rtmsg *)(buf + 16);
        uint32_t off = 16 + sizeof(*rtm);
        rtm->rtm_family = AF_INET;
        rtm->rtm_dst_len = (uint8_t)prefix_len4(iface->netmask);
        rtm->rtm_table = RT_TABLE_MAIN;
        rtm->rtm_protocol = RTPROT_KERNEL;
        rtm->rtm_scope = RT_SCOPE_LINK;
        rtm->rtm_type = RTN_UNICAST;
        nl_attr(buf, &off, RTA_DST, net, 4);
        int oif = i + 1;
        nl_attr(buf, &off, RTA_OIF, &oif, 4);
        nl_attr(buf, &off, RTA_PREFSRC, iface->ip, 4);
        nl_send_one(s, buf, off, RTM_NEWROUTE, NLM_F_MULTI, seq);

        if (iface->gw[0] | iface->gw[1] | iface->gw[2] | iface->gw[3]) {
            memset(buf, 0, sizeof(buf));
            rtm = (struct rtmsg *)(buf + 16);
            off = 16 + sizeof(*rtm);
            rtm->rtm_family = AF_INET;
            rtm->rtm_dst_len = 0;
            rtm->rtm_table = RT_TABLE_MAIN;
            rtm->rtm_protocol = RTPROT_BOOT;
            rtm->rtm_scope = RT_SCOPE_UNIVERSE;
            rtm->rtm_type = RTN_UNICAST;
            nl_attr(buf, &off, RTA_GATEWAY, iface->gw, 4);
            nl_attr(buf, &off, RTA_OIF, &oif, 4);
            nl_send_one(s, buf, off, RTM_NEWROUTE, NLM_F_MULTI, seq);
        }
    }
}

static uint32_t prefix_mask4(uint8_t pfx)
{
    uint32_t m = pfx >= 32 ? 0xffffffffu :
                 (pfx ? 0xffffffffu << (32 - pfx) : 0);
    return m;
}

static void send_neigh(socket_t *s, uint32_t seq)
{
    uint8_t ip[4], mac[6];
    for (int i = 0; net_arp_get(i, ip, mac, NULL); i++) {
        uint8_t buf[256];
        memset(buf, 0, sizeof(buf));
        struct ndmsg *n = (struct ndmsg *)(buf + 16);
        uint32_t off = 16 + sizeof(*n);
        n->ndm_family = AF_INET;
        n->ndm_ifindex = 2;           /* first Ethernet interface */
        n->ndm_state = 0x02;          /* NUD_REACHABLE */
        n->ndm_type = 0;
        nl_attr(buf, &off, 1, ip, 4);   /* NDA_DST */
        nl_attr(buf, &off, 2, mac, 6);  /* NDA_LLADDR */
        nl_send_one(s, buf, off, RTM_NEWNEIGH, NLM_F_MULTI, seq);
    }
}

static int nl_apply_addr(socket_t *s, const struct nlmsghdr *nh,
                         const uint8_t *payload, uint32_t plen, int add)
{
    if (plen < sizeof(struct ifaddrmsg))
        return -EINVAL;
    const struct ifaddrmsg *ifa = (const struct ifaddrmsg *)payload;
    if (ifa->ifa_index == 0 || ifa->ifa_index > (uint32_t)net_iface_count())
        return -ENODEV;
    net_iface_t *iface = net_get_iface(ifa->ifa_index - 1);
    if (!iface)
        return -ENODEV;
    const uint8_t *addr = NULL;
    uint32_t alen = 0;
    uint32_t off = sizeof(struct ifaddrmsg);
    while (off + 4 <= plen) {
        const struct rtattr *rta = (const struct rtattr *)(payload + off);
        if (rta->rta_len < 4 || off + rta->rta_len > plen)
            break;
        if (rta->rta_type == IFA_LOCAL || rta->rta_type == IFA_ADDRESS) {
            addr = payload + off + 4;
            alen = rta->rta_len - 4;
        }
        off += NL_ALIGN4(rta->rta_len);
    }
    if (!addr)
        return -EINVAL;
    if (ifa->ifa_family == AF_INET && alen >= 4) {
        if (add) {
            if (ifa->ifa_prefixlen > 32)
                return -EINVAL;
            memcpy(iface->ip, addr, 4);
            uint32_t m = prefix_mask4(ifa->ifa_prefixlen);
            iface->netmask[0] = (uint8_t)(m >> 24);
            iface->netmask[1] = (uint8_t)(m >> 16);
            iface->netmask[2] = (uint8_t)(m >> 8);
            iface->netmask[3] = (uint8_t)m;
        } else if (memcmp(iface->ip, addr, 4) == 0) {
            memset(iface->ip, 0, 4);
        }
        return 0;
    }
    if (ifa->ifa_family == AF_INET6 && alen >= 16) {
        if (add) {
            memcpy(iface->ip6_global, addr, 16);
            iface->ip6_prefix_len = ifa->ifa_prefixlen ? ifa->ifa_prefixlen : 64;
        } else if (memcmp(iface->ip6_global, addr, 16) == 0) {
            memset(iface->ip6_global, 0, 16);
            iface->ip6_prefix_len = 0;
        }
        return 0;
    }
    return -EAFNOSUPPORT;
}

static int nl_apply_link(const uint8_t *payload, uint32_t plen)
{
    if (plen < sizeof(struct ifinfomsg))
        return -EINVAL;
    const struct ifinfomsg *ifi = (const struct ifinfomsg *)payload;
    if (ifi->ifi_index <= 0 || ifi->ifi_index > net_iface_count())
        return -ENODEV;
    net_iface_t *iface = net_get_iface(ifi->ifi_index - 1);
    if (!iface)
        return -ENODEV;
    if (ifi->ifi_flags & IFF_UP)
        iface->flags |= NET_IF_UP;
    else if (ifi->ifi_change & IFF_UP)
        iface->flags &= ~NET_IF_UP;
    uint32_t off = sizeof(struct ifinfomsg);
    while (off + 4 <= plen) {
        const struct rtattr *rta = (const struct rtattr *)(payload + off);
        if (rta->rta_len < 4 || off + rta->rta_len > plen)
            break;
        if (rta->rta_type == IFLA_MTU && rta->rta_len >= 8) {
            uint32_t mtu = net_rd32(payload + off + 4);
            if (mtu >= 68 && mtu <= 65536)
                iface->mtu = mtu;
        }
        off += NL_ALIGN4(rta->rta_len);
    }
    return 0;
}

static int nl_apply_route(const uint8_t *payload, uint32_t plen, int add)
{
    if (plen < sizeof(struct rtmsg))
        return -EINVAL;
    const struct rtmsg *rtm = (const struct rtmsg *)payload;
    uint32_t off = sizeof(struct rtmsg);
    const uint8_t *gw = NULL;
    int oif = 0;
    while (off + 4 <= plen) {
        const struct rtattr *rta = (const struct rtattr *)(payload + off);
        if (rta->rta_len < 4 || off + rta->rta_len > plen)
            break;
        if (rta->rta_type == RTA_GATEWAY && rta->rta_len >= 8)
            gw = payload + off + 4;
        else if (rta->rta_type == RTA_OIF && rta->rta_len >= 8)
            oif = (int)net_rd32(payload + off + 4);
        off += NL_ALIGN4(rta->rta_len);
    }
    if (rtm->rtm_family != AF_INET || rtm->rtm_dst_len != 0 || !gw)
        return -EOPNOTSUPP;          /* default IPv4 route only */
    if (!oif) {
        for (int i = 0; i < net_iface_count(); i++)
            if (net_get_iface(i)->type == NET_IFACE_ETHERNET) { oif = i + 1; break; }
    }
    if (oif <= 0 || oif > net_iface_count())
        return -ENODEV;
    net_iface_t *iface = net_get_iface(oif - 1);
    if (!iface)
        return -ENODEV;
    if (add)
        memcpy(iface->gw, gw, 4);
    else if (memcmp(iface->gw, gw, 4) == 0)
        memset(iface->gw, 0, 4);
    return 0;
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
        if (type == RTM_GETLINK) {
            send_links(s, seq);
            nl_send_done(s, seq);
        } else if (type == RTM_GETADDR) {
            send_addrs(s, seq);
            nl_send_done(s, seq);
        } else if (type == RTM_GETROUTE) {
            send_routes(s, seq);
            nl_send_done(s, seq);
        } else if (type == RTM_GETNEIGH) {
            send_neigh(s, seq);
            nl_send_done(s, seq);
        } else if (type == RTM_NEWADDR || type == RTM_DELADDR ||
                   type == RTM_SETLINK || type == RTM_NEWROUTE ||
                   type == RTM_DELROUTE) {
            const uint8_t *payload = (const uint8_t *)(nh + 1);
            uint32_t plen = nh->nlmsg_len - 16;
            int err = 0;
            if (type == RTM_NEWADDR)
                err = nl_apply_addr(s, nh, payload, plen, 1);
            else if (type == RTM_DELADDR)
                err = nl_apply_addr(s, nh, payload, plen, 0);
            else if (type == RTM_SETLINK)
                err = nl_apply_link(payload, plen);
            else if (type == RTM_NEWROUTE)
                err = nl_apply_route(payload, plen, 1);
            else
                err = nl_apply_route(payload, plen, 0);
            nl_send_error(s, seq, err, nh);
            off += NL_ALIGN4(nh->nlmsg_len);
            continue;
        } else {
            nl_send_error(s, seq, -EOPNOTSUPP, nh);
            off += NL_ALIGN4(nh->nlmsg_len);
            continue;
        }
        if (flags & NLM_F_ACK)
            nl_send_error(s, seq, 0, nh);
        off += NL_ALIGN4(nh->nlmsg_len);
    }
    return 0;
}
