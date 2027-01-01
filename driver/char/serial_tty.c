/* ============================================================================
 * /dev/ttyS0../dev/ttySN - serial tty line disciplines (one per UART)
 *
 * Each detected serial port gets its own termios state, canonical/raw input
 * buffers, session and foreground pgrp.  Input is polled from the scheduler
 * tick (no UART IRQ needed).  Output goes to the corresponding serial port
 * (char device 10 + port).
 * ============================================================================ */

#include "driver/char/serial.h"
#include "driver/char/char.h"
#include "driver/char/termios.h"
#include "fs/devfs.h"
#include "io.h"
#include "lib/printk.h"
#include "lib/string.h"
#include "kernel/signal.h"
#include "kernel/sched.h"
#include "kernel/process.h"
#include "errno.h"
#include <stdint.h>

#define SERIAL_TTY_LINE_MAX 256
#define TTY_IOCTL_CLEAR     0x1
#define SERIAL_TTY_BASE     17  /* char device ids 17..20 (serial.c owns 10..13) */

extern int copy_from_user(void *kernel_dst, const void *user_src, size_t n);
extern int copy_to_user(void *user_dst, const void *kernel_src, size_t n);
extern int send_signal_group(int pgid, int signum);

typedef struct {
    struct linux_termios termios;
    char line[SERIAL_TTY_LINE_MAX];
    int line_len, line_pos, line_ready;
    char raw[SERIAL_TTY_LINE_MAX];
    int raw_len, raw_pos;
    volatile int foreground_pgid;
    volatile int session;
    int active;
    uint16_t cols, rows;
} serial_tty_t;

static serial_tty_t st[SERIAL_MAX_PORTS];

static const struct linux_termios default_termios = {
    .c_iflag = ICRNL,
    .c_oflag = OPOST | ONLCR,
    .c_cflag = CREAD | CS8,
    .c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK,
    .c_cc = {
        [VINTR] = 0x03, [VQUIT] = 0x1C, [VERASE] = 0x7F, [VKILL] = 0x15,
        [VEOF] = 0x04, [VMIN] = 1, [VTIME] = 0, [VSUSP] = 0x1A,
        [VSTART] = 0x11, [VSTOP] = 0x13, [VEOL] = 0,
    },
};

static serial_tty_t *get_st(int scnd_id)
{
    int port = (scnd_id == 0xF0) ? 0 : scnd_id;
    if (port < 0 || port >= SERIAL_MAX_PORTS)
        return NULL;
    return &st[port];
}

static void serial_tty_out(serial_tty_t *s, char c)
{
    int port = (int)(s - st);
    cwrite(SERIAL_BASE_DEVICE_ID + port, 0, c);
}

static void serial_tty_echo(serial_tty_t *s, int c)
{
    if ((s->termios.c_oflag & OPOST) && (s->termios.c_oflag & ONLCR) && c == '\n')
        serial_tty_out(s, '\r');
    serial_tty_out(s, (char)c);
}

static void serial_tty_reset(serial_tty_t *s)
{
    s->line_len = 0; s->line_pos = 0; s->line_ready = 0;
    s->raw_len = 0; s->raw_pos = 0;
}

/* Raw input queue helpers: recycle the buffer when drained (same bug as
 * the VT raw queue: a monotonic raw_len eventually blocks all input). */
static void serial_raw_compact(serial_tty_t *s)
{
    if (s->raw_pos >= s->raw_len) {
        s->raw_pos = 0;
        s->raw_len = 0;
    }
}

static int serial_raw_append(serial_tty_t *s, char c)
{
    serial_raw_compact(s);
    if (s->raw_len >= SERIAL_TTY_LINE_MAX)
        return -1;
    s->raw[s->raw_len++] = c;
    return 0;
}

static int serial_raw_has_space(serial_tty_t *s)
{
    serial_raw_compact(s);
    return s->raw_len < SERIAL_TTY_LINE_MAX;
}

static void serial_tty_erase(serial_tty_t *s)
{
    if (s->line_len <= 0)
        return;
    s->line_len--;
    if (s->termios.c_lflag & ECHO) {
        if (s->termios.c_lflag & ECHOE) {
            serial_tty_out(s, '\b'); serial_tty_out(s, ' ');
            serial_tty_out(s, '\b');
        } else {
            serial_tty_echo(s, s->termios.c_cc[VERASE]);
        }
    }
}

static void serial_tty_kill(serial_tty_t *s)
{
    if (s->termios.c_lflag & ECHO) {
        if (s->termios.c_lflag & (ECHOE | ECHOK)) {
            for (int i = 0; i < s->line_len; i++) {
                serial_tty_out(s, '\b'); serial_tty_out(s, ' ');
                serial_tty_out(s, '\b');
            }
        } else {
            serial_tty_echo(s, s->termios.c_cc[VKILL]);
        }
    }
    s->line_len = 0;
}

