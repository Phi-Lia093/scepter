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
#include "kernel/netns.h"
#include "net/socket.h"
#include "lib/string.h"
#include "errno.h"

#define TCP_FIN 0x01
#define TCP_SYN 0x02
#define TCP_RST 0x04
#define TCP_PSH 0x08
#define TCP_ACK 0x10
#define TCP_ECN_ECE 0x40
#define TCP_ECN_CWR 0x80

extern void vfs_poll_wakeup(void);

static int seq_lt(uint32_t a, uint32_t b) { return (int32_t)(a - b) < 0; }
static int seq_le(uint32_t a, uint32_t b) { return (int32_t)(a - b) <= 0; }
static int seq_gt(uint32_t a, uint32_t b) { return (int32_t)(a - b) > 0; }
static int seq_ge(uint32_t a, uint32_t b) { return (int32_t)(a - b) >= 0; }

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
        } else if (kind == 8 && olen == 10) {
            s->peer_tsval = net_rd32(opts + i + 2);
            s->peer_tsecr = net_rd32(opts + i + 6);
            s->peer_ts_seen = 1;
            s->ts_ok = 1;
        } else if (kind == 5 && olen >= 10 && ((olen - 2) % 8) == 0) {
            s->sack_count = 0;
            uint32_t n = (olen - 2) / 8;
            if (n > 4) n = 4;
            for (uint32_t b = 0; b < n; b++) {
                s->sack_start[b] = net_rd32(opts + i + 2 + b * 8);
                s->sack_end[b] = net_rd32(opts + i + 6 + b * 8);
            }
            s->sack_count = (uint8_t)n;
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
                            uint32_t ack, const uint8_t *data, uint32_t len);

static void tcp_congestion_event(socket_t *s, uint32_t now)
{
    uint32_t mss = tcp_effective_mss(s);
    uint32_t old = s->snd_cwnd ? s->snd_cwnd : 4 * mss;
    s->in_recovery = 1;
    s->recovery_high_seq = s->snd_nxt;
    s->prr_delivered = 0;
    s->tlp_at = 0;
    if (s->cc_algo == 1) {             /* CUBIC-style epoch */
        s->cubic_wmax = old;
        s->cubic_epoch = now;
        s->cubic_origin = old;
        /* K = cbrt(Wmax*(1-beta)/C) in integer seconds (C=0.4, beta=0.7). */
        uint32_t wm = old / mss;
        uint32_t k = 0;
        for (uint32_t cand = 1; cand <= 64; cand++) {
            uint64_t cube = (uint64_t)cand * cand * cand * 4u;
            if (cube >= (uint64_t)wm * 3u) { k = cand; break; }
        }
        s->cubic_k = k;
        s->snd_ssthresh = old - old * 3u / 10u;
        if (s->snd_ssthresh < 2u * mss)
            s->snd_ssthresh = 2u * mss;
        s->snd_cwnd = s->snd_ssthresh;
    } else {
        s->snd_ssthresh = old / 2u;
        if (s->snd_ssthresh < 2u * mss)
            s->snd_ssthresh = 2u * mss;
        s->snd_cwnd = s->snd_ssthresh;
    }
}

