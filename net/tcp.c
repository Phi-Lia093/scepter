/* ============================================================================
 * Scepter Kernel - TCP (RFC 793 subset)
 *
 * Client/server state machine with in-order receive, receive/transmit windows,
 * ACK handling, RST, FIN and timer-based retransmission.  The implementation
 * is single-CPU with fixed per-socket buffers, and includes out-of-order
 * reassembly, SACK-permitted/SACK emission, window scaling, MSS negotiation and
 * a NewReno-style congestion window.
 * ========================================================================= */

#include "net/net.h"
#include "net/socket.h"
#include "lib/string.h"
#include "errno.h"

#define TCP_FIN 0x01
#define TCP_SYN 0x02
#define TCP_RST 0x04
#define TCP_PSH 0x08
#define TCP_ACK 0x10

extern void vfs_poll_wakeup(void);

static int seq_lt(uint32_t a, uint32_t b) { return (int32_t)(a - b) < 0; }
static int seq_le(uint32_t a, uint32_t b) { return (int32_t)(a - b) <= 0; }
static int seq_gt(uint32_t a, uint32_t b) { return (int32_t)(a - b) > 0; }

static uint32_t tcp_rto(uint32_t retry)
{
    uint32_t shift = retry > 4 ? 4 : retry;
    return SOCK_TCP_RTO_TICKS << shift;
}

static uint32_t tcp_rx_space(const socket_t *s)
{
    return (s->rx_len < SOCK_TCP_RX_BUF) ? SOCK_TCP_RX_BUF - s->rx_len : 0;
}

static uint32_t tcp_next_iss(const socket_t *s)
{
    uint32_t v = net_now_ticks() * 2654435761u;
    v ^= ((uint32_t)s->local_port << 16) | s->remote_port;
    if (s->domain == AF_INET6) {
        for (int i = 0; i < 16; i++)
            v = (v * 33u) ^ s->remote_ip6[i];
    } else {
        v ^= ((uint32_t)s->remote_ip[0] << 24) |
             ((uint32_t)s->remote_ip[1] << 16) |
             ((uint32_t)s->remote_ip[2] << 8) | s->remote_ip[3];
    }
    v ^= 0x5bd1e995u;
    return v ? v : 1;
}

static uint32_t tcp_effective_mss(const socket_t *s)
{
    uint32_t m = s->mss_peer ? s->mss_peer : SOCK_TCP_MSS;
    if (m < 536)
        m = 536;
    if (m > SOCK_TCP_MSS)
        m = SOCK_TCP_MSS;
    return m;
}

static void tcp_parse_options(socket_t *s, const uint8_t *opts, uint32_t len)
{
    uint32_t i = 0;
    while (i < len) {
        uint8_t kind = opts[i];
        if (kind == 0)
            break;
        if (kind == 1) {
            i++;
            continue;
        }
        if (i + 1 >= len)
            break;
        uint8_t olen = opts[i + 1];
        if (olen < 2 || i + olen > len)
            break;
        if (kind == 2 && olen == 4) {
            uint16_t m = net_rd16(opts + i + 2);
            if (m >= 536 && m <= SOCK_TCP_MSS)
                s->mss_peer = m;
        } else if (kind == 3 && olen == 3) {
            uint8_t shift = opts[i + 2];
            if (shift > 14)
                shift = 14;
            s->snd_wscale = shift;
        } else if (kind == 4 && olen == 2) {
            s->sack_ok = 1;
        }
        i += olen;
    }
}

static void tcp_ooo_shift(socket_t *s, uint32_t n)
{
    if (n >= SOCK_TCP_RX_BUF) {
        memset(s->ooo_buf, 0, SOCK_TCP_RX_BUF);
        memset(s->ooo_valid, 0, SOCK_TCP_RX_BUF);
        return;
    }
    memmove(s->ooo_buf, s->ooo_buf + n, SOCK_TCP_RX_BUF - n);
    memset(s->ooo_buf + SOCK_TCP_RX_BUF - n, 0, n);
    memmove(s->ooo_valid, s->ooo_valid + n, SOCK_TCP_RX_BUF - n);
    memset(s->ooo_valid + SOCK_TCP_RX_BUF - n, 0, n);
}

