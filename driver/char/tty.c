#include "driver/char/tty.h"
#include "driver/char/vga.h"
#include "driver/char/char.h"
#include "timer.h"
#include "driver/char/termios.h"
#include "fs/devfs.h"
#include "kernel/signal.h"
#include "kernel/sched.h"
#include "kernel/process.h"
#include "mm/slab.h"
#include "errno.h"
#include "lib/printk.h"
#include "lib/string.h"
#include <stdint.h>

/* =========================================================================
 * Virtual terminals (tty1..tty12) on the VGA text / graphics console
 *
 * Each VT owns its screen cells, cursor, ANSI parser state, termios line
 * discipline, session and foreground process group.  Only the active VT is
 * drawn through the hardware backend; switching VTs clears the backend and
 * replays the newly active VT's cells.  /dev/tty0 is the active console
 * (whichever VT is displayed); /dev/tty1..ttyN are individual VTs.
 * ========================================================================= */

#define TAB_WIDTH   8
#define TTY_LINE_MAX 256
#define TTY_MAX_VT   12
#define TTY_IOCTL_CLEAR  0x1
#define TTY_IOCTL_SET_FG 0x2
#define TTY_IOCTL_GET_FG 0x3

typedef enum {
    TTY_STATE_NORMAL,
    TTY_STATE_ESC,
    TTY_STATE_CSI,
} tty_state_t;

typedef struct {
    uint16_t *cells;      /* cols*rows cells: (fg << 12) | (bg << 8) | char */
    uint8_t  col, row;
    int      cols, rows;
    tty_color_t fg, bg;
    tty_state_t state;
    int      params[8];
    int      param_count;
    int      current_param;
    uint8_t  bold;
    struct kernel_termios termios;
    char     line_buf[TTY_LINE_MAX];
    int      line_len, line_pos, line_ready;
    char     raw_buf[TTY_LINE_MAX];
    int      raw_len, raw_pos;
    volatile int foreground_pgid;
    volatile int session;
    int      in_use;
} vt_t;

static vt_t vts[TTY_MAX_VT];
static int active_vt = 0;
static int vt_count = 12;
static tty_backend_t tty_be;
static int tty_be_ready = 0;

static const struct kernel_termios default_termios = {
    .c_iflag = ICRNL,
    .c_oflag = OPOST | ONLCR,
    .c_cflag = CREAD | CS8,
    .c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK,
    .c_cc = {
        [VINTR]  = 0x03, [VQUIT] = 0x1C, [VERASE] = 0x7F, [VKILL] = 0x15,
        [VEOF]   = 0x04, [VMIN] = 1, [VTIME] = 0, [VSUSP] = 0x1A,
        [VSTART] = 0x11, [VSTOP] = 0x13, [VEOL] = 0,
    },
};

extern int copy_from_user(void *kernel_dst, const void *user_src, size_t n);
extern int copy_to_user(void *user_dst, const void *kernel_src, size_t n);
extern int send_signal_group(int pgid, int signum);

static void vt_clear(vt_t *v);
static void vt_putchar(vt_t *v, char c);
static void vt_puts_v(vt_t *v, const char *s);
static void vt_update_cursor(vt_t *v);
extern wait_queue_head_t select_wq;

/* Resolve a devfs minor to a VT: 0xF0 = active console (/dev/tty0),
 * 0..TTY_MAX_VT-1 = tty1..tty12. */
static vt_t *vt_from_scnd(int scnd_id)
{
    if (scnd_id == 0xF0)
        return &vts[active_vt];
    if (scnd_id < 0 || scnd_id >= vt_count)
        return &vts[active_vt];
    return &vts[scnd_id];
}