static void tcp_cc_on_ack(socket_t *s, uint32_t data_acked, uint32_t now)
{
    uint32_t mss = tcp_effective_mss(s);
    if (!data_acked)
        return;
    if (s->in_recovery) {
        uint32_t ssth = s->snd_ssthresh ? s->snd_ssthresh : 2 * mss;
        uint32_t add = data_acked > 65535 ? 65535 : data_acked;
        if ((uint32_t)s->prr_delivered + add > 65535)
            add = 65535 - s->prr_delivered;
        s->prr_delivered += (uint16_t)add;
        uint32_t unacked = s->snd_nxt - s->snd_una;
        uint32_t target = ssth + ((uint32_t)s->prr_delivered * mss) /
                          (unacked + s->prr_delivered + 1);
        if (target < ssth) target = ssth;
        if (target > 65535) target = 65535;
        s->snd_cwnd = target;
        if (seq_ge(s->snd_una, s->recovery_high_seq))
            s->in_recovery = 0;
        return;
    }
    if (s->snd_cwnd < s->snd_ssthresh) {
        s->snd_cwnd += data_acked < mss ? data_acked : mss;
    } else if (s->cc_algo == 1 && s->cubic_wmax) {
        uint32_t t = (now - s->cubic_epoch) / 100u; /* seconds (100 Hz) */
        int64_t d = (int64_t)t - (int64_t)s->cubic_k;
        int64_t cube = d * d * d;
        int64_t target_mss = (int64_t)(s->cubic_wmax / mss) +
                             cube * 4 / 10;
        if (target_mss < 1) target_mss = 1;
        uint32_t target = (uint32_t)target_mss * mss;
        if (target > s->snd_cwnd)
            s->snd_cwnd = target;
        else if (t > s->cubic_k && target > s->cubic_origin)
            s->snd_cwnd = target;
    } else {
        uint32_t inc = (mss * mss) / (s->snd_cwnd ? s->snd_cwnd : mss);
        if (!inc) inc = 1;
        s->snd_cwnd += inc;
    }
    if (s->snd_cwnd > 65535)
        s->snd_cwnd = 65535;
}

static void tcp_rack_record(socket_t *s, uint32_t seq, uint32_t end,
                           uint32_t now)
{
    if (s->rack_count >= 16) {
        memmove(s->rack_seq, s->rack_seq + 1, 15 * sizeof(uint32_t));
        memmove(s->rack_end, s->rack_end + 1, 15 * sizeof(uint32_t));
        memmove(s->rack_xmit, s->rack_xmit + 1, 15 * sizeof(uint32_t));
        s->rack_count = 15;
    }
    s->rack_seq[s->rack_count] = seq;
    s->rack_end[s->rack_count] = end;
    s->rack_xmit[s->rack_count] = now;
    s->rack_count++;
}

static void tcp_rack_on_ack(socket_t *s, uint32_t ack, uint32_t now)
{
    uint8_t w = 0;
    for (uint8_t i = 0; i < s->rack_count; i++) {
        if (seq_le(s->rack_end[i], ack)) {
            uint32_t rtt = now - s->rack_xmit[i];
            if (rtt < s->rack_rtt_min || !s->rack_rtt_min)
                s->rack_rtt_min = rtt ? rtt : 1;
            s->rack_rtt = (s->rack_rtt * 7 + rtt) / 8;
            continue;
        }
        s->rack_seq[w] = s->rack_seq[i];
        s->rack_end[w] = s->rack_end[i];
        s->rack_xmit[w] = s->rack_xmit[i];
        w++;
    }
    s->rack_count = w;
}

static void tcp_retransmit_holes(socket_t *s)
{
    uint32_t mss = tcp_effective_mss(s);
    uint32_t base = s->snd_una;
    uint32_t issued = s->snd_nxt - base;
    if (!issued)
        return;
    /* Sort the small SACK block list. */
    for (int i = 0; i < (int)s->sack_count; i++)
        for (int j = i + 1; j < (int)s->sack_count; j++)
            if (seq_gt(s->sack_start[j], s->sack_start[i])) {
                uint32_t a = s->sack_start[i], b = s->sack_start[j];
                s->sack_start[i] = b; s->sack_start[j] = a;
                a = s->sack_end[i]; b = s->sack_end[j];
                s->sack_end[i] = b; s->sack_end[j] = a;
            }
    uint32_t pos = base;
    uint32_t end_all = base + issued;
    for (int b = 0; b <= (int)s->sack_count; b++) {
        uint32_t stop = end_all;
        uint32_t block_end = end_all;
        if (b < (int)s->sack_count) {
            uint32_t bs = s->sack_start[b], be = s->sack_end[b];
            if (seq_le(bs, base)) {
                if (seq_gt(be, pos)) pos = be > end_all ? end_all : be;
                continue;
            }
            if (seq_lt(bs, end_all)) stop = bs;
            if (seq_lt(be, end_all)) block_end = be;
        }
        while (seq_lt(pos, stop)) {
            uint32_t off = pos - base;
            if (off >= s->tx_len)
                break;
            uint32_t n = stop - pos;
            if (n > mss) n = mss;
            if (n > s->tx_len - off) n = s->tx_len - off;
            if (!n) break;
            tcp_send_segment(s, TCP_ACK | TCP_PSH, pos, s->rcv_nxt,
                             s->tx_buf + off, n);
            pos += n;
        }
        if (b < (int)s->sack_count && seq_gt(block_end, pos))
            pos = block_end;
    }
}