static void tcp_ooo_drain(socket_t *s)
{
    for (;;) {
        uint32_t space = tcp_rx_space(s);
        if (!space || !s->ooo_valid[0])
            break;
        uint32_t run = 0;
        while (run < space && s->ooo_valid[run])
            run++;
        if (!run)
            break;
        for (uint32_t i = 0; i < run; i++) {
            s->rx_buf[s->rx_tail] = s->ooo_buf[i];
            s->rx_tail = (s->rx_tail + 1) % SOCK_TCP_RX_BUF;
        }
        s->rx_len += run;
        s->rcv_nxt += run;
        tcp_ooo_shift(s, run);
    }
}

static void tcp_ooo_store(socket_t *s, uint32_t seq,
                          const uint8_t *data, uint32_t len)
{
    if (seq_lt(seq, s->rcv_nxt)) {
        uint32_t skip = s->rcv_nxt - seq;
        if (skip >= len)
            return;
        seq += skip;
        data += skip;
        len -= skip;
    }
    uint32_t off = seq - s->rcv_nxt;
    if (off >= SOCK_TCP_RX_BUF)
        return;
    if (len > SOCK_TCP_RX_BUF - off)
        len = SOCK_TCP_RX_BUF - off;
    if (!len)
        return;
    memcpy(s->ooo_buf + off, data, len);
    memset(s->ooo_valid + off, 1, len);
    tcp_ooo_drain(s);
}

static int tcp_send_segment(socket_t *s, uint8_t flags, uint32_t seq,
                            uint32_t ack, const uint8_t *data, uint32_t len)
{
    if (!s || !s->iface)
        return -ENETUNREACH;
    uint32_t hlen = 20;
    uint8_t options[20];
    memset(options, 0, sizeof(options));
    uint32_t olen = 0;
    if (flags & TCP_SYN) {
        options[0] = 2; options[1] = 4;
        net_wr16(options + 2, SOCK_TCP_MSS);
        options[4] = 4; options[5] = 2;       /* SACK permitted */
        options[6] = 1;                       /* NOP */
        options[7] = 3; options[8] = 3; options[9] = s->rcv_wscale;
        options[10] = 1; options[11] = 1;     /* pad to 12 */
        olen = 12;
    } else if (s->sack_ok && (flags & TCP_ACK) && len == 0) {
        int start = -1, end = -1;
        for (uint32_t i = 1; i < SOCK_TCP_RX_BUF; i++)
            if (s->ooo_valid[i]) { start = (int)i; break; }
        if (start >= 0) {
            end = start;
            while (end < SOCK_TCP_RX_BUF && s->ooo_valid[end])
                end++;
            options[0] = 1; options[1] = 1;
            options[2] = 5; options[3] = 10;  /* one SACK block */
            net_wr32(options + 4, s->rcv_nxt + (uint32_t)start);
            net_wr32(options + 8, s->rcv_nxt + (uint32_t)end);
            olen = 12;
        }
    }
    hlen = 20 + olen;
    uint32_t mss = tcp_effective_mss(s);
    if (len > mss)
        return -EMSGSIZE;
    uint8_t seg[40 + SOCK_TCP_MSS];
    memset(seg, 0, hlen);
    net_wr16(seg + 0, s->local_port);
    net_wr16(seg + 2, s->remote_port);
    net_wr32(seg + 4, seq);
    net_wr32(seg + 8, ack);
    seg[12] = (uint8_t)((hlen / 4) << 4);
    seg[13] = flags;
    uint32_t win = tcp_rx_space(s);
    if (flags & TCP_SYN) {
        if (win > 65535) win = 65535;
    } else {
        win >>= s->rcv_wscale;
        if (win > 65535) win = 65535;
    }
    net_wr16(seg + 14, (uint16_t)win);
    net_wr16(seg + 16, 0);
    net_wr16(seg + 18, 0);
    if (olen)
        memcpy(seg + 20, options, olen);
    if (len)
        memcpy(seg + hlen, data, len);
    if (s->domain == AF_INET6) {
        net_wr16(seg + 16, net_checksum_pseudo6(s->local_ip6, s->remote_ip6,
                                                IPPROTO_TCP, seg, hlen + len));
        return net_ipv6_send_on(s->iface, s->local_ip6, s->remote_ip6,
                                IPPROTO_TCP, seg, hlen + len);
    }
    net_wr16(seg + 16, net_checksum_pseudo(s->local_ip, s->remote_ip,
                                           IPPROTO_TCP, seg, hlen + len));
    return net_ipv4_send_on(s->iface, s->local_ip, s->remote_ip,
                            IPPROTO_TCP, seg, hlen + len);
}

