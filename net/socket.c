/* ============================================================================
 * Scepter Kernel - Linux-compatible socket layer
 *
 * Implements AF_INET SOCK_STREAM (TCP), SOCK_DGRAM/UDP, and raw ICMP sockets,
 * the Linux i386 socketcall and direct socket syscalls, basic network ioctls,
 * and the bridge from socket descriptors to the VFS open-file table.
 * ========================================================================= */

#include "net/net.h"
#include "kernel/netns.h"
#include "net/socket.h"
#include "fs/fs.h"
#include "mm/slab.h"
#include "mm/buddy.h"
#include "paging.h"
#include "kernel/sched.h"
#include "uaccess.h"
#include "errno.h"
#include "lib/string.h"

extern wait_queue_head_t select_wq;
extern void vfs_poll_wakeup(void);

#define SOCK_IOV_MAX 16

struct sock_iovec {
    void    *iov_base;
    uint32_t iov_len;
};

struct sockaddr_in_k {
    uint16_t sin_family;
    uint16_t sin_port;
    uint8_t  sin_addr[4];
    uint8_t  sin_zero[8];
};

struct sockaddr_in6_k {
    uint16_t sin6_family;
    uint16_t sin6_port;
    uint32_t sin6_flowinfo;
    uint8_t  sin6_addr[16];
    uint32_t sin6_scope_id;
};

typedef struct {
    uint8_t ip[16];
    uint16_t port;
    uint8_t family;
    uint8_t mac[6];
    uint16_t ifindex;
    uint16_t protocol;
    uint8_t pkttype;
    uint32_t nl_pid;
    uint32_t nl_groups;
} sock_peer_t;

static socket_t g_sockets[SOCK_MAX];
static uint16_t g_next_port = 40000;
static uint32_t g_socket_serial;

#define UNIX_NAMED_MAX 32
typedef struct { int used; char path[108]; socket_t *socket; } unix_named_t;
static unix_named_t g_unix_named[UNIX_NAMED_MAX];

static unix_named_t *unix_named_find(const char *path)
{
    for (int i = 0; i < UNIX_NAMED_MAX; i++)
        if (g_unix_named[i].used && strcmp(g_unix_named[i].path, path) == 0)
            return &g_unix_named[i];
    return NULL;
}

static void unix_named_unbind(socket_t *s)
{
    for (int i = 0; i < UNIX_NAMED_MAX; i++)
        if (g_unix_named[i].used && g_unix_named[i].socket == s)
            g_unix_named[i].used = 0;
}

static int unix_path_copy(const void *addr, uint32_t len, char out[108])
{
    if (!addr || len < 2)
        return -EINVAL;
    struct sockaddr_un u;
    memset(&u, 0, sizeof(u));
    uint32_t n = len < sizeof(u) ? len : sizeof(u);
    if (copy_from_user(&u, addr, n) < 0)
        return -EFAULT;
    if (u.sun_family != AF_UNIX)
        return -EAFNOSUPPORT;
    if (u.sun_path[0] == 0)
        return -EOPNOTSUPP;       /* abstract names not implemented */
    int nul = 0;
    for (int i = 0; i < 108; i++)
        if (u.sun_path[i] == 0) { nul = 1; break; }
    if (!nul)
        return -ENAMETOOLONG;
    memcpy(out, u.sun_path, 108);
    return 0;
}

static int sock_packet_tx_ring_flush(socket_t *s);
static int sock_send_kernel(socket_t *s, open_file_t *file,
                            const uint8_t *buf, uint32_t len, int flags,
                            const sock_peer_t *dst, int have_dst);


/* ------------------------------------------------------------------------- */
/* Helpers                                                                    */
/* ------------------------------------------------------------------------- */

static int is_any_ip(const uint8_t ip[4])
{
    return (ip[0] | ip[1] | ip[2] | ip[3]) == 0;
}

static void wake_all(void)
{
    vfs_poll_wakeup();
}

static int port_in_use(const socket_t *owner, uint16_t port, int kind)
{
    for (int i = 0; i < SOCK_MAX; i++) {
        const socket_t *s = &g_sockets[i];
        if (!s->used || s == owner || s->kind != kind || !s->local_port)
            continue;
        if (s->net_ns != owner->net_ns)
            continue;
        if (s->local_port == port)
            return 1;
    }
    return 0;
}

static uint16_t alloc_local_port(socket_t *s, int kind)
{
    for (int i = 0; i < 30000; i++) {
        uint16_t p = g_next_port++;
        if (p < 32768)
            p += 32768;
        if (!p)
            continue;
        if (!port_in_use(s, p, kind))
            return p;
    }
    return 0;
}

static void sock_slot_destroy(socket_t *s)
{
    if (!s)
        return;
    if (s->kind == SOCK_KIND_TCP && s->tcp_state == TCP_LISTEN) {
        for (int i = 0; i < SOCK_MAX; i++) {
            socket_t *c = &g_sockets[i];
            if (c->used && c != s && c->parent == s) {
                c->parent = NULL;
                c->orphaned = 1;
                c->tcp_state = TCP_CLOSED;
                c->error = ECONNABORTED;
                c->rx_eof = 1;
            }
        }
    }
    if (s->peer) {
        s->peer->rx_eof = 1;
        s->peer->peer = NULL;
        s->peer = NULL;
        wake_all();
    }
    if (s->rx_buf)
        kfree(s->rx_buf);
    if (s->tx_buf)
        kfree(s->tx_buf);
    if (s->ooo_buf)
        kfree(s->ooo_buf);
    if (s->ooo_valid)
        kfree(s->ooo_valid);
    if (s->filter_insns)
        kfree(s->filter_insns);
    if (s->ring_mem)
        page_free(s->ring_mem);
    memset(s, 0, sizeof(*s));
}

static socket_t *sock_from_fd(int fd, open_file_t **file_out, int *err)
{
    open_file_t *file = fs_get_file(fd);
    if (!file) {
        if (err) *err = -EBADF;
        return NULL;
    }
    if (!file->socket) {
        fs_file_put(file);
        if (err) *err = -ENOTSOCK;
        return NULL;
    }
    if (file_out)
        *file_out = file;
    else
        fs_file_put(file);
    return (socket_t *)file->socket;
}

static int fd_nonblock(const open_file_t *file, int flags)
{
    return (file && (file->flags & O_NONBLOCK)) ||
           (flags & MSG_DONTWAIT);
}

void sock_init(void)
{
    memset(g_sockets, 0, sizeof(g_sockets));
    g_next_port = 40000;
    g_socket_serial = 1;
}

socket_t *sock_get_slot(int index)
{
    if (index < 0 || index >= SOCK_MAX)
        return NULL;
    return &g_sockets[index];
}

socket_t *sock_alloc(int domain, int type, int protocol, int *err_out)
{
    int flags = type & (SOCK_CLOEXEC | SOCK_NONBLOCK);
    int base = type & ~(SOCK_CLOEXEC | SOCK_NONBLOCK);
    int kind = SOCK_KIND_FREE;

    (void)flags;
    if (domain == AF_INET || domain == AF_INET6) {
        if (base == SOCK_STREAM && (protocol == 0 || protocol == IPPROTO_TCP)) {
            kind = SOCK_KIND_TCP;
            protocol = IPPROTO_TCP;
        } else if (base == SOCK_DGRAM &&
                   (protocol == 0 || protocol == IPPROTO_UDP)) {
            kind = SOCK_KIND_UDP;
            protocol = IPPROTO_UDP;
        } else if (base == SOCK_RAW &&
                   ((domain == AF_INET && protocol == IPPROTO_ICMP) ||
                    (domain == AF_INET6 && protocol == IPPROTO_ICMPV6))) {
            kind = SOCK_KIND_RAW_ICMP;
        } else if (domain == AF_INET && base == SOCK_RAW &&
                   protocol >= 1 && protocol <= 255) {
            kind = SOCK_KIND_RAW_IP;
        } else {
            if (err_out) *err_out = -EPROTONOSUPPORT;
            return NULL;
        }
    } else if (domain == AF_UNIX && base == SOCK_STREAM && protocol == 0) {
        kind = SOCK_KIND_UNIX;
        protocol = 0;
    } else if (domain == AF_PACKET &&
               (base == SOCK_DGRAM || base == SOCK_RAW)) {
        kind = SOCK_KIND_PACKET;
        /* AF_PACKET protocol is supplied in network byte order. */
    } else if (domain == AF_NETLINK) {
        if ((base == SOCK_DGRAM || base == SOCK_RAW) &&
            protocol == NETLINK_ROUTE) {
            kind = SOCK_KIND_NETLINK;
            protocol = NETLINK_ROUTE;
        } else {
            if (err_out) *err_out = -EPROTONOSUPPORT;
            return NULL;
        }
    } else {
        if (err_out) *err_out = -EAFNOSUPPORT;
        return NULL;
    }

    for (int i = 0; i < SOCK_MAX; i++) {
        socket_t *s = &g_sockets[i];
        if (s->used)
            continue;
        memset(s, 0, sizeof(*s));
        s->used = 1;
        s->kind = kind;
        s->domain = domain;
        s->type = base;
        s->protocol = protocol;
        s->net_ns = net_active_ns();
        s->rcvbuf = (kind == SOCK_KIND_TCP) ? SOCK_TCP_RX_BUF : 65536;
        s->sndbuf = (kind == SOCK_KIND_TCP) ? SOCK_TCP_TX_BUF : 65536;
        if (kind == SOCK_KIND_TCP) {
            s->rx_buf = (uint8_t *)kalloc(SOCK_TCP_RX_BUF);
            s->tx_buf = (uint8_t *)kalloc(SOCK_TCP_TX_BUF);
            s->ooo_buf = (uint8_t *)kalloc(SOCK_TCP_RX_BUF);
            s->ooo_valid = (uint8_t *)kalloc(SOCK_TCP_RX_BUF);
            if (!s->rx_buf || !s->tx_buf || !s->ooo_buf || !s->ooo_valid) {
                if (s->rx_buf) kfree(s->rx_buf);
                if (s->tx_buf) kfree(s->tx_buf);
                if (s->ooo_buf) kfree(s->ooo_buf);
                if (s->ooo_valid) kfree(s->ooo_valid);
                memset(s, 0, sizeof(*s));
                if (err_out) *err_out = -ENOMEM;
                return NULL;
            }
            memset(s->ooo_buf, 0, SOCK_TCP_RX_BUF);
            memset(s->ooo_valid, 0, SOCK_TCP_RX_BUF);
            s->tcp_state = TCP_CLOSED;
            s->snd_cwnd = 4 * SOCK_TCP_MSS;
            s->snd_ssthresh = 65535;
            s->mss_peer = SOCK_TCP_MSS;
            s->rcv_wscale = 3;
            s->keepalive_idle = 7200;
            s->keepalive_intvl = 75;
            s->keepalive_cnt = 9;
            s->cc_algo = 1;
            s->rack_rtt_min = 20;
            s->rack_rtt = 100;
            s->last_activity = net_now_ticks();
        } else if (kind == SOCK_KIND_UNIX) {
            s->rx_buf = (uint8_t *)kalloc(SOCK_TCP_RX_BUF);
            if (!s->rx_buf) {
                memset(s, 0, sizeof(*s));
                if (err_out) *err_out = -ENOMEM;
                return NULL;
            }
            s->tcp_state = TCP_CLOSED;
        }
        return s;
    }
    if (err_out) *err_out = -ENFILE;
    return NULL;
}

void sock_close(void *sock)
{
    socket_t *s = (socket_t *)sock;
    if (!s || !s->used)
        return;

    if (s->kind == SOCK_KIND_UNIX) {
        unix_named_unbind(s);
        sock_slot_destroy(s);
        return;
    }

    if (s->kind == SOCK_KIND_TCP) {
        if (s->tcp_state == TCP_LISTEN || s->tcp_state == TCP_CLOSED) {
            sock_slot_destroy(s);
            return;
        }
        tcp_close_socket(s);
        s->orphaned = 1;
        if (s->tcp_state == TCP_CLOSED)
            sock_slot_destroy(s);
        return;
    }
    sock_slot_destroy(s);
}

void sock_timer_tick(void)
{
    for (int i = 0; i < SOCK_MAX; i++) {
        socket_t *s = &g_sockets[i];
        if (s->used && s->kind == SOCK_KIND_TCP && s->orphaned &&
            s->tcp_state == TCP_CLOSED)
            sock_slot_destroy(s);
    }
}

/* ------------------------------------------------------------------------- */
/* Poll/read/write hooks used by VFS                                          */
/* ------------------------------------------------------------------------- */

