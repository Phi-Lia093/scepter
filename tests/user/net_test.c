#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/un.h>
#include <net/if.h>

#ifndef CLONE_NEWNET
#define CLONE_NEWNET 0x40000000
#endif
#ifndef AF_NETLINK
#define AF_NETLINK 16
#endif
#ifndef AF_PACKET
#define AF_PACKET 17
#endif
#ifndef NETLINK_ROUTE
#define NETLINK_ROUTE 0
#endif
#ifndef NETLINK_USERSOCK
#define NETLINK_USERSOCK 2
#endif
#ifndef SOL_NETLINK
#define SOL_NETLINK 270
#endif
#ifndef SOL_PACKET
#define SOL_PACKET 263
#endif
#ifndef SO_ATTACH_FILTER
#define SO_ATTACH_FILTER 26
#endif

struct nlmsghdr { uint32_t len; uint16_t type, flags; uint32_t seq, pid; };
struct nlmsgerr { int error; struct nlmsghdr msg; };
struct ifinfomsg { uint8_t family, pad; uint16_t type; int32_t index; uint32_t flags, change; };
struct ifaddrmsg { uint8_t family, prefixlen, flags, scope; uint32_t index; };
struct rtmsg { uint8_t family, dst_len, src_len, tos, table, protocol, scope, type; uint32_t flags; };
struct ndmsg { uint8_t family, pad1; uint16_t pad2; int32_t ifindex; uint16_t state; uint8_t flags, type; };
struct rtattr { uint16_t len, type; };
struct tcmsg { uint8_t family, pad1; uint16_t pad2; int32_t ifindex; uint32_t handle, parent, info; };
struct fib_rule_hdr { uint8_t family, dst_len, src_len, tos, table, res1, res2, action; uint32_t flags; };
struct sockaddr_nl_k { uint16_t family; uint16_t pad; uint32_t pid; uint32_t groups; };
struct sockaddr_ll_k { uint16_t family; uint16_t protocol; int32_t ifindex; uint16_t hatype; uint8_t pkttype, halen; uint8_t addr[8]; };
struct sock_filter_k { uint16_t code; uint8_t jt, jf; uint32_t k; };
struct sock_fprog_k { uint16_t len; struct sock_filter_k *filter; };
struct tpacket_req_k { uint32_t block_size, block_nr, frame_size, frame_nr; };

#define NLMSG_ERROR 2
#define NLMSG_DONE 3
#define NLM_F_REQUEST 1
#define NLM_F_MULTI 2
#define NLM_F_ACK 4
#define NLM_F_ROOT 0x100
#define NLM_F_MATCH 0x200
#define NLM_F_DUMP (NLM_F_ROOT | NLM_F_MATCH)
#define NLM_F_REPLACE 0x100
#define NLM_F_EXCL 0x200
#define NLM_F_CREATE 0x400
#define RTM_NEWLINK 16
#define RTM_DELLINK 17
#define RTM_GETLINK 18
#define RTM_SETLINK 19
#define RTM_NEWADDR 20
#define RTM_DELADDR 21
#define RTM_GETADDR 22
#define RTM_NEWROUTE 24
#define RTM_DELROUTE 25
#define RTM_GETROUTE 26
#define RTM_NEWNEIGH 28
#define RTM_DELNEIGH 29
#define RTM_GETNEIGH 30
#define RTM_NEWRULE 32
#define RTM_DELRULE 33
#define RTM_GETRULE 34
#define RTM_NEWQDISC 36
#define RTM_DELQDISC 37
#define RTM_GETQDISC 38
#define IFLA_ADDRESS 1
#define IFLA_IFNAME 3
#define IFLA_MTU 4
#define IFLA_LINKINFO 18
#define IFLA_NET_NS_PID 22
#define IFLA_INFO_KIND 1
#define IFLA_INFO_DATA 2
#define VETH_INFO_PEER 1
#define IFA_ADDRESS 1
#define IFA_LOCAL 2
#define IFA_LABEL 3
#define RTA_DST 1
#define RTA_OIF 4
#define RTA_GATEWAY 5
#define RTA_PRIORITY 6
#define RTA_TABLE 15
#define NDA_DST 1
#define NDA_LLADDR 2
#define FRA_PRIORITY 6
#define FRA_TABLE 15
#define FRA_DST 2
#define FRA_SRC 1
#define TCA_KIND 1
#define RT_TABLE_MAIN 254
#define RTPROT_BOOT 3
#define RTPROT_STATIC 4
#define RT_SCOPE_UNIVERSE 0
#define RT_SCOPE_LINK 253
#define RTN_UNICAST 1

static int failures, total;
static void check(const char *name, int ok)
{
    total++;
    if (!ok) failures++;
    printf("NT %-34s %s\n", name, ok ? "ok" : "FAIL");
}

/* ---------------- netlink helpers ---------------- */
static int nl_seq = 0;