static void tcp_wake(void)
{
    extern wait_queue_head_t select_wq;
    wake_up(&select_wq);
    vfs_poll_wakeup();
}


static void tcp_enqueue_accept(socket_t *listener, socket_t *child)
{
    if (listener->accept_count >= listener->backlog) {
        child->tcp_state = TCP_CLOSED;
        child->orphaned = 1;
        child->error = ECONNABORTED;
        return;
    }
    child->parent = listener;
    listener->accept_q[listener->accept_tail] = child;
    listener->accept_tail = (listener->accept_tail + 1) % SOCK_TCP_BACKLOG;
    listener->accept_count++;
    tcp_wake();
}

static void tcp_output(socket_t *s)
{
    if (!s || s->tcp_state == TCP_CLOSED || s->tcp_state == TCP_LISTEN ||
        s->tcp_state == TCP_SYN_SENT || s->tcp_state == TCP_SYN_RCVD ||
        s->tcp_state == TCP_TIME_WAIT)
        return;
    uint32_t unacked = s->snd_nxt - s->snd_una;
    uint32_t mss = tcp_effective_mss(s);
    if (!s->snd_cwnd)
        s->snd_cwnd = 4 * mss;
    uint32_t win = s->snd_wnd ? s->snd_wnd : 1;
    if (win > s->snd_cwnd)
        win = s->snd_cwnd;
    if (win < 1)
        win = 1;
    int sent = 0;
    while (unacked < s->tx_len && unacked < win) {
        uint32_t n = s->tx_len - unacked;
        if (n > mss)
            n = mss;
        if (n > win - unacked)
            n = win - unacked;
        if (tcp_send_segment(s, TCP_ACK | TCP_PSH, s->snd_nxt, s->rcv_nxt,
                             s->tx_buf + unacked, n) < 0)
            break;
        s->snd_nxt += n;
        unacked += n;
        sent = 1;
    }
    if (s->fin_queued && !s->fin_sent && unacked >= s->tx_len) {
        if (tcp_send_segment(s, TCP_FIN | TCP_ACK, s->snd_nxt, s->rcv_nxt,
                             NULL, 0) == 0) {
            s->snd_nxt++;
            s->fin_sent = 1;
            sent = 1;
        }
    }
    if (sent) {
        s->retrans_at = net_now_ticks() + tcp_rto((uint32_t)s->retrans_count);
    } else if (unacked < s->tx_len && s->retrans_at == 0) {
        /* Zero-window probe / blocked sender: retry from the timer. */
        s->retrans_at = net_now_ticks() + tcp_rto((uint32_t)s->retrans_count);
    }
}

int tcp_connect_start(socket_t *s)
{
    if (!s || !s->iface)
        return -ENETUNREACH;
    s->iss = tcp_next_iss(s);
    s->snd_una = s->iss;
    s->snd_nxt = s->iss + 1;
    s->snd_wnd = 0;
    s->fin_queued = 0;
    s->fin_sent = 0;
    s->retrans_count = 0;
    s->snd_wscale = 0;
    s->sack_ok = 0;
    s->mss_peer = SOCK_TCP_MSS;
    s->snd_cwnd = 4 * SOCK_TCP_MSS;
    s->snd_ssthresh = 65535;
    s->dup_acks = 0;
    s->retrans_at = net_now_ticks() + SOCK_TCP_RTO_TICKS;
    s->tcp_state = TCP_SYN_SENT;
    if (tcp_send_segment(s, TCP_SYN, s->iss, 0, NULL, 0) < 0) {
        s->tcp_state = TCP_CLOSED;
        s->error = ENETUNREACH;
        return -ENETUNREACH;
    }
    return 0;
}