int sock_poll(void *sock)
{
    socket_t *s = (socket_t *)sock;
    if (!s || !s->used)
        return POLLNVAL;
    if (s->error)
        return POLLERR | POLLHUP;
    if (s->kind == SOCK_KIND_UNIX) {
        int mask = 0;
        if (s->rx_len > 0 || s->rx_eof ||
            (s->tcp_state == TCP_LISTEN && s->accept_count > 0))
            mask |= POLLIN;
        if (s->peer && !s->peer->rx_eof)
            mask |= POLLOUT;
        if (s->rx_eof)
            mask |= POLLHUP;
        return mask;
    }
    if (s->kind == SOCK_KIND_TCP) {
        int mask = 0;
        if (s->tcp_state == TCP_LISTEN) {
            if (s->accept_count > 0)
                mask |= POLLIN;
        } else if (s->rx_len > 0 || s->rx_eof ||
                   s->tcp_state == TCP_CLOSED)
            mask |= POLLIN;
        if ((s->tcp_state == TCP_ESTABLISHED ||
             s->tcp_state == TCP_CLOSE_WAIT) &&
            !s->shut_wr && !s->fin_queued &&
            s->tx_len < SOCK_TCP_TX_BUF)
            mask |= POLLOUT;
        if (s->rx_eof || s->tcp_state == TCP_CLOSED)
            mask |= POLLHUP;
        return mask;
    }
    int mask = POLLOUT;
    if (s->rxq_count > 0)
        mask |= POLLIN;
    return mask;
}

static int sock_dequeue_dgram(socket_t *s, void *buf, uint32_t count,
                              int flags, sock_peer_t *from)
{
    while (s->rxq_count == 0) {
        if (flags & MSG_DONTWAIT)
            return -EAGAIN;
        if (current && current->pending)
            return -EINTR;
        sleep_on(&select_wq);
    }
    sock_dgram_t *d = &s->rxq[s->rxq_head];
    uint32_t n = d->len < count ? d->len : count;
    if (buf && n)
        memcpy(buf, d->data, n);
    if (from) {
        memset(from, 0, sizeof(*from));
        if (d->family == AF_INET6) {
            memcpy(from->ip, d->src_ip6, 16);
            from->family = AF_INET6;
        } else {
            memcpy(from->ip, d->src_ip, 4);
            from->family = AF_INET;
        }
        from->port = d->src_port;
        memcpy(from->mac, d->src_mac, 6);
        from->ifindex = d->ifindex;
        from->protocol = d->protocol;
        from->pkttype = d->pkttype;
    }
    s->rxq_head = (s->rxq_head + 1) % SOCK_DGRAM_Q;
    s->rxq_count--;
    wake_all();
    return (int)n;
}

int sock_read(void *sock, void *buf, size_t count, int flags)
{
    socket_t *s = (socket_t *)sock;
    if (!s || !buf)
        return -EFAULT;

    if (s->kind == SOCK_KIND_UDP || s->kind == SOCK_KIND_RAW_ICMP ||
        s->kind == SOCK_KIND_RAW_IP || s->kind == SOCK_KIND_PACKET ||
        s->kind == SOCK_KIND_NETLINK)
        return sock_dequeue_dgram(s, buf, (uint32_t)count, flags, NULL);

    if (s->kind == SOCK_KIND_UNIX) {
        for (;;) {
            if (s->rx_len > 0)
                break;
            if (s->rx_eof)
                return 0;
            if (flags & MSG_DONTWAIT)
                return -EAGAIN;
            if (current && current->pending)
                return -EINTR;
            sleep_on(&select_wq);
        }
        uint32_t n = count < s->rx_len ? (uint32_t)count : s->rx_len;
        uint8_t *out = (uint8_t *)buf;
        uint32_t save_head = s->rx_head, save_len = s->rx_len;
        for (uint32_t i = 0; i < n; i++) {
            out[i] = s->rx_buf[s->rx_head];
            s->rx_head = (s->rx_head + 1) % SOCK_TCP_RX_BUF;
        }
        if (flags & MSG_PEEK) {
            s->rx_head = save_head;
            s->rx_len = save_len;
        } else {
            s->rx_len -= n;
            wake_all();
        }
        return (int)n;
    }

    if (s->kind != SOCK_KIND_TCP)
        return -EOPNOTSUPP;
    if (s->tcp_state == TCP_LISTEN)
        return -ENOTCONN;

    for (;;) {
        if (s->error)
            return -s->error;
        if (s->rx_len > 0)
            break;
        if (s->shut_rd || s->rx_eof)
            return 0;
        if (s->tcp_state == TCP_CLOSED)
            return 0;
        if (s->tcp_state != TCP_ESTABLISHED &&
            s->tcp_state != TCP_FIN_WAIT_1 &&
            s->tcp_state != TCP_FIN_WAIT_2 &&
            s->tcp_state != TCP_CLOSE_WAIT)
            return -ENOTCONN;
        if (flags & MSG_DONTWAIT)
            return -EAGAIN;
        if (current && current->pending)
            return -EINTR;
        sleep_on(&select_wq);
    }

    uint32_t save_head = s->rx_head;
    uint32_t save_len = s->rx_len;
    uint32_t n = tcp_recv_data(s, buf, (uint32_t)count);
    if (flags & MSG_PEEK) {
        s->rx_head = save_head;
        s->rx_len = save_len;
    } else {
        wake_all();
    }
    return (int)n;
}

static int sock_send_tcp_block(socket_t *s, open_file_t *file,
                               const uint8_t *buf, uint32_t len, int flags)
{
    uint32_t sent = 0;
    while (sent < len) {
        if (s->error)
            return sent ? (int)sent : -s->error;
        if (s->shut_wr || s->fin_queued)
            return sent ? (int)sent : -EPIPE;
        int n = tcp_send_data(s, buf + sent, len - sent);
        if (n > 0) {
            sent += (uint32_t)n;
            wake_all();
            continue;
        }
        if (n < 0)
            return sent ? (int)sent : n;
        if (fd_nonblock(file, flags))
            return sent ? (int)sent : -EAGAIN;
        if (current && current->pending)
            return sent ? (int)sent : -EINTR;
        if (s->tcp_state != TCP_ESTABLISHED &&
            s->tcp_state != TCP_CLOSE_WAIT)
            return sent ? (int)sent : -EPIPE;
        sleep_on(&select_wq);
    }
    return (int)sent;
}

int sock_write(void *sock, const void *buf, size_t count, int flags)
{
    socket_t *s = (socket_t *)sock;
    if (!s || (!buf && count))
        return -EFAULT;
    if (s->kind == SOCK_KIND_UNIX) {
        const uint8_t *in = (const uint8_t *)buf;
        uint32_t sent = 0;
        while (sent < count) {
            socket_t *peer = s->peer;
            if (!peer || peer->rx_eof)
                return sent ? (int)sent : -EPIPE;
            uint32_t space = SOCK_TCP_RX_BUF - peer->rx_len;
            if (space) {
                uint32_t n = (uint32_t)count - sent;
                if (n > space)
                    n = space;
                for (uint32_t i = 0; i < n; i++) {
                    peer->rx_buf[peer->rx_tail] = in[sent + i];
                    peer->rx_tail = (peer->rx_tail + 1) % SOCK_TCP_RX_BUF;
                }
                peer->rx_len += n;
                sent += n;
                wake_all();
                continue;
            }
            if (flags & MSG_DONTWAIT)
                return sent ? (int)sent : -EAGAIN;
            if (current && current->pending)
                return sent ? (int)sent : -EINTR;
            sleep_on(&select_wq);
        }
        return (int)sent;
    }
    if (s->kind == SOCK_KIND_TCP)
        return sock_send_tcp_block(s, NULL, (const uint8_t *)buf,
                                   (uint32_t)count, flags);
    if (s->kind == SOCK_KIND_UDP) {
        if (!s->connected)
            return -EDESTADDRREQ;
        if (s->domain == AF_INET6)
            return sock_udp6_sendto(s, buf, (uint32_t)count,
                                    s->remote_ip6, s->remote_port,
                                    flags, NULL);
        return sock_udp_sendto(s, buf, (uint32_t)count,
                               s->remote_ip, s->remote_port, flags, NULL);
    }
    if (s->kind == SOCK_KIND_RAW_ICMP || s->kind == SOCK_KIND_RAW_IP) {
        if (!s->connected && s->kind == SOCK_KIND_RAW_IP)
            return -EDESTADDRREQ;
        if (s->kind == SOCK_KIND_RAW_ICMP && !s->connected)
            return -EDESTADDRREQ;
        sock_peer_t dst;
        memset(&dst, 0, sizeof(dst));
        if (s->domain == AF_INET6) {
            memcpy(dst.ip, s->remote_ip6, 16);
            dst.family = AF_INET6;
        } else {
            memcpy(dst.ip, s->remote_ip, 4);
            dst.family = AF_INET;
        }
        dst.port = 0;
        return sock_send_kernel(s, NULL, (const uint8_t *)buf,
                                (uint32_t)count, flags, &dst, 1);
    }
    if (s->kind == SOCK_KIND_PACKET) {
        if (s->ring_tx)
            return sock_packet_tx_ring_flush(s);
        return -EDESTADDRREQ;
    }
    if (s->kind == SOCK_KIND_NETLINK) {
        int r = sock_netlink_handle(s, (const uint8_t *)buf, (uint32_t)count);
        return r < 0 ? r : (int)count;
    }
    return -EOPNOTSUPP;
}

void sock_raw_deliver(net_iface_t *iface, const uint8_t src_ip[4],
                      const uint8_t dst_ip[4], const uint8_t *ip_packet,
                      uint32_t ip_len, uint8_t protocol)
{
    (void)iface;
    (void)dst_ip;
    if (ip_len > SOCK_DGRAM_MAX)
        return;
    for (int i = 0; i < SOCK_MAX; i++) {
        socket_t *s = &g_sockets[i];
        if (!s->used || s->net_ns != net_active_ns() ||
            (s->kind != SOCK_KIND_RAW_ICMP && s->kind != SOCK_KIND_RAW_IP) ||
            s->protocol != protocol)
            continue;
        if (s->connected && memcmp(s->remote_ip, src_ip, 4) != 0)
            continue;
        if (s->rxq_count >= SOCK_RAW_Q)
            continue;
        sock_dgram_t *d = &s->rxq[s->rxq_tail];
        memset(d, 0, sizeof(*d));
        memcpy(d->src_ip, src_ip, 4);
        d->src_port = 0;
        d->len = (uint16_t)ip_len;
        memcpy(d->data, ip_packet, ip_len);
        s->rxq_tail = (s->rxq_tail + 1) % SOCK_DGRAM_Q;
        s->rxq_count++;
        wake_all();
    }
}

static uint32_t bpf_ld(const uint8_t *p, uint32_t k, uint32_t n, int *ok)
{
    *ok = 1;
    if (k + n > 65535) { *ok = 0; return 0; }
    if (n == 1) return p[k];
    if (n == 2) return net_rd16(p + k);
    return net_rd32(p + k);
}

/* Small classic-BPF interpreter.  It covers the common seccomp/tcpdump-style
 * loads, ALU ops, jumps and RET K/A forms used by socket filters. */
static uint32_t sock_bpf_run(const struct sock_filter *f, uint16_t flen,
                             const uint8_t *data, uint32_t len)
{
    uint32_t A = 0, X = 0, M[16];
    int pc = 0;
    memset(M, 0, sizeof(M));
    while (pc < (int)flen) {
        const struct sock_filter *ins = &f[pc];
        uint16_t c = ins->code;
        uint32_t k = ins->k;
        int ok = 1;
        uint32_t val;
        switch (c) {
        case 0x00: A = k; break;                         /* LD IMM */
        case 0x20:                                           /* LD W ABS */
            val = bpf_ld(data, k, 4, &ok); if (!ok) return 0; A = val; break;
        case 0x28:                                           /* LD H ABS */
            val = bpf_ld(data, k, 2, &ok); if (!ok) return 0; A = val; break;
        case 0x30:                                           /* LD B ABS */
            if (k >= len) return 0; A = data[k]; break;
        case 0x40:
            val = bpf_ld(data, X + k, 4, &ok); if (!ok) return 0; A = val; break;
        case 0x48:
            val = bpf_ld(data, X + k, 2, &ok); if (!ok) return 0; A = val; break;
        case 0x50:
            if (X + k >= len) return 0; A = data[X + k]; break;
        case 0x60: A = M[k & 15]; break;                  /* LD MEM */
        case 0x80: A = len; break;                       /* LD LEN */
        case 0x02: M[k & 15] = A; break;                  /* ST */
        case 0x03: M[k & 15] = X; break;                  /* STX */
        case 0x07: X = A; break;                          /* TAX */
        case 0x87: A = X; break;                          /* TXA */
        case 0x04: A += k; break;
        case 0x14: A -= k; break;
        case 0x24: A *= k; break;
        case 0x34: if (!k) return 0; A /= k; break;
        case 0x44: A |= k; break;
        case 0x54: A &= k; break;
        case 0x64: A <<= (k & 31); break;
        case 0x74: A >>= (k & 31); break;
        case 0x84: A = (uint32_t)-(int32_t)A; break;
        case 0x0c: A += X; break;
        case 0x1c: A -= X; break;
        case 0x2c: A *= X; break;
        case 0x3c: if (!X) return 0; A /= X; break;
        case 0x4c: A |= X; break;
        case 0x5c: A &= X; break;
        case 0x6c: A <<= (X & 31); break;
        case 0x7c: A >>= (X & 31); break;
        case 0x05: pc += (int)k; continue;                /* JA */
        case 0x15: pc += (A == k) ? ins->jt : ins->jf; continue;
        case 0x25: pc += (A > k) ? ins->jt : ins->jf; continue;
        case 0x35: pc += (A >= k) ? ins->jt : ins->jf; continue;
        case 0x45: pc += (A & k) ? ins->jt : ins->jf; continue;
        case 0x1d: pc += (A == X) ? ins->jt : ins->jf; continue;
        case 0x2d: pc += (A > X) ? ins->jt : ins->jf; continue;
        case 0x3d: pc += (A >= X) ? ins->jt : ins->jf; continue;
        case 0x4d: pc += (A & X) ? ins->jt : ins->jf; continue;
        case 0x06: return k;                              /* RET K */
        case 0x16: return A;                              /* RET A */
        default: return 0;                                /* unsupported */
        }
        pc++;
    }
    return 0;
}

