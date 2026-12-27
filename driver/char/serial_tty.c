/* ============================================================================
 * /dev/ttyS0 - serial console tty
 *
 * A small line-discipline front end for the first serial port (COM1 /
 * serial0).  It is intentionally separate from the VGA-backed tty0: the
 * latter renders ANSI into text cells while a serial terminal interprets
 * escape sequences itself, so only the input side (canonical editing, echo,
 * signals) and the termios ioctls are shared in spirit.
 *
 * Input is polled from the PIT tick (no UART IRQ is required).  The tick
 * wakes readers blocked in char_read_block() when data is ready.  Selecting
 * it as the console is done from the kernel command line:
 *
 *      console=ttyS0
 *
 * The command line is read from /boot/cmdline by the boot loader and passed
 * to init through the CONSOLE environment variable.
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

extern int copy_from_user(void *kernel_dst, const void *user_src, size_t n);
extern int copy_to_user(void *user_dst, const void *kernel_src, size_t n);
extern int send_signal_group(int pgid, int signum);

static struct {
    struct kernel_termios termios;
    char line[SERIAL_TTY_LINE_MAX];
    int line_len;
    int line_pos;
    int line_ready;
    char raw[SERIAL_TTY_LINE_MAX];
    int raw_len;
    int raw_pos;
    volatile int foreground_pgid;
    volatile int session;
    int active;
    uint16_t cols;
    uint16_t rows;
} st;

static const struct kernel_termios default_termios = {
    .c_iflag = ICRNL,
    .c_oflag = OPOST | ONLCR,
    .c_cflag = CREAD | CS8,
    .c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK,
    .c_cc = {
        [VINTR]  = 0x03,
        [VQUIT]  = 0x1C,
        [VERASE] = 0x7F,
        [VKILL]  = 0x15,
        [VEOF]   = 0x04,
        [VMIN]   = 1,
        [VTIME]  = 0,
        [VSUSP]  = 0x1A,
        [VSTART] = 0x11,
        [VSTOP]  = 0x13,
    },
};

static void tty_out(char c)
{
    serial_write_char(c);
}

static void tty_echo(int c)
{
    /* serial_write_char() already expands '\n' to CRLF. */
    tty_out((char)c);
}

static void tty_reset_input(void)
{
    st.line_len = 0;
    st.line_pos = 0;
    st.line_ready = 0;
    st.raw_len = 0;
    st.raw_pos = 0;
}

static void tty_line_erase(void)
{
    if (st.line_len <= 0)
        return;
    st.line_len--;
    if (st.termios.c_lflag & ECHO) {
        if (st.termios.c_lflag & ECHOE) {
            tty_out('\b');
            tty_out(' ');
            tty_out('\b');
        } else {
            tty_echo(st.termios.c_cc[VERASE]);
        }
    }
}

static void tty_line_kill(void)
{
    if (st.termios.c_lflag & ECHO) {
        int i;
        for (i = 0; i < st.line_len; i++) {
            tty_out('\b');
            tty_out(' ');
            tty_out('\b');
        }
    }
    st.line_len = 0;
}

static void tty_process_byte(int c)
{
    uint32_t lflag = st.termios.c_lflag;
    uint32_t iflag = st.termios.c_iflag;

    if (lflag & ISIG) {
        int signum = 0;
        if (c == st.termios.c_cc[VINTR]) signum = SIGINT;
        else if (c == st.termios.c_cc[VQUIT]) signum = SIGQUIT;
        else if (c == st.termios.c_cc[VSUSP]) signum = SIGTSTP;
        if (signum) {
            int fg = st.foreground_pgid;
            if (fg > 0) {
                send_signal_group(fg, signum);
                if (lflag & ICANON)
                    st.line_len = 0;
                return;
            }
        }
    }

    if (lflag & ICANON) {
        if (c == st.termios.c_cc[VERASE] || c == 0x08) {
            tty_line_erase();
            return;
        }
        if (c == st.termios.c_cc[VKILL]) {
            tty_line_kill();
            return;
        }
        if (st.termios.c_cc[VEOF] && c == st.termios.c_cc[VEOF]) {
            if (st.line_len == 0) {
                st.line_pos = 0;
                st.line_ready = 1;
            }
            return;
        }
        if (c == '\r' && (iflag & ICRNL))
            c = '\n';
        if (c == '\n') {
            if (lflag & ECHO)
                tty_echo('\n');
            if (st.line_len < SERIAL_TTY_LINE_MAX - 1)
                st.line[st.line_len++] = '\n';
            st.line_pos = 0;
            st.line_ready = 1;
            return;
        }
        if (c >= 32 && c < 127) {
            if (st.line_len < SERIAL_TTY_LINE_MAX - 1) {
                st.line[st.line_len++] = (char)c;
                if (lflag & ECHO)
                    tty_echo(c);
            }
        }
        return;                 /* other control characters are discarded */
    }

    /* Non-canonical (raw) mode: a plain byte buffer. */
    if (st.raw_len < SERIAL_TTY_LINE_MAX) {
        st.raw[st.raw_len++] = (char)c;
        if (lflag & ECHO)
            tty_echo(c);
    }
}

/* Poll COM1 and feed any waiting bytes through the line discipline. */
static int serial_tty_drain(void)
{
    int got = 0;
    int c;

    if (!st.active)
        return 0;
    while ((c = serial_try_read(0)) >= 0) {
        tty_process_byte(c);
        got = 1;
    }
    return got;
}