void tcp_listen_socket(socket_t *s, int backlog)
{
    if (!s)
        return;
    if (backlog <= 0)
        backlog = 1;
    if (backlog > SOCK_TCP_BACKLOG)
        backlog = SOCK_TCP_BACKLOG;
    s->backlog = backlog;
    s->tcp_state = TCP_LISTEN;
}

int tcp_send_data(socket_t *s, const void *data, uint32_t len)
{
    if (!s || !data || len == 0)
        return 0;
    if (s->tcp_state != TCP_ESTABLISHED && s->tcp_state != TCP_CLOSE_WAIT)
        return s->error ? -s->error : -EPIPE;
    if (s->shut_wr || s->fin_queued)
        return -EPIPE;
    uint32_t space = SOCK_TCP_TX_BUF - s->tx_len;
    if (!space)
        return 0;
    uint32_t n = len < space ? len : space;
    memcpy(s->tx_buf + s->tx_len, data, n);
    s->tx_len += n;
    tcp_output(s);
    return (int)n;
}

uint32_t tcp_recv_data(socket_t *s, void *buf, uint32_t len)
{
    if (!s || !buf)
        return 0;
    uint32_t n = len < s->rx_len ? len : s->rx_len;
    uint8_t *out = (uint8_t *)buf;
    for (uint32_t i = 0; i < n; i++) {
        out[i] = s->rx_buf[s->rx_head];
        s->rx_head = (s->rx_head + 1) % SOCK_TCP_RX_BUF;
    }
    s->rx_len -= n;
    tcp_ooo_drain(s);
    /* Opening receive-window space after the user reads must produce an ACK;
     * otherwise a peer that filled our 32 KiB window waits forever. */
    if (s->tcp_state == TCP_ESTABLISHED || s->tcp_state == TCP_CLOSE_WAIT ||
        s->tcp_state == TCP_FIN_WAIT_1 || s->tcp_state == TCP_FIN_WAIT_2)
        tcp_send_segment(s, TCP_ACK, s->snd_nxt, s->rcv_nxt, NULL, 0);
    return n;
}

void tcp_close_socket(socket_t *s)
{
    if (!s)
        return;
    switch (s->tcp_state) {
    case TCP_CLOSED:
    case TCP_LISTEN:
        s->tcp_state = TCP_CLOSED;
        break;
    case TCP_ESTABLISHED:
        s->fin_queued = 1;
        s->tcp_state = TCP_FIN_WAIT_1;
        tcp_output(s);
        break;
    case TCP_CLOSE_WAIT:
        s->fin_queued = 1;
        s->tcp_state = TCP_LAST_ACK;
        tcp_output(s);
        break;
    default:
        break;
    }
}

void tcp_shutdown_socket(socket_t *s, int how)
{
    if (!s)
        return;
    if (how == SHUT_RD || how == SHUT_RDWR) {
        s->shut_rd = 1;
        s->rx_eof = 1;
        tcp_wake();
    }
    if (how == SHUT_WR || how == SHUT_RDWR) {
        s->shut_wr = 1;
        if (s->tcp_state == TCP_ESTABLISHED) {
            s->fin_queued = 1;
            s->tcp_state = TCP_FIN_WAIT_1;
            tcp_output(s);
        } else if (s->tcp_state == TCP_CLOSE_WAIT) {
            s->fin_queued = 1;
            s->tcp_state = TCP_LAST_ACK;
            tcp_output(s);
        }
    }
}

static void tcp_abort(socket_t *s, int err)
{
    s->error = err;
    s->tcp_state = TCP_CLOSED;
    s->rx_eof = 1;
    tcp_wake();
}