static int nl_open(void)
{
    int fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
    if (fd < 0) return -1;
    struct sockaddr_nl_k a;
    memset(&a, 0, sizeof(a));
    a.family = AF_NETLINK;
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0) { close(fd); return -1; }
    struct timeval tv = { 2, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return fd;
}

static void nl_attr(uint8_t *buf, int *off, uint16_t type,
                    const void *data, int len)
{
    struct rtattr *a = (struct rtattr *)(buf + *off);
    a->type = type;
    a->len = (uint16_t)(4 + len);
    if (len) memcpy(buf + *off + 4, data, len);
    *off += ((a->len + 3) & ~3);
}

static int nl_talk(int fd, uint16_t type, uint16_t flags,
                   const void *payload, int plen,
                   const uint8_t *attrs, int alen, int want_ack)
{
    uint8_t buf[1024];
    memset(buf, 0, sizeof(buf));
    struct nlmsghdr *nh = (struct nlmsghdr *)buf;
    nh->type = type;
    nh->flags = (uint16_t)(NLM_F_REQUEST | flags | (want_ack ? NLM_F_ACK : 0));
    nh->seq = (uint32_t)++nl_seq;
    if (plen) memcpy(buf + 16, payload, plen);
    if (alen) memcpy(buf + 16 + ((plen + 3) & ~3), attrs, alen);
    nh->len = (uint32_t)(16 + ((plen + 3) & ~3) + alen);
    if (send(fd, buf, nh->len, 0) < 0) return -errno;
    if (!want_ack) return 0;
    for (;;) {
        uint8_t rb[2048];
        int n = (int)recv(fd, rb, sizeof(rb), 0);
        if (n < 0) return -errno;
        for (int off = 0; off + 16 <= n; ) {
            struct nlmsghdr *h = (struct nlmsghdr *)(rb + off);
            if (h->len < 16 || off + (int)h->len > n) break;
            if (h->type == NLMSG_ERROR) {
                struct nlmsgerr *e = (struct nlmsgerr *)(h + 1);
                return e->error;
            }
            if (h->type == NLMSG_DONE) return 0;
            off += (h->len + 3) & ~3;
        }
    }
}

static int nl_dump(int fd, uint16_t type, uint8_t *out, int cap)
{
    uint8_t req[32];
    memset(req, 0, sizeof(req));
    struct nlmsghdr *nh = (struct nlmsghdr *)req;
    nh->type = type;
    nh->flags = NLM_F_REQUEST | NLM_F_DUMP;
    nh->seq = (uint32_t)++nl_seq;
    nh->len = 16;
    if (send(fd, req, 16, 0) < 0) return -errno;
    int total = 0;
    for (;;) {
        uint8_t rb[4096];
        int n = (int)recv(fd, rb, sizeof(rb), 0);
        if (n < 0) return -errno;
        for (int off = 0; off + 16 <= n; ) {
            struct nlmsghdr *h = (struct nlmsghdr *)(rb + off);
            if (h->len < 16 || off + (int)h->len > n) break;
            if (h->type == NLMSG_DONE) return total;
            if (h->type == NLMSG_ERROR) {
                struct nlmsgerr *e = (struct nlmsgerr *)(h + 1);
                return e->error ? e->error : total;
            }
            if (total + (int)h->len <= cap) {
                memcpy(out + total, h, h->len);
                total += (int)h->len;
            }
            off += (h->len + 3) & ~3;
        }
    }
}

static int dump_find_bytes(const uint8_t *buf, int len, const void *needle,
                           int nlen, int *msg_type)
{
    for (int i = 0; i + nlen <= len; i++) {
        if (memcmp(buf + i, needle, nlen) == 0) {
            /* locate enclosing message header backwards */
            if (msg_type) *msg_type = 0;
            return 1;
        }
    }
    return 0;
}

static int if_index(const char *name)
{
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return -1;
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, name, IFNAMSIZ - 1);
    if (ioctl(s, SIOCGIFINDEX, &ifr) < 0) { close(s); return -1; }
    int idx = ifr.ifr_ifru.ifru_ivalue;
    close(s);
    return idx;
}

static int if_get_mac(const char *name, uint8_t mac[6])
{
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return -1;
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, name, IFNAMSIZ - 1);
    int r = ioctl(s, SIOCGIFHWADDR, &ifr);
    if (r == 0) memcpy(mac, ifr.ifr_ifru.ifru_hwaddr.sa_data, 6);
    close(s);
    return r;
}