/* Called from the PIT interrupt (kernel/sched.c timer_tick) at 100 Hz. */
void serial_tty_tick(void)
{
    if (!st.active)
        return;
    if (serial_tty_drain())
        char_wakeup(CHAR_DEV_TTYS0);
}

static int serial_tty_read(int scnd_id)
{
    (void)scnd_id;

    if (st.session && current->sid == st.session &&
        current->pgid != st.foreground_pgid) {
        send_signal_group(current->pgid, SIGTTIN);
        return -EINTR;
    }

    serial_tty_drain();

    if (st.line_ready) {
        int c = (unsigned char)st.line[st.line_pos++];
        if (st.line_pos >= st.line_len) {
            st.line_ready = 0;
            st.line_pos = 0;
            st.line_len = 0;
        }
        return c;
    }
    if (st.raw_pos < st.raw_len)
        return (unsigned char)st.raw[st.raw_pos++];
    return 0;                   /* char_read_block() sleeps on the wait queue */
}

static int serial_tty_poll(int scnd_id)
{
    (void)scnd_id;
    serial_tty_drain();
    return st.line_ready || st.raw_pos < st.raw_len;
}

static int serial_tty_write(int scnd_id, char c)
{
    (void)scnd_id;
    if ((st.termios.c_lflag & TOSTOP) && st.session &&
        current->sid == st.session &&
        current->pgid != st.foreground_pgid) {
        send_signal_group(current->pgid, SIGTTOU);
        return -EINTR;
    }
    serial_write_char(c);
    return 0;
}

static int serial_tty_ioctl(int prim_id, int scnd_id, unsigned int command,
                            uint32_t arg)
{
    (void)prim_id;
    (void)scnd_id;

    switch (command) {
    case TCGETS:
        return copy_to_user((void *)arg, &st.termios,
                            sizeof(st.termios)) < 0 ? -EFAULT : 0;
    case TCSETS:
    case TCSETSW:
        return copy_from_user(&st.termios, (void *)arg,
                              sizeof(st.termios)) < 0 ? -EFAULT : 0;
    case TCSETSF:
        if (copy_from_user(&st.termios, (void *)arg,
                           sizeof(st.termios)) < 0)
            return -EFAULT;
        tty_reset_input();
        return 0;
    case TIOCGWINSZ: {
        struct kernel_winsize ws = { st.rows, st.cols, 0, 0 };
        return copy_to_user((void *)arg, &ws, sizeof(ws)) < 0 ? -EFAULT : 0;
    }
    case TIOCSCTTY:
        if (current->sid != current->pid)
            return -EPERM;
        if (st.session && st.session != current->sid)
            return -EPERM;
        st.session = current->sid;
        st.foreground_pgid = current->pgid;
        return 0;
    case TIOCNOTTY:
        if (!st.session || st.session != current->sid)
            return -ENOTTY;
        if (current->sid == current->pid) {
            if (st.foreground_pgid > 0) {
                send_signal_group(st.foreground_pgid, SIGHUP);
                send_signal_group(st.foreground_pgid, SIGCONT);
            }
            st.session = 0;
            st.foreground_pgid = 0;
        }
        return 0;
    case TIOCSPGRP: {
        int pgid;
        if (st.session && st.session != current->sid)
            return -EPERM;
        if (copy_from_user(&pgid, (void *)arg, sizeof(pgid)) < 0)
            return -EFAULT;
        if (pgid <= 0 || !process_group_in_session(pgid, (int)current->sid))
            return -EPERM;
        st.foreground_pgid = pgid;
        return 0;
    }
    case TIOCGPGRP: {
        int pgid = st.foreground_pgid;
        if (copy_to_user((void *)arg, &pgid, sizeof(pgid)) < 0)
            return -EFAULT;
        return 0;
    }
    case TTY_IOCTL_CLEAR:
    case TIOCOUTQ:
        return 0;
    default:
        return -ENOTTY;
    }
}

static char_ops_t serial_tty_ops = {
    .read  = serial_tty_read,
    .write = serial_tty_write,
    .poll  = serial_tty_poll,
    .ioctl = serial_tty_ioctl,
};

void serial_tty_hangup_session(int sid)
{
    if (!sid || st.session != sid)
        return;
    if (st.foreground_pgid > 0) {
        send_signal_group(st.foreground_pgid, SIGHUP);
        send_signal_group(st.foreground_pgid, SIGCONT);
    }
    st.session = 0;
    st.foreground_pgid = 0;
}

void serial_tty_init(void)
{
    if (serial_get_port_count() <= 0) {
        printk("[ttyS0] no serial port available; serial console disabled\n");
        return;
    }

    memset(&st, 0, sizeof(st));
    st.termios = default_termios;
    st.cols = 80;
    st.rows = 25;
    st.active = 1;

    if (register_char_device(CHAR_DEV_TTYS0, &serial_tty_ops) != 0) {
        printk("[ttyS0] failed to register character device\n");
        st.active = 0;
        return;
    }
    char_set_blocking(CHAR_DEV_TTYS0, 1);
    devfs_register_device("ttyS0", DT_CHRDEV, CHAR_DEV_TTYS0, 0);
    printk("[ttyS0] serial console registered (COM1, 115200 8N1)\n");
}