static void tcp_rx_syn(socket_t *listener, net_iface_t *iface, int domain,
                       const uint8_t *src_addr, const uint8_t *dst_addr,
                       uint16_t src_port, uint16_t dst_port, uint32_t seq,
                       uint16_t win, const uint8_t *opts, uint32_t optlen)
{
    if (listener->accept_count >= listener->backlog)
        return;
    int err = 0;
    socket_t *child = sock_alloc(domain, SOCK_STREAM, 0, &err);
    if (!child)
        return;
    child->iface = iface;
    if (domain == AF_INET6) {
        memcpy(child->local_ip6, dst_addr, 16);
        memcpy(child->remote_ip6, src_addr, 16);
    } else {
        memcpy(child->local_ip, iface->ip, 4);
        memcpy(child->remote_ip, src_addr, 4);
    }
    child->local_port = dst_port;
    child->remote_port = src_port;
    child->bound = 1;
    child->connected = 1;
    child->parent = listener;
    /* Until accept() hands out an fd, the timer is responsible for cleaning
     * up a child that dies during the handshake. */
    child->orphaned = 1;
    child->irs = seq;
    child->rcv_nxt = seq + 1;
    child->iss = tcp_next_iss(child);
    child->snd_una = child->iss;
    child->snd_nxt = child->iss + 1;
    tcp_parse_options(child, opts, optlen);
    child->snd_wnd = (uint32_t)win << child->snd_wscale;
    child->snd_cwnd = 4 * tcp_effective_mss(child);
    child->snd_ssthresh = 65535;
    child->dup_acks = 0;
    child->retrans_at = net_now_ticks() + SOCK_TCP_RTO_TICKS;
    child->tcp_state = TCP_SYN_RCVD;
    if (tcp_send_segment(child, TCP_SYN | TCP_ACK, child->iss,
                         child->rcv_nxt, NULL, 0) < 0) {
        child->tcp_state = TCP_CLOSED;
        child->orphaned = 1;
    }
}

