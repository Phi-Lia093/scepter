#ifndef NET_SOCKET_H
#define NET_SOCKET_H

#include <stdint.h>
#include <stddef.h>
#include "net/net.h"

/* =========================================================================
 * Linux i386 socket ABI structures and internal socket state.
 *
 * The public structures follow the Linux i386 UAPI layouts as used by musl:
 * sockaddr_in is 16 bytes, ifreq is 32 bytes, and the socketcall argument
 * vector is six 32-bit words.
 * ========================================================================= */

#define AF_UNSPEC       0
#define AF_UNIX         1
#define AF_INET         2
#define AF_INET6        10
#define AF_NETLINK      16
#define AF_PACKET       17
#define PF_UNIX         AF_UNIX
#define PF_INET         AF_INET
#define PF_INET6        AF_INET6
#define PF_NETLINK      AF_NETLINK
#define PF_PACKET       AF_PACKET
#define NETLINK_ROUTE   0
#define NETLINK_USERSOCK 2
#define NETLINK_KOBJECT_UEVENT 15
#define NETLINK_GENERIC 16

#define SOCK_STREAM     1
#define SOCK_DGRAM      2
#define SOCK_RAW        3
#define SOCK_CLOEXEC    02000000
#define SOCK_NONBLOCK   00004000

#define IPPROTO_IP      0
#define IPPROTO_ICMP    1
#define IPPROTO_TCP     6
#define IPPROTO_UDP     17
#define IPPROTO_IPV6    41
#define IPPROTO_ICMPV6  58
#define IPPROTO_RAW     255

#define SOL_SOCKET      1
#define SOL_IP          0
#define SOL_TCP         6
#define SOL_PACKET      263

#define SO_DEBUG        1
#define SO_REUSEADDR    2
#define SO_TYPE         3
#define SO_ERROR        4
#define SO_DONTROUTE    5
#define SO_BROADCAST    6
#define SO_SNDBUF       7
#define SO_RCVBUF       8
#define SO_ATTACH_FILTER 26
#define SO_DETACH_FILTER 27

#define PACKET_RX_RING  5
#define PACKET_AUXDATA  8
#define PACKET_ORIGDEV  9
#define PACKET_VERSION  10
#define PACKET_TX_RING  13
#define PACKET_FANOUT   18
#define PACKET_QDISC_BYPASS 20
#define PACKET_IGNORE_OUTGOING 23
#define TPACKET_V1      0
#define TPACKET_V2      1
#define TPACKET_V3      2
#define PACKET_FANOUT_HASH      0
#define PACKET_FANOUT_LB        1
#define PACKET_FANOUT_CPU       2
#define PACKET_FANOUT_ROLLOVER  3
#define PACKET_FANOUT_RND       4
#define PACKET_FANOUT_QM        5
#define PACKET_HOST     0
#define PACKET_OTHERHOST 3
#define PACKET_OUTGOING 4

#define SO_KEEPALIVE    9
#define SO_OOBINLINE    10
#define SO_NO_CHECK     11
#define SO_PRIORITY     12
#define SO_LINGER       13
#define SO_REUSEPORT    15
#define SO_RCVLOWAT     18
#define SO_SNDLOWAT     19
#define SO_RCVTIMEO     20
#define SO_SNDTIMEO     21
#define SO_BINDTODEVICE 25
#define SO_PROTOCOL     38
#define SO_DOMAIN       39

#define IP_TOS          1
#define IP_TTL          2
#define IP_HDRINCL      3
#define IP_OPTIONS      4
#define IP_MULTICAST_IF 32
#define IP_MULTICAST_TTL 33
#define IP_MULTICAST_LOOP 34
#define IP_ADD_MEMBERSHIP 35
#define IP_DROP_MEMBERSHIP 36

#define TCP_NODELAY     1
#define TCP_MAXSEG      2
#define TCP_KEEPIDLE    4
#define TCP_KEEPINTVL   5
#define TCP_KEEPCNT     6
#define TCP_QUICKACK    12
#define TCP_CONGESTION  13
#define TCP_USER_TIMEOUT 18
#define TCP_ECN_ECE     0x40
#define TCP_ECN_CWR     0x80

