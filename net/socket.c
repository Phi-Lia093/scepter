/* ============================================================================
 * Scepter Kernel - Linux-compatible socket layer
 *
 * Implements AF_INET SOCK_STREAM (TCP), SOCK_DGRAM/UDP, and raw ICMP sockets,
 * the Linux i386 socketcall and direct socket syscalls, basic network ioctls,
 * and the bridge from socket descriptors to the VFS open-file table.
 * ========================================================================= */

#include "net/net.h"
#include "net/socket.h"
#include "fs/fs.h"
#include "mm/slab.h"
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

typedef struct {
    uint8_t ip[4];
    uint16_t port;
} sock_peer_t;

static socket_t g_sockets[SOCK_MAX];
static uint16_t g_next_port = 40000;
static uint32_t g_socket_serial;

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
    if (s->rx_buf)
        kfree(s->rx_buf);
    if (s->tx_buf)
        kfree(s->tx_buf);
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
    if (domain != AF_INET) {
        if (err_out) *err_out = -EAFNOSUPPORT;
        return NULL;
    }
    if (base == SOCK_STREAM && (protocol == 0 || protocol == IPPROTO_TCP)) {
        kind = SOCK_KIND_TCP;
        protocol = IPPROTO_TCP;
    } else if (base == SOCK_DGRAM &&
               (protocol == 0 || protocol == IPPROTO_UDP)) {
        kind = SOCK_KIND_UDP;
        protocol = IPPROTO_UDP;
    } else if (base == SOCK_RAW && protocol == IPPROTO_ICMP) {
        kind = SOCK_KIND_RAW_ICMP;
    } else {
        if (err_out) *err_out = -EPROTONOSUPPORT;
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
        s->rcvbuf = (kind == SOCK_KIND_TCP) ? SOCK_TCP_RX_BUF : 65536;
        s->sndbuf = (kind == SOCK_KIND_TCP) ? SOCK_TCP_TX_BUF : 65536;
        if (kind == SOCK_KIND_TCP) {
            s->rx_buf = (uint8_t *)kalloc(SOCK_TCP_RX_BUF);
            s->tx_buf = (uint8_t *)kalloc(SOCK_TCP_TX_BUF);
            if (!s->rx_buf || !s->tx_buf) {
                if (s->rx_buf) kfree(s->rx_buf);
                if (s->tx_buf) kfree(s->tx_buf);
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
        memcpy(from->ip, d->src_ip, 4);
        from->port = d->src_port;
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

    if (s->kind == SOCK_KIND_UDP || s->kind == SOCK_KIND_RAW_ICMP)
        return sock_dequeue_dgram(s, buf, (uint32_t)count, flags, NULL);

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
    if (s->kind == SOCK_KIND_TCP)
        return sock_send_tcp_block(s, NULL, (const uint8_t *)buf,
                                   (uint32_t)count, flags);
    if (s->kind == SOCK_KIND_UDP) {
        if (!s->connected)
            return -EDESTADDRREQ;
        return sock_udp_sendto(s, buf, (uint32_t)count,
                               s->remote_ip, s->remote_port, flags, NULL);
    }
    if (s->kind == SOCK_KIND_RAW_ICMP) {
        if (!s->connected)
            return -EDESTADDRREQ;
        sock_peer_t dst;
        memcpy(dst.ip, s->remote_ip, 4);
        dst.port = 0;
        return sock_send_kernel(s, NULL, (const uint8_t *)buf,
                                (uint32_t)count, flags, &dst, 1);
    }
    return -EOPNOTSUPP;
}

void sock_raw_deliver(net_iface_t *iface, const uint8_t src_ip[4],
                      const uint8_t dst_ip[4], const uint8_t *ip_packet,
                      uint32_t ip_len, uint8_t protocol)
{
    (void)iface;
    (void)dst_ip;
    if (protocol != IPPROTO_ICMP || ip_len > SOCK_DGRAM_MAX)
        return;
    for (int i = 0; i < SOCK_MAX; i++) {
        socket_t *s = &g_sockets[i];
        if (!s->used || s->kind != SOCK_KIND_RAW_ICMP ||
            s->protocol != protocol)
            continue;
        if (s->connected && memcmp(s->remote_ip, src_ip, 4) != 0)
            continue;
        if (s->rxq_count >= SOCK_RAW_Q)
            continue;
        sock_dgram_t *d = &s->rxq[s->rxq_tail];
        memcpy(d->src_ip, src_ip, 4);
        d->src_port = 0;
        d->len = (uint16_t)ip_len;
        memcpy(d->data, ip_packet, ip_len);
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
        if (!s->used || s->kind != SOCK_KIND_UDP)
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
    out->port = net_rd16((const uint8_t *)&a.sin_port);
    memcpy(out->ip, a.sin_addr, 4);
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
    if (s->kind == SOCK_KIND_RAW_ICMP && current->euid != 0) {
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

int sock_sys_bind(int fd, const void *addr, uint32_t len)
{
    int err;
    open_file_t *file = NULL;
    socket_t *s = sock_from_fd(fd, &file, &err);
    if (!s)
        return err;
    int r;
    if (s->kind == SOCK_KIND_RAW_ICMP) {
        r = 0;
    } else {
        sock_peer_t a;
        r = copy_sockaddr_in(addr, len, &a);
        if (r == 0) {
            if (s->bound) {
                r = -EINVAL;
            } else if (a.port && port_in_use(s, a.port, s->kind)) {
                r = -EADDRINUSE;
            } else {
                memcpy(s->local_ip, a.ip, 4);
                s->local_port = a.port;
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
    sock_peer_t dst;
    int r = copy_sockaddr_in(addr, len, &dst);
    if (r < 0) {
        fs_file_put(file);
        return r;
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
    if (s->kind == SOCK_KIND_RAW_ICMP) {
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
    if (net_route(dst.ip, &iface) < 0) {
        fs_file_put(file);
        return -ENETUNREACH;
    }
    if (!s->local_port)
        s->local_port = alloc_local_port(s, SOCK_KIND_TCP);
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
    if (s->kind != SOCK_KIND_TCP || s->tcp_state != TCP_LISTEN) {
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
        int r = put_sockaddr_in(addr, len, child->remote_ip,
                                child->remote_port);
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
    return put_sockaddr_in(addr, len, s->remote_ip, s->remote_port);
}

/* ------------------------------------------------------------------------- */
/* Send/receive helpers                                                       */
/* ------------------------------------------------------------------------- */

static int sock_send_kernel(socket_t *s, open_file_t *file,
                            const uint8_t *buf, uint32_t len, int flags,
                            const sock_peer_t *dst, int have_dst)
{
    if (s->kind == SOCK_KIND_TCP) {
        if (!s->connected)
            return -ENOTCONN;
        return sock_send_tcp_block(s, file, buf, len, flags);
    }
    if (s->kind == SOCK_KIND_UDP) {
        sock_peer_t to;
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
    if (s->kind == SOCK_KIND_RAW_ICMP) {
        sock_peer_t to;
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
    if (s->kind == SOCK_KIND_UDP || s->kind == SOCK_KIND_RAW_ICMP) {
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
    if (addr) {
        int r = copy_sockaddr_in(addr, alen, &dst);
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
    int r = sock_send_kernel(s, file, kbuf, (uint32_t)len, flags,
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
            int sr = put_sockaddr_in(addr, alen, from.ip, from.port);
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
    if (mh.msg_name) {
        int r = copy_sockaddr_in(mh.msg_name, mh.msg_namelen, &dst);
        if (r < 0) {
            kfree(kbuf);
            fs_file_put(file);
            return r;
        }
        have_dst = 1;
    }
    int r = sock_send_kernel(s, file, kbuf, total, flags, &dst, have_dst);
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
            struct sockaddr_in_k a;
            memset(&a, 0, sizeof(a));
            a.sin_family = AF_INET;
            net_wr16((uint8_t *)&a.sin_port, from.port);
            memcpy(a.sin_addr, from.ip, 4);
            uint32_t cap = mh.msg_namelen;
            uint32_t n = cap < sizeof(a) ? cap : sizeof(a);
            if (n && copy_to_user(mh.msg_name, &a, n) < 0)
                r = -EFAULT;
            else {
                mh.msg_namelen = sizeof(a);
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
        if (optname == TCP_MAXSEG || optname == TCP_KEEPIDLE ||
            optname == TCP_KEEPINTVL || optname == TCP_KEEPCNT)
            return 0;
        return -ENOPROTOOPT;
    }
    if (level == SOL_PACKET)
        return 0;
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
        return -EOPNOTSUPP;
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
    case SC_SENDMMSG:
        return -ENOSYS;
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