static void vt_resize(vt_t *v, int cols, int rows)
{
    if (cols <= 0) cols = 80;
    if (rows <= 0) rows = 25;
    int total = cols * rows;
    uint16_t *cells = (uint16_t *)kalloc((size_t)total * sizeof(uint16_t));
    if (!cells)
        return;
    uint8_t fg = v ? (uint8_t)v->fg : (uint8_t)TTY_WHITE;
    uint8_t bg = v ? (uint8_t)v->bg : (uint8_t)TTY_BLACK;
    uint16_t blank = (uint16_t)(fg | (bg << 4) | (0x07 << 8));
    for (int i = 0; i < total; i++)
        cells[i] = blank;
    if (v->cells)
        kfree(v->cells);
    v->cells = cells;
    v->cols = cols;
    v->rows = rows;
    if (v->col >= cols) v->col = 0;
    if (v->row >= rows) v->row = rows - 1;
}

static void vt_write_cell(vt_t *v, int col, int row, char c, uint8_t fg, uint8_t bg)
{
    if (col < 0 || row < 0 || col >= v->cols || row >= v->rows || !v->cells)
        return;
    /* Low byte = character, high byte = VGA attribute: bits 0-3 foreground,
     * bits 4-7 background (matches the hardware text buffer and gfxcon). */
    v->cells[row * v->cols + col] =
        (uint16_t)((uint8_t)c | (uint16_t)(((fg & 0x0F) | ((bg & 0x0F) << 4)) << 8));
    if (vt_count > 0 && v == &vts[active_vt] && tty_be_ready)
        tty_be.write_cell(col, row, c, fg, bg);
}

static void vt_update_cursor(vt_t *v)
{
    if (v == &vts[active_vt] && tty_be_ready)
        tty_be.set_cursor(v->col, v->row);
}

static void vt_clear_hw(vt_t *v)
{
    if (v == &vts[active_vt] && tty_be_ready)
        tty_be.clear();
}

static void vt_clear(vt_t *v)
{
    /* Hand the VGA console over to userspace: after the first user clear,
     * the kernel stops writing to the screen (serial only). */
    extern int kernel_vga_enabled;
    kernel_vga_enabled = 0;
    if (v->cells) {
        uint16_t blank = (uint16_t)(' ' | (uint16_t)(((v->fg & 0x0F) | ((v->bg & 0x0F) << 4)) << 8));
        for (int i = 0; i < v->cols * v->rows; i++)
            v->cells[i] = blank;
    }
    vt_clear_hw(v);
    v->col = 0;
    v->row = 0;
    vt_update_cursor(v);
}

static void vt_newline(vt_t *v)
{
    v->col = 0;
    v->row++;
    if (v->row >= v->rows) {
        if (tty_be_ready && v == &vts[active_vt])
            tty_be.scroll();
        if (v->cells && v->cols > 0 && v->rows > 1) {
            int stride = v->cols * (int)sizeof(uint16_t);
            memmove(v->cells, v->cells + v->cols,
                    (size_t)stride * (size_t)(v->rows - 1));
            uint16_t blank = (uint16_t)(' ' | (uint16_t)(((v->fg & 0x0F) | ((v->bg & 0x0F) << 4)) << 8));
            for (int i = 0; i < v->cols; i++)
                v->cells[(v->rows - 1) * v->cols + i] = blank;
        }
        v->row = v->rows - 1;
    }
}