static void tcp_input(socket_t *s, net_iface_t *iface,
                      const uint8_t src_ip[4], uint16_t src_port,
                      uint16_t dst_port, uint32_t seq, uint32_t ack,
                      uint16_t win, uint8_t flags, const uint8_t *payload,
                      uint32_t plen, const uint8_t *opts, uint32_t optlen)
{
    (void)iface;
    (void)src_port;
    (void)dst_port;
    uint32_t now = net_now_ticks();

    if (flags & TCP_RST) {
        if (s->tcp_state == TCP_SYN_SENT)
            tcp_abort(s, ECONNREFUSED);
        else
            tcp_abort(s, ECONNRESET);
        return;
    }

    if (s->tcp_state == TCP_SYN_SENT) {
        if ((flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK) &&
            ack == s->iss + 1) {
            s->irs = seq;
            s->rcv_nxt = seq + 1;
            s->snd_una = ack;
            s->snd_nxt = ack;
            tcp_parse_options(s, opts, optlen);
            s->snd_wnd = (uint32_t)win << s->snd_wscale;
            s->snd_cwnd = 4 * tcp_effective_mss(s);
            s->snd_ssthresh = 65535;
            s->retrans_count = 0;
            s->retrans_at = 0;
            s->tcp_state = TCP_ESTABLISHED;
            s->fin_sent = 0;
            tcp_send_segment(s, TCP_ACK, s->snd_nxt, s->rcv_nxt, NULL, 0);
            tcp_output(s);
            tcp_wake();
        }
        return;
    }

    if (s->tcp_state == TCP_SYN_RCVD) {
        if (!(flags & TCP_ACK) || ack != s->iss + 1)
            return;
        s->snd_una = ack;
        s->snd_nxt = ack;
        s->snd_wnd = (uint32_t)win << s->snd_wscale;
        s->retrans_count = 0;
        s->retrans_at = 0;
        s->tcp_state = TCP_ESTABLISHED;
        tcp_enqueue_accept(s->parent, s);
        return;
    }

    if (s->tcp_state == TCP_TIME_WAIT) {
        if (flags & TCP_FIN)
            tcp_send_segment(s, TCP_ACK, s->snd_nxt, s->rcv_nxt, NULL, 0);
        return;
    }

    int ack_advanced = 0;
    if (flags & TCP_ACK) {
        if (seq_gt(ack, s->snd_una) && seq_le(ack, s->snd_nxt)) {
            uint32_t acked = ack - s->snd_una;
            uint32_t data_acked = acked > s->tx_len ? s->tx_len : acked;
            if (data_acked) {
                memmove(s->tx_buf, s->tx_buf + data_acked,
                        s->tx_len - data_acked);
                s->tx_len -= data_acked;
            }
            s->snd_una = ack;
            if (seq_lt(s->snd_nxt, s->snd_una))
                s->snd_nxt = s->snd_una;
            s->retrans_count = 0;
            s->retrans_at = 0;
            s->dup_acks = 0;
            ack_advanced = 1;
            if (data_acked) {
                uint32_t mss = tcp_effective_mss(s);
                if (s->snd_cwnd < s->snd_ssthresh) {
                    s->snd_cwnd += data_acked < mss ? data_acked : mss;
                } else {
                    uint32_t inc = (mss * mss) / (s->snd_cwnd ?
                                                   s->snd_cwnd : mss);
                    if (!inc) inc = 1;
                    s->snd_cwnd += inc;
                }
                if (s->snd_cwnd > 65535)
                    s->snd_cwnd = 65535;
            }

            if (s->fin_sent && ack == s->snd_nxt) {
                if (s->tcp_state == TCP_FIN_WAIT_1)
                    s->tcp_state = TCP_FIN_WAIT_2;
                else if (s->tcp_state == TCP_CLOSING)
                    s->tcp_state = TCP_TIME_WAIT;
                else if (s->tcp_state == TCP_LAST_ACK)
                    s->tcp_state = TCP_CLOSED;
            }
            if (s->tcp_state == TCP_TIME_WAIT)
                s->timewait_at = now + SOCK_TCP_TIMEWAIT;
        } else if (seq_lt(ack, s->snd_una)) {
            /* stale ACK: ignore */
        } else if (seq_gt(ack, s->snd_nxt)) {
            tcp_send_segment(s, TCP_ACK, s->snd_nxt, s->rcv_nxt, NULL, 0);
            return;
        } else if (ack == s->snd_una && plen == 0 && s->tx_len > 0 &&
                   (s->tcp_state == TCP_ESTABLISHED ||
                    s->tcp_state == TCP_CLOSE_WAIT)) {
            if (s->dup_acks < 0xffff)
                s->dup_acks++;
            if (s->dup_acks == 3) {
                uint32_t mss = tcp_effective_mss(s);
                s->snd_ssthresh = s->snd_cwnd / 2;
                if (s->snd_ssthresh < 2 * mss)
                    s->snd_ssthresh = 2 * mss;
                s->snd_cwnd = s->snd_ssthresh + 3 * mss;
                s->snd_nxt = s->snd_una;
                s->fin_sent = 0;
                tcp_output(s);
                s->retrans_at = now + tcp_rto((uint32_t)s->retrans_count);
            } else if (s->dup_acks > 3) {
                s->snd_cwnd += tcp_effective_mss(s);
                if (s->snd_cwnd > 65535)
                    s->snd_cwnd = 65535;
            }
        }
        s->snd_wnd = (uint32_t)win << s->snd_wscale;
    }

    if (plen && (s->tcp_state == TCP_ESTABLISHED ||
                 s->tcp_state == TCP_FIN_WAIT_1 ||
                 s->tcp_state == TCP_FIN_WAIT_2 ||
                 s->tcp_state == TCP_CLOSE_WAIT)) {
        uint32_t before = s->rcv_nxt;
        tcp_ooo_store(s, seq, payload, plen);
        /* ACK every data segment (or duplicate/out-of-order segment); the
         * SACK block tells the peer exactly what is buffered. */
        tcp_send_segment(s, TCP_ACK, s->snd_nxt, s->rcv_nxt, NULL, 0);
        if (s->rcv_nxt != before)
            tcp_wake();
    }

    if ((flags & TCP_FIN) && seq_le(seq + plen, s->rcv_nxt)) {
        if (seq + plen == s->rcv_nxt) {
            s->rcv_nxt++;
            s->rx_eof = 1;
            tcp_send_segment(s, TCP_ACK, s->snd_nxt, s->rcv_nxt, NULL, 0);
            if (s->tcp_state == TCP_ESTABLISHED)
                s->tcp_state = TCP_CLOSE_WAIT;
            else if (s->tcp_state == TCP_FIN_WAIT_1)
                s->tcp_state = TCP_CLOSING;
            else if (s->tcp_state == TCP_FIN_WAIT_2) {
                s->tcp_state = TCP_TIME_WAIT;
                s->timewait_at = now + SOCK_TCP_TIMEWAIT;
            }
            tcp_wake();
        }
    }

    if (ack_advanced) {
        if (s->snd_una == s->snd_nxt && s->tx_len == 0 && !s->fin_queued) {
            s->retrans_at = 0;
        } else if (s->retrans_at == 0) {
            s->retrans_at = now + SOCK_TCP_RTO_TICKS;
        }
        tcp_output(s);
    }
}