static int link_create(const char *name, const char *kind, const char *peer)
{
    int fd = nl_open();
    if (fd < 0) return -1;
    uint8_t buf[512], info[128], pdata[128];
    int off = 0;
    nl_attr(buf, &off, IFLA_IFNAME, name, strlen(name) + 1);
    int ioff = 0;
    nl_attr(info, &ioff, IFLA_INFO_KIND, kind, strlen(kind) + 1);
    if (peer) {
        uint8_t vpeer[160];
        memset(vpeer, 0, sizeof(vpeer));
        struct ifinfomsg pm;
        memset(&pm, 0, sizeof(pm));
        memcpy(vpeer, &pm, sizeof(pm));
        int voff = (int)sizeof(pm);
        nl_attr(vpeer, &voff, IFLA_IFNAME, peer, strlen(peer) + 1);
        uint8_t pdata[256];
        memset(pdata, 0, sizeof(pdata));
        int doff = 0;
        nl_attr(pdata, &doff, VETH_INFO_PEER, vpeer, voff);
        nl_attr(info, &ioff, IFLA_INFO_DATA, pdata, doff);
    }
    nl_attr(buf, &off, IFLA_LINKINFO, info, ioff);
    struct ifinfomsg ifi;
    memset(&ifi, 0, sizeof(ifi));
    uint16_t flags = NLM_F_CREATE | NLM_F_EXCL;
    int r = nl_talk(fd, RTM_NEWLINK, flags, &ifi, sizeof(ifi), buf, off, 1);
    close(fd);
    return r;
}

static int link_set_up(int fd, int idx)
{
    struct ifinfomsg ifi;
    memset(&ifi, 0, sizeof(ifi));
    ifi.index = idx;
    ifi.flags = IFF_UP;
    ifi.change = IFF_UP;
    return nl_talk(fd, RTM_SETLINK, 0, &ifi, sizeof(ifi), NULL, 0, 1);
}

static int link_move(int fd, int idx, int pid)
{
    struct ifinfomsg ifi;
    memset(&ifi, 0, sizeof(ifi));
    ifi.index = idx;
    uint8_t attrs[16];
    int off = 0;
    uint32_t p = htonl((uint32_t)pid);
    nl_attr(attrs, &off, IFLA_NET_NS_PID, &p, 4);
    return nl_talk(fd, RTM_SETLINK, 0, &ifi, sizeof(ifi), attrs, off, 1);
}

static int addr_add(int fd, int idx, int family, const void *addr, int prefix, int add)
{
    struct ifaddrmsg ifa;
    memset(&ifa, 0, sizeof(ifa));
    ifa.family = (uint8_t)family;
    ifa.prefixlen = (uint8_t)prefix;
    ifa.index = (uint32_t)idx;
    uint8_t attrs[64];
    int off = 0;
    int alen = family == AF_INET ? 4 : 16;
    nl_attr(attrs, &off, IFA_LOCAL, addr, alen);
    nl_attr(attrs, &off, IFA_ADDRESS, addr, alen);
    return nl_talk(fd, add ? RTM_NEWADDR : RTM_DELADDR,
                   add ? (NLM_F_CREATE | NLM_F_EXCL) : 0,
                   &ifa, sizeof(ifa), attrs, off, 1);
}

static int route_add(int fd, int idx, const uint8_t *dst, int prefix,
                     const uint8_t *gw, int add)
{
    struct rtmsg r;
    memset(&r, 0, sizeof(r));
    r.family = AF_INET;
    r.dst_len = (uint8_t)prefix;
    r.table = RT_TABLE_MAIN;
    r.protocol = RTPROT_STATIC;
    r.scope = gw ? RT_SCOPE_UNIVERSE : RT_SCOPE_LINK;
    r.type = RTN_UNICAST;
    uint8_t attrs[128];
    int off = 0;
    if (dst && prefix) nl_attr(attrs, &off, RTA_DST, dst, 4);
    if (gw) nl_attr(attrs, &off, RTA_GATEWAY, gw, 4);
    uint32_t oif = htonl((uint32_t)idx);
    nl_attr(attrs, &off, RTA_OIF, &oif, 4);
    return nl_talk(fd, add ? RTM_NEWROUTE : RTM_DELROUTE,
                   add ? (NLM_F_CREATE | NLM_F_EXCL) : 0,
                   &r, sizeof(r), attrs, off, 1);
}

static int rule_add(int fd, uint32_t prio, uint32_t table,
                    const uint8_t *dst, int dlen, int add)
{
    struct fib_rule_hdr fh;
    memset(&fh, 0, sizeof(fh));
    fh.family = AF_INET;
    fh.dst_len = (uint8_t)dlen;
    fh.table = table > 255 ? RT_TABLE_MAIN : (uint8_t)table;
    fh.action = 1;
    uint8_t attrs[80];
    int off = 0;
    uint32_t pprio = htonl(prio);
    uint32_t ptable = htonl(table);
    nl_attr(attrs, &off, FRA_PRIORITY, &pprio, 4);
    if (table != fh.table) nl_attr(attrs, &off, FRA_TABLE, &ptable, 4);
    if (dst && dlen) nl_attr(attrs, &off, FRA_DST, dst, 4);
    return nl_talk(fd, add ? RTM_NEWRULE : RTM_DELRULE, 0,
                   &fh, sizeof(fh), attrs, off, 1);
}