#define MSG_OOB         0x0001
#define MSG_PEEK        0x0002
#define MSG_DONTROUTE   0x0004
#define MSG_CTRUNC      0x0008
#define MSG_TRUNC       0x0020
#define MSG_DONTWAIT    0x0040
#define MSG_EOR         0x0080
#define MSG_WAITALL     0x0100
#define MSG_CONFIRM     0x0800
#define MSG_NOSIGNAL    0x4000
#define MSG_MORE        0x8000

#define SHUT_RD         0
#define SHUT_WR         1
#define SHUT_RDWR       2

#define SOCK_SOL_IFNAME_LEN 16
#define IFF_UP          0x0001
#define IFF_BROADCAST   0x0002
#define IFF_LOOPBACK    0x0008
#define IFF_RUNNING     0x0040
#define IFF_MULTICAST   0x1000

#define SIOCGIFCONF     0x8912
#define SIOCGIFFLAGS    0x8913
#define SIOCSIFFLAGS    0x8914
#define SIOCGIFADDR     0x8915
#define SIOCSIFADDR     0x8916
#define SIOCGIFDSTADDR  0x8917
#define SIOCSIFDSTADDR  0x8918
#define SIOCGIFBRDADDR  0x8919
#define SIOCSIFBRDADDR  0x891a
#define SIOCGIFNETMASK  0x891b
#define SIOCSIFNETMASK  0x891c
#define SIOCGIFMETRIC   0x891d
#define SIOCSIFMETRIC   0x891e
#define SIOCGIFMTU      0x8921
#define SIOCSIFMTU      0x8922
#define SIOCGIFHWADDR   0x8927
#define SIOCGIFTXQLEN   0x8942
#define SIOCSIFTXQLEN   0x8943
#define SIOCGIFINDEX    0x8933
#define SIOCADDRT       0x890B
#define SIOCDELRT       0x890C

struct sockaddr {
    uint16_t sa_family;
    char     sa_data[14];
};

struct in_addr {
    uint32_t s_addr;
};

struct sockaddr_in {
    uint16_t sin_family;
    uint16_t sin_port;
    struct in_addr sin_addr;
    uint8_t  sin_zero[8];
};

struct in6_addr {
    uint8_t s6_addr[16];
};

struct sockaddr_in6 {
    uint16_t       sin6_family;
    uint16_t       sin6_port;
    uint32_t       sin6_flowinfo;
    struct in6_addr sin6_addr;
    uint32_t       sin6_scope_id;
};


struct sockaddr_storage {
    uint16_t ss_family;
    char     __data[126];
};

struct sockaddr_ll {
    uint16_t sll_family;
    uint16_t sll_protocol;
    int32_t  sll_ifindex;
    uint16_t sll_hatype;
    uint8_t  sll_pkttype;
    uint8_t  sll_halen;
    uint8_t  sll_addr[8];
};

struct sockaddr_un {
    uint16_t sun_family;
    char     sun_path[108];
};


struct iovec;

struct msghdr {
    void          *msg_name;
    uint32_t       msg_namelen;
    struct iovec  *msg_iov;
    uint32_t       msg_iovlen;
    void          *msg_control;
    uint32_t       msg_controllen;
    uint32_t       msg_flags;
};

struct ifreq {
    char ifr_name[16];
    union {
        struct sockaddr ifru_addr;
        struct sockaddr ifru_dstaddr;
        struct sockaddr ifru_broadaddr;
        struct sockaddr ifru_netmask;
        struct sockaddr ifru_hwaddr;
        short           ifru_flags;
        int             ifru_ivalue;
        int             ifru_mtu;
        char            ifru_slave[16];
        char            ifru_newname[16];
        void           *ifru_data;
    } ifr_ifru;
};

struct ifconf {
    int   ifc_len;
    union {
        char         *ifcu_buf;
        struct ifreq *ifcu_req;
    } ifc_ifcu;
};

/* ---- Linux netlink / rtnetlink ABI subset ---- */
#define NLMSG_NOOP      1
#define NLMSG_ERROR     2
#define NLMSG_DONE      3
#define NLMSG_OVERRUN   4