void net_tcp_rx(net_iface_t *iface, const uint8_t src_ip[4],
                const uint8_t dst_ip[4], const uint8_t *data, uint32_t len)
{
    if (len < 20)
        return;
    uint32_t hlen = (data[12] >> 4) * 4u;
    if (hlen < 20 || hlen > len)
        return;
    if (net_checksum_pseudo(src_ip, dst_ip, IPPROTO_TCP, data, len) != 0)
        return;
    uint16_t sport = net_rd16(data + 0);
    uint16_t dport = net_rd16(data + 2);
    uint32_t seq = net_rd32(data + 4);
    uint32_t ack = net_rd32(data + 8);
    uint8_t flags = data[13];
    uint16_t win = net_rd16(data + 14);
    const uint8_t *payload = data + hlen;
    uint32_t plen = len - hlen;
    const uint8_t *opts = data + 20;
    uint32_t optlen = hlen - 20;

    socket_t *listener = NULL;
    for (int i = 0; i < SOCK_MAX; i++) {
        socket_t *s = sock_get_slot(i);
        if (!s || !s->used || s->kind != SOCK_KIND_TCP)
            continue;
        if (s->tcp_state == TCP_CLOSED)
            continue;
        if (s->tcp_state == TCP_LISTEN) {
            if (s->local_port == dport &&
                (memcmp(s->local_ip, dst_ip, 4) == 0 ||
                 (s->local_ip[0] | s->local_ip[1] |
                  s->local_ip[2] | s->local_ip[3]) == 0))
                listener = s;
            continue;
        }
        if (s->local_port == dport && s->remote_port == sport &&
            memcmp(s->remote_ip, src_ip, 4) == 0 &&
            (memcmp(s->local_ip, dst_ip, 4) == 0 ||
             (s->local_ip[0] | s->local_ip[1] |
              s->local_ip[2] | s->local_ip[3]) == 0)) {
            tcp_input(s, iface, src_ip, sport, dport, seq, ack, win,
                      flags, payload, plen, opts, optlen);
            return;
        }
    }

    if (listener && (flags & TCP_SYN) && !(flags & TCP_ACK)) {
        tcp_rx_syn(listener, iface, AF_INET, src_ip, dst_ip, sport, dport,
                   seq, win, opts, optlen);
    }
}

