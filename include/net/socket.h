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
#define AF_PACKET       17
#define PF_UNIX         AF_UNIX
#define PF_INET         AF_INET
#define PF_INET6        AF_INET6
#define PF_PACKET       AF_PACKET

#define SOCK_STREAM     1
#define SOCK_DGRAM      2
#define SOCK_RAW        3
#define SOCK_CLOEXEC    02000000
#define SOCK_NONBLOCK   00004000

#define IPPROTO_IP      0
#define IPPROTO_ICMP    1
#define IPPROTO_TCP     6
#define IPPROTO_UDP     17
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
    uint16_t src_port;
    uint16_t len;
    uint8_t  data[SOCK_DGRAM_MAX];
} sock_dgram_t;

typedef struct socket {
    int          used;
    int          orphaned;      /* no fd points at this TCP socket anymore */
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
} socket_t;

/* ---- socket layer, implemented in net/socket.c ---- */
void sock_close(void *sock);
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

#endif /* NET_SOCKET_H */