static void vt_execute_csi(vt_t *v, char command)
{
    int n, m;
    switch (command) {
    case 'A':
        n = (v->param_count > 0 && v->params[0] > 0) ? v->params[0] : 1;
        v->row = v->row >= n ? (uint8_t)(v->row - n) : 0;
        break;
    case 'B':
        n = (v->param_count > 0 && v->params[0] > 0) ? v->params[0] : 1;
        v->row = (uint8_t)((v->row + n < v->rows) ? v->row + n : v->rows - 1);
        break;
    case 'C':
        n = (v->param_count > 0 && v->params[0] > 0) ? v->params[0] : 1;
        v->col = (uint8_t)((v->col + n < v->cols) ? v->col + n : v->cols - 1);
        break;
    case 'D':
        n = (v->param_count > 0 && v->params[0] > 0) ? v->params[0] : 1;
        v->col = v->col >= n ? (uint8_t)(v->col - n) : 0;
        break;
    case 'H':
    case 'f':
        n = (v->param_count > 0 && v->params[0] > 0) ? v->params[0] - 1 : 0;
        m = (v->param_count > 1 && v->params[1] > 0) ? v->params[1] - 1 : 0;
        if (n >= v->rows) n = v->rows - 1;
        if (m >= v->cols) m = v->cols - 1;
        v->col = (uint8_t)m;
        v->row = (uint8_t)n;
        v->state = TTY_STATE_NORMAL;
        vt_update_cursor(v);
        return;
    case 'J':
        n = (v->param_count > 0) ? v->params[0] : 0;
        if (n == 2) { vt_clear(v); return; }
        break;
    case 'K':
        for (int col = v->col; col < v->cols; col++)
            vt_write_cell(v, col, v->row, ' ', v->fg, v->bg);
        break;
    case 'm':
        for (int i = 0; i < v->param_count; i++) {
            int param = v->params[i];
            static const uint8_t ansi_to_vga[] = {0,4,2,6,1,5,3,7};
            if (param == 0) {
                v->fg = TTY_WHITE; v->bg = TTY_BLACK; v->bold = 0;
            } else if (param == 1) {
                v->bold = 1;
            } else if (param >= 30 && param <= 37) {
                v->fg = (tty_color_t)(ansi_to_vga[param - 30] + (v->bold ? 8 : 0));
            } else if (param >= 40 && param <= 47) {
                v->bg = (tty_color_t)ansi_to_vga[param - 40];
            }
        }
        break;
    }
    vt_update_cursor(v);
}

static void vt_putchar(vt_t *v, char c)
{
    switch (v->state) {
    case TTY_STATE_NORMAL:
        if (c == '\033') { v->state = TTY_STATE_ESC; return; }
        switch (c) {
        case '\n': vt_newline(v); break;
        case '\r': v->col = 0; break;
        case '\b':
            if (v->col > 0) { v->col--; vt_write_cell(v, v->col, v->row, ' ', v->fg, v->bg); }
            break;
        case '\t':
            {
                int next_tab = ((v->col / TAB_WIDTH) + 1) * TAB_WIDTH;
                if (next_tab >= v->cols) vt_newline(v);
                else while (v->col < next_tab) {
                    vt_write_cell(v, v->col, v->row, ' ', v->fg, v->bg);
                    v->col++;
                }
            }
            break;
        case '\a': break;
        default:
            if (c >= 32 && c <= 126) {
                vt_write_cell(v, v->col, v->row, c, v->fg, v->bg);
                v->col++;
                if (v->col >= v->cols) vt_newline(v);
            }
            break;
        }
        break;
    case TTY_STATE_ESC:
        if (c == '[') {
            v->state = TTY_STATE_CSI;
            v->param_count = 0;
            v->current_param = 0;
            for (int i = 0; i < 8; i++) v->params[i] = 0;
        } else {
            v->state = TTY_STATE_NORMAL;
        }
        break;
    case TTY_STATE_CSI:
        if (c >= '0' && c <= '9') {
            v->current_param = v->current_param * 10 + (c - '0');
        } else if (c == ';') {
            if (v->param_count < 8)
                v->params[v->param_count++] = v->current_param;
            v->current_param = 0;
        } else if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) {
            if (v->param_count < 8)
                v->params[v->param_count++] = v->current_param;
            vt_execute_csi(v, c);
            v->state = TTY_STATE_NORMAL;
        } else {
            v->state = TTY_STATE_NORMAL;
        }
        break;
    }
    vt_update_cursor(v);
}

/* ---- public single-console API (kernel console = VT1) ------------------- */