static int tcp_send_segment(socket_t *s, uint8_t flags, uint32_t seq,
                            uint32_t ack, const uint8_t *data, uint32_t len)
{
    if (!s || !s->iface)
        return -ENETUNREACH;
    if (flags & TCP_ACK)
        s->delayed_ack_pending = 0;
    uint32_t hlen = 20;
    uint8_t options[40];
    memset(options, 0, sizeof(options));
    uint32_t olen = 0;
    uint32_t tsval = net_now_ticks() * 10u;   /* RFC 7323 millisecond clock */
    uint8_t txflags = flags;
    if (s->ecn_request) {
        if (txflags & TCP_SYN)
            txflags |= TCP_ECN_ECE | TCP_ECN_CWR;
        else if (s->ecn_ok) {
            if (s->ecn_ece) txflags |= TCP_ECN_ECE;
            if (s->ecn_cwr) {
                txflags |= TCP_ECN_CWR;
                if (len) s->ecn_cwr = 0;
            }
        }
    }
    if (flags & TCP_SYN) {
        options[olen++] = 2; options[olen++] = 4;
        net_wr16(options + olen, SOCK_TCP_MSS); olen += 2; /* MSS */
        options[olen++] = 4; options[olen++] = 2;          /* SACK permitted */
        options[olen++] = 3; options[olen++] = 3;
        options[olen++] = s->rcv_wscale;                   /* window scale */
        options[olen++] = 1;                               /* NOP */
    }
    if (s->ts_ok && olen + 12 <= 40) {
        options[olen++] = 1; options[olen++] = 1;
        options[olen++] = 8; options[olen++] = 10;
        net_wr32(options + olen, tsval); olen += 4;
        net_wr32(options + olen, s->ts_recent); olen += 4;
        s->ts_last_ack_sent = tsval;
    }
    if (s->sack_ok && (flags & TCP_ACK) && len == 0 && olen + 12 <= 40) {
        uint32_t blocks_s[4], blocks_e[4];
        int nblocks = 0;
        uint32_t i = 1;
        while (i < SOCK_TCP_RX_BUF && nblocks < 4 && olen + 2 + (nblocks + 1) * 8 <= 40) {
            while (i < SOCK_TCP_RX_BUF && !s->ooo_valid[i]) i++;
            if (i >= SOCK_TCP_RX_BUF) break;
            uint32_t start = i;
            while (i < SOCK_TCP_RX_BUF && s->ooo_valid[i]) i++;
            uint32_t end = i;
            if (nblocks == 0) {
                blocks_s[0] = s->rcv_nxt + start;
                blocks_e[0] = s->rcv_nxt + end;
                nblocks = 1;
            } else {
                blocks_s[nblocks] = s->rcv_nxt + start;
                blocks_e[nblocks] = s->rcv_nxt + end;
                nblocks++;
            }
        }
        if (nblocks > 3) nblocks = 3;
        if (nblocks) {
            options[olen++] = 1; options[olen++] = 1;
            options[olen++] = 5;
            options[olen++] = (uint8_t)(2 + nblocks * 8);
            for (int b = 0; b < nblocks; b++) {
                net_wr32(options + olen, blocks_s[b]); olen += 4;
                net_wr32(options + olen, blocks_e[b]); olen += 4;
            }
        }
    }
    while (olen & 3u)
        options[olen++] = 1;
    hlen = 20 + olen;
    uint32_t mss = tcp_effective_mss(s);
    if (len > mss)
        return -EMSGSIZE;
    uint8_t seg[60 + SOCK_TCP_MSS];
    memset(seg, 0, hlen);
    net_wr16(seg + 0, s->local_port);
    net_wr16(seg + 2, s->remote_port);
    net_wr32(seg + 4, seq);
    net_wr32(seg + 8, ack);
    seg[12] = (uint8_t)((hlen / 4) << 4);
    seg[13] = txflags;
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
    uint32_t now = net_now_ticks();
    if (s->pacing_next && (int32_t)(now - s->pacing_next) < 0)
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
    int burst = 0;
    while (unacked < s->tx_len && unacked < win && burst < 4) {
        uint32_t n = s->tx_len - unacked;
        if (n > mss)
            n = mss;
        if (n > win - unacked)
            n = win - unacked;
        if (tcp_send_segment(s, TCP_ACK | TCP_PSH, s->snd_nxt, s->rcv_nxt,
                             s->tx_buf + unacked, n) < 0)
            break;
        tcp_rack_record(s, s->snd_nxt, s->snd_nxt + n, now);
        s->snd_nxt += n;
        unacked += n;
        sent = 1;
        burst++;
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
        s->rack_end_seq = s->snd_nxt;
        s->rack_xmit_tick = now;
        s->pacing_next = now + 1;
        s->last_activity = now;
        s->retrans_at = now + tcp_rto((uint32_t)s->retrans_count);
        if (s->snd_una < s->snd_nxt && !s->tlp_at)
            s->tlp_at = now + (s->rack_rtt_min ? s->rack_rtt_min : 20) + 10;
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
    s->ts_ok = 1;
    s->ecn_ok = 0;
    s->ecn_ece = 0;
    s->ecn_cwr = 0;
    s->ecn_ce_seen = 0;
    s->in_recovery = 0;
    s->tlp_at = 0;
    s->rack_count = 0;
    s->ts_recent_ok = 0;
    s->peer_ts_seen = 0;
    s->ts_recent = 0;
    s->cc_algo = 1;
    s->cubic_wmax = 0;
    s->cubic_k = 0;
    s->cubic_epoch = net_now_ticks();
    s->rack_rtt_min = 20;
    s->rack_rtt = 100;
    s->rack_timer_at = 0;
    s->pacing_next = 0;
    s->delayed_ack_pending = 0;
    s->last_activity = net_now_ticks();
    s->keepalive_at = 0;
    s->keepalive_probes = 0;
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
                       uint16_t win, uint8_t flags,
                       const uint8_t *opts, uint32_t optlen)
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
    child->ts_recent = child->peer_tsval;
    child->ts_recent_ok = child->peer_ts_seen;
    child->cc_algo = 1;
    child->ecn_request = listener->ecn_request;
    child->ecn_ok = (listener->ecn_request && (flags & TCP_ECN_ECE)) ? 1 : 0;
    child->cubic_epoch = net_now_ticks();
    child->cubic_wmax = 0;
    child->rack_rtt_min = 20;
    child->rack_rtt = 100;
    child->last_activity = net_now_ticks();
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
    s->last_activity = now;
    s->keepalive_probes = 0;
    if (s->ecn_ok && s->tcp_state != TCP_SYN_SENT) {
        if (flags & TCP_ECN_ECE) {
            if (!s->ecn_ce_seen) {
                tcp_congestion_event(s, now);
                s->ecn_ce_seen = 1;
            }
            s->ecn_cwr = 1;
            s->ecn_ece = 1;
        }
        if (flags & TCP_ECN_CWR) {
            s->ecn_cwr = 0;
            s->ecn_ece = 0;
            s->ecn_ce_seen = 0;
        }
    }
    if (s->tcp_state != TCP_SYN_SENT) {
        s->peer_ts_seen = 0;
        tcp_parse_options(s, opts, optlen);
        if (s->ts_ok && s->ts_recent_ok && s->peer_ts_seen &&
            (int32_t)(s->peer_tsval - s->ts_recent) < 0)
            return;                     /* PAWS: stale timestamp */
        if (s->peer_ts_seen) {
            s->ts_recent = s->peer_tsval;
            s->ts_recent_ok = 1;
        }
    }

    if (s->tcp_state == TCP_SYN_SENT) {
        if ((flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK) &&
            ack == s->iss + 1) {
            s->irs = seq;
            s->rcv_nxt = seq + 1;
            s->snd_una = ack;
            s->snd_nxt = ack;
            tcp_parse_options(s, opts, optlen);
            if (s->peer_ts_seen) {
                s->ts_recent = s->peer_tsval;
                s->ts_recent_ok = 1;
            }
            if (s->ecn_request && (flags & TCP_ECN_ECE))
                s->ecn_ok = 1;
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
            s->tlp_at = 0;
            s->sack_count = 0;
            tcp_rack_on_ack(s, ack, now);
            tcp_cc_on_ack(s, data_acked, now);
            if (seq_ge(ack, s->recovery_high_seq))
                s->in_recovery = 0;
            if (s->rack_end_seq &&
                seq_ge(ack, s->rack_end_seq))
                s->rack_timer_at = 0;
            else if (s->rack_end_seq && seq_gt(s->rack_end_seq, ack) &&
                     !s->rack_timer_at) {
                uint32_t rto = s->rack_rtt_min ? s->rack_rtt_min : 20;
                s->rack_timer_at = now + rto;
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
                tcp_congestion_event(s, now);
                s->snd_cwnd = s->snd_ssthresh + 3 * mss;
                tcp_retransmit_holes(s);
                s->retrans_at = now + tcp_rto((uint32_t)s->retrans_count);
                s->rack_timer_at = now + (s->rack_rtt_min ? s->rack_rtt_min : 20);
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
        int needs_immediate_ack = (seq != s->rcv_nxt) ||
                                  s->delayed_ack_pending ||
                                  s->quickack ||
                                  plen >= tcp_effective_mss(s);
        if (needs_immediate_ack) s->quickack = 0;
        tcp_ooo_store(s, seq, payload, plen);
        if (needs_immediate_ack) {
            tcp_send_segment(s, TCP_ACK, s->snd_nxt, s->rcv_nxt, NULL, 0);
        } else {
            s->delayed_ack_pending = 1;
            s->ack_due_at = now + 4;   /* 40 ms delayed ACK */
        }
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
        if (!s || !s->used || s->kind != SOCK_KIND_TCP ||
            s->net_ns != net_active_ns())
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
                   seq, win, flags, opts, optlen);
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
            s->domain != AF_INET6 || s->tcp_state == TCP_CLOSED ||
            s->net_ns != net_active_ns())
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
                   seq, win, flags, opts, optlen);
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
        if (s->delayed_ack_pending && (int32_t)(now - s->ack_due_at) >= 0)
            tcp_send_segment(s, TCP_ACK, s->snd_nxt, s->rcv_nxt, NULL, 0);
        if (s->pacing_next && (int32_t)(now - s->pacing_next) >= 0 &&
            s->tx_len > (s->snd_nxt - s->snd_una))
            tcp_output(s);
        if (s->tcp_state == TCP_ESTABLISHED && s->keepalive_on &&
            (int32_t)(now - s->last_activity) >=
                (int32_t)(s->keepalive_idle * 100u) &&
            (!s->keepalive_at || (int32_t)(now - s->keepalive_at) >= 0)) {
            if (s->keepalive_probes >= s->keepalive_cnt) {
                tcp_abort(s, ETIMEDOUT);
                continue;
            }
            tcp_send_segment(s, TCP_ACK, s->snd_una - 1, s->rcv_nxt, NULL, 0);
            s->keepalive_probes++;
            s->keepalive_at = now + s->keepalive_intvl * 100u;
        }
        if (s->tlp_at && (int32_t)(now - s->tlp_at) >= 0 &&
            s->snd_nxt != s->snd_una) {
            s->tlp_at = 0;
            if (s->tx_len > 0)
                tcp_send_segment(s, TCP_ACK | TCP_PSH, s->snd_una,
                                 s->rcv_nxt, s->tx_buf, 1);
            else
                tcp_send_segment(s, TCP_ACK, s->snd_una, s->rcv_nxt, NULL, 0);
            s->retrans_at = now + tcp_rto((uint32_t)s->retrans_count);
        }
        if (s->rack_timer_at && (int32_t)(now - s->rack_timer_at) >= 0 &&
            s->snd_nxt != s->snd_una) {
            tcp_retransmit_holes(s);
            s->rack_timer_at = 0;
            s->retrans_at = now + tcp_rto((uint32_t)s->retrans_count);
        }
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
            tcp_congestion_event(s, now);
            s->dup_acks = 0;
            s->rack_timer_at = 0;
            s->pacing_next = 0;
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