void net_tcp6_rx(net_iface_t *iface, const uint8_t src_ip[16],
                 const uint8_t dst_ip[16], const uint8_t *data, uint32_t len)
{
    if (len < 20)
        return;
    uint32_t hlen = (data[12] >> 4) * 4u;
    if (hlen < 20 || hlen > len)
        return;
    if (net_checksum_pseudo6(src_ip, dst_ip, IPPROTO_TCP, data, len) != 0)
        return;
    uint16_t sport = net_rd16(data + 0);
    uint16_t dport = net_rd16(data + 2);
    uint32_t seq = net_rd32(data + 4);
    uint32_t ack = net_rd32(data + 8);
    uint8_t flags = data[13];
    uint16_t win = net_rd16(data + 14);
    const uint8_t *payload = data + hlen;
    uint32_t plen = len - hlen;
    const uint8_t *opts = data + 20;
    uint32_t optlen = hlen - 20;

    socket_t *listener = NULL;
    for (int i = 0; i < SOCK_MAX; i++) {
        socket_t *s = sock_get_slot(i);
        if (!s || !s->used || s->kind != SOCK_KIND_TCP ||
            s->domain != AF_INET6 || s->tcp_state == TCP_CLOSED)
            continue;
        if (s->tcp_state == TCP_LISTEN) {
            if (s->local_port == dport &&
                (memcmp(s->local_ip6, dst_ip, 16) == 0 ||
                 (s->local_ip6[0] | s->local_ip6[1] | s->local_ip6[14] |
                  s->local_ip6[15]) == 0))
                listener = s;
            continue;
        }
        if (s->local_port == dport && s->remote_port == sport &&
            memcmp(s->remote_ip6, src_ip, 16) == 0 &&
            (memcmp(s->local_ip6, dst_ip, 16) == 0 ||
             (s->local_ip6[0] | s->local_ip6[1] | s->local_ip6[14] |
              s->local_ip6[15]) == 0)) {
            tcp_input(s, iface, src_ip, sport, dport, seq, ack, win,
                      flags, payload, plen, opts, optlen);
            return;
        }
    }
    if (listener && (flags & TCP_SYN) && !(flags & TCP_ACK))
        tcp_rx_syn(listener, iface, AF_INET6, src_ip, dst_ip, sport, dport,
                   seq, win, opts, optlen);
}

void net_tcp_timer_tick(void)
{
    uint32_t now = net_now_ticks();
    for (int i = 0; i < SOCK_MAX; i++) {
        socket_t *s = sock_get_slot(i);
        if (!s || !s->used || s->kind != SOCK_KIND_TCP)
            continue;
        if (s->tcp_state == TCP_TIME_WAIT) {
            if ((int32_t)(now - s->timewait_at) >= 0) {
                s->tcp_state = TCP_CLOSED;
                tcp_wake();
            }
            continue;
        }
        if (s->tcp_state == TCP_CLOSED || s->tcp_state == TCP_LISTEN)
            continue;
        if (!s->retrans_at || (int32_t)(now - s->retrans_at) < 0)
            continue;
        s->retrans_count++;
        if (s->retrans_count > SOCK_TCP_MAX_RETRY) {
            tcp_abort(s, ETIMEDOUT);
            continue;
        }
        s->retrans_at = now + tcp_rto((uint32_t)s->retrans_count);
        if (s->tcp_state == TCP_ESTABLISHED || s->tcp_state == TCP_CLOSE_WAIT ||
            s->tcp_state == TCP_FIN_WAIT_1 || s->tcp_state == TCP_FIN_WAIT_2 ||
            s->tcp_state == TCP_CLOSING || s->tcp_state == TCP_LAST_ACK) {
            uint32_t mss = tcp_effective_mss(s);
            uint32_t half = s->snd_cwnd / 2;
            s->snd_ssthresh = half < 2 * mss ? 2 * mss : half;
            s->snd_cwnd = mss;
            s->dup_acks = 0;
        }
        if (s->tcp_state == TCP_SYN_SENT) {
            s->snd_nxt = s->iss + 1;
            tcp_send_segment(s, TCP_SYN, s->iss, 0, NULL, 0);
        } else if (s->tcp_state == TCP_SYN_RCVD) {
            tcp_send_segment(s, TCP_SYN | TCP_ACK, s->iss, s->rcv_nxt, NULL, 0);
        } else {
            s->snd_nxt = s->snd_una;
            s->fin_sent = 0;
            tcp_output(s);
        }
    }
}