void tty_putchar(char c) { vt_putchar(&vts[0], c); }
void tty_puts(const char *str) { while (*str) vt_putchar(&vts[0], *str++); }
void tty_clear(void) { vt_clear(&vts[0]); }
void tty_set_color(tty_color_t fg, tty_color_t bg) { vts[0].fg = fg; vts[0].bg = bg; }
void tty_get_cursor(uint8_t *col, uint8_t *row)
{
    if (col) *col = vts[0].col;
    if (row) *row = vts[0].row;
}
void tty_set_cursor(int col, int row)
{
    vt_t *v = &vts[0];
    if (col < 0) col = 0;
    if (row < 0) row = 0;
    if (col >= v->cols) col = v->cols - 1;
    if (row >= v->rows) row = v->rows - 1;
    v->col = (uint8_t)col;
    v->row = (uint8_t)row;
    vt_update_cursor(v);
}
void tty_set_foreground(int pgid) { vts[0].foreground_pgid = pgid; }
int tty_get_foreground(void) { return vts[0].foreground_pgid; }

/* ---- per-VT line discipline --------------------------------------------- */

static void vt_echo_char(vt_t *v, int c)
{
    if (c == '\n')
        vt_putchar(v, '\r');
    vt_putchar(v, (char)c);
}

static void vt_line_erase(vt_t *v)
{
    if (v->line_len <= 0)
        return;
    v->line_len--;
    if ((v->termios.c_lflag & ECHO) && (v->termios.c_lflag & ECHOE))
        vt_puts_v(v, "\b \b");
    else if (v->termios.c_lflag & ECHO)
        vt_echo_char(v, v->termios.c_cc[VERASE]);
}

static void vt_puts_v(vt_t *v, const char *s)
{
    while (*s) vt_putchar(v, *s++);
}

static void vt_line_kill(vt_t *v)
{
    if (v->termios.c_lflag & ECHO) {
        if (v->termios.c_lflag & (ECHOE | ECHOK)) {
            for (int i = 0; i < v->line_len; i++)
                vt_puts_v(v, "\b \b");
        } else {
            vt_echo_char(v, v->termios.c_cc[VKILL]);
        }
    }
    v->line_len = 0;
}

static void vt_reset_input(vt_t *v)
{
    v->line_len = v->line_pos = v->line_ready = 0;
    v->raw_len = v->raw_pos = 0;
}

static int vt_handle_control(vt_t *v, int ascii)
{
    if (!(v->termios.c_lflag & ISIG))
        return 0;
    int signum = 0;
    if (ascii == v->termios.c_cc[VINTR])
        signum = SIGINT;
    else if (ascii == v->termios.c_cc[VQUIT])
        signum = SIGQUIT;
    else if (ascii == v->termios.c_cc[VSUSP])
        signum = SIGTSTP;
    if (signum == 0)
        return 0;
    int fg = v->foreground_pgid;
    if (fg > 0) {
        send_signal_group(fg, signum);
        return 1;
    }
    return 0;
}

int tty_handle_control(int ascii)
{
    return vt_handle_control(&vts[active_vt], ascii);
}

void tty_hangup_session(int sid)
{
    if (!sid) return;
    for (int i = 0; i < vt_count; i++) {
        vt_t *v = &vts[i];
        if (v->session != sid)
            continue;
        if (v->foreground_pgid > 0) {
            send_signal_group(v->foreground_pgid, SIGHUP);
            send_signal_group(v->foreground_pgid, SIGCONT);
        }
        v->session = 0;
        v->foreground_pgid = 0;
    }
}