static void serial_tty_process(serial_tty_t *s, int c)
{
    uint32_t lflag = s->termios.c_lflag;
    uint32_t iflag = s->termios.c_iflag;

    if (lflag & ISIG) {
        int signum = 0;
        if (c == s->termios.c_cc[VINTR]) signum = SIGINT;
        else if (c == s->termios.c_cc[VQUIT]) signum = SIGQUIT;
        else if (c == s->termios.c_cc[VSUSP]) signum = SIGTSTP;
        if (signum && s->foreground_pgid > 0) {
            send_signal_group(s->foreground_pgid, signum);
            if (lflag & ICANON)
                s->line_len = 0;
            return;
        }
    }
    if (lflag & ICANON) {
        if (c == s->termios.c_cc[VERASE] || c == 0x08) { serial_tty_erase(s); return; }
        if (c == s->termios.c_cc[VKILL]) { serial_tty_kill(s); return; }
        if (s->termios.c_cc[VEOF] && c == s->termios.c_cc[VEOF]) {
            if (s->line_len == 0) {
                s->line_len = 0; s->line_pos = 0; s->line_ready = 1;
            }
            return;
        }
        if (c == '\r' && (iflag & ICRNL))
            c = '\n';
        if (c == '\n' || (s->termios.c_cc[VEOL] && c == s->termios.c_cc[VEOL])) {
            if ((lflag & ECHO) || (lflag & ECHONL))
                serial_tty_echo(s, '\n');
            if (s->line_len < SERIAL_TTY_LINE_MAX - 1)
                s->line[s->line_len++] = '\n';
            s->line_pos = 0;
            s->line_ready = 1;
            return;
        }
        if (c >= 32 && c < 127) {
            if (s->line_len < SERIAL_TTY_LINE_MAX - 1) {
                s->line[s->line_len++] = (char)c;
                if (lflag & ECHO)
                    serial_tty_echo(s, c);
            }
            return;
        }
        return;
    }
    if (serial_raw_append(s, (char)c) == 0) {
        if (s->termios.c_lflag & ECHO)
            serial_tty_echo(s, c);
    }
}

static int serial_tty_drain(serial_tty_t *s)
{
    int got = 0;
    int port = (int)(s - st);
    int c;
    if (!s->active)
        return 0;
    for (;;) {
        /* Leave bytes in the UART while the raw queue is full instead of
         * dropping them. */
        if (!(s->termios.c_lflag & ICANON) && !serial_raw_has_space(s))
            break;
        c = serial_try_read(port);
        if (c < 0)
            break;
        serial_tty_process(s, c);
        got = 1;
    }
    return got;
}

void serial_tty_tick(void)
{
    for (int i = 0; i < SERIAL_MAX_PORTS; i++) {
        if (!st[i].active)
            continue;
        if (serial_tty_drain(&st[i]))
            char_wakeup(SERIAL_TTY_BASE + i);
    }
}

static int serial_tty_read(int scnd_id)
{
    serial_tty_t *s = get_st(scnd_id);
    if (!s || !s->active)
        return 0;
    if (s->session && current->sid == s->session &&
        current->pgid != s->foreground_pgid) {
        send_signal_group(current->pgid, SIGTTIN);
        return -EINTR;
    }
    serial_tty_drain(s);
    if (s->line_ready) {
        int c = (unsigned char)s->line[s->line_pos++];
        if (s->line_pos >= s->line_len) {
            s->line_ready = 0; s->line_pos = 0; s->line_len = 0;
        }
        return c;
    }
    if (s->raw_pos < s->raw_len)
        return (unsigned char)s->raw[s->raw_pos++];
    return 0;
}

static int serial_tty_poll(int scnd_id)
{
    serial_tty_t *s = get_st(scnd_id);
    if (!s || !s->active)
        return 0;
    serial_tty_drain(s);
    return s->line_ready || s->raw_pos < s->raw_len;
}

static int serial_tty_write(int scnd_id, char c)
{
    serial_tty_t *s = get_st(scnd_id);
    if (!s || !s->active)
        return -1;
    if ((s->termios.c_lflag & TOSTOP) && s->session &&
        current->sid == s->session &&
        current->pgid != s->foreground_pgid) {
        send_signal_group(current->pgid, SIGTTOU);
        return -EINTR;
    }
    if ((s->termios.c_oflag & OPOST) && (s->termios.c_oflag & ONLCR) && c == '\n')
        serial_tty_out(s, '\r');
    serial_tty_out(s, c);
    return 0;
}