#define NLM_F_REQUEST   0x0001
#define NLM_F_MULTI     0x0002
#define NLM_F_ACK       0x0004
#define NLM_F_ECHO      0x0008
#define NLM_F_ROOT      0x0100
#define NLM_F_MATCH     0x0200
#define NLM_F_ATOMIC    0x0400
#define NLM_F_DUMP      (NLM_F_ROOT | NLM_F_MATCH)
#define NLM_F_REPLACE   0x0100
#define NLM_F_EXCL      0x0200
#define NLM_F_CREATE    0x0400
#define NLM_F_APPEND    0x0800

#define RTM_NEWLINK     16
#define RTM_DELLINK     17
#define RTM_GETLINK     18
#define RTM_SETLINK     19
#define RTM_NEWADDR     20
#define RTM_DELADDR     21
#define RTM_GETADDR     22
#define RTM_NEWROUTE    24
#define RTM_DELROUTE    25
#define RTM_GETROUTE    26
#define RTM_NEWNEIGH    28
#define RTM_DELNEIGH    29
#define RTM_GETNEIGH    30
#define RTM_NEWRULE     32
#define RTM_DELRULE     33
#define RTM_GETRULE     34
#define RTM_NEWQDISC    36
#define RTM_DELQDISC    37
#define RTM_GETQDISC    38
#define RTM_NEWTCLASS   40
#define RTM_DELTCLASS   41
#define RTM_GETTCLASS   42
#define RTM_NEWTFILTER  44
#define RTM_DELTFILTER  45
#define RTM_GETTFILTER  46

#define IFLA_ADDRESS    1
#define IFLA_BROADCAST  2
#define IFLA_IFNAME     3
#define IFLA_MTU        4
#define IFLA_QDISC      6
#define IFLA_TXQLEN     13
#define IFLA_OPERSTATE  16
#define IFLA_LINKMODE   17
#define IFLA_STATS64    23
#define IFLA_LINKINFO   18
#define IFLA_NET_NS_PID 22
#define IFLA_NET_NS_FD  28
#define IFLA_INFO_KIND  1
#define IFLA_INFO_DATA  2
#define VETH_INFO_PEER  1

#define IFA_ADDRESS     1
#define IFA_LOCAL       2
#define IFA_LABEL       3
#define IFA_BROADCAST   4
#define IFA_FLAGS       8

#define RTA_DST         1
#define RTA_SRC         2
#define RTA_IIF         3
#define RTA_OIF         4
#define RTA_GATEWAY     5
#define RTA_PRIORITY    6
#define RTA_PREFSRC     7
#define RTA_METRICS     8
#define RTA_TABLE       15
#define NDA_DST         1
#define NDA_LLADDR      2
#define NDA_CACHEINFO   3

#define RT_TABLE_DEFAULT 253
#define RT_TABLE_MAIN   254
#define RT_TABLE_LOCAL  255
#define RT_SCOPE_UNIVERSE 0
#define RT_SCOPE_LINK   253
#define RT_SCOPE_HOST   254
#define RTPROT_BOOT     3
#define RTPROT_KERNEL   2
#define RTN_UNICAST     1
#define RTN_UNREACHABLE 7
#define RTN_BLACKHOLE   6
#define RTN_PROHIBIT    8
#define FIB_RULE_ACT_TO_TBL 1
#define FIB_RULE_ACT_UNREACHABLE 7
#define FRA_SRC         1
#define FRA_DST         2
#define FRA_PRIORITY    6
#define FRA_SUPPRESS_PREFIXLEN 14
#define FRA_TABLE       15
#define FRA_FWMARK      10
#define TCA_KIND        1
#define TCA_OPTIONS     2
#define TC_H_ROOT       0xFFFFFFFFu
#define TC_H_INGRESS    0xFFFFFFF1u
#define TCA_CLS_FLAGS_SKIP_HW 1

/* Classic BPF (socket filter) ABI */
struct sock_filter {
    uint16_t code;
    uint8_t  jt;
    uint8_t  jf;
    uint32_t k;
};

struct sock_fprog {
    uint16_t             len;
    struct sock_filter  *filter;
};

/* Packet mmap ring request (subset of Linux tpacket_req) */
struct tpacket_req {
    uint32_t tp_block_size;
    uint32_t tp_block_nr;
    uint32_t tp_frame_size;
    uint32_t tp_frame_nr;
};