static void vt_process_byte(vt_t *v, int c)
{
    uint32_t lflag = v->termios.c_lflag;
    uint32_t iflag = v->termios.c_iflag;

    if (lflag & ISIG) {
        if (c == v->termios.c_cc[VINTR] || c == v->termios.c_cc[VQUIT] ||
            c == v->termios.c_cc[VSUSP]) {
            if (vt_handle_control(v, c)) {
                if (lflag & ICANON)
                    v->line_len = 0;
                return;
            }
        }
    }
    if (lflag & ICANON) {
        if (c == v->termios.c_cc[VERASE] || c == 0x08) {
            vt_line_erase(v);
            return;
        }
        if (c == v->termios.c_cc[VKILL]) {
            vt_line_kill(v);
            return;
        }
        if (v->termios.c_cc[VEOF] && c == v->termios.c_cc[VEOF]) {
            if (v->line_len == 0) {
                v->line_buf[0] = '\0';
                v->line_len = 0;
                v->line_pos = 0;
                v->line_ready = 1;
            }
            return;
        }
        if (c == '\r' && (iflag & ICRNL))
            c = '\n';
        if (c == '\n' || (v->termios.c_cc[VEOL] && c == v->termios.c_cc[VEOL])) {
            if ((lflag & ECHO) || (lflag & ECHONL))
                vt_echo_char(v, '\n');
            if (v->line_len < TTY_LINE_MAX - 1) {
                v->line_buf[v->line_len++] = '\n';
            }
            v->line_pos = 0;
            v->line_ready = 1;
            return;
        }
        if (c >= 32 && c < 127) {
            if (v->line_len < TTY_LINE_MAX - 1) {
                v->line_buf[v->line_len++] = (char)c;
                if (lflag & ECHO)
                    vt_echo_char(v, c);
            }
            return;
        }
        return;
    }
    if (v->raw_len < TTY_LINE_MAX) {
        v->raw_buf[v->raw_len++] = (char)c;
        if (v->termios.c_lflag & ECHO)
            vt_echo_char(v, c);
    }
}

/* Drain keyboard bytes into the active VT. */
static void vt_pump(void)
{
    vt_t *v = &vts[active_vt];
    while (char_poll(3, 0)) {
        int c = cread(3, 0);
        if (c <= 0)
            break;
        vt_process_byte(v, c);
        if ((v->termios.c_lflag & ICANON) && v->line_ready)
            break;
    }
}

static int vt_read(vt_t *v)
{
    if (!v->in_use)
        return -EIO;
    if (v->session && current->sid == v->session &&
        current->pgid != v->foreground_pgid) {
        send_signal_group(current->pgid, SIGTTIN);
        return -EINTR;
    }
    for (;;) {
        if (v->line_ready) {
            int c = (uint8_t)v->line_buf[v->line_pos++];
            if (v->line_pos >= v->line_len) {
                v->line_ready = 0;
                v->line_pos = 0;
                v->line_len = 0;
            }
            return c;
        }
        if (v->raw_pos < v->raw_len)
            return (uint8_t)v->raw_buf[v->raw_pos++];

        if (v != &vts[active_vt]) {
            /* Non-active VT: nothing is typed into it until it is switched
             * to; block briefly (sleeping on the keyboard queue). */
            if (current->pending)
                return -EINTR;
            vt_pump();
            if (v->line_ready || v->raw_pos < v->raw_len)
                continue;
            sleep_on(&select_wq);
            continue;
        }
        vt_pump();
        if (v->line_ready)
            continue;
        if (v->raw_pos < v->raw_len)
            return (uint8_t)v->raw_buf[v->raw_pos++];

        if (v->termios.c_lflag & ICANON) {
            int c = char_read_block(3, 0);
            if (c < 0)
                return c;
            vt_process_byte(v, c);
        } else {
            unsigned vmin  = v->termios.c_cc[VMIN];
            unsigned vtime = v->termios.c_cc[VTIME];
            if (vmin == 0)
                vmin = 1;
            if (vmin == 1 && vtime == 0) {
                int c = char_read_block(3, 0);
                if (c < 0)
                    return c;
                return c;
            }
            uint32_t start = timer_get_ticks();
            uint32_t limit = vtime ? start + (uint32_t)vtime * 10 : 0;
            while ((unsigned)v->raw_len < vmin) {
                if (char_poll(3, 0)) {
                    int c = cread(3, 0);
                    if (c > 0) {
                        v->raw_buf[v->raw_len++] = (char)c;
                        start = timer_get_ticks();
                        limit = vtime ? start + (uint32_t)vtime * 10 : 0;
                        continue;
                    }
                }
                if (vtime && v->raw_len > 0 && timer_get_ticks() >= limit)
                    break;
                int c = char_read_block(3, 0);
                if (c < 0)
                    return c;
                if (c > 0) {
                    v->raw_buf[v->raw_len++] = (char)c;
                    start = timer_get_ticks();
                    limit = vtime ? start + (uint32_t)vtime * 10 : 0;
                }
            }
            if (v->raw_len > 0)
                return (uint8_t)v->raw_buf[v->raw_pos++];
            return 0;
        }
    }
}