static int neigh_add(int fd, int idx, const uint8_t *ip, const uint8_t mac[6], int add)
{
    struct ndmsg n;
    memset(&n, 0, sizeof(n));
    n.family = AF_INET;
    n.ifindex = idx;
    n.state = 0x02;
    uint8_t attrs[48];
    int off = 0;
    nl_attr(attrs, &off, NDA_DST, ip, 4);
    nl_attr(attrs, &off, NDA_LLADDR, mac, 6);
    return nl_talk(fd, add ? RTM_NEWNEIGH : RTM_DELNEIGH,
                   add ? (NLM_F_CREATE | NLM_F_EXCL) : 0,
                   &n, sizeof(n), attrs, off, 1);
}

static int qdisc_add(int fd, int idx, const char *kind, int add)
{
    struct tcmsg tc;
    memset(&tc, 0, sizeof(tc));
    tc.ifindex = idx;
    tc.handle = 0x80010000u;
    tc.parent = 0xffffffffu;
    uint8_t attrs[64];
    int off = 0;
    nl_attr(attrs, &off, TCA_KIND, kind, strlen(kind) + 1);
    return nl_talk(fd, add ? RTM_NEWQDISC : RTM_DELQDISC,
                   add ? (NLM_F_CREATE | NLM_F_EXCL) : 0,
                   &tc, sizeof(tc), attrs, off, 1);
}

/* ---------------- AF_UNIX ---------------- */
static int test_unix(void)
{
    const char *path = "/tmp/nt_stream.sock";
    unlink(path);
    int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un a;
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    strcpy(a.sun_path, path);
    int r = lfd >= 0 ? bind(lfd, (struct sockaddr *)&a, sizeof(a)) : -1;
    struct stat st;
    int stat_ok = lstat(path, &st) == 0 && S_ISSOCK(st.st_mode);
    check("AF_UNIX path bind inode", lfd >= 0 && r == 0 && stat_ok);
    r = listen(lfd, 4);
    int cfd = socket(AF_UNIX, SOCK_STREAM, 0);
    errno = 0;
    r = cfd >= 0 ? connect(cfd, (struct sockaddr *)&a, sizeof(a)) : -1;
    int conerr = errno;
    errno = 0;
    int afd = accept(lfd, NULL, NULL);
    int accerr = errno;
    char buf[32];
    ssize_t s = afd >= 0 ? send(afd, "unix-stream", 11, 0) : -1;
    int senderr = errno;
    ssize_t g = cfd >= 0 ? recv(cfd, buf, sizeof(buf) - 1, 0) : -1;
    int recverr = errno;
    if (g > 0) buf[g] = 0;
    check("AF_UNIX stream connect/data", r == 0 && afd >= 0 && s == 11 &&
          g == 11 && !strcmp(buf, "unix-stream"));
    if (afd >= 0) close(afd);
    if (cfd >= 0) close(cfd);
    /* permissions: write access required for connect */
    chmod(path, 0);
    int prpipe[2]; pipe(prpipe);
    pid_t pch = fork();
    if (pch == 0) {
        close(prpipe[0]);
        setgid(1000); setuid(1000);
        int c2 = socket(AF_UNIX, SOCK_STREAM, 0);
        errno = 0;
        int cr = c2 >= 0 ? connect(c2, (struct sockaddr *)&a, sizeof(a)) : -1;
        int ce = errno;
        char code = (cr < 0 && ce == EACCES) ? 'Y' : 'N';
        write(prpipe[1], &code, 1);
        _exit(0);
    }
    close(prpipe[1]);
    char pcode = 'N'; read(prpipe[0], &pcode, 1); close(prpipe[0]);
    int pst = 0; waitpid(pch, &pst, 0);
    check("AF_UNIX inode permission", pcode == 'Y');
    chmod(path, 0600);
    if (lfd >= 0) close(lfd);
    /* unlink removes the socket inode and binding */
    unlink(path);
    int l2 = socket(AF_UNIX, SOCK_STREAM, 0);
    errno = 0;
    r = l2 >= 0 ? bind(l2, (struct sockaddr *)&a, sizeof(a)) : -1;
    check("AF_UNIX unlink/rebind", r == 0);
    if (l2 >= 0) close(l2);
    unlink(path);

    /* abstract namespace */
    struct sockaddr_un ab;
    memset(&ab, 0, sizeof(ab));
    ab.sun_family = AF_UNIX;
    ab.sun_path[0] = 0;
    strcpy(ab.sun_path + 1, "scepter-abs-test");
    socklen_t ablen = (socklen_t)(2 + 1 + strlen("scepter-abs-test"));
    int al = socket(AF_UNIX, SOCK_STREAM, 0);
    r = al >= 0 ? bind(al, (struct sockaddr *)&ab, ablen) : -1;
    if (al >= 0) listen(al, 4);
    int ac = socket(AF_UNIX, SOCK_STREAM, 0);
    int acr = ac >= 0 ? connect(ac, (struct sockaddr *)&ab, ablen) : -1;
    int aa = accept(al, NULL, NULL);
    if (aa >= 0) send(aa, "abs", 3, 0);
    ssize_t ag = ac >= 0 ? recv(ac, buf, sizeof(buf) - 1, 0) : -1;
    if (ag > 0) buf[ag] = 0;
    check("AF_UNIX abstract name", r == 0 && acr == 0 && aa >= 0 &&
          ag == 3 && !strcmp(buf, "abs"));
    if (aa >= 0) close(aa);
    if (ac >= 0) close(ac);
    if (al >= 0) close(al);

    /* datagram namespace */
    const char *dpath = "/tmp/nt_dgram.sock";
    unlink(dpath);
    int d1 = socket(AF_UNIX, SOCK_DGRAM, 0);
    int d2 = socket(AF_UNIX, SOCK_DGRAM, 0);
    struct sockaddr_un da;
    memset(&da, 0, sizeof(da));
    da.sun_family = AF_UNIX;
    strcpy(da.sun_path, dpath);
    int dr = d1 >= 0 ? bind(d1, (struct sockaddr *)&da, sizeof(da)) : -1;
    ssize_t ds = d2 >= 0 ? sendto(d2, "dgram", 5, 0,
                                  (struct sockaddr *)&da, sizeof(da)) : -1;
    struct sockaddr_un from;
    socklen_t fl = sizeof(from);
    memset(&from, 0, sizeof(from));
    ssize_t dg = d1 >= 0 ? recvfrom(d1, buf, sizeof(buf) - 1, 0,
                                    (struct sockaddr *)&from, &fl) : -1;
    if (dg > 0) buf[dg] = 0;
    check("AF_UNIX SOCK_DGRAM sendto/recv", dr == 0 && ds == 5 &&
          dg == 5 && !strcmp(buf, "dgram") && from.sun_family == AF_UNIX);
    if (d1 >= 0) close(d1);
    if (d2 >= 0) close(d2);
    unlink(dpath);
    return failures == 0;
}