#define TP_STATUS_KERNEL      0
#define TP_STATUS_USER        1
#define TP_STATUS_COPY        2
#define TP_STATUS_LOSING      4
#define TP_STATUS_SEND_REQUEST 1
#define TP_STATUS_AVAILABLE   0

struct tpacket_hdr {
    uint32_t tp_status;
    uint32_t tp_len;
    uint32_t tp_snaplen;
    uint16_t tp_mac;
    uint16_t tp_net;
    uint32_t tp_sec;
    uint32_t tp_usec;
};

struct tpacket2_hdr {
    uint32_t tp_status;
    uint32_t tp_len;
    uint32_t tp_snaplen;
    uint16_t tp_mac;
    uint16_t tp_net;
    uint32_t tp_sec;
    uint32_t tp_nsec;
    uint16_t tp_vlan_tci;
    uint16_t tp_padding;
};

struct tpacket3_hdr {
    uint32_t tp_next_offset;
    uint32_t tp_sec;
    uint32_t tp_nsec;
    uint32_t tp_snaplen;
    uint32_t tp_len;
    uint32_t tp_status;
    uint16_t tp_mac;
    uint16_t tp_net;
    uint32_t tp_vlan_tci;
    uint16_t tp_vlan_tpid;
    uint8_t  tp_padding[8];
};

struct tpacket_auxdata {
    uint32_t tp_status;
    uint32_t tp_len;
    uint32_t tp_snaplen;
    uint16_t tp_mac;
    uint16_t tp_net;
    uint16_t tp_vlan_tci;
    uint16_t tp_vlan_tpid;
};

struct sockaddr_nl {
    uint16_t nl_family;
    uint16_t nl_pad;
    uint32_t nl_pid;
    uint32_t nl_groups;
};

struct nlmsghdr {
    uint32_t nlmsg_len;
    uint16_t nlmsg_type;
    uint16_t nlmsg_flags;
    uint32_t nlmsg_seq;
    uint32_t nlmsg_pid;
};

struct nlmsgerr {
    int32_t           error;
    struct nlmsghdr   msg;
};

struct ifinfomsg {
    uint8_t  ifi_family;
    uint8_t  __ifi_pad;
    uint16_t ifi_type;
    int32_t  ifi_index;
    uint32_t ifi_flags;
    uint32_t ifi_change;
};

struct ifaddrmsg {
    uint8_t  ifa_family;
    uint8_t  ifa_prefixlen;
    uint8_t  ifa_flags;
    uint8_t  ifa_scope;
    uint32_t ifa_index;
};

struct ndmsg {
    uint8_t  ndm_family;
    uint8_t  ndm_pad1;
    uint16_t ndm_pad2;
    int32_t  ndm_ifindex;
    uint16_t ndm_state;
    uint8_t  ndm_flags;
    uint8_t  ndm_type;
};

struct rtmsg {
    uint8_t  rtm_family;
    uint8_t  rtm_dst_len;
    uint8_t  rtm_src_len;
    uint8_t  rtm_tos;
    uint8_t  rtm_table;
    uint8_t  rtm_protocol;
    uint8_t  rtm_scope;
    uint8_t  rtm_type;
    uint32_t rtm_flags;
};

struct rtattr {
    uint16_t rta_len;
    uint16_t rta_type;
};

struct fib_rule_hdr {
    uint8_t  family;
    uint8_t  dst_len;
    uint8_t  src_len;
    uint8_t  tos;
    uint8_t  table;
    uint8_t  res1;
    uint8_t  res2;
    uint8_t  action;
    uint32_t flags;
};

struct tcmsg {
    uint8_t  tcm_family;
    uint8_t  tcm__pad1;
    uint16_t tcm__pad2;
    int32_t  tcm_ifindex;
    uint32_t tcm_handle;
    uint32_t tcm_parent;
    uint32_t tcm_info;
};