static int tty_read_cb(int scnd_id) { return vt_read(vt_from_scnd(scnd_id)); }

static int tty_poll_cb(int scnd_id)
{
    vt_t *v = vt_from_scnd(scnd_id);
    if (v == &vts[active_vt])
        vt_pump();
    if (v->line_ready)
        return 1;
    if (v->raw_pos < v->raw_len)
        return 1;
    return 0;
}

static int tty_write_cb(int scnd_id, char c)
{
    vt_t *v = vt_from_scnd(scnd_id);
    if ((v->termios.c_lflag & TOSTOP) && v->session &&
        current->sid == v->session && current->pgid != v->foreground_pgid) {
        send_signal_group(current->pgid, SIGTTOU);
        return -EINTR;
    }
    if ((v->termios.c_oflag & OPOST) && (v->termios.c_oflag & ONLCR) && c == '\n') {
        vt_putchar(v, '\r');
        vt_putchar(v, '\n');
    } else {
        vt_putchar(v, c);
    }
    return 0;
}

static int tty_ioctl_cb(int prim_id, int scnd_id, unsigned int command, uint32_t arg)
{
    (void)prim_id;
    vt_t *v = vt_from_scnd(scnd_id);
    switch (command) {
    case TTY_IOCTL_CLEAR: vt_clear(v); return 0;
    case TTY_IOCTL_SET_FG: v->foreground_pgid = (int)arg; return 0;
    case TTY_IOCTL_GET_FG: return v->foreground_pgid;
    case TCGETS:
        if (copy_to_user((void *)arg, &v->termios, sizeof(v->termios)) < 0)
            return -EFAULT;
        return 0;
    case TCSETS:
    case TCSETSW:
        if (copy_from_user(&v->termios, (void *)arg, sizeof(v->termios)) < 0)
            return -EFAULT;
        return 0;
    case TCSETSF:
        if (copy_from_user(&v->termios, (void *)arg, sizeof(v->termios)) < 0)
            return -EFAULT;
        vt_reset_input(v);
        return 0;
    case TIOCGWINSZ: {
        struct kernel_winsize ws = { (uint16_t)v->rows, (uint16_t)v->cols, 0, 0 };
        if (copy_to_user((void *)arg, &ws, sizeof(ws)) < 0)
            return -EFAULT;
        return 0;
    }
    case TIOCSCTTY:
        if (current->sid != current->pid)
            return -EPERM;
        if (v->session && v->session != current->sid)
            return -EPERM;
        v->session = current->sid;
        v->foreground_pgid = current->pgid;
        return 0;
    case TIOCNOTTY:
        if (!v->session || v->session != current->sid)
            return -ENOTTY;
        if (current->sid == current->pid) {
            if (v->foreground_pgid > 0) {
                send_signal_group(v->foreground_pgid, SIGHUP);
                send_signal_group(v->foreground_pgid, SIGCONT);
            }
            v->session = 0;
            v->foreground_pgid = 0;
        }
        return 0;
    case TIOCSPGRP: {
        int pgid;
        if (v->session && v->session != current->sid)
            return -EPERM;
        if (copy_from_user(&pgid, (void *)arg, sizeof(pgid)) < 0)
            return -EFAULT;
        if (pgid <= 0 || !process_group_in_session(pgid, (int)current->sid))
            return -EPERM;
        v->foreground_pgid = pgid;
        return 0;
    }
    case TIOCGPGRP: {
        int pgid = v->foreground_pgid;
        if (copy_to_user((void *)arg, &pgid, sizeof(pgid)) < 0)
            return -EFAULT;
        return 0;
    }
    case VT_GETACTIVE:
        return active_vt;
    case VT_SETACTIVE:
        tty_switch_vt((int)arg);
        return 0;
    case VT_GETCOUNT:
        return vt_count;
    default:
        return -ENOTTY;
    }
}