static void packet_ring_deliver(socket_t *s, const uint8_t *frame, uint32_t len)
{
    if (!s->ring_mem || s->ring_tx || !s->ring_frame_size || !s->ring_frame_nr)
        return;
    uint32_t fpb = s->ring_block_size / s->ring_frame_size;
    if (!fpb) return;
    for (uint32_t slot = 0; slot < s->ring_frame_nr; slot++) {
        uint32_t block = slot / fpb, frame_idx = slot % fpb;
        uint32_t off = block * s->ring_block_size + frame_idx * s->ring_frame_size;
        if (off + sizeof(struct tpacket_hdr) > s->ring_len)
            break;
        struct tpacket_hdr *h = (struct tpacket_hdr *)((uint8_t *)s->ring_mem + off);
        if (h->tp_status != TP_STATUS_KERNEL)
            continue;
        uint32_t room = s->ring_frame_size - 32;
        if (len > room) len = room;
        memcpy((uint8_t *)h + 32, frame, len);
        h->tp_len = len;
        h->tp_snaplen = len;
        h->tp_mac = 32;
        h->tp_net = 32 + (s->type == SOCK_RAW ? 14 : 0);
        h->tp_sec = net_now_ticks() / 100;
        h->tp_usec = (net_now_ticks() % 100) * 10000;
        h->tp_status = TP_STATUS_USER;
        wake_all();
        return;
    }
}

void sock_packet_deliver(net_iface_t *iface, const uint8_t *frame, uint32_t len)
{
    if (!iface || iface->type != NET_IFACE_ETHERNET || !frame || len < 14)
        return;
    int index = -1;
    for (int i = 0; i < net_iface_count(); i++)
        if (net_get_iface(i) == iface) { index = i + 1; break; }
    if (index < 1)
        return;
    uint16_t etype = net_rd16(frame + 12);
    uint16_t proto_be = (uint16_t)((etype >> 8) | (etype << 8));
    uint32_t fanout_pick = (uint32_t)net_now_ticks();
    for (int i = 0; i < SOCK_MAX; i++) {
        socket_t *s = &g_sockets[i];
        if (!s->used || s->kind != SOCK_KIND_PACKET ||
            s->net_ns != net_active_ns())
            continue;
        if (s->ifindex && s->ifindex != index)
            continue;
        if (s->packet_proto && s->packet_proto != proto_be &&
            s->packet_proto != 0x0003 && s->packet_proto != 0x0300)
            continue;
        uint32_t off = (s->type == SOCK_RAW) ? 0 : 14;
        uint32_t n = len - off;
        if (n > SOCK_DGRAM_MAX)
            n = SOCK_DGRAM_MAX;
        if (s->filter_len &&
            sock_bpf_run(s->filter_insns, s->filter_len, frame + off, n) == 0)
            continue;
        if (s->fanout_id) {
            /* Round-robin among sockets in the same fanout group. */
            int group_count = 0, group_pos = 0;
            for (int j = 0; j < SOCK_MAX; j++) {
                socket_t *q = &g_sockets[j];
                if (q->used && q->kind == SOCK_KIND_PACKET &&
                    q->net_ns == s->net_ns && q->fanout_id == s->fanout_id) {
                    if (q == s) group_pos = group_count;
                    group_count++;
                }
            }
            if (group_count && (fanout_pick % (uint32_t)group_count) !=
                               (uint32_t)group_pos)
                continue;
        }
        if (s->ring_mem) {
            packet_ring_deliver(s, frame, len);
            continue;
        }
        if (s->rxq_count >= SOCK_UDP_Q)
            continue;
        sock_dgram_t *d = &s->rxq[s->rxq_tail];
        memset(d, 0, sizeof(*d));
        d->len = (uint16_t)n;
        memcpy(d->data, frame + off, n);
        memcpy(d->src_mac, frame + 6, 6);
        d->ifindex = (uint16_t)index;
        d->protocol = etype;
        d->pkttype = 0;
        s->rxq_tail = (s->rxq_tail + 1) % SOCK_DGRAM_Q;
        s->rxq_count++;
        wake_all();
    }
}

void sock_udp_deliver(net_iface_t *iface, const uint8_t src_ip[4],
                      uint16_t src_port, const uint8_t dst_ip[4],
                      uint16_t dst_port, const uint8_t *data, uint32_t len)
{
    (void)iface;
    if (len > SOCK_DGRAM_MAX)
        return;
    for (int i = 0; i < SOCK_MAX; i++) {
        socket_t *s = &g_sockets[i];
        if (!s->used || s->kind != SOCK_KIND_UDP ||
            s->net_ns != net_active_ns())
            continue;
        if (s->local_port != dst_port)
            continue;
        if (!is_any_ip(s->local_ip) && memcmp(s->local_ip, dst_ip, 4) != 0)
            continue;
        if (s->connected &&
            (s->remote_port != src_port ||
             memcmp(s->remote_ip, src_ip, 4) != 0))
            continue;
        if (s->rxq_count >= SOCK_UDP_Q)
            continue;
        sock_dgram_t *d = &s->rxq[s->rxq_tail];
        memset(d, 0, sizeof(*d));
        memcpy(d->src_ip, src_ip, 4);
        d->src_port = src_port;
        d->len = (uint16_t)len;
        if (len)
            memcpy(d->data, data, len);
        s->rxq_tail = (s->rxq_tail + 1) % SOCK_UDP_Q;
        s->rxq_count++;
        wake_all();
    }
}

void sock_udp6_deliver(net_iface_t *iface, const uint8_t src[16],
                       uint16_t src_port, const uint8_t dst[16],
                       uint16_t dst_port, const uint8_t *data, uint32_t len)
{
    (void)iface;
    if (len > SOCK_DGRAM_MAX)
        return;
    for (int i = 0; i < SOCK_MAX; i++) {
        socket_t *s = &g_sockets[i];
        if (!s->used || s->kind != SOCK_KIND_UDP ||
            s->domain != AF_INET6 || s->net_ns != net_active_ns())
            continue;
        if (s->local_port != dst_port)
            continue;
        if ((s->local_ip6[0] | s->local_ip6[1] | s->local_ip6[14] |
             s->local_ip6[15]) &&
            memcmp(s->local_ip6, dst, 16) != 0)
            continue;
        if (s->connected &&
            (s->remote_port != src_port ||
             memcmp(s->remote_ip6, src, 16) != 0))
            continue;
        if (s->rxq_count >= SOCK_UDP_Q)
            continue;
        sock_dgram_t *d = &s->rxq[s->rxq_tail];
        memset(d, 0, sizeof(*d));
        memcpy(d->src_ip6, src, 16);
        d->family = AF_INET6;
        d->src_port = src_port;
        d->len = (uint16_t)len;
        if (len)
            memcpy(d->data, data, len);
        s->rxq_tail = (s->rxq_tail + 1) % SOCK_DGRAM_Q;
        s->rxq_count++;
        wake_all();
    }
}

void sock_raw6_deliver(net_iface_t *iface, const uint8_t src[16],
                       const uint8_t dst[16], const uint8_t *payload,
                       uint32_t len)
{
    (void)iface;
    (void)dst;
    if (len > SOCK_DGRAM_MAX)
        return;
    for (int i = 0; i < SOCK_MAX; i++) {
        socket_t *s = &g_sockets[i];
        if (!s->used || s->kind != SOCK_KIND_RAW_ICMP ||
            s->domain != AF_INET6 || s->protocol != IPPROTO_ICMPV6 ||
            s->net_ns != net_active_ns())
            continue;
        if (s->connected && memcmp(s->remote_ip6, src, 16) != 0)
            continue;
        if (s->rxq_count >= SOCK_RAW_Q)
            continue;
        sock_dgram_t *d = &s->rxq[s->rxq_tail];
        memset(d, 0, sizeof(*d));
        memcpy(d->src_ip6, src, 16);
        d->family = AF_INET6;
        d->len = (uint16_t)len;
        memcpy(d->data, payload, len);
        s->rxq_tail = (s->rxq_tail + 1) % SOCK_DGRAM_Q;
        s->rxq_count++;
        wake_all();
    }
}

/* ------------------------------------------------------------------------- */
/* Address conversion and socket operations                                   */
/* ------------------------------------------------------------------------- */

static int copy_sockaddr_in(const void *user_addr, uint32_t len,
                            sock_peer_t *out)
{
    if (!user_addr || len < sizeof(struct sockaddr_in))
        return -EINVAL;
    struct sockaddr_in_k a;
    if (copy_from_user(&a, user_addr, sizeof(a)) < 0)
        return -EFAULT;
    if (a.sin_family != AF_INET)
        return -EAFNOSUPPORT;
    memset(out, 0, sizeof(*out));
    out->family = AF_INET;
    out->port = net_rd16((const uint8_t *)&a.sin_port);
    memcpy(out->ip, a.sin_addr, 4);
    return 0;
}

static int copy_sockaddr_any(const void *user_addr, uint32_t len,
                             sock_peer_t *out)
{
    if (!user_addr || len < 2)
        return -EINVAL;
    uint16_t fam = 0;
    if (copy_from_user(&fam, user_addr, sizeof(fam)) < 0)
        return -EFAULT;
    if (fam == AF_INET)
        return copy_sockaddr_in(user_addr, len, out);
    if (fam != AF_INET6 || len < sizeof(struct sockaddr_in6_k))
        return -EAFNOSUPPORT;
    struct sockaddr_in6_k a;
    if (copy_from_user(&a, user_addr, sizeof(a)) < 0)
        return -EFAULT;
    memset(out, 0, sizeof(*out));
    out->family = AF_INET6;
    out->port = net_rd16((const uint8_t *)&a.sin6_port);
    memcpy(out->ip, a.sin6_addr, 16);
    return 0;
}

static int put_sockaddr_in(void *user_addr, uint32_t *user_len,
                           const uint8_t ip[4], uint16_t port)
{
    if (!user_addr)
        return 0;
    if (!user_len)
        return -EFAULT;
    uint32_t cap;
    if (copy_from_user(&cap, user_len, sizeof(cap)) < 0)
        return -EFAULT;
    struct sockaddr_in_k a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    net_wr16((uint8_t *)&a.sin_port, port);
    memcpy(a.sin_addr, ip, 4);
    uint32_t n = cap < sizeof(a) ? cap : sizeof(a);
    if (n && copy_to_user(user_addr, &a, n) < 0)
        return -EFAULT;
    uint32_t actual = sizeof(a);
    if (copy_to_user(user_len, &actual, sizeof(actual)) < 0)
        return -EFAULT;
    return 0;
}

static void fill_peer_addr(socket_t *s, const sock_peer_t *from,
                           void *dst, uint32_t cap, uint32_t *actual)
{
    if (s->kind == SOCK_KIND_NETLINK) {
        struct sockaddr_nl a;
        memset(&a, 0, sizeof(a));
        a.nl_family = AF_NETLINK;
        a.nl_pid = from->nl_pid;
        a.nl_groups = from->nl_groups;
        uint32_t n = cap < sizeof(a) ? cap : sizeof(a);
        if (n)
            memcpy(dst, &a, n);
        *actual = sizeof(a);
        return;
    }
    if (s->kind == SOCK_KIND_PACKET) {
        struct sockaddr_ll a;
        memset(&a, 0, sizeof(a));
        a.sll_family = AF_PACKET;
        net_wr16((uint8_t *)&a.sll_protocol, from->protocol);
        a.sll_ifindex = (int32_t)from->ifindex;
        a.sll_hatype = 1;
        a.sll_pkttype = from->pkttype;
        a.sll_halen = 6;
        memcpy(a.sll_addr, from->mac, 6);
        uint32_t n = cap < sizeof(a) ? cap : sizeof(a);
        if (n)
            memcpy(dst, &a, n);
        *actual = sizeof(a);
        return;
    }
    if (from->family == AF_INET6 || s->domain == AF_INET6) {
        struct sockaddr_in6_k a;
        memset(&a, 0, sizeof(a));
        a.sin6_family = AF_INET6;
        net_wr16((uint8_t *)&a.sin6_port, from->port);
        memcpy(a.sin6_addr, from->ip, 16);
        uint32_t n = cap < sizeof(a) ? cap : sizeof(a);
        if (n)
            memcpy(dst, &a, n);
        *actual = sizeof(a);
        return;
    }
    struct sockaddr_in_k a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    net_wr16((uint8_t *)&a.sin_port, from->port);
    memcpy(a.sin_addr, from->ip, 4);
    uint32_t n = cap < sizeof(a) ? cap : sizeof(a);
    if (n)
        memcpy(dst, &a, n);
    *actual = sizeof(a);
}