static int serial_tty_ioctl(int prim_id, int scnd_id, unsigned int command,
                            uint32_t arg)
{
    (void)prim_id;
    serial_tty_t *s = get_st(scnd_id);
    if (!s || !s->active)
        return -ENOTTY;
    switch (command) {
    case TCGETS:
        return copy_to_user((void *)arg, &s->termios, sizeof(s->termios)) < 0 ? -EFAULT : 0;
    case TCSETS:
    case TCSETSW: {
        if (copy_from_user(&s->termios, (void *)arg, sizeof(s->termios)) < 0)
            return -EFAULT;
        serial_apply_termios((int)(s - st), s->termios.c_cflag);
        return 0;
    }
    case TCSETSF:
        if (copy_from_user(&s->termios, (void *)arg, sizeof(s->termios)) < 0)
            return -EFAULT;
        serial_apply_termios((int)(s - st), s->termios.c_cflag);
        serial_tty_reset(s);
        return 0;
    case TIOCGWINSZ: {
        struct linux_winsize ws = { s->rows, s->cols, 0, 0 };
        return copy_to_user((void *)arg, &ws, sizeof(ws)) < 0 ? -EFAULT : 0;
    }
    case TIOCSCTTY:
        if (current->sid != current->pid)
            return -EPERM;
        if (s->session && s->session != current->sid)
            return -EPERM;
        s->session = current->sid;
        s->foreground_pgid = current->pgid;
        return 0;
    case TIOCNOTTY:
        if (!s->session || s->session != current->sid)
            return -ENOTTY;
        if (current->sid == current->pid) {
            if (s->foreground_pgid > 0) {
                send_signal_group(s->foreground_pgid, SIGHUP);
                send_signal_group(s->foreground_pgid, SIGCONT);
            }
            s->session = 0;
            s->foreground_pgid = 0;
        }
        return 0;
    case TIOCSPGRP: {
        int pgid;
        if (s->session && s->session != current->sid)
            return -EPERM;
        if (copy_from_user(&pgid, (void *)arg, sizeof(pgid)) < 0)
            return -EFAULT;
        if (pgid <= 0 || !process_group_in_session(pgid, (int)current->sid))
            return -EPERM;
        s->foreground_pgid = pgid;
        return 0;
    }
    case TIOCGPGRP: {
        int pgid = s->foreground_pgid;
        if (copy_to_user((void *)arg, &pgid, sizeof(pgid)) < 0)
            return -EFAULT;
        return 0;
    }
    case TTY_IOCTL_CLEAR:
    case TIOCOUTQ:
    case TCSBRK:
        return 0;
    case TCSETA:
    case TCSETAW:
    case TCSETAF:
    case TCGETA: {
        struct linux_termio to;
        static const uint8_t idx[TERMIO_NCC] = {
            VINTR, VQUIT, VERASE, VKILL, VEOF, VEOL, VMIN, VTIME
        };
        /* conversion (kept local to serial_tty.c to avoid shared globals) */
        if (command == TCGETA) {
            memset(&to, 0, sizeof(to));
            to.c_iflag = (uint16_t)s->termios.c_iflag;
            to.c_oflag = (uint16_t)s->termios.c_oflag;
            to.c_cflag = (uint16_t)s->termios.c_cflag;
            to.c_lflag = (uint16_t)s->termios.c_lflag;
            to.c_line = s->termios.c_line;
            for (int i = 0; i < TERMIO_NCC; i++)
                to.c_cc[i] = s->termios.c_cc[idx[i]];
            if (copy_to_user((void *)arg, &to, sizeof(to)) < 0)
                return -EFAULT;
            return 0;
        }
        if (copy_from_user(&to, (void *)arg, sizeof(to)) < 0)
            return -EFAULT;
        s->termios.c_iflag = to.c_iflag;
        s->termios.c_oflag = to.c_oflag;
        s->termios.c_cflag = to.c_cflag;
        s->termios.c_lflag = to.c_lflag;
        s->termios.c_line = to.c_line;
        for (int i = 0; i < TERMIO_NCC; i++)
            s->termios.c_cc[idx[i]] = to.c_cc[i];
        serial_apply_termios((int)(s - st), s->termios.c_cflag);
        if (command == TCSETAF)
            serial_tty_reset(s);
        return 0;
    }
    case TCFLSH:
        if (arg == TCIFLUSH || arg == TCIOFLUSH)
            serial_tty_reset(s);
        return 0;
    case TCXONC:
        if (arg == TCOOFF || arg == TCOON || arg == TCIOFF || arg == TCION)
            return 0;   /* no hardware flow control */
        return -EINVAL;
    case TIOCINQ: /* == FIONREAD */ {
        int avail = 0;
        if (s->line_ready) avail = s->line_len - s->line_pos;
        else if (s->raw_pos < s->raw_len) avail = s->raw_len - s->raw_pos;
        if (copy_to_user((void *)arg, &avail, sizeof(avail)) < 0)
            return -EFAULT;
        return 0;
    }
    case TIOCSWINSZ: {
        struct linux_winsize ws;
        if (copy_from_user(&ws, (void *)arg, sizeof(ws)) < 0)
            return -EFAULT;
        if (ws.ws_row == 0 || ws.ws_col == 0)
            return -EINVAL;
        s->rows = ws.ws_row;
        s->cols = ws.ws_col;
        if (s->foreground_pgid > 0)
            send_signal_group(s->foreground_pgid, SIGWINCH);
        return 0;
    }
    case TIOCMGET:
    case TIOCMSET:
    case TIOCMBIS:
    case TIOCMBIC: {
        int port = (int)(s - st);
        int cur = serial_get_modem(port, NULL, NULL);
        if (cur < 0)
            cur = 0;
        if (command == TIOCMGET) {
            if (copy_to_user((void *)arg, &cur, sizeof(cur)) < 0)
                return -EFAULT;
            return 0;
        }
        int bits;
        int dtr, rts;
        serial_get_modem(port, &dtr, &rts);
        if (copy_from_user(&bits, (void *)arg, sizeof(bits)) < 0)
            return -EFAULT;
        if (command == TIOCMBIS) {
            if (bits & TIOCM_DTR) dtr = 1;
            if (bits & TIOCM_RTS) rts = 1;
        } else if (command == TIOCMBIC) {
            if (bits & TIOCM_DTR) dtr = 0;
            if (bits & TIOCM_RTS) rts = 0;
        } else {
            dtr = (bits & TIOCM_DTR) ? 1 : 0;
            rts = (bits & TIOCM_RTS) ? 1 : 0;
        }
        serial_set_modem(port, dtr, rts);
        return 0;
    }
    case TIOCGSOFTCAR: {
        int soft = (s->termios.c_cflag & CLOCAL) ? 1 : 0;
        if (copy_to_user((void *)arg, &soft, sizeof(soft)) < 0)
            return -EFAULT;
        return 0;
    }
    case TIOCSSOFTCAR: {
        int soft;
        if (copy_from_user(&soft, (void *)arg, sizeof(soft)) < 0)
            return -EFAULT;
        if (soft) s->termios.c_cflag |= CLOCAL; else s->termios.c_cflag &= ~CLOCAL;
        return 0;
    }
    case TIOCGSID: {
        int sid = s->session;
        if (copy_to_user((void *)arg, &sid, sizeof(sid)) < 0)
            return -EFAULT;
        return 0;
    }
    default:
        return -ENOTTY;
    }
}