/* socketcall numbers from the Linux i386 ABI */
#define SC_SOCKET       1
#define SC_BIND         2
#define SC_CONNECT      3
#define SC_LISTEN       4
#define SC_ACCEPT       5
#define SC_GETSOCKNAME  6
#define SC_GETPEERNAME  7
#define SC_SOCKETPAIR   8
#define SC_SEND         9
#define SC_RECV         10
#define SC_SENDTO       11
#define SC_RECVFROM     12
#define SC_SHUTDOWN     13
#define SC_SETSOCKOPT   14
#define SC_GETSOCKOPT   15
#define SC_SENDMSG      16
#define SC_RECVMSG      17
#define SC_ACCEPT4      18
#define SC_RECVMMSG     19
#define SC_SENDMMSG     20

/* ---- internal socket state ---- */
#define SOCK_MAX            32
#define SOCK_UDP_Q          8
#define SOCK_RAW_Q          8
#define SOCK_DGRAM_Q        8
#define SOCK_DGRAM_MAX      1600
#define SOCK_TCP_RX_BUF     32768
#define SOCK_TCP_TX_BUF     32768
#define SOCK_TCP_MSS        1460
#define SOCK_TCP_BACKLOG    8
#define SOCK_TCP_RTO_TICKS  100   /* 1 second at 100 Hz */
#define SOCK_TCP_MAX_RETRY  8
#define SOCK_TCP_TIMEWAIT   (30 * 100)

typedef enum {
    SOCK_KIND_FREE = 0,
    SOCK_KIND_UDP,
    SOCK_KIND_TCP,
    SOCK_KIND_RAW_ICMP,
    SOCK_KIND_RAW_IP,
    SOCK_KIND_UNIX,
    SOCK_KIND_PACKET,
    SOCK_KIND_NETLINK,
} sock_kind_t;

typedef enum {
    TCP_CLOSED = 0,
    TCP_LISTEN,
    TCP_SYN_SENT,
    TCP_SYN_RCVD,
    TCP_ESTABLISHED,
    TCP_FIN_WAIT_1,
    TCP_FIN_WAIT_2,
    TCP_CLOSE_WAIT,
    TCP_CLOSING,
    TCP_LAST_ACK,
    TCP_TIME_WAIT,
} tcp_state_t;

typedef struct sock_dgram {
    uint8_t  src_ip[4];
    uint8_t  src_ip6[16];
    uint8_t  family;
    uint16_t src_port;
    uint16_t len;
    uint8_t  src_mac[6];
    uint16_t ifindex;
    uint16_t protocol;        /* EtherType in host order */
    uint8_t  pkttype;
    uint8_t  reserved;
    uint32_t aux_len;
    uint16_t aux_mac;
    uint16_t aux_net;
    uint8_t  unix_abstract;
    uint8_t  unix_path_len;
    char     unix_path[108];
    uint32_t nl_src_pid;
    uint32_t nl_src_groups;
    uint8_t  data[SOCK_DGRAM_MAX];
} sock_dgram_t;