/* Switch the visible VT (0-based).  Redraws the target VT's cells. */
void tty_switch_vt(int idx)
{
    if (idx < 0 || idx >= vt_count || !vts[idx].in_use)
        return;
    if (idx == active_vt)
        return;
    active_vt = idx;
    vt_t *v = &vts[idx];
    if (tty_be_ready) {
        tty_be.clear();
        for (int r = 0; r < v->rows; r++)
            for (int c = 0; c < v->cols; c++) {
                uint16_t cell = v->cells ? v->cells[r * v->cols + c]
                                         : (uint16_t)(' ' | (0x07 << 8));
                uint8_t attr = (uint8_t)(cell >> 8);
                tty_be.write_cell(c, r, (char)(cell & 0xFF),
                                  (uint8_t)(attr & 0x0F),
                                  (uint8_t)((attr >> 4) & 0x0F));
            }
    }
    vt_update_cursor(v);
    char_wakeup(3);
}

int tty_get_active_vt(void) { return active_vt; }

void tty_set_vt_count(int n)
{
    if (n < 1) n = 1;
    if (n > TTY_MAX_VT) n = TTY_MAX_VT;
    vt_count = n;
}

void tty_attach_backend(tty_backend_t *be)
{
    if (!be)
        return;
    tty_be = *be;
    if (tty_be.cols <= 0) tty_be.cols = 80;
    if (tty_be.rows <= 0) tty_be.rows = 25;
    tty_be_ready = 1;
    for (int i = 0; i < vt_count; i++) {
        vt_t *v = &vts[i];
        vt_resize(v, tty_be.cols, tty_be.rows);
    }
    vt_update_cursor(&vts[active_vt]);
}

void tty_init(void)
{
    for (int i = 0; i < TTY_MAX_VT; i++) {
        vt_t *v = &vts[i];
        memset(v, 0, sizeof(*v));
        v->fg = TTY_WHITE;
        v->bg = TTY_BLACK;
        v->state = TTY_STATE_NORMAL;
        v->termios = default_termios;
        v->in_use = 1;
    }
    if (!tty_be_ready) {
        vga_fill_tty_backend(&tty_be);
        tty_be_ready = 1;
    }
    for (int i = 0; i < TTY_MAX_VT; i++)
        vt_resize(&vts[i], tty_be.cols, tty_be.rows);

    char_ops_t ops = { .read = tty_read_cb, .write = tty_write_cb,
                       .poll = tty_poll_cb, .ioctl = tty_ioctl_cb };
    register_char_device(2, &ops);
    devfs_register_device("tty0", DT_CHRDEV, 2, 0xF0);
    for (int i = 0; i < TTY_MAX_VT; i++) {
        char name[8] = { 't', 't', 'y', (char)('1' + (i < 9 ? i : 0)), 0, 0 };
        if (i >= 9) {
            name[3] = '1';
            name[4] = (char)('0' + (i - 9));
            name[5] = 0;
        }
        devfs_register_device(name, DT_CHRDEV, 2, i);
    }
}