static int put_peer_addr_user(socket_t *s, const sock_peer_t *from,
                              void *user_addr, uint32_t *user_len)
{
    if (!user_addr)
        return 0;
    if (!user_len)
        return -EFAULT;
    uint32_t cap;
    if (copy_from_user(&cap, user_len, sizeof(cap)) < 0)
        return -EFAULT;
    uint8_t buf[128];
    uint32_t actual = 0;
    fill_peer_addr(s, from, buf, cap, &actual);
    uint32_t n = cap < actual ? cap : actual;
    if (n > sizeof(buf))
        n = sizeof(buf);
    if (n && copy_to_user(user_addr, buf, n) < 0)
        return -EFAULT;
    if (copy_to_user(user_len, &actual, sizeof(actual)) < 0)
        return -EFAULT;
    return 0;
}

int sock_udp_local_port(socket_t *s)
{
    if (!s->local_port)
        s->local_port = alloc_local_port(s, SOCK_KIND_UDP);
    return s->local_port ? 0 : -EADDRINUSE;
}

int sock_udp_sendto(socket_t *s, const void *data, uint32_t len,
                    const uint8_t dst_ip[4], uint16_t dst_port,
                    int flags, net_iface_t *force_iface)
{
    (void)flags;
    if (!s || s->kind != SOCK_KIND_UDP)
        return -EINVAL;
    if (!dst_ip || !dst_port)
        return -EDESTADDRREQ;
    if (len > 65507)
        return -EMSGSIZE;
    if (!s->local_port && sock_udp_local_port(s) < 0)
        return -EADDRINUSE;

    net_iface_t *iface = force_iface;
    if (!iface) {
        if (net_route(dst_ip, &iface) < 0)
            return -ENETUNREACH;
    }
    uint8_t src_ip[4];
    if (!is_any_ip(s->local_ip))
        memcpy(src_ip, s->local_ip, 4);
    else if (iface->type == NET_IFACE_LOOPBACK) {
        src_ip[0] = 127; src_ip[1] = 0; src_ip[2] = 0; src_ip[3] = 1;
    } else
        memcpy(src_ip, iface->ip, 4);
    if (is_any_ip(src_ip))
        return -ENETUNREACH;
    if (iface->type != NET_IFACE_LOOPBACK && len > iface->mtu - 28)
        return -EMSGSIZE;

    if (len > 65000)
        return -EMSGSIZE;
    uint8_t *udp = (uint8_t *)kalloc(8 + len);
    if (!udp)
        return -ENOMEM;
    net_wr16(udp + 0, s->local_port);
    net_wr16(udp + 2, dst_port);
    net_wr16(udp + 4, (uint16_t)(len + 8));
    net_wr16(udp + 6, 0);
    if (len)
        memcpy(udp + 8, data, len);
    uint16_t csum = net_checksum_pseudo(src_ip, dst_ip, IPPROTO_UDP,
                                        udp, len + 8);
    net_wr16(udp + 6, csum ? csum : 0xffff);
    int r = net_ipv4_send_on(iface, src_ip, dst_ip, IPPROTO_UDP,
                             udp, len + 8);
    kfree(udp);
    if (r < 0)
        return r;
    s->iface = iface;
    return (int)len;
}

int sock_udp6_sendto(socket_t *s, const void *data, uint32_t len,
                     const uint8_t dst_ip6[16], uint16_t dst_port,
                     int flags, net_iface_t *force_iface)
{
    (void)flags;
    if (!s || s->kind != SOCK_KIND_UDP)
        return -EINVAL;
    if (!dst_ip6 || !dst_port)
        return -EDESTADDRREQ;
    if (len > 65507)
        return -EMSGSIZE;
    if (!s->local_port && sock_udp_local_port(s) < 0)
        return -EADDRINUSE;
    net_iface_t *iface = force_iface;
    if (!iface && net_route6(dst_ip6, &iface) < 0)
        return -ENETUNREACH;
    uint8_t src[16];
    if (s->local_ip6[0] | s->local_ip6[1] | s->local_ip6[14] | s->local_ip6[15])
        memcpy(src, s->local_ip6, 16);
    else
        memcpy(src, iface->ip6, 16);
    if (len + 8 + 40 > iface->mtu)
        return -EMSGSIZE;
    if (len > 65000)
        return -EMSGSIZE;
    uint8_t *udp = (uint8_t *)kalloc(8 + len);
    if (!udp)
        return -ENOMEM;
    net_wr16(udp + 0, s->local_port);
    net_wr16(udp + 2, dst_port);
    net_wr16(udp + 4, (uint16_t)(len + 8));
    net_wr16(udp + 6, 0);
    if (len)
        memcpy(udp + 8, data, len);
    uint16_t csum = net_checksum_pseudo6(src, dst_ip6, IPPROTO_UDP,
                                         udp, len + 8);
    net_wr16(udp + 6, csum ? csum : 0xffff);
    int r = net_ipv6_send_on(iface, src, dst_ip6, IPPROTO_UDP, udp, len + 8);
    kfree(udp);
    if (r < 0)
        return r;
    s->iface = iface;
    return (int)len;
}

static int sock_packet_send(socket_t *s, const uint8_t *buf, uint32_t len,
                            const void *user_addr, uint32_t alen)
{
    if (s->ring_tx && (!user_addr || alen == 0))
        return sock_packet_tx_ring_flush(s);
    struct sockaddr_ll ll;
    if (!user_addr || alen < sizeof(ll) ||
        copy_from_user(&ll, user_addr, sizeof(ll)) < 0)
        return -EINVAL;
    if (ll.sll_family != AF_PACKET)
        return -EINVAL;
    int idx = ll.sll_ifindex ? ll.sll_ifindex : s->ifindex;
    if (idx <= 0 || idx > net_iface_count())
        return -ENODEV;
    net_iface_t *iface = net_get_iface(idx - 1);
    if (!iface || iface->type != NET_IFACE_ETHERNET)
        return -ENODEV;
    uint8_t frame[NET_MAX_FRAME];
    uint32_t flen;
    if (s->type == SOCK_RAW) {
        if (len < 14 || len > sizeof(frame))
            return -EMSGSIZE;
        memcpy(frame, buf, len);
        flen = len;
    } else {
        if (len + 14 > sizeof(frame))
            return -EMSGSIZE;
        if (ll.sll_halen >= 6)
            memcpy(frame, ll.sll_addr, 6);
        else
            memset(frame, 0xff, 6);
        memcpy(frame + 6, iface->mac, 6);
        uint16_t proto = s->packet_proto ? s->packet_proto : ll.sll_protocol;
        uint16_t etype = (uint16_t)((proto >> 8) | (proto << 8));
        net_wr16(frame + 12, etype);
        memcpy(frame + 14, buf, len);
        flen = len + 14;
    }
    int r = net_transmit(iface, frame, flen);
    return r < 0 ? r : (int)len;
}

int sock_mmap(void *sock, uint32_t length, uint32_t *phys)
{
    socket_t *s = (socket_t *)sock;
    if (!s || s->kind != SOCK_KIND_PACKET || !s->ring_mem || !phys)
        return -EINVAL;
    if (length > s->ring_len)
        return -EINVAL;
    *phys = s->ring_phys;
    return 0;
}

static int sock_packet_tx_ring_flush(socket_t *s)
{
    if (!s || !s->ring_mem || !s->ring_tx || !s->ring_frame_size)
        return -EINVAL;
    net_iface_t *iface = (s->ifindex > 0 && s->ifindex <= net_iface_count()) ?
                         net_get_iface(s->ifindex - 1) : net_get_iface(1);
    if (!iface)
        return -ENODEV;
    uint32_t fpb = s->ring_block_size / s->ring_frame_size;
    int count = 0;
    for (uint32_t slot = 0; slot < s->ring_frame_nr; slot++) {
        uint32_t off = (slot / fpb) * s->ring_block_size +
                       (slot % fpb) * s->ring_frame_size;
        if (off + 32 > s->ring_len)
            break;
        struct tpacket_hdr *h = (struct tpacket_hdr *)((uint8_t *)s->ring_mem + off);
        if (h->tp_status != TP_STATUS_SEND_REQUEST)
            continue;
        uint32_t n = h->tp_snaplen ? h->tp_snaplen : h->tp_len;
        if (n > s->ring_frame_size - 32)
            n = s->ring_frame_size - 32;
        if (n > 14) {
            net_transmit(iface, (uint8_t *)h + 32, n);
            count++;
        }
        h->tp_status = TP_STATUS_AVAILABLE;
    }
    if (count)
        wake_all();
    return count;
}