/* ---------------- netlink + namespaces ---------------- */
static int test_netlink(void)
{
    int fd = nl_open();
    if (fd < 0) { check("netlink open", 0); return 0; }
    uint8_t dump[8192];
    int n = nl_dump(fd, RTM_GETLINK, dump, sizeof(dump));
    check("rtnl GETLINK dump", n > 0 && dump_find_bytes(dump, n, "lo", 3, NULL));
    n = nl_dump(fd, RTM_GETADDR, dump, sizeof(dump));
    check("rtnl GETADDR dump", n > 0);
    n = nl_dump(fd, RTM_GETROUTE, dump, sizeof(dump));
    check("rtnl GETROUTE dump", n > 0);
    n = nl_dump(fd, RTM_GETRULE, dump, sizeof(dump));
    check("rtnl GETRULE defaults", n > 0);

    int cr = link_create("dummy0", "dummy", NULL);
    int didx = if_index("dummy0");
    check("rtnl create dummy", cr == 0 && didx > 0);
    int up = link_set_up(fd, didx);
    uint8_t a1[4] = {10, 99, 0, 1}, a2[4] = {10, 99, 0, 2};
    int ar1 = addr_add(fd, didx, AF_INET, a1, 24, 1);
    int ar2 = addr_add(fd, didx, AF_INET, a2, 24, 1);
    n = nl_dump(fd, RTM_GETADDR, dump, sizeof(dump));
    check("rtnl primary+secondary addr", up == 0 && ar1 == 0 && ar2 == 0 &&
          dump_find_bytes(dump, n, a1, 4, NULL) &&
          dump_find_bytes(dump, n, a2, 4, NULL));
    uint8_t dst[4] = {10, 123, 0, 0};
    int rr = route_add(fd, didx, dst, 16, a1, 1);
    n = nl_dump(fd, RTM_GETROUTE, dump, sizeof(dump));
    check("rtnl static route add/dump", rr == 0 &&
          dump_find_bytes(dump, n, dst, 4, NULL) &&
          dump_find_bytes(dump, n, a1, 4, NULL));
    int ru = rule_add(fd, 100, 100, dst, 16, 1);
    n = nl_dump(fd, RTM_GETRULE, dump, sizeof(dump));
    uint32_t pr = 100;
    check("rtnl policy rule add/dump", ru == 0 &&
          dump_find_bytes(dump, n, dst, 4, NULL) &&
          dump_find_bytes(dump, n, &pr, 4, NULL));
    int rud = rule_add(fd, 100, 100, dst, 16, 0);
    check("rtnl policy rule del", rud == 0);
    uint8_t nip[4] = {10, 99, 0, 9}, nmac[6] = {2, 1, 2, 3, 4, 5};
    int nr = neigh_add(fd, didx, nip, nmac, 1);
    n = nl_dump(fd, RTM_GETNEIGH, dump, sizeof(dump));
    check("rtnl neighbor add/dump", nr == 0 &&
          dump_find_bytes(dump, n, nip, 4, NULL) &&
          dump_find_bytes(dump, n, nmac, 6, NULL));
    int nrd = neigh_add(fd, didx, nip, nmac, 0);
    check("rtnl neighbor del", nrd == 0);
    int qr = qdisc_add(fd, didx, "pfifo", 1);
    n = nl_dump(fd, RTM_GETQDISC, dump, sizeof(dump));
    check("rtnl qdisc add/dump", qr == 0 &&
          dump_find_bytes(dump, n, "pfifo", 6, NULL));
    int qrd = qdisc_add(fd, didx, "pfifo", 0);
    check("rtnl qdisc del", qrd == 0);
    int rrd = route_add(fd, didx, dst, 16, a1, 0);
    int ard = addr_add(fd, didx, AF_INET, a2, 24, 0);
    check("rtnl route/addr delete", rrd == 0 && ard == 0);

    /* NETLINK_USERSOCK unicast */
    int u1 = socket(AF_NETLINK, SOCK_DGRAM, NETLINK_USERSOCK);
    int u2 = socket(AF_NETLINK, SOCK_DGRAM, NETLINK_USERSOCK);
    struct sockaddr_nl_k ua;
    memset(&ua, 0, sizeof(ua)); ua.family = AF_NETLINK;
    int ub1 = u1 >= 0 ? bind(u1, (struct sockaddr *)&ua, sizeof(ua)) : -1;
    int ub2 = u2 >= 0 ? bind(u2, (struct sockaddr *)&ua, sizeof(ua)) : -1;
    socklen_t ul = sizeof(ua);
    struct sockaddr_nl_k u1a, u2a;
    memset(&u1a, 0, sizeof(u1a)); memset(&u2a, 0, sizeof(u2a));
    if (u1 >= 0) getsockname(u1, (struct sockaddr *)&u1a, &ul);
    ul = sizeof(ua);
    if (u2 >= 0) getsockname(u2, (struct sockaddr *)&u2a, &ul);
    ssize_t us = u1 >= 0 ? sendto(u1, "uok", 3, 0,
                                  (struct sockaddr *)&u2a, sizeof(u2a)) : -1;
    struct sockaddr_nl_k from;
    socklen_t fl = sizeof(from);
    memset(&from, 0, sizeof(from));
    ssize_t ug = u2 >= 0 ? recvfrom(u2, dump, 16, 0,
                                    (struct sockaddr *)&from, &fl) : -1;
    check("NETLINK_USERSOCK unicast", ub1 == 0 && ub2 == 0 && us == 3 &&
          ug == 3 && !memcmp(dump, "uok", 3) && from.pid == u1a.pid);
    if (u1 >= 0) close(u1);
    if (u2 >= 0) close(u2);

    /* create veth pair */
    int vr = link_create("veth0", "veth", "veth1");
    int v0 = if_index("veth0"), v1 = if_index("veth1");
    check("rtnl create veth pair", vr == 0 && v0 > 0 && v1 > 0);
    link_set_up(fd, v0);
    link_set_up(fd, v1);

    /* AF_PACKET + classic BPF + veth */
    int pfd = socket(AF_PACKET, SOCK_RAW, htons(0x0003));
    struct sockaddr_ll_k pll;
    memset(&pll, 0, sizeof(pll));
    pll.family = AF_PACKET;
    pll.protocol = htons(0x0003);
    pll.ifindex = v1;
    int pbind = pfd >= 0 ? bind(pfd, (struct sockaddr *)&pll, sizeof(pll)) : -1;
    int ver = 2;
    int pv = pfd >= 0 ? setsockopt(pfd, SOL_PACKET, 10 /*PACKET_VERSION*/,
                                   &ver, sizeof(ver)) : -1;
    int vgot = -1; socklen_t vlen = sizeof(vgot);
    if (pfd >= 0) getsockopt(pfd, SOL_PACKET, 10, &vgot, &vlen);
    check("AF_PACKET TPACKET_V2 version", pbind == 0 && pv == 0 && vgot == 2);
    struct sock_filter_k bpf[5] = {
        { 0x28, 0, 0, 12 },          /* ldh [12] */
        { 0x15, 1, 0, 0x0800 },      /* jeq 0x0800 accept */
        { 0x06, 0, 0, 0 },           /* ret 0 */
        { 0x06, 0, 0, 0xffff },      /* ret 65535 */
        { 0x06, 0, 0, 0 },
    };
    struct sock_fprog_k fp = { 4, bpf };
    int bf = pfd >= 0 ? setsockopt(pfd, SOL_SOCKET, SO_ATTACH_FILTER,
                                   &fp, sizeof(fp)) : -1;
    check("AF_PACKET full cBPF attach", bf == 0);
    uint8_t mac0[6], mac1[6];
    if_get_mac("veth0", mac0);
    if_get_mac("veth1", mac1);
    uint8_t frame[64];
    memset(frame, 0, sizeof(frame));
    memcpy(frame, mac1, 6); memcpy(frame + 6, mac0, 6);
    frame[12] = 0x08; frame[13] = 0x00;
    memcpy(frame + 14, "packet-ok", 9);
    struct sockaddr_ll_k sll;
    memset(&sll, 0, sizeof(sll));
    sll.family = AF_PACKET; sll.protocol = htons(0x0800);
    sll.ifindex = v0; sll.halen = 6; memcpy(sll.addr, mac1, 6);
    ssize_t ps = pfd >= 0 ? sendto(pfd, frame, 23, 0,
                                   (struct sockaddr *)&sll, sizeof(sll)) : -1;
    usleep(50000);
    uint8_t pbuf[128];
    ssize_t pg = pfd >= 0 ? recv(pfd, pbuf, sizeof(pbuf), MSG_DONTWAIT) : -1;
    check("AF_PACKET veth send/recv", ps == 23 && pg == 23 &&
          !memcmp(pbuf + 14, "packet-ok", 9));
    if (pfd >= 0) close(pfd);

    /* IPv6 over veth: NDP resolution, fragmentation and reassembly. */
    {
        uint8_t v61[16] = {0xfd,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
        uint8_t v62[16] = {0xfd,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2};
        int a61 = addr_add(fd, v0, AF_INET6, v61, 64, 1);
        int a62 = addr_add(fd, v1, AF_INET6, v62, 64, 1);
        int u6 = socket(AF_INET6, SOCK_DGRAM, 0);
        struct sockaddr_in6 b6;
        memset(&b6, 0, sizeof(b6));
        b6.sin6_family = AF_INET6;
        b6.sin6_addr = in6addr_any;
        int b6r = u6 >= 0 ? bind(u6, (struct sockaddr *)&b6, sizeof(b6)) : -1;
        socklen_t b6l = sizeof(b6);
        if (u6 >= 0) getsockname(u6, (struct sockaddr *)&b6, &b6l);
        struct sockaddr_in6 d6;
        memset(&d6, 0, sizeof(d6));
        d6.sin6_family = AF_INET6;
        memcpy(&d6.sin6_addr, v62, 16);
        d6.sin6_port = b6.sin6_port;
        ssize_t q1 = u6 >= 0 ? sendto(u6, "v6ndp", 5, 0,
                                      (struct sockaddr *)&d6, sizeof(d6)) : -1;
        usleep(300000);
        char big[1550];
        memset(big, 0x5a, sizeof(big));
        ssize_t q2 = u6 >= 0 ? sendto(u6, big, sizeof(big), 0,
                                      (struct sockaddr *)&d6, sizeof(d6)) : -1;
        usleep(300000);
        int large = 0, small = 0;
        for (int tries = 0; tries < 6; tries++) {
            char rb[1700];
            ssize_t r = u6 >= 0 ? recv(u6, rb, sizeof(rb), MSG_DONTWAIT) : -1;
            if (r == 1550) large++;
            else if (r == 5) small++;
            else if (r < 0) break;
        }
        check("IPv6 NDP+fragmentation/reassembly", a61 == 0 && a62 == 0 &&
              b6r == 0 && q1 >= 0 && q2 == 1550 && large == 1);
        (void)small;
        if (u6 >= 0) close(u6);
    }

    /* move dummy0 into a child network namespace and back */
    int p2c[2], c2p[2];
    pipe(p2c); pipe(c2p);
    pid_t ch = fork();
    if (ch == 0) {
        close(p2c[1]); close(c2p[0]);
        close(fd);
        syscall(310, CLONE_NEWNET);  /* unshare(CLONE_NEWNET) */
        char x = 'R';
        write(c2p[1], &x, 1);
        read(p2c[0], &x, 1);
        int ci = if_index("dummy0");
        int cfd = nl_open();
        int pr = ci > 0 && cfd >= 0 ? link_move(cfd, ci, getppid()) : -1;
        if (cfd >= 0) close(cfd);
        x = (pr == 0) ? 'B' : 'F';
        write(c2p[1], &x, 1);
        _exit(pr == 0 ? 0 : 1);
    }
    close(p2c[0]); close(c2p[1]);
    char x;
    read(c2p[0], &x, 1);
    int mv = link_move(fd, didx, (int)ch);
    x = 'G'; write(p2c[1], &x, 1);
    read(c2p[0], &x, 1);
    int st = 0;
    waitpid(ch, &st, 0);
    int back = if_index("dummy0");
    check("netns interface move child/back", mv == 0 && x == 'B' &&
          WIFEXITED(st) && WEXITSTATUS(st) == 0 && back > 0);
    close(p2c[1]); close(c2p[0]);

    /* delete dummy0 */
    int del = nl_talk(fd, RTM_DELLINK, 0, NULL, 0, NULL, 0, 0);
    (void)del;
    close(fd);
    return failures == 0;
}

/* ---------------- TCP / IPv6 loopback ---------------- */
static int test_tcp(int fd_unused)
{
    (void)fd_unused;
    int s = socket(AF_INET, SOCK_STREAM, 0);
    char cname[16] = "cubic";
    int cc = s >= 0 ? setsockopt(s, IPPROTO_TCP, 13, cname, sizeof(cname)) : -1;
    char got[16]; socklen_t gl = sizeof(got);
    int cg = s >= 0 ? getsockopt(s, IPPROTO_TCP, 13, got, &gl) : -1;
    check("TCP_CONGESTION cubic", cc == 0 && cg == 0 && !strcmp(got, "cubic"));
    strcpy(cname, "reno");
    cc = s >= 0 ? setsockopt(s, IPPROTO_TCP, 13, cname, sizeof(cname)) : -1;
    check("TCP_CONGESTION reno", cc == 0);
    int qa = 1;
    int qr = s >= 0 ? setsockopt(s, IPPROTO_TCP, 12 /*QUICKACK*/, &qa, sizeof(qa)) : -1;
    int tos = 2;
    int tr = s >= 0 ? setsockopt(s, IPPROTO_IP, 1 /*TOS*/, &tos, sizeof(tos)) : -1;
    int tgot = -1; socklen_t tlen = sizeof(tgot);
    if (s >= 0) getsockopt(s, IPPROTO_IP, 1, &tgot, &tlen);
    check("TCP_QUICKACK + IP_TOS ECN", qr == 0 && tr == 0 && tgot == 2);
    if (s >= 0) close(s);

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    int br = lfd >= 0 ? bind(lfd, (struct sockaddr *)&a, sizeof(a)) : -1;
    socklen_t al = sizeof(a);
    if (lfd >= 0) getsockname(lfd, (struct sockaddr *)&a, &al);
    int lr = lfd >= 0 ? listen(lfd, 4) : -1;
    int c = socket(AF_INET, SOCK_STREAM, 0);
    int ecn = 2;
    if (c >= 0) setsockopt(c, IPPROTO_IP, 1, &ecn, sizeof(ecn));
    int cr = c >= 0 ? connect(c, (struct sockaddr *)&a, sizeof(a)) : -1;
    int afd = lfd >= 0 ? accept(lfd, NULL, NULL) : -1;
    char buf[32];
    ssize_t tx = afd >= 0 ? send(afd, "tcp-ok", 6, 0) : -1;
    ssize_t rx = c >= 0 ? recv(c, buf, sizeof(buf) - 1, 0) : -1;
    if (rx > 0) buf[rx] = 0;
    check("TCP loopback ECN/data", br == 0 && lr == 0 && cr == 0 &&
          afd >= 0 && tx == 6 && rx == 6 && !strcmp(buf, "tcp-ok"));
    if (afd >= 0) close(afd);
    if (c >= 0) close(c);
    if (lfd >= 0) close(lfd);

    int u = socket(AF_INET6, SOCK_DGRAM, 0);
    struct sockaddr_in6 a6;
    memset(&a6, 0, sizeof(a6));
    a6.sin6_family = AF_INET6;
    a6.sin6_addr = in6addr_loopback;
    a6.sin6_port = 0;
    int b6 = u >= 0 ? bind(u, (struct sockaddr *)&a6, sizeof(a6)) : -1;
    socklen_t l6 = sizeof(a6);
    if (u >= 0) getsockname(u, (struct sockaddr *)&a6, &l6);
    ssize_t s6 = u >= 0 ? sendto(u, "v6ok", 4, 0,
                                 (struct sockaddr *)&a6, sizeof(a6)) : -1;
    char b6buf[16];
    ssize_t r6 = u >= 0 ? recv(u, b6buf, sizeof(b6buf), 0) : -1;
    check("IPv6 UDP loopback", b6 == 0 && s6 == 4 && r6 == 4 &&
          !memcmp(b6buf, "v6ok", 4));
    if (u >= 0) close(u);
    return failures == 0;
}

int main(void)
{
    setbuf(stdout, NULL);
    printf("NETTEST start\n");
    test_unix();
    test_netlink();
    test_tcp(0);
    printf("NETTEST total=%d failures=%d\n", total, failures);
    printf(failures ? "NETTEST FAIL\n" : "NETTEST OK\n");
    return 0;
}