typedef struct socket {
    int          used;
    int          orphaned;      /* no fd points at this TCP socket anymore */
    uint32_t     net_ns;
    int          kind;
    int          domain;
    int          type;
    int          protocol;

    uint8_t      local_ip[4];
    uint8_t      remote_ip[4];
    uint16_t     local_port;
    uint16_t     remote_port;
    int          bound;
    int          connected;
    net_iface_t *iface;

    int          error;         /* pending positive errno value */
    int          reuseaddr;
    int          broadcast;
    int          tcp_nodelay;
    uint32_t     rcvbuf;
    uint32_t     sndbuf;

    /* UDP / raw ICMP receive queue */
    sock_dgram_t rxq[SOCK_DGRAM_Q];
    int          rxq_head;
    int          rxq_tail;
    int          rxq_count;

    /* TCP state */
    int          tcp_state;
    int          backlog;
    struct socket *accept_q[SOCK_TCP_BACKLOG];
    int          accept_head;
    int          accept_tail;
    int          accept_count;
    struct socket *parent;
    struct socket *peer;          /* AF_UNIX socketpair peer */
    int          ifindex;         /* AF_PACKET bound ifindex (0 = all) */
    uint16_t     packet_proto;    /* AF_PACKET sll_protocol (network order) */
    char         unix_path[108];  /* named AF_UNIX bind path */
    uint16_t     unix_path_len;
    uint8_t      unix_abstract;
    char         unix_peer_path[108]; /* connected AF_UNIX peer */
    uint16_t     unix_peer_len;
    uint8_t      unix_peer_abstract;
    uint32_t     fanout_id;
    uint32_t     fanout_mode;
    uint8_t      packet_version;
    uint8_t      packet_auxdata;
    uint8_t      packet_ignore_outgoing;
    uint32_t     packet_rx_packets;
    uint32_t     packet_rx_dropped;
    uint32_t     packet_tx_packets;
    struct sock_filter *filter_insns;
    uint16_t     filter_len;
    void        *bpf_prog;        /* SO_ATTACH_BPF loaded program */
    void        *ring_mem;
    uint32_t     ring_phys;
    uint32_t     ring_len;
    uint32_t     ring_block_size;
    uint32_t     ring_block_nr;
    uint32_t     ring_frame_size;
    uint32_t     ring_frame_nr;
    uint32_t     ring_head;
    int          ring_tx;
    uint32_t     nl_pid;          /* AF_NETLINK local port id */
    uint32_t     nl_groups;       /* AF_NETLINK multicast groups */

    uint8_t     *rx_buf;
    uint8_t     *tx_buf;
    uint32_t     rx_head;
    uint32_t     rx_tail;
    uint32_t     rx_len;
    uint32_t     tx_len;
    uint32_t     snd_una;
    uint32_t     snd_nxt;
    uint32_t     snd_wnd;
    uint32_t     iss;
    uint32_t     irs;
    uint32_t     rcv_nxt;

    int          rx_eof;
    int          shut_rd;
    int          shut_wr;
    int          fin_queued;
    int          fin_sent;
    uint32_t     retrans_at;
    int          retrans_count;
    uint32_t     timewait_at;

    /* Advanced TCP state: congestion control, options, out-of-order buffer. */
    uint32_t     snd_cwnd;
    uint32_t     snd_ssthresh;
    uint16_t     mss_peer;
    uint8_t      snd_wscale;
    uint8_t      rcv_wscale;
    uint8_t      sack_ok;
    uint16_t     dup_acks;
    uint8_t     *ooo_buf;
    uint8_t     *ooo_valid;

    /* TCP timestamps/PAWS, keepalive, delayed ACK, SACK recovery, RACK,
     * CUBIC/BIC congestion control and pacing state. */
    uint8_t      ts_ok;
    uint8_t      ts_recent_ok;
    uint32_t     ts_recent;
    uint32_t     ts_last_ack_sent;
    uint32_t     peer_tsval;
    uint32_t     peer_tsecr;
    uint8_t      peer_ts_seen;
    uint8_t      delayed_ack_pending;
    uint32_t     ack_due_at;
    uint8_t      keepalive_on;
    uint32_t     keepalive_idle;
    uint32_t     keepalive_intvl;
    uint32_t     keepalive_cnt;
    uint8_t      keepalive_probes;
    uint32_t     last_activity;
    uint32_t     keepalive_at;
    uint32_t     sack_start[4];
    uint32_t     sack_end[4];
    uint8_t      sack_count;
    uint32_t     rack_end_seq;
    uint32_t     rack_xmit_tick;
    uint32_t     rack_rtt_min;
    uint32_t     rack_rtt;
    uint32_t     rack_timer_at;
    uint8_t      cc_algo;
    uint32_t     cubic_wmax;
    uint32_t     cubic_k;
    uint32_t     cubic_epoch;
    uint32_t     cubic_origin;
    uint32_t     pacing_next;
    uint8_t      ip_tos;
    uint8_t      ecn_request;
    uint8_t      ecn_ok;
    uint8_t      ecn_ece;
    uint8_t      ecn_cwr;
    uint8_t      ecn_ce_seen;
    uint8_t      in_recovery;
    uint8_t      quickack;
    uint8_t      rack_count;
    uint16_t     prr_delivered;
    uint32_t     recovery_high_seq;
    uint32_t     tlp_at;
    uint32_t     rack_seq[16];
    uint32_t     rack_end[16];
    uint32_t     rack_xmit[16];

    /* IPv6 endpoint addresses (AF_INET6 sockets). */
    uint8_t      local_ip6[16];
    uint8_t      remote_ip6[16];
} socket_t;