int sock_sys_socket(int domain, int type, int protocol)
{
    int err = 0;
    int sock_flags = type & (SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (type & ~(SOCK_STREAM | SOCK_DGRAM | SOCK_RAW |
                 SOCK_CLOEXEC | SOCK_NONBLOCK))
        return -EINVAL;
    socket_t *s = sock_alloc(domain, type, protocol, &err);
    if (!s)
        return err;
    if ((s->kind == SOCK_KIND_RAW_ICMP || s->kind == SOCK_KIND_RAW_IP ||
         s->kind == SOCK_KIND_PACKET) && current->euid != 0) {
        sock_slot_destroy(s);
        return -EPERM;
    }
    int fflags = O_RDWR;
    if (sock_flags & SOCK_NONBLOCK)
        fflags |= O_NONBLOCK;
    int fd = fs_alloc_socket_fd(s, fflags,
                                (sock_flags & SOCK_CLOEXEC) ? 1 : 0);
    if (fd < 0) {
        sock_slot_destroy(s);
        return -ENFILE;
    }
    return fd;
}

int sock_sys_socketpair(int domain, int type, int protocol, int *user_sv)
{
    int sock_flags = type & (SOCK_CLOEXEC | SOCK_NONBLOCK);
    int base = type & ~(SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (domain != AF_UNIX || base != SOCK_STREAM || protocol != 0)
        return -EOPNOTSUPP;
    if (!user_sv || !valid_user_pointer(user_sv, 2 * sizeof(int)))
        return -EFAULT;
    int err = 0;
    socket_t *a = sock_alloc(AF_UNIX, SOCK_STREAM, 0, &err);
    if (!a)
        return err;
    socket_t *b = sock_alloc(AF_UNIX, SOCK_STREAM, 0, &err);
    if (!b) {
        sock_slot_destroy(a);
        return err;
    }
    a->peer = b;
    b->peer = a;
    int fflags = O_RDWR | ((sock_flags & SOCK_NONBLOCK) ? O_NONBLOCK : 0);
    int fd0 = fs_alloc_socket_fd(a, fflags,
                                 (sock_flags & SOCK_CLOEXEC) ? 1 : 0);
    if (fd0 < 0) {
        sock_slot_destroy(a);
        sock_slot_destroy(b);
        return -ENFILE;
    }
    int fd1 = fs_alloc_socket_fd(b, fflags,
                                 (sock_flags & SOCK_CLOEXEC) ? 1 : 0);
    if (fd1 < 0) {
        fs_close(fd0);           /* destroys a and unlinks b */
        sock_slot_destroy(b);
        return -ENFILE;
    }
    int sv[2] = {fd0, fd1};
    if (copy_to_user(user_sv, sv, sizeof(sv)) < 0) {
        fs_close(fd0);
        fs_close(fd1);
        return -EFAULT;
    }
    return 0;
}

int sock_sys_bind(int fd, const void *addr, uint32_t len)
{
    int err;
    open_file_t *file = NULL;
    socket_t *s = sock_from_fd(fd, &file, &err);
    if (!s)
        return err;
    int r;
    if (s->kind == SOCK_KIND_UNIX) {
        char path[108];
        r = unix_path_copy(addr, len, path);
        if (r == 0) {
            if (s->bound) {
                r = -EINVAL;
            } else if (unix_named_find(path)) {
                r = -EADDRINUSE;
            } else {
                for (int i = 0; i < UNIX_NAMED_MAX; i++) {
                    if (!g_unix_named[i].used) {
                        g_unix_named[i].used = 1;
                        memcpy(g_unix_named[i].path, path, 108);
                        g_unix_named[i].socket = s;
                        memcpy(s->unix_path, path, 108);
                        s->bound = 1;
                        r = 0;
                        break;
                    }
                    if (i == UNIX_NAMED_MAX - 1)
                        r = -ENOSPC;
                }
            }
        }
    } else if (s->kind == SOCK_KIND_RAW_ICMP) {
        r = 0;
    } else if (s->kind == SOCK_KIND_NETLINK) {
        struct sockaddr_nl nl;
        if (!addr || len < sizeof(nl))
            r = -EINVAL;
        else if (copy_from_user(&nl, addr, sizeof(nl)) < 0)
            r = -EFAULT;
        else if (nl.nl_family != AF_NETLINK)
            r = -EAFNOSUPPORT;
        else {
            s->nl_groups = nl.nl_groups;
            if (nl.nl_pid) {
                s->nl_pid = nl.nl_pid;
            } else {
                uint32_t pid = current ? current->pid : 1;
                for (;;) {
                    int used = 0;
                    for (int i = 0; i < SOCK_MAX; i++)
                        if (g_sockets[i].used &&
                            g_sockets[i].kind == SOCK_KIND_NETLINK &&
                            g_sockets[i].net_ns == s->net_ns &&
                            &g_sockets[i] != s &&
                            g_sockets[i].nl_pid == pid)
                            used = 1;
                    if (!used)
                        break;
                    pid++;
                }
                s->nl_pid = pid;
            }
            s->bound = 1;
            r = 0;
        }
    } else if (s->kind == SOCK_KIND_PACKET) {
        struct sockaddr_ll ll;
        if (!addr || len < sizeof(ll))
            r = -EINVAL;
        else if (copy_from_user(&ll, addr, sizeof(ll)) < 0)
            r = -EFAULT;
        else if (ll.sll_family != AF_PACKET || ll.sll_ifindex < 0 ||
                 ll.sll_ifindex > net_iface_count())
            r = -EINVAL;
        else {
            s->ifindex = ll.sll_ifindex;
            if (ll.sll_protocol)
                s->packet_proto = ll.sll_protocol;
            s->bound = 1;
            r = 0;
        }
    } else {
        sock_peer_t a;
        r = copy_sockaddr_any(addr, len, &a);
        if (r == 0) {
            if (s->bound) {
                r = -EINVAL;
            } else if (a.port && port_in_use(s, a.port, s->kind)) {
                r = -EADDRINUSE;
            } else {
                if (s->domain == AF_INET6)
                    memcpy(s->local_ip6, a.ip, 16);
                else
                    memcpy(s->local_ip, a.ip, 4);
                s->local_port = a.port;
                if (!s->local_port) {
                    s->local_port = alloc_local_port(s, s->kind);
                    if (!s->local_port) {
                        r = -EADDRINUSE;
                        fs_file_put(file);
                        return r;
                    }
                }
                s->bound = 1;
            }
        }
    }
    fs_file_put(file);
    return r;
}

int sock_sys_connect(int fd, const void *addr, uint32_t len)
{
    int err;
    open_file_t *file = NULL;
    socket_t *s = sock_from_fd(fd, &file, &err);
    if (!s)
        return err;
    if (s->kind == SOCK_KIND_UNIX) {
        char path[108];
        int r = unix_path_copy(addr, len, path);
        if (r < 0) {
            fs_file_put(file);
            return r;
        }
        unix_named_t *b = unix_named_find(path);
        if (!b || b->socket == s) {
            fs_file_put(file);
            return -ENOENT;
        }
        socket_t *listener = b->socket;
        if (listener->tcp_state != TCP_LISTEN ||
            listener->accept_count >= listener->backlog) {
            fs_file_put(file);
            return -ECONNREFUSED;
        }
        socket_t *server = sock_alloc(AF_UNIX, SOCK_STREAM, 0, &err);
        if (!server) {
            fs_file_put(file);
            return err;
        }
        s->peer = server;
        server->peer = s;
        s->connected = 1;
        server->connected = 1;
        listener->accept_q[listener->accept_tail] = server;
        listener->accept_tail = (listener->accept_tail + 1) % SOCK_TCP_BACKLOG;
        listener->accept_count++;
        server->parent = listener;
        wake_all();
        fs_file_put(file);
        return 0;
    }
    if (s->kind == SOCK_KIND_NETLINK) {
        struct sockaddr_nl nl;
        if (!addr || len < sizeof(nl)) {
            fs_file_put(file);
            return -EINVAL;
        }
        if (copy_from_user(&nl, addr, sizeof(nl)) < 0) {
            fs_file_put(file);
            return -EFAULT;
        }
        if (nl.nl_family != AF_NETLINK) {
            fs_file_put(file);
            return -EAFNOSUPPORT;
        }
        s->connected = 1;
        fs_file_put(file);
        return 0;
    }
    if (s->kind == SOCK_KIND_PACKET) {
        fs_file_put(file);
        return -EOPNOTSUPP;
    }
    sock_peer_t dst;
    int r = copy_sockaddr_any(addr, len, &dst);
    if (r < 0) {
        fs_file_put(file);
        return r;
    }
    if (s->kind == SOCK_KIND_UDP && s->domain == AF_INET6) {
        net_iface_t *iface = NULL;
        if (net_route6(dst.ip, &iface) < 0) {
            fs_file_put(file);
            return -ENETUNREACH;
        }
        if (!s->local_port)
            s->local_port = alloc_local_port(s, SOCK_KIND_UDP);
        if (!s->local_port) {
            fs_file_put(file);
            return -EADDRINUSE;
        }
        if (!(s->local_ip6[0] | s->local_ip6[1] | s->local_ip6[14] |
              s->local_ip6[15]))
            memcpy(s->local_ip6, iface->ip6, 16);
        memcpy(s->remote_ip6, dst.ip, 16);
        s->remote_port = dst.port;
        s->iface = iface;
        s->connected = 1;
        fs_file_put(file);
        return 0;
    }
    if (s->kind == SOCK_KIND_UDP) {
        net_iface_t *iface = NULL;
        if (net_route(dst.ip, &iface) < 0) {
            fs_file_put(file);
            return -ENETUNREACH;
        }
        if (!s->local_port)
            s->local_port = alloc_local_port(s, SOCK_KIND_UDP);
        if (!s->local_port) {
            fs_file_put(file);
            return -EADDRINUSE;
        }
        if (is_any_ip(s->local_ip)) {
            if (iface->type == NET_IFACE_LOOPBACK) {
                s->local_ip[0] = 127; s->local_ip[1] = 0;
                s->local_ip[2] = 0; s->local_ip[3] = 1;
            } else
                memcpy(s->local_ip, iface->ip, 4);
        }
        memcpy(s->remote_ip, dst.ip, 4);
        s->remote_port = dst.port;
        s->iface = iface;
        s->connected = 1;
        fs_file_put(file);
        return r;
    }
    if (s->kind == SOCK_KIND_RAW_ICMP || s->kind == SOCK_KIND_RAW_IP) {
        if (s->domain == AF_INET6)
            memcpy(s->remote_ip6, dst.ip, 16);
        else
            memcpy(s->remote_ip, dst.ip, 4);
        s->connected = 1;
        fs_file_put(file);
        return 0;
    }
    if (s->kind != SOCK_KIND_TCP) {
        fs_file_put(file);
        return -EOPNOTSUPP;
    }
    if (s->tcp_state == TCP_ESTABLISHED) {
        fs_file_put(file);
        return -EISCONN;
    }
    if (s->tcp_state != TCP_CLOSED) {
        fs_file_put(file);
        return -EALREADY;
    }
    net_iface_t *iface = NULL;
    if (s->domain == AF_INET6) {
        if (net_route6(dst.ip, &iface) < 0) {
            fs_file_put(file);
            return -ENETUNREACH;
        }
    } else if (net_route(dst.ip, &iface) < 0) {
        fs_file_put(file);
        return -ENETUNREACH;
    }
    if (!s->local_port)
        s->local_port = alloc_local_port(s, SOCK_KIND_TCP);
    if (!s->local_port) {
        fs_file_put(file);
        return -EADDRINUSE;
    }
    if (s->domain == AF_INET6) {
        if (!(s->local_ip6[0] | s->local_ip6[1] | s->local_ip6[14] |
              s->local_ip6[15]))
            memcpy(s->local_ip6, iface->ip6, 16);
        memcpy(s->remote_ip6, dst.ip, 16);
    } else {
        if (is_any_ip(s->local_ip)) {
            if (iface->type == NET_IFACE_LOOPBACK) {
                s->local_ip[0] = 127; s->local_ip[1] = 0;
                s->local_ip[2] = 0; s->local_ip[3] = 1;
            } else
                memcpy(s->local_ip, iface->ip, 4);
        }
        memcpy(s->remote_ip, dst.ip, 4);
    }
    s->remote_port = dst.port;
    s->iface = iface;
    s->connected = 1;
    r = tcp_connect_start(s);
    if (r < 0) {
        fs_file_put(file);
        return r;
    }
    int nonblock = (file->flags & O_NONBLOCK) != 0;
    while (s->tcp_state == TCP_SYN_SENT || s->tcp_state == TCP_SYN_RCVD) {
        if (nonblock) {
            fs_file_put(file);
            return -EINPROGRESS;
        }
        if (current->pending) {
            fs_file_put(file);
            return -EINTR;
        }
        sleep_on(&select_wq);
    }
    r = 0;
    if (s->tcp_state == TCP_CLOSED || s->error)
        r = s->error ? -s->error : -ECONNREFUSED;
    else if (s->tcp_state != TCP_ESTABLISHED)
        r = -ECONNREFUSED;
    fs_file_put(file);
    return r;
}

int sock_sys_listen(int fd, int backlog)
{
    int err;
    open_file_t *file = NULL;
    socket_t *s = sock_from_fd(fd, &file, &err);
    if (!s)
        return err;
    int r = 0;
    if (s->kind == SOCK_KIND_UNIX) {
        if (!s->bound) {
            r = -EINVAL;
        } else {
            if (backlog <= 0) backlog = 1;
            if (backlog > SOCK_TCP_BACKLOG) backlog = SOCK_TCP_BACKLOG;
            s->backlog = backlog;
            s->tcp_state = TCP_LISTEN;
            s->accept_head = s->accept_tail = s->accept_count = 0;
            r = 0;
        }
        fs_file_put(file);
        return r;
    }
    if (s->kind != SOCK_KIND_TCP) {
        r = -EOPNOTSUPP;
    } else if (s->tcp_state != TCP_CLOSED && s->tcp_state != TCP_LISTEN) {
        r = -EINVAL;
    } else {
        if (!s->local_port)
            s->local_port = alloc_local_port(s, SOCK_KIND_TCP);
        if (!s->local_port)
            r = -EADDRINUSE;
        else {
            s->bound = 1;
            tcp_listen_socket(s, backlog);
            s->accept_head = s->accept_tail = s->accept_count = 0;
        }
    }
    fs_file_put(file);
    return r;
}

int sock_sys_accept4(int fd, void *addr, uint32_t *len, int flags)
{
    int err;
    open_file_t *file = NULL;
    socket_t *s = sock_from_fd(fd, &file, &err);
    if (!s)
        return err;
    if ((s->kind != SOCK_KIND_TCP && s->kind != SOCK_KIND_UNIX) ||
        s->tcp_state != TCP_LISTEN) {
        fs_file_put(file);
        return -EINVAL;
    }
    if (flags & ~(SOCK_CLOEXEC | SOCK_NONBLOCK)) {
        fs_file_put(file);
        return -EINVAL;
    }
    int nonblock = (file->flags & O_NONBLOCK) ||
                   (flags & SOCK_NONBLOCK);
    while (s->accept_count == 0) {
        if (s->tcp_state != TCP_LISTEN) {
            fs_file_put(file);
            return -EINVAL;
        }
        if (nonblock) {
            fs_file_put(file);
            return -EAGAIN;
        }
        if (current->pending) {
            fs_file_put(file);
            return -EINTR;
        }
        sleep_on(&select_wq);
    }
    socket_t *child = s->accept_q[s->accept_head];
    s->accept_q[s->accept_head] = NULL;
    s->accept_head = (s->accept_head + 1) % SOCK_TCP_BACKLOG;
    s->accept_count--;
    child->parent = NULL;
    child->orphaned = 0;
    int fflags = O_RDWR | ((flags & SOCK_NONBLOCK) ? O_NONBLOCK : 0);
    int newfd = fs_alloc_socket_fd(child, fflags,
                                   (flags & SOCK_CLOEXEC) ? 1 : 0);
    if (newfd < 0) {
        sock_slot_destroy(child);
        fs_file_put(file);
        return -ENFILE;
    }
    if (addr && len) {
        int r;
        if (child->domain == AF_UNIX) {
            struct sockaddr_un u;
            memset(&u, 0, sizeof(u));
            u.sun_family = AF_UNIX;
            /* Named listener path identifies the server side of the accepted
             * connection; peers have no bound name yet. */
            memcpy(u.sun_path, s->unix_path, 108);
            uint32_t cap = 0;
            if (copy_from_user(&cap, len, sizeof(cap)) < 0) {
                fs_file_put(file);
                return -EFAULT;
            }
            uint32_t n = cap < sizeof(u) ? cap : sizeof(u);
            if (n && copy_to_user(addr, &u, n) < 0) {
                fs_file_put(file);
                return -EFAULT;
            }
            uint32_t actual = sizeof(u);
            if (copy_to_user(len, &actual, sizeof(actual)) < 0) {
                fs_file_put(file);
                return -EFAULT;
            }
            r = 0;
        } else if (child->domain == AF_INET6) {
            sock_peer_t p;
            memset(&p, 0, sizeof(p));
            p.family = AF_INET6;
            p.port = child->remote_port;
            memcpy(p.ip, child->remote_ip6, 16);
            r = put_peer_addr_user(child, &p, addr, len);
        } else {
            r = put_sockaddr_in(addr, len, child->remote_ip,
                                child->remote_port);
        }
        if (r < 0) {
            fs_file_put(file);
            return r;
        }
    }
    fs_file_put(file);
    wake_all();
    return newfd;
}

int sock_sys_getsockname(int fd, void *addr, uint32_t *len)
{
    int err;
    socket_t *s = sock_from_fd(fd, NULL, &err);
    if (!s)
        return err;
    if (s->domain == AF_UNIX) {
        struct sockaddr_un u;
        memset(&u, 0, sizeof(u));
        u.sun_family = AF_UNIX;
        memcpy(u.sun_path, s->unix_path, 108);
        uint32_t cap = 0;
        if (!len || copy_from_user(&cap, len, sizeof(cap)) < 0)
            return -EFAULT;
        uint32_t n = cap < sizeof(u) ? cap : sizeof(u);
        if (n && copy_to_user(addr, &u, n) < 0)
            return -EFAULT;
        uint32_t actual = sizeof(u);
        if (copy_to_user(len, &actual, sizeof(actual)) < 0)
            return -EFAULT;
        return 0;
    }
    if (s->domain == AF_INET6) {
        sock_peer_t p;
        memset(&p, 0, sizeof(p));
        p.family = AF_INET6;
        p.port = s->local_port;
        memcpy(p.ip, s->local_ip6, 16);
        return put_peer_addr_user(s, &p, addr, len);
    }
    if (s->kind == SOCK_KIND_NETLINK) {
        sock_peer_t p;
        memset(&p, 0, sizeof(p));
        p.nl_pid = s->nl_pid;
        p.nl_groups = s->nl_groups;
        return put_peer_addr_user(s, &p, addr, len);
    }
    if (s->kind == SOCK_KIND_PACKET) {
        sock_peer_t p;
        memset(&p, 0, sizeof(p));
        p.ifindex = (uint16_t)s->ifindex;
        p.protocol = (uint16_t)((s->packet_proto >> 8) | (s->packet_proto << 8));
        if (s->ifindex > 0 && s->ifindex <= net_iface_count()) {
            net_iface_t *i = net_get_iface(s->ifindex - 1);
            if (i) memcpy(p.mac, i->mac, 6);
        }
        return put_peer_addr_user(s, &p, addr, len);
    }
    return put_sockaddr_in(addr, len, s->local_ip, s->local_port);
}

int sock_sys_getpeername(int fd, void *addr, uint32_t *len)
{
    int err;
    socket_t *s = sock_from_fd(fd, NULL, &err);
    if (!s)
        return err;
    if (!s->connected)
        return -ENOTCONN;
    if (s->domain == AF_INET6) {
        sock_peer_t p;
        memset(&p, 0, sizeof(p));
        p.family = AF_INET6;
        p.port = s->remote_port;
        memcpy(p.ip, s->remote_ip6, 16);
        return put_peer_addr_user(s, &p, addr, len);
    }
    return put_sockaddr_in(addr, len, s->remote_ip, s->remote_port);
}

/* ------------------------------------------------------------------------- */
/* Send/receive helpers                                                       */
/* ------------------------------------------------------------------------- */

static int sock_send_kernel(socket_t *s, open_file_t *file,
                            const uint8_t *buf, uint32_t len, int flags,
                            const sock_peer_t *dst, int have_dst)
{
    if (s->kind == SOCK_KIND_NETLINK)
        return sock_netlink_handle(s, buf, len);
    if (s->kind == SOCK_KIND_TCP) {
        if (!s->connected)
            return -ENOTCONN;
        return sock_send_tcp_block(s, file, buf, len, flags);
    }
    if (s->kind == SOCK_KIND_UDP && s->domain == AF_INET6) {
        const uint8_t *to6;
        uint16_t port;
        if (have_dst) {
            to6 = dst->ip;
            port = dst->port;
        } else if (s->connected) {
            to6 = s->remote_ip6;
            port = s->remote_port;
        } else
            return -EDESTADDRREQ;
        return sock_udp6_sendto(s, buf, len, to6, port, flags, NULL);
    }
    if (s->kind == SOCK_KIND_UDP) {
        sock_peer_t to;
        memset(&to, 0, sizeof(to));
        if (have_dst)
            to = *dst;
        else if (s->connected) {
            memcpy(to.ip, s->remote_ip, 4);
            to.port = s->remote_port;
        } else
            return -EDESTADDRREQ;
        if (have_dst && !s->connected && !s->bound) {
            /* sendto on an unbound UDP socket uses the route source. */
        }
        int r = sock_udp_sendto(s, buf, len, to.ip, to.port, flags, NULL);
        if (r >= 0 && have_dst && !s->connected && !s->bound) {
            /* Connected state is not implied by sendto. */
        }
        return r;
    }
    if (s->kind == SOCK_KIND_PACKET)
        return -EDESTADDRREQ;
    if (s->kind == SOCK_KIND_RAW_IP) {
        sock_peer_t to;
        memset(&to, 0, sizeof(to));
        if (have_dst)
            to = *dst;
        else if (s->connected) {
            memcpy(to.ip, s->remote_ip, 4);
            to.port = 0;
        } else
            return -EDESTADDRREQ;
        net_iface_t *iface = NULL;
        if (net_route(to.ip, &iface) < 0)
            return -ENETUNREACH;
        uint8_t src[4];
        if (!is_any_ip(s->local_ip))
            memcpy(src, s->local_ip, 4);
        else if (iface->type == NET_IFACE_LOOPBACK) {
            src[0] = 127; src[1] = 0; src[2] = 0; src[3] = 1;
        } else
            memcpy(src, iface->ip, 4);
        int r = net_ipv4_send_on(iface, src, to.ip, (uint8_t)s->protocol,
                                 buf, len);
        return r < 0 ? r : (int)len;
    }
    if (s->kind == SOCK_KIND_RAW_ICMP && s->domain == AF_INET6) {
        sock_peer_t to;
        memset(&to, 0, sizeof(to));
        if (have_dst)
            to = *dst;
        else if (s->connected) {
            memcpy(to.ip, s->remote_ip6, 16);
            to.port = 0;
        } else
            return -EDESTADDRREQ;
        net_iface_t *iface = NULL;
        if (net_route6(to.ip, &iface) < 0)
            return -ENETUNREACH;
        uint8_t src[16];
        if (s->local_ip6[0] | s->local_ip6[1] | s->local_ip6[14] |
            s->local_ip6[15])
            memcpy(src, s->local_ip6, 16);
        else
            memcpy(src, iface->ip6, 16);
        uint8_t *icmp = (uint8_t *)kalloc(len ? len : 1);
        if (!icmp)
            return -ENOMEM;
        if (len)
            memcpy(icmp, buf, len);
        /* Linux raw ICMPv6 sockets let the kernel fill a zeroed checksum
         * (ping6 deliberately sends htons(0) at offset 2). */
        if (len >= 4 && icmp[2] == 0 && icmp[3] == 0)
            net_wr16(icmp + 2, net_checksum_pseudo6(src, to.ip,
                                                    IPPROTO_ICMPV6, icmp, len));
        int r = net_ipv6_send_on(iface, src, to.ip, IPPROTO_ICMPV6, icmp, len);
        kfree(icmp);
        return r < 0 ? r : (int)len;
    }
    if (s->kind == SOCK_KIND_RAW_ICMP) {
        sock_peer_t to;
        memset(&to, 0, sizeof(to));
        if (have_dst)
            to = *dst;
        else if (s->connected) {
            memcpy(to.ip, s->remote_ip, 4);
            to.port = 0;
        } else
            return -EDESTADDRREQ;
        net_iface_t *iface = NULL;
        if (net_route(to.ip, &iface) < 0)
            return -ENETUNREACH;
        uint8_t src[4];
        if (!is_any_ip(s->local_ip))
            memcpy(src, s->local_ip, 4);
        else if (iface->type == NET_IFACE_LOOPBACK) {
            src[0] = 127; src[1] = 0; src[2] = 0; src[3] = 1;
        } else
            memcpy(src, iface->ip, 4);
        int r = net_ipv4_send_on(iface, src, to.ip, IPPROTO_ICMP, buf, len);
        return r < 0 ? r : (int)len;
    }
    return -EOPNOTSUPP;
}

static int sock_recv_kernel(socket_t *s, open_file_t *file, uint8_t *buf,
                            uint32_t len, int flags, sock_peer_t *from,
                            int *truncated)
{
    if (truncated) *truncated = 0;
    if (s->kind == SOCK_KIND_UDP || s->kind == SOCK_KIND_RAW_ICMP ||
        s->kind == SOCK_KIND_RAW_IP || s->kind == SOCK_KIND_PACKET ||
        s->kind == SOCK_KIND_NETLINK) {
        int r = sock_dequeue_dgram(s, buf, len, flags, from);
        return r;
    }
    if (s->kind != SOCK_KIND_TCP)
        return -EOPNOTSUPP;
    if (s->tcp_state == TCP_LISTEN)
        return -ENOTCONN;
    for (;;) {
        if (s->error)
            return -s->error;
        if (s->rx_len > 0)
            break;
        if (s->shut_rd || s->rx_eof)
            return 0;
        if (s->tcp_state == TCP_CLOSED)
            return 0;
        if (s->tcp_state != TCP_ESTABLISHED &&
            s->tcp_state != TCP_FIN_WAIT_1 &&
            s->tcp_state != TCP_FIN_WAIT_2 &&
            s->tcp_state != TCP_CLOSE_WAIT)
            return -ENOTCONN;
        if (fd_nonblock(file, flags))
            return -EAGAIN;
        if (current && current->pending)
            return -EINTR;
        sleep_on(&select_wq);
    }
    uint32_t save_head = s->rx_head, save_len = s->rx_len;
    uint32_t n = tcp_recv_data(s, buf, len);
    if (flags & MSG_PEEK) {
        s->rx_head = save_head;
        s->rx_len = save_len;
    } else
        wake_all();
    if (from) {
        memcpy(from->ip, s->remote_ip, 4);
        from->port = s->remote_port;
    }
    return (int)n;
}

int sock_sys_sendto(int fd, const void *buf, size_t len, int flags,
                    const void *addr, uint32_t alen)
{
    int err;
    open_file_t *file = NULL;
    socket_t *s = sock_from_fd(fd, &file, &err);
    if (!s)
        return err;
    if (len > 65536) {
        fs_file_put(file);
        return -EMSGSIZE;
    }
    sock_peer_t dst;
    memset(&dst, 0, sizeof(dst));
    int have_dst = 0;
    int is_packet = (s->kind == SOCK_KIND_PACKET);
    int is_netlink = (s->kind == SOCK_KIND_NETLINK);
    if (addr && !is_packet && !is_netlink) {
        int r = copy_sockaddr_any(addr, alen, &dst);
        if (r < 0) {
            fs_file_put(file);
            return r;
        }
        have_dst = 1;
    }
    uint8_t *kbuf = (uint8_t *)kalloc(len ? len : 1);
    if (!kbuf) {
        fs_file_put(file);
        return -ENOMEM;
    }
    if (len && copy_from_user(kbuf, buf, len) < 0) {
        kfree(kbuf);
        fs_file_put(file);
        return -EFAULT;
    }
    int r = is_packet
        ? sock_packet_send(s, kbuf, (uint32_t)len, addr, alen)
        : sock_send_kernel(s, file, kbuf, (uint32_t)len, flags,
                           &dst, have_dst);
    kfree(kbuf);
    fs_file_put(file);
    return r;
}

int sock_sys_recvfrom(int fd, void *buf, size_t len, int flags,
                      void *addr, uint32_t *alen)
{
    int err;
    open_file_t *file = NULL;
    socket_t *s = sock_from_fd(fd, &file, &err);
    if (!s)
        return err;
    if (len > 65536) {
        fs_file_put(file);
        return -EMSGSIZE;
    }
    uint8_t *kbuf = (uint8_t *)kalloc(len ? len : 1);
    if (!kbuf) {
        fs_file_put(file);
        return -ENOMEM;
    }
    sock_peer_t from;
    memset(&from, 0, sizeof(from));
    int trunc = 0;
    int r = sock_recv_kernel(s, file, kbuf, (uint32_t)len, flags,
                             &from, &trunc);
    if (r >= 0) {
        if (r && copy_to_user(buf, kbuf, (uint32_t)r) < 0)
            r = -EFAULT;
        if (r >= 0 && addr && alen) {
            int sr = put_peer_addr_user(s, &from, addr, alen);
            if (sr < 0)
                r = sr;
        }
    }
    kfree(kbuf);
    fs_file_put(file);
    return r;
}

int sock_sys_sendmsg(int fd, const void *user_msg, int flags)
{
    int err;
    open_file_t *file = NULL;
    socket_t *s = sock_from_fd(fd, &file, &err);
    if (!s)
        return err;
    struct msghdr mh;
    if (copy_from_user(&mh, user_msg, sizeof(mh)) < 0) {
        fs_file_put(file);
        return -EFAULT;
    }
    if (mh.msg_iovlen > SOCK_IOV_MAX) {
        fs_file_put(file);
        return -EMSGSIZE;
    }
    struct sock_iovec iov[SOCK_IOV_MAX];
    if (mh.msg_iovlen &&
        copy_from_user(iov, mh.msg_iov,
                       mh.msg_iovlen * sizeof(struct sock_iovec)) < 0) {
        fs_file_put(file);
        return -EFAULT;
    }
    uint32_t total = 0;
    for (uint32_t i = 0; i < mh.msg_iovlen; i++) {
        if (iov[i].iov_len > 65536 - total) {
            fs_file_put(file);
            return -EMSGSIZE;
        }
        total += iov[i].iov_len;
    }
    uint8_t *kbuf = (uint8_t *)kalloc(total ? total : 1);
    if (!kbuf) {
        fs_file_put(file);
        return -ENOMEM;
    }
    uint32_t off = 0;
    for (uint32_t i = 0; i < mh.msg_iovlen; i++) {
        if (iov[i].iov_len &&
            copy_from_user(kbuf + off, iov[i].iov_base, iov[i].iov_len) < 0) {
            kfree(kbuf);
            fs_file_put(file);
            return -EFAULT;
        }
        off += iov[i].iov_len;
    }
    sock_peer_t dst;
    memset(&dst, 0, sizeof(dst));
    int have_dst = 0;
    if (mh.msg_name && s->kind != SOCK_KIND_PACKET &&
        s->kind != SOCK_KIND_NETLINK) {
        int r = copy_sockaddr_any(mh.msg_name, mh.msg_namelen, &dst);
        if (r < 0) {
            kfree(kbuf);
            fs_file_put(file);
            return r;
        }
        have_dst = 1;
    }
    int r = (s->kind == SOCK_KIND_PACKET)
        ? sock_packet_send(s, kbuf, total, mh.msg_name, mh.msg_namelen)
        : sock_send_kernel(s, file, kbuf, total, flags, &dst, have_dst);
    kfree(kbuf);
    fs_file_put(file);
    return r;
}

int sock_sys_recvmsg(int fd, void *user_msg, int flags)
{
    int err;
    open_file_t *file = NULL;
    socket_t *s = sock_from_fd(fd, &file, &err);
    if (!s)
        return err;
    struct msghdr mh;
    if (copy_from_user(&mh, user_msg, sizeof(mh)) < 0) {
        fs_file_put(file);
        return -EFAULT;
    }
    if (mh.msg_iovlen > SOCK_IOV_MAX) {
        fs_file_put(file);
        return -EMSGSIZE;
    }
    struct sock_iovec iov[SOCK_IOV_MAX];
    if (mh.msg_iovlen &&
        copy_from_user(iov, mh.msg_iov,
                       mh.msg_iovlen * sizeof(struct sock_iovec)) < 0) {
        fs_file_put(file);
        return -EFAULT;
    }
    uint32_t total = 0;
    for (uint32_t i = 0; i < mh.msg_iovlen; i++) {
        if (iov[i].iov_len > 65536 - total) {
            fs_file_put(file);
            return -EMSGSIZE;
        }
        total += iov[i].iov_len;
    }
    uint8_t *kbuf = (uint8_t *)kalloc(total ? total : 1);
    if (!kbuf) {
        fs_file_put(file);
        return -ENOMEM;
    }
    sock_peer_t from;
    memset(&from, 0, sizeof(from));
    int trunc = 0;
    int r = sock_recv_kernel(s, file, kbuf, total, flags, &from, &trunc);
    if (r >= 0) {
        uint32_t off = 0;
        for (uint32_t i = 0; i < mh.msg_iovlen && off < (uint32_t)r; i++) {
            uint32_t n = iov[i].iov_len;
            if (n > (uint32_t)r - off)
                n = (uint32_t)r - off;
            if (n && copy_to_user(iov[i].iov_base, kbuf + off, n) < 0) {
                r = -EFAULT;
                break;
            }
            off += n;
        }
        if (r >= 0 && mh.msg_name && mh.msg_namelen) {
            uint8_t abuf[128];
            uint32_t actual = 0;
            fill_peer_addr(s, &from, abuf, mh.msg_namelen, &actual);
            uint32_t n = mh.msg_namelen < actual ? mh.msg_namelen : actual;
            if (n > sizeof(abuf)) n = sizeof(abuf);
            if (n && copy_to_user(mh.msg_name, abuf, n) < 0)
                r = -EFAULT;
            else {
                mh.msg_namelen = actual;
                if (copy_to_user(&((struct msghdr *)user_msg)->msg_namelen,
                                 &mh.msg_namelen, sizeof(mh.msg_namelen)) < 0)
                    r = -EFAULT;
            }
        }
        if (r >= 0) {
            mh.msg_flags = trunc ? MSG_TRUNC : 0;
            mh.msg_controllen = 0;
            if (copy_to_user(user_msg, &mh, sizeof(mh)) < 0)
                r = -EFAULT;
        }
    }
    kfree(kbuf);
    fs_file_put(file);
    return r;
}

struct sock_mmsghdr {
    struct msghdr msg_hdr;
    uint32_t msg_len;
};

int sock_sys_sendmmsg(int fd, void *msgvec, unsigned int vlen, unsigned int flags)
{
    if (!msgvec || !valid_user_pointer(msgvec, vlen * sizeof(struct sock_mmsghdr)))
        return -EFAULT;
    if (vlen > 1024)
        return -EINVAL;
    unsigned int done = 0;
    for (unsigned int i = 0; i < vlen; i++) {
        uint8_t *entry = (uint8_t *)msgvec + i * sizeof(struct sock_mmsghdr);
        int r = sock_sys_sendmsg(fd, entry, (int)flags);
        if (r < 0) {
            if (done == 0)
                return r;
            break;
        }
        uint32_t len = (uint32_t)r;
        if (copy_to_user(entry + sizeof(struct msghdr), &len, sizeof(len)) < 0)
            return done ? (int)done : -EFAULT;
        done++;
    }
    return (int)done;
}

int sock_sys_recvmmsg(int fd, void *msgvec, unsigned int vlen,
                      unsigned int flags, void *timeout)
{
    (void)timeout;               /* accepted; recvmsg blocking gates the call */
    if (!msgvec || !valid_user_pointer(msgvec, vlen * sizeof(struct sock_mmsghdr)))
        return -EFAULT;
    if (vlen > 1024)
        return -EINVAL;
    unsigned int done = 0;
    for (unsigned int i = 0; i < vlen; i++) {
        uint8_t *entry = (uint8_t *)msgvec + i * sizeof(struct sock_mmsghdr);
        int f = (int)flags | (done ? MSG_DONTWAIT : 0);
        int r = sock_sys_recvmsg(fd, entry, f);
        if (r < 0) {
            if (done == 0)
                return r;
            break;
        }
        uint32_t len = (uint32_t)r;
        if (copy_to_user(entry + sizeof(struct msghdr), &len, sizeof(len)) < 0)
            return done ? (int)done : -EFAULT;
        done++;
    }
    return (int)done;
}

int sock_sys_setsockopt(int fd, int level, int optname,
                        const void *optval, uint32_t optlen)
{
    int err;
    socket_t *s = sock_from_fd(fd, NULL, &err);
    if (!s)
        return err;
    int val = 0;
    if (level == SOL_SOCKET) {
        if (optval && optlen >= sizeof(int) &&
            copy_from_user(&val, optval, sizeof(val)) < 0)
            return -EFAULT;
        switch (optname) {
        case SO_REUSEADDR:
        case SO_REUSEPORT:
            s->reuseaddr = val ? 1 : 0;
            return 0;
        case SO_BROADCAST:
            s->broadcast = val ? 1 : 0;
            return 0;
        case SO_ATTACH_FILTER: {
            if (!optval || optlen < sizeof(struct sock_fprog))
                return -EINVAL;
            struct sock_fprog fp;
            if (copy_from_user(&fp, optval, sizeof(fp)) < 0)
                return -EFAULT;
            if (fp.len == 0) {
                if (s->filter_insns) kfree(s->filter_insns);
                s->filter_insns = NULL;
                s->filter_len = 0;
                return 0;
            }
            if (fp.len > 64)
                return -EINVAL;
            struct sock_filter *nf = (struct sock_filter *)kalloc(fp.len * 8);
            if (!nf)
                return -ENOMEM;
            if (copy_from_user(nf, fp.filter, fp.len * 8) < 0) {
                kfree(nf);
                return -EFAULT;
            }
            if (s->filter_insns) kfree(s->filter_insns);
            s->filter_insns = nf;
            s->filter_len = fp.len;
            return 0;
        }
        case SO_DETACH_FILTER:
            if (s->filter_insns) kfree(s->filter_insns);
            s->filter_insns = NULL;
            s->filter_len = 0;
            return 0;
        case SO_RCVBUF:
            if (val < 4096) val = 4096;
            if (val > 65536) val = 65536;
            s->rcvbuf = (uint32_t)val;
            return 0;
        case SO_SNDBUF:
            if (val < 4096) val = 4096;
            if (val > 65536) val = 65536;
            s->sndbuf = (uint32_t)val;
            return 0;
        case SO_KEEPALIVE:
            s->keepalive_on = val ? 1 : 0;
            s->last_activity = net_now_ticks();
            s->keepalive_probes = 0;
            s->keepalive_at = 0;
            return 0;
        case SO_DEBUG:
        case SO_DONTROUTE:
        case SO_OOBINLINE:
        case SO_NO_CHECK:
        case SO_LINGER:
        case SO_RCVTIMEO:
        case SO_SNDTIMEO:
        case SO_BINDTODEVICE:
        case SO_PRIORITY:
            return 0;
        default:
            return -ENOPROTOOPT;
        }
    }
    if (level == IPPROTO_IP) {
        switch (optname) {
        case IP_TOS:
        case IP_TTL:
        case IP_OPTIONS:
        case IP_HDRINCL:
        case IP_MULTICAST_IF:
        case IP_MULTICAST_TTL:
        case IP_MULTICAST_LOOP:
        case IP_ADD_MEMBERSHIP:
        case IP_DROP_MEMBERSHIP:
            return 0;
        default:
            return -ENOPROTOOPT;
        }
    }
    if (level == IPPROTO_TCP) {
        if (optname == TCP_NODELAY && optlen >= sizeof(int) &&
            optval && copy_from_user(&val, optval, sizeof(val)) == 0) {
            s->tcp_nodelay = val ? 1 : 0;
            return 0;
        }
        if ((optname == TCP_KEEPIDLE || optname == TCP_KEEPINTVL ||
             optname == TCP_KEEPCNT) && optlen >= sizeof(int)) {
            if (!optval || copy_from_user(&val, optval, sizeof(val)) < 0)
                return -EFAULT;
            if (val <= 0)
                return -EINVAL;
            if (optname == TCP_KEEPIDLE) s->keepalive_idle = (uint32_t)val;
            else if (optname == TCP_KEEPINTVL) s->keepalive_intvl = (uint32_t)val;
            else s->keepalive_cnt = (uint32_t)val;
            return 0;
        }
        if (optname == 13 && optval && optlen > 1) { /* TCP_CONGESTION */
            char name[16];
            uint32_t n = optlen < sizeof(name) - 1 ? optlen : sizeof(name) - 1;
            if (copy_from_user(name, optval, n) < 0)
                return -EFAULT;
            name[n] = 0;
            if (strncmp(name, "cubic", 5) == 0 ||
                strncmp(name, "bic", 3) == 0) {
                s->cc_algo = 1;
                return 0;
            }
            if (strncmp(name, "reno", 4) == 0) {
                s->cc_algo = 0;
                return 0;
            }
            return -ENOPROTOOPT;
        }
        if (optname == TCP_MAXSEG)
            return 0;
        return -ENOPROTOOPT;
    }
    if (level == IPPROTO_IPV6 || level == IPPROTO_ICMPV6)
        return 0;                 /* hop-limit/interface/filter options */
    if (level == SOL_PACKET) {
        if (optname == PACKET_FANOUT && optlen >= sizeof(int)) {
            int arg;
            if (!optval || copy_from_user(&arg, optval, sizeof(arg)) < 0)
                return -EFAULT;
            s->fanout_id = (uint32_t)(arg & 0xffff);
            s->fanout_mode = (uint32_t)((uint32_t)arg >> 16);
            return 0;
        }
        if (optname == PACKET_VERSION)
            return 0;
        if (optname == PACKET_RX_RING || optname == PACKET_TX_RING) {
            if (s->kind != SOCK_KIND_PACKET || optlen < sizeof(struct tpacket_req))
                return -EINVAL;
            struct tpacket_req r;
            if (copy_from_user(&r, optval, sizeof(r)) < 0)
                return -EFAULT;
            if (!r.tp_block_size || !r.tp_block_nr || !r.tp_frame_size ||
                !r.tp_frame_nr || r.tp_frame_size > r.tp_block_size ||
                r.tp_frame_size < 64)
                return -EINVAL;
            uint32_t total = r.tp_block_size * r.tp_block_nr;
            if (total > (1u << 20) || r.tp_frame_nr > 4096)
                return -EINVAL;
            void *mem = page_alloc(total);
            if (!mem)
                return -ENOMEM;
            memset(mem, 0, total);
            if (s->ring_mem)
                page_free(s->ring_mem);
            s->ring_mem = mem;
            s->ring_phys = VIRT_TO_PHYS(mem);
            s->ring_len = total;
            s->ring_block_size = r.tp_block_size;
            s->ring_block_nr = r.tp_block_nr;
            s->ring_frame_size = r.tp_frame_size;
            s->ring_frame_nr = r.tp_frame_nr;
            s->ring_tx = (optname == PACKET_TX_RING);
            return 0;
        }
        return 0;
    }
    return -ENOPROTOOPT;
}

int sock_sys_getsockopt(int fd, int level, int optname,
                        void *optval, uint32_t *user_len)
{
    int err;
    socket_t *s = sock_from_fd(fd, NULL, &err);
    if (!s)
        return err;
    uint32_t cap;
    if (!user_len || copy_from_user(&cap, user_len, sizeof(cap)) < 0)
        return -EFAULT;
    int val = 0;
    if (level == SOL_SOCKET) {
        switch (optname) {
        case SO_ERROR:
            val = s->error;
            s->error = 0;
            break;
        case SO_TYPE:
            val = s->type;
            break;
        case SO_DOMAIN:
            val = s->domain;
            break;
        case SO_PROTOCOL:
            val = s->protocol;
            break;
        case SO_REUSEADDR:
        case SO_REUSEPORT:
            val = s->reuseaddr;
            break;
        case SO_BROADCAST:
            val = s->broadcast;
            break;
        case SO_RCVBUF:
            val = (int)s->rcvbuf;
            break;
        case SO_SNDBUF:
            val = (int)s->sndbuf;
            break;
        case SO_KEEPALIVE:
        case SO_DEBUG:
        case SO_DONTROUTE:
        case SO_OOBINLINE:
            val = 0;
            break;
        default:
            return -ENOPROTOOPT;
        }
        uint32_t n = cap < sizeof(val) ? cap : sizeof(val);
        if (n && optval && copy_to_user(optval, &val, n) < 0)
            return -EFAULT;
        uint32_t actual = sizeof(val);
        if (copy_to_user(user_len, &actual, sizeof(actual)) < 0)
            return -EFAULT;
        return 0;
    }
    if (level == IPPROTO_IP) {
        if (optname == IP_TTL) val = 64;
        else if (optname == IP_TOS) val = 0;
        else return -ENOPROTOOPT;
        uint32_t n = cap < sizeof(val) ? cap : sizeof(val);
        if (n && optval && copy_to_user(optval, &val, n) < 0)
            return -EFAULT;
        uint32_t actual = sizeof(val);
        if (copy_to_user(user_len, &actual, sizeof(actual)) < 0)
            return -EFAULT;
        return 0;
    }
    if (level == IPPROTO_TCP && optname == TCP_NODELAY) {
        val = s->tcp_nodelay;
        uint32_t n = cap < sizeof(val) ? cap : sizeof(val);
        if (n && optval && copy_to_user(optval, &val, n) < 0)
            return -EFAULT;
        uint32_t actual = sizeof(val);
        if (copy_to_user(user_len, &actual, sizeof(actual)) < 0)
            return -EFAULT;
        return 0;
    }
    return -ENOPROTOOPT;
}

int sock_sys_shutdown(int fd, int how)
{
    int err;
    socket_t *s = sock_from_fd(fd, NULL, &err);
    if (!s)
        return err;
    if (how < SHUT_RD || how > SHUT_RDWR)
        return -EINVAL;
    if (s->kind == SOCK_KIND_TCP) {
        tcp_shutdown_socket(s, how);
        return 0;
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* socketcall                                                                 */
/* ------------------------------------------------------------------------- */

int sock_sys_socketcall(int call, uint32_t *user_args)
{
    uint32_t a[6];
    if (!user_args || !valid_user_pointer(user_args, sizeof(a)))
        return -EFAULT;
    if (copy_from_user(a, user_args, sizeof(a)) < 0)
        return -EFAULT;

    switch (call) {
    case SC_SOCKET:
        return sock_sys_socket((int)a[0], (int)a[1], (int)a[2]);
    case SC_BIND:
        return sock_sys_bind((int)a[0], (const void *)a[1], a[2]);
    case SC_CONNECT:
        return sock_sys_connect((int)a[0], (const void *)a[1], a[2]);
    case SC_LISTEN:
        return sock_sys_listen((int)a[0], (int)a[1]);
    case SC_ACCEPT:
        return sock_sys_accept4((int)a[0], (void *)a[1],
                                (uint32_t *)a[2], 0);
    case SC_ACCEPT4:
        return sock_sys_accept4((int)a[0], (void *)a[1],
                                (uint32_t *)a[2], (int)a[3]);
    case SC_GETSOCKNAME:
        return sock_sys_getsockname((int)a[0], (void *)a[1],
                                    (uint32_t *)a[2]);
    case SC_GETPEERNAME:
        return sock_sys_getpeername((int)a[0], (void *)a[1],
                                    (uint32_t *)a[2]);
    case SC_SOCKETPAIR:
        return sock_sys_socketpair((int)a[0], (int)a[1], (int)a[2],
                                   (int *)a[3]);
    case SC_SEND:
        return sock_sys_sendto((int)a[0], (const void *)a[1], a[2],
                               (int)a[3], NULL, 0);
    case SC_RECV:
        return sock_sys_recvfrom((int)a[0], (void *)a[1], a[2],
                                 (int)a[3], NULL, NULL);
    case SC_SENDTO:
        return sock_sys_sendto((int)a[0], (const void *)a[1], a[2],
                               (int)a[3], (const void *)a[4], a[5]);
    case SC_RECVFROM:
        return sock_sys_recvfrom((int)a[0], (void *)a[1], a[2],
                                 (int)a[3], (void *)a[4],
                                 (uint32_t *)a[5]);
    case SC_SHUTDOWN:
        return sock_sys_shutdown((int)a[0], (int)a[1]);
    case SC_SETSOCKOPT:
        return sock_sys_setsockopt((int)a[0], (int)a[1], (int)a[2],
                                   (const void *)a[3], a[4]);
    case SC_GETSOCKOPT:
        return sock_sys_getsockopt((int)a[0], (int)a[1], (int)a[2],
                                   (void *)a[3], (uint32_t *)a[4]);
    case SC_SENDMSG:
        return sock_sys_sendmsg((int)a[0], (const void *)a[1], (int)a[2]);
    case SC_RECVMSG:
        return sock_sys_recvmsg((int)a[0], (void *)a[1], (int)a[2]);
    case SC_RECVMMSG:
        return sock_sys_recvmmsg((int)a[0], (void *)a[1], a[2],
                                  a[3], (void *)a[4]);
    case SC_SENDMMSG:
        return sock_sys_sendmmsg((int)a[0], (void *)a[1], a[2], a[3]);
    default:
        return -EINVAL;
    }
}

/* ------------------------------------------------------------------------- */
/* Linux-compatible network ioctl subset                                      */
/* ------------------------------------------------------------------------- */

static void fill_sockaddr(struct sockaddr *sa, const uint8_t ip[4])
{
    memset(sa, 0, sizeof(*sa));
    sa->sa_family = AF_INET;
    net_wr16((uint8_t *)&sa->sa_data[0], 0);
    memcpy(&sa->sa_data[2], ip, 4);
}

static int iface_find_by_name(const char *name)
{
    for (int i = 0; i < net_iface_count(); i++) {
        net_iface_t *iface = net_get_iface(i);
        if (iface && strncmp(iface->name, name, 16) == 0)
            return i;
    }
    return -1;
}

static int copy_ifreq_get(void *user, struct ifreq *ifr)
{
    if (!user || copy_from_user(ifr, user, sizeof(*ifr)) < 0)
        return -EFAULT;
    ifr->ifr_name[15] = '\0';
    return 0;
}

static int put_ifreq(void *user, const struct ifreq *ifr)
{
    return copy_to_user(user, ifr, sizeof(*ifr)) < 0 ? -EFAULT : 0;
}

int sock_ioctl(void *sock, uint32_t cmd, uint32_t arg)
{
    socket_t *s = (socket_t *)sock;
    (void)s;

    if (cmd == SIOCGIFCONF) {
        struct ifconf ifc;
        if (!arg || copy_from_user(&ifc, (void *)arg, sizeof(ifc)) < 0)
            return -EFAULT;
        char *buf = (char *)ifc.ifc_ifcu.ifcu_buf;
        int used = 0;
        for (int i = 0; i < net_iface_count(); i++) {
            net_iface_t *iface = net_get_iface(i);
            if (!iface || !(iface->flags & NET_IF_UP))
                continue;
            if (ifc.ifc_len - used < (int)sizeof(struct ifreq))
                break;
            if (buf) {
                struct ifreq ifr;
                memset(&ifr, 0, sizeof(ifr));
                strncpy(ifr.ifr_name, iface->name, 15);
                fill_sockaddr(&ifr.ifr_ifru.ifru_addr, iface->ip);
                if (copy_to_user(buf + used, &ifr, sizeof(ifr)) < 0)
                    return -EFAULT;
            }
            used += sizeof(struct ifreq);
        }
        ifc.ifc_len = used;
        if (copy_to_user((void *)arg, &ifc, sizeof(ifc)) < 0)
            return -EFAULT;
        return 0;
    }

    switch (cmd) {
    case SIOCGIFINDEX:
    case SIOCGIFHWADDR:
    case SIOCGIFADDR:
    case SIOCGIFNETMASK:
    case SIOCGIFBRDADDR:
    case SIOCGIFDSTADDR:
    case SIOCGIFFLAGS:
    case SIOCGIFMTU:
    case SIOCGIFTXQLEN:
    case SIOCSIFTXQLEN:
    case SIOCSIFADDR:
    case SIOCSIFNETMASK:
    case SIOCSIFFLAGS:
    case SIOCSIFMTU:
        break;
    default:
        return -ENOTTY;
    }

    struct ifreq ifr;
    int r = copy_ifreq_get((void *)arg, &ifr);
    if (r < 0)
        return r;
    int idx = iface_find_by_name(ifr.ifr_name);
    if (idx < 0)
        return -ENODEV;
    net_iface_t *iface = net_get_iface(idx);

    switch (cmd) {
    case SIOCGIFINDEX:
        ifr.ifr_ifru.ifru_ivalue = idx + 1;
        break;
    case SIOCGIFHWADDR:
        memset(&ifr.ifr_ifru.ifru_hwaddr, 0, sizeof(struct sockaddr));
        ifr.ifr_ifru.ifru_hwaddr.sa_family =
            iface->type == NET_IFACE_LOOPBACK ? 772 : 1;
        memcpy(ifr.ifr_ifru.ifru_hwaddr.sa_data, iface->mac, 6);
        break;
    case SIOCGIFADDR:
        fill_sockaddr(&ifr.ifr_ifru.ifru_addr, iface->ip);
        break;
    case SIOCGIFNETMASK:
        fill_sockaddr(&ifr.ifr_ifru.ifru_netmask, iface->netmask);
        break;
    case SIOCGIFBRDADDR: {
        uint8_t b[4];
        for (int i = 0; i < 4; i++)
            b[i] = (uint8_t)(iface->ip[i] | (uint8_t)~iface->netmask[i]);
        fill_sockaddr(&ifr.ifr_ifru.ifru_broadaddr, b);
        break;
    }
    case SIOCGIFDSTADDR:
        fill_sockaddr(&ifr.ifr_ifru.ifru_dstaddr, iface->gw);
        break;
    case SIOCGIFFLAGS:
        ifr.ifr_ifru.ifru_flags = (short)(
            ((iface->flags & NET_IF_UP) ? IFF_UP | IFF_RUNNING : 0) |
            IFF_BROADCAST | IFF_MULTICAST |
            ((iface->type == NET_IFACE_LOOPBACK) ? IFF_LOOPBACK : 0));
        break;
    case SIOCGIFMTU:
        ifr.ifr_ifru.ifru_mtu = (int)iface->mtu;
        break;
    case SIOCGIFTXQLEN:
        ifr.ifr_ifru.ifru_ivalue = 1000;
        break;
    case SIOCSIFTXQLEN:
        if (current->euid != 0) return -EPERM;
        break;
    case SIOCSIFADDR: {
        if (current->euid != 0) return -EPERM;
        struct sockaddr *sa = &ifr.ifr_ifru.ifru_addr;
        if (sa->sa_family != AF_INET) return -EAFNOSUPPORT;
        memcpy(iface->ip, &sa->sa_data[2], 4);
        break;
    }
    case SIOCSIFNETMASK: {
        if (current->euid != 0) return -EPERM;
        struct sockaddr *sa = &ifr.ifr_ifru.ifru_netmask;
        if (sa->sa_family != AF_INET) return -EAFNOSUPPORT;
        memcpy(iface->netmask, &sa->sa_data[2], 4);
        break;
    }
    case SIOCSIFFLAGS:
        if (current->euid != 0) return -EPERM;
        if (ifr.ifr_ifru.ifru_flags & IFF_UP)
            iface->flags |= NET_IF_UP;
        else
            iface->flags &= ~NET_IF_UP;
        break;
    case SIOCSIFMTU:
        if (current->euid != 0) return -EPERM;
        if (ifr.ifr_ifru.ifru_mtu < 68 ||
            ifr.ifr_ifru.ifru_mtu > NET_MAX_FRAME)
            return -EINVAL;
        iface->mtu = (uint32_t)ifr.ifr_ifru.ifru_mtu;
        break;
    default:
        return -ENOTTY;
    }
    return put_ifreq((void *)arg, &ifr);
}