static char_ops_t serial_tty_ops = {
    .read = serial_tty_read, .write = serial_tty_write,
    .poll = serial_tty_poll, .ioctl = serial_tty_ioctl,
};

void serial_tty_hangup_session(int sid)
{
    if (!sid)
        return;
    for (int i = 0; i < SERIAL_MAX_PORTS; i++) {
        serial_tty_t *s = &st[i];
        if (!s->active || s->session != sid)
            continue;
        if (s->foreground_pgid > 0) {
            send_signal_group(s->foreground_pgid, SIGHUP);
            send_signal_group(s->foreground_pgid, SIGCONT);
        }
        s->session = 0;
        s->foreground_pgid = 0;
    }
}

void serial_tty_init(void)
{
    int count = serial_get_port_count();
    if (count <= 0) {
        printk("[ttyS] no serial port available; serial console disabled\n");
        return;
    }
    if (count > SERIAL_MAX_PORTS)
        count = SERIAL_MAX_PORTS;

    memset(st, 0, sizeof(st));
    char_ops_t ops = serial_tty_ops;
    for (int i = 0; i < count; i++) {
        st[i].termios = default_termios;
        st[i].cols = 80;
        st[i].rows = 25;
        st[i].active = 1;
        int dev = SERIAL_TTY_BASE + i;
        if (register_char_device(dev, &ops) != 0) {
            st[i].active = 0;
            continue;
        }
        char_set_blocking(dev, 1);
        char name[8] = { 't', 't', 'y', 'S', (char)('0' + i), 0 };
        devfs_register_device(name, DT_CHRDEV, dev, 0);
    }
    printk("[ttyS] %d serial tty%s registered (ttyS0..ttyS%d)\n",
           count, count == 1 ? "" : "s", count - 1);
}