/* ---- socket layer, implemented in net/socket.c ---- */
void sock_close(void *sock);
int  sock_mmap(void *sock, uint32_t length, uint32_t *phys);
int  sock_read(void *sock, void *buf, size_t count, int flags);
int  sock_write(void *sock, const void *buf, size_t count, int flags);
int  sock_poll(void *sock);
int  sock_ioctl(void *sock, uint32_t cmd, uint32_t arg);
int  sock_get_socket(int fd, socket_t **out);

void sock_init(void);
void sock_timer_tick(void);
socket_t *sock_alloc(int domain, int type, int protocol, int *err_out);
socket_t *sock_get_slot(int index);
int tcp_connect_start(socket_t *s);
void tcp_listen_socket(socket_t *s, int backlog);
int tcp_send_data(socket_t *s, const void *data, uint32_t len);
uint32_t tcp_recv_data(socket_t *s, void *buf, uint32_t len);
void tcp_close_socket(socket_t *s);
void tcp_shutdown_socket(socket_t *s, int how);
int  sock_udp_sendto(socket_t *s, const void *data, uint32_t len,
                     const uint8_t dst_ip[4], uint16_t dst_port,
                     int flags, net_iface_t *force_iface);
int  sock_udp_local_port(socket_t *s);

/* Called by protocol receive paths. */
void sock_packet_deliver(net_iface_t *iface, const uint8_t *frame, uint32_t len);
void sock_packet_deliver_tx(net_iface_t *iface, const uint8_t *frame, uint32_t len);
int sock_netlink_handle(socket_t *s, const uint8_t *data, uint32_t len);
int sock_udp6_sendto(socket_t *s, const void *data, uint32_t len,
                     const uint8_t dst_ip6[16], uint16_t dst_port,
                     int flags, net_iface_t *force_iface);
void sock_udp6_deliver(net_iface_t *iface, const uint8_t src[16],
                       uint16_t src_port, const uint8_t dst[16],
                       uint16_t dst_port, const uint8_t *data, uint32_t len);
void sock_raw6_deliver(net_iface_t *iface, const uint8_t src[16],
                       const uint8_t dst[16], const uint8_t *payload,
                       uint32_t len);
void sock_udp_deliver(net_iface_t *iface, const uint8_t src_ip[4],
                      uint16_t src_port, const uint8_t dst_ip[4],
                      uint16_t dst_port, const uint8_t *data, uint32_t len);
void sock_raw_deliver(net_iface_t *iface, const uint8_t src_ip[4],
                      const uint8_t dst_ip[4], const uint8_t *ip_packet,
                      uint32_t ip_len, uint8_t protocol);

/* Linux socket syscall entry points (user pointers; net/socket.c). */
int sock_sys_socket(int domain, int type, int protocol);
int sock_sys_bind(int fd, const void *addr, uint32_t len);
int sock_sys_connect(int fd, const void *addr, uint32_t len);
int sock_sys_listen(int fd, int backlog);
int sock_sys_accept4(int fd, void *addr, uint32_t *len, int flags);
int sock_sys_getsockname(int fd, void *addr, uint32_t *len);
int sock_sys_getpeername(int fd, void *addr, uint32_t *len);
int sock_sys_sendto(int fd, const void *buf, size_t len, int flags,
                    const void *addr, uint32_t alen);
int sock_sys_recvfrom(int fd, void *buf, size_t len, int flags,
                      void *addr, uint32_t *alen);
int sock_sys_sendmsg(int fd, const void *msg, int flags);
int sock_sys_recvmsg(int fd, void *msg, int flags);
int sock_sys_setsockopt(int fd, int level, int optname,
                        const void *optval, uint32_t optlen);
int sock_sys_getsockopt(int fd, int level, int optname,
                        void *optval, uint32_t *optlen);
int sock_sys_shutdown(int fd, int how);
int sock_sys_socketcall(int call, uint32_t *user_args);
int sock_sys_socketpair(int domain, int type, int protocol, int *user_sv);
int sock_sys_sendmmsg(int fd, void *msgvec, unsigned int vlen, unsigned int flags);
int sock_sys_recvmmsg(int fd, void *msgvec, unsigned int vlen, unsigned int flags, void *timeout);

#endif /* NET_SOCKET_H */
