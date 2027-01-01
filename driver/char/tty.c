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
    uint16_t *cells;      /* cols*rows VGA cells: char | (attribute << 8), attr = fg | bg<<4 */
    uint8_t  col, row;
    int      cols, rows;
    tty_color_t fg, bg;
    tty_state_t state;
    int      params[8];
    int      param_count;
    int      current_param;
    uint8_t  bold;
    uint8_t  dim;           /* SGR 2 faint */
    uint8_t  underline;     /* SGR 4 underline */
    uint8_t  italic;        /* SGR 3 italic */
    uint8_t  blink;         /* SGR 5/6 blink */
    uint8_t  reverse;       /* SGR 7: swap fg/bg on output */
    uint8_t *styles;        /* per-cell TTY_STYLE_* flags (cols*rows) */
    uint16_t *alt_cells;    /* alternate screen buffer (?47/?1047/?1049) */
    uint8_t  *alt_styles;
    int       alt_active;
    uint8_t  alt_saved_col, alt_saved_row;
    uint8_t  alt_saved_valid;
    uint8_t  out_stopped;   /* IXON: output paused by VSTOP (^S) */
    uint8_t  cursor_visible;/* DECTCEM (CSI ?25 h/l) */
    uint8_t  saved_valid;
    uint8_t  saved_col, saved_row, saved_fg, saved_bg;
    int      top_margin, bottom_margin;   /* scroll region (inclusive, 0-based) */
    int      priv;          /* CSI started with '?' */
    struct linux_termios termios;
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

static const struct linux_termios default_termios = {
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
static void vt_scroll_up(vt_t *v, int top, int bottom, int count);
static void vt_scroll_down(vt_t *v, int top, int bottom, int count);
static void vt_draw_cell(vt_t *v, int col, int row);
static void vt_redraw_all(vt_t *v);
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

static uint8_t vt_style_bits(const vt_t *v)
{
    uint8_t f = 0;
    if (v->bold) f |= TTY_STYLE_BOLD;
    if (v->dim) f |= TTY_STYLE_DIM;
    if (v->underline) f |= TTY_STYLE_UNDERLINE;
    if (v->italic) f |= TTY_STYLE_ITALIC;
    if (v->blink) f |= TTY_STYLE_BLINK;
    return f;
}

static uint16_t vt_pack_cell(char c, uint8_t fg, uint8_t bg)
{
    return (uint16_t)((uint8_t)c |
        (uint16_t)(((fg & 0x0F) | ((bg & 0x0F) << 4)) << 8));
}

static void vt_resize(vt_t *v, int cols, int rows)
{
    if (cols <= 0) cols = 80;
    if (rows <= 0) rows = 25;
    int total = cols * rows;
    uint16_t *main_cells = (uint16_t *)kalloc((size_t)total * sizeof(uint16_t));
    uint8_t  *main_styles = (uint8_t *)kalloc((size_t)total);
    uint16_t *alt_cells = (uint16_t *)kalloc((size_t)total * sizeof(uint16_t));
    uint8_t  *alt_styles = (uint8_t *)kalloc((size_t)total);
    if (!main_cells || !main_styles || !alt_cells || !alt_styles) {
        if (main_cells) kfree(main_cells);
        if (main_styles) kfree(main_styles);
        if (alt_cells) kfree(alt_cells);
        if (alt_styles) kfree(alt_styles);
        return;
    }
    uint8_t fg = v ? (uint8_t)v->fg : (uint8_t)TTY_WHITE;
    uint8_t bg = v ? (uint8_t)v->bg : (uint8_t)TTY_BLACK;
    uint16_t blank = vt_pack_cell(' ', fg, bg);
    for (int i = 0; i < total; i++) {
        main_cells[i] = blank; main_styles[i] = 0;
        alt_cells[i] = blank;  alt_styles[i] = 0;
    }
    if (v->cells) kfree(v->cells);
    if (v->styles) kfree(v->styles);
    if (v->alt_cells) kfree(v->alt_cells);
    if (v->alt_styles) kfree(v->alt_styles);
    if (v->alt_active) {
        v->cells = alt_cells; v->styles = alt_styles;
        v->alt_cells = main_cells; v->alt_styles = main_styles;
    } else {
        v->cells = main_cells; v->styles = main_styles;
        v->alt_cells = alt_cells; v->alt_styles = alt_styles;
    }
    v->cols = cols;
    v->rows = rows;
    v->top_margin = 0;
    v->bottom_margin = rows - 1;
    if (v->col >= cols) v->col = 0;
    if (v->row >= rows) v->row = rows - 1;
}

/* Write one cell to the VT buffer; fg/bg are effective values (reverse
 * already applied by the caller); `style` is the TTY_STYLE_* flags. */
static void vt_store_cell(vt_t *v, int col, int row, char c, uint8_t fg,
                          uint8_t bg, uint8_t style)
{
    if (col < 0 || row < 0 || col >= v->cols || row >= v->rows || !v->cells)
        return;
    int idx = row * v->cols + col;
    v->cells[idx] = vt_pack_cell(c, fg, bg);
    if (v->styles)
        v->styles[idx] = style;
}

/* Draw one already-stored cell to the hardware backend. */
static void vt_draw_cell(vt_t *v, int col, int row)
{
    if (vt_count <= 0 || v != &vts[active_vt] || !tty_be_ready || !v->cells)
        return;
    int idx = row * v->cols + col;
    uint16_t cell = v->cells[idx];
    uint8_t attr = (uint8_t)(cell >> 8);
    uint8_t fg = attr & 0x0F, bg = (attr >> 4) & 0x0F;
    uint8_t style = v->styles ? v->styles[idx] : 0;
    if (tty_be.write_attr)
        tty_be.write_attr(col, row, (char)(cell & 0xFF), fg, bg, style);
    else
        tty_be.write_cell(col, row, (char)(cell & 0xFF), fg, bg);
}

/* Repaint the whole visible VT buffer to the backend (no clear). */
static void vt_redraw_all(vt_t *v)
{
    if (vt_count <= 0 || v != &vts[active_vt] || !tty_be_ready)
        return;
    for (int r = 0; r < v->rows; r++)
        for (int c = 0; c < v->cols; c++)
            vt_draw_cell(v, c, r);
}

static void vt_write_cell(vt_t *v, int col, int row, char c, uint8_t fg, uint8_t bg)
{
    uint8_t eff_fg = fg, eff_bg = bg;
    if (v->reverse) { eff_fg = bg; eff_bg = fg; }
    uint8_t style = vt_style_bits(v);
    vt_store_cell(v, col, row, c, eff_fg, eff_bg, style);
    if (vt_count > 0 && v == &vts[active_vt] && tty_be_ready) {
        if (tty_be.write_attr)
            tty_be.write_attr(col, row, c, eff_fg, eff_bg, style);
        else
            tty_be.write_cell(col, row, c, eff_fg, eff_bg);
    }
}

static void vt_update_cursor(vt_t *v)
{
    if (v == &vts[active_vt] && tty_be_ready) {
        if (tty_be.cursor_enable)
            tty_be.cursor_enable(v->cursor_visible);
        if (v->cursor_visible)
            tty_be.set_cursor(v->col, v->row);
    }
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
        uint8_t fg = (uint8_t)v->fg, bg = (uint8_t)v->bg;
        if (v->reverse) { uint8_t t = fg; fg = bg; bg = t; }
        uint16_t blank = vt_pack_cell(' ', fg, bg);
        for (int i = 0; i < v->cols * v->rows; i++) {
            v->cells[i] = blank;
            if (v->styles) v->styles[i] = 0;
        }
    }
    vt_clear_hw(v);
    v->col = 0;
    v->row = 0;
    vt_update_cursor(v);
}

static void vt_newline(vt_t *v)
{
    v->col = 0;
    if (v->row < v->bottom_margin) {
        v->row++;
        return;
    }
    /* At the bottom margin: scroll only the active scroll region. */
    vt_scroll_up(v, v->top_margin, v->bottom_margin, 1);
}

/* Raw input queue helpers.  raw_pos/raw_len only move forward, so the queue
 * must be recycled once it drains; without this raw_len eventually reaches
 * TTY_LINE_MAX and all further keyboard input is silently dropped (the
 * "terminal freezes after typing enough characters" bug). */
static void vt_raw_compact(vt_t *v)
{
    if (v->raw_pos >= v->raw_len) {
        v->raw_pos = 0;
        v->raw_len = 0;
    }
}

static int vt_raw_append(vt_t *v, char c)
{
    vt_raw_compact(v);
    if (v->raw_len >= TTY_LINE_MAX)
        return -1;
    v->raw_buf[v->raw_len++] = c;
    return 0;
}

static int vt_raw_has_space(vt_t *v)
{
    vt_raw_compact(v);
    return v->raw_len < TTY_LINE_MAX;
}

/* Queue bytes into the VT's input side (terminal replies to DSR/DA). */
static void vt_reply(vt_t *v, const char *s)
{
    while (*s) {
        if (vt_raw_append(v, *s) < 0)
            break;
        s++;
    }
}

static int param_or(const vt_t *v, int i, int def)
{
    if (i < v->param_count && v->params[i] > 0)
        return v->params[i];
    return def;
}

static uint16_t vt_blank_cell(vt_t *v)
{
    uint8_t fg = (uint8_t)v->fg, bg = (uint8_t)v->bg;
    if (v->reverse) { uint8_t t = fg; fg = bg; bg = t; }
    return (uint16_t)(' ' | (uint16_t)((fg & 0x0F) | ((bg & 0x0F) << 4)) << 8);
}

static uint8_t vt_blank_style(vt_t *v)
{
    return (uint8_t)(vt_style_bits(v) & (TTY_STYLE_BOLD | TTY_STYLE_DIM |
                     TTY_STYLE_UNDERLINE | TTY_STYLE_ITALIC |
                     TTY_STYLE_BLINK));
}

/* Scroll rows [top..bottom] up by `count` (blank rows at bottom); redraw the
 * affected rows on the active VT. */
static void vt_scroll_up(vt_t *v, int top, int bottom, int count)
{
    if (count <= 0 || !v->cells)
        return;
    if (top < 0) top = 0;
    if (bottom >= v->rows) bottom = v->rows - 1;
    if (top >= bottom)
        return;
    if (count > bottom - top + 1)
        count = bottom - top + 1;
    for (int r = top; r + count <= bottom; r++) {
        memcpy(&v->cells[r * v->cols], &v->cells[(r + count) * v->cols],
               (size_t)v->cols * sizeof(uint16_t));
        if (v->styles)
            memcpy(&v->styles[r * v->cols], &v->styles[(r + count) * v->cols],
                   (size_t)v->cols);
    }
    for (int r = bottom - count + 1; r <= bottom; r++)
        for (int c = 0; c < v->cols; c++) {
            v->cells[r * v->cols + c] = vt_blank_cell(v);
            if (v->styles) v->styles[r * v->cols + c] = vt_blank_style(v);
        }
    if (v == &vts[active_vt] && tty_be_ready)
        for (int r = top; r <= bottom; r++)
            for (int c = 0; c < v->cols; c++)
                vt_draw_cell(v, c, r);
}

static void vt_scroll_down(vt_t *v, int top, int bottom, int count)
{
    if (count <= 0 || !v->cells)
        return;
    if (top < 0) top = 0;
    if (bottom >= v->rows) bottom = v->rows - 1;
    if (top >= bottom)
        return;
    if (count > bottom - top + 1)
        count = bottom - top + 1;
    for (int r = bottom; r - count >= top; r--) {
        memcpy(&v->cells[r * v->cols], &v->cells[(r - count) * v->cols],
               (size_t)v->cols * sizeof(uint16_t));
        if (v->styles)
            memcpy(&v->styles[r * v->cols], &v->styles[(r - count) * v->cols],
                   (size_t)v->cols);
    }
    for (int r = top; r < top + count; r++)
        for (int c = 0; c < v->cols; c++) {
            v->cells[r * v->cols + c] = vt_blank_cell(v);
            if (v->styles) v->styles[r * v->cols + c] = vt_blank_style(v);
        }
    if (v == &vts[active_vt] && tty_be_ready)
        for (int r = top; r <= bottom; r++)
            for (int c = 0; c < v->cols; c++)
                vt_draw_cell(v, c, r);
}

static void vt_erase_cell(vt_t *v, int col, int row, int count)
{
    uint8_t fg = (uint8_t)v->fg, bg = (uint8_t)v->bg;
    if (v->reverse) { uint8_t t = fg; fg = bg; bg = t; }
    uint8_t style = vt_blank_style(v);
    for (int i = 0; i < count && col + i < v->cols; i++) {
        vt_store_cell(v, col + i, row, ' ', fg, bg, style);
        if (v == &vts[active_vt] && tty_be_ready)
            vt_draw_cell(v, col + i, row);
    }
}

static void vt_execute_csi(vt_t *v, char command)
{
    int n, m;
    switch (command) {
    case 'A':   /* CUU cursor up */
        n = param_or(v, 0, 1);
        for (int i = 0; i < n && v->row > 0; i++) v->row--;
        break;
    case 'B':   /* CUD cursor down */
        n = param_or(v, 0, 1);
        for (int i = 0; i < n && v->row < v->rows - 1; i++) v->row++;
        break;
    case 'C':   /* CUF cursor forward */
        v->col = (uint8_t)((v->col + param_or(v, 0, 1) < v->cols) ? v->col + param_or(v, 0, 1) : v->cols - 1);
        break;
    case 'D':   /* CUB cursor back */
        n = param_or(v, 0, 1);
        v->col = v->col >= n ? (uint8_t)(v->col - n) : 0;
        break;
    case 'E':   /* CNL next line */
        n = param_or(v, 0, 1);
        v->row = (uint8_t)((v->row + n < v->rows) ? v->row + n : v->rows - 1);
        v->col = 0;
        break;
    case 'F':   /* CPL prev line */
        n = param_or(v, 0, 1);
        v->row = v->row >= n ? (uint8_t)(v->row - n) : 0;
        v->col = 0;
        break;
    case 'G':   /* CHA column */
        n = param_or(v, 0, 1) - 1;
        v->col = (uint8_t)(n < v->cols ? n : v->cols - 1);
        break;
    case 'd':   /* VPA row */
        n = param_or(v, 0, 1) - 1;
        v->row = (uint8_t)(n < v->rows ? n : v->rows - 1);
        break;
    case 'H':   /* CUP */
    case 'f':
        n = param_or(v, 0, 1) - 1;
        m = param_or(v, 1, 1) - 1;
        if (n >= v->rows) n = v->rows - 1;
        if (m >= v->cols) m = v->cols - 1;
        v->row = (uint8_t)n;
        v->col = (uint8_t)m;
        break;
    case 'J':   /* ED */
        n = v->param_count > 0 ? v->params[0] : 0;
        if (n == 0) {
            vt_erase_cell(v, v->col, v->row, v->cols - v->col);
            for (int r = v->row + 1; r < v->rows; r++)
                vt_erase_cell(v, 0, r, v->cols);
        } else if (n == 1) {
            for (int r = 0; r < v->row; r++)
                vt_erase_cell(v, 0, r, v->cols);
            vt_erase_cell(v, 0, v->row, v->col + 1);
        } else if (n == 2 || n == 3) {
            vt_clear(v);
        }
        break;
    case 'K':   /* EL */
        n = v->param_count > 0 ? v->params[0] : 0;
        if (n == 0) vt_erase_cell(v, v->col, v->row, v->cols - v->col);
        else if (n == 1) vt_erase_cell(v, 0, v->row, v->col + 1);
        else if (n == 2) vt_erase_cell(v, 0, v->row, v->cols);
        break;
    case 'L':   /* IL insert lines at cursor */
        n = param_or(v, 0, 1);
        vt_scroll_down(v, v->row, v->bottom_margin, n);
        vt_scroll_up(v, v->top_margin, v->top_margin, 0);
        break;
    case 'M':   /* DL delete lines at cursor */
        n = param_or(v, 0, 1);
        vt_scroll_up(v, v->row, v->bottom_margin, n);
        break;
    case 'P':   /* DCH delete characters */
        n = param_or(v, 0, 1);
        if (v->cells && v->row < v->rows) {
            uint16_t blank_cell = vt_blank_cell(v);
            uint8_t blank_style = vt_blank_style(v);
            int row = v->row;
            for (int c = v->col; c < v->cols; c++) {
                if (c + n < v->cols) {
                    v->cells[row * v->cols + c] = v->cells[row * v->cols + c + n];
                    if (v->styles)
                        v->styles[row * v->cols + c] = v->styles[row * v->cols + c + n];
                } else {
                    v->cells[row * v->cols + c] = blank_cell;
                    if (v->styles) v->styles[row * v->cols + c] = blank_style;
                }
            }
            if (v == &vts[active_vt] && tty_be_ready)
                for (int c = v->col; c < v->cols; c++)
                    vt_draw_cell(v, c, row);
        }
        break;
    case '@':   /* ICH insert characters */
        n = param_or(v, 0, 1);
        if (v->cells && v->row < v->rows) {
            uint16_t blank_cell = vt_blank_cell(v);
            uint8_t blank_style = vt_blank_style(v);
            int row = v->row;
            for (int c = v->cols - 1; c >= v->col; c--) {
                if (c - n >= v->col) {
                    v->cells[row * v->cols + c] = v->cells[row * v->cols + c - n];
                    if (v->styles)
                        v->styles[row * v->cols + c] = v->styles[row * v->cols + c - n];
                } else {
                    v->cells[row * v->cols + c] = blank_cell;
                    if (v->styles) v->styles[row * v->cols + c] = blank_style;
                }
            }
            if (v == &vts[active_vt] && tty_be_ready)
                for (int c = v->col; c < v->cols; c++)
                    vt_draw_cell(v, c, row);
        }
        break;
    case 'X':   /* ECH erase chars */
        n = param_or(v, 0, 1);
        vt_erase_cell(v, v->col, v->row, n);
        break;
    case 'S':   /* SU scroll up */
        vt_scroll_up(v, v->top_margin, v->bottom_margin, param_or(v, 0, 1));
        break;
    case 'T':   /* SD scroll down */
        vt_scroll_down(v, v->top_margin, v->bottom_margin, param_or(v, 0, 1));
        break;
    case 'r':   /* DECSTBM set scroll region */
        n = param_or(v, 0, 1) - 1;
        m = param_or(v, 1, v->rows) - 1;
        if (n < 0) n = 0;
        if (m >= v->rows) m = v->rows - 1;
        if (n < m) {
            v->top_margin = n;
            v->bottom_margin = m;
            v->row = 0;
            v->col = 0;
        }
        break;
    case 's':   /* SCOSC save cursor */
        v->saved_col = v->col; v->saved_row = v->row;
        v->saved_fg = (uint8_t)v->fg; v->saved_bg = (uint8_t)v->bg;
        v->saved_valid = 1;
        break;
    case 'u':   /* SCORC restore cursor */
        if (v->saved_valid) {
            v->col = v->saved_col; v->row = v->saved_row;
            v->fg = (tty_color_t)v->saved_fg; v->bg = (tty_color_t)v->saved_bg;
        }
        break;
    case 'n':   /* DSR */
        n = v->param_count > 0 ? v->params[0] : 0;
        if (n == 5) {
            vt_reply(v, "\033[0n");
        } else if (n == 6) {
            char buf[32];
            int len = 0;
            buf[len++] = '\033'; buf[len++] = '[';
            int rr = v->row + 1, cc = v->col + 1;
            char tmp[8]; int t;
            t = 0; do { tmp[t++] = (char)('0' + rr % 10); rr /= 10; } while (rr);
            while (t) buf[len++] = tmp[--t];
            buf[len++] = ';';
            t = 0; do { tmp[t++] = (char)('0' + cc % 10); cc /= 10; } while (cc);
            while (t) buf[len++] = tmp[--t];
            buf[len++] = 'n'; buf[len] = 0;
            vt_reply(v, buf);
        }
        break;
    case 'c':   /* DA - primary device attributes: VT100 with ANSI colours */
        if (v->param_count == 0 || v->params[0] == 0)
            vt_reply(v, "\033[?1;2c");
        break;
    case 'h':   /* SM set mode */
    case 'l':   /* RM reset mode */
        if (v->priv) {
            for (int i = 0; i < v->param_count; i++) {
                int mode = v->params[i];
                if (mode == 25) {                 /* DECTCEM show/hide cursor */
                    v->cursor_visible = (command == 'h');
                } else if (mode == 47 || mode == 1047 || mode == 1049) {
                    int enter = (command == 'h');
                    if (mode == 1049) {
                        if (enter) {
                            /* save main-screen cursor, switch to blank alt */
                            v->alt_saved_col = v->col;
                            v->alt_saved_row = v->row;
                            v->alt_saved_valid = 1;
                            if (!v->alt_active) {
                                uint16_t *tc = v->cells; v->cells = v->alt_cells; v->alt_cells = tc;
                                uint8_t *ts = v->styles; v->styles = v->alt_styles; v->alt_styles = ts;
                                v->alt_active = 1;
                                vt_clear(v);
                            }
                            v->top_margin = 0; v->bottom_margin = v->rows - 1;
                            v->row = 0; v->col = 0;
                        } else if (v->alt_active) {
                            uint16_t *tc = v->cells; v->cells = v->alt_cells; v->alt_cells = tc;
                            uint8_t *ts = v->styles; v->styles = v->alt_styles; v->alt_styles = ts;
                            v->alt_active = 0;
                            if (v->alt_saved_valid) {
                                v->col = v->alt_saved_col; v->row = v->alt_saved_row;
                            }
                            v->top_margin = 0; v->bottom_margin = v->rows - 1;
                            vt_clear_hw(v);
                            vt_redraw_all(v);
                        }
                    } else if (mode == 47 || mode == 1047) {
                        if (enter && !v->alt_active) {
                            uint16_t *tc = v->cells; v->cells = v->alt_cells; v->alt_cells = tc;
                            uint8_t *ts = v->styles; v->styles = v->alt_styles; v->alt_styles = ts;
                            v->alt_active = 1;
                            if (mode == 1047) vt_clear(v);
                            else vt_clear_hw(v), vt_redraw_all(v);
                        } else if (!enter && v->alt_active) {
                            uint16_t *tc = v->cells; v->cells = v->alt_cells; v->alt_cells = tc;
                            uint8_t *ts = v->styles; v->styles = v->alt_styles; v->alt_styles = ts;
                            v->alt_active = 0;
                            vt_clear_hw(v);
                            vt_redraw_all(v);
                        }
                    }
                } else if (mode == 1048) {
                    if (command == 'h') {
                        v->alt_saved_col = v->col; v->alt_saved_row = v->row;
                        v->alt_saved_valid = 1;
                    } else if (v->alt_saved_valid) {
                        v->col = v->alt_saved_col; v->row = v->alt_saved_row;
                    }
                } else if (mode == 7) {
                    /* DECAWM auto-wrap: not tracked separately; always on */
                }
            }
        }
        break;
    case 'm':   /* SGR */
        if (v->param_count == 0) {
            v->params[0] = 0; v->param_count = 1;
        }
        for (int i = 0; i < v->param_count; i++) {
            int param = v->params[i];
            static const uint8_t ansi_to_vga[] = {0,4,2,6,1,5,3,7};
            if (param == 0) {
                v->fg = TTY_WHITE; v->bg = TTY_BLACK; v->bold = 0; v->reverse = 0;
                v->dim = 0; v->italic = 0; v->underline = 0; v->blink = 0;
            } else if (param == 1) {
                v->bold = 1; v->dim = 0;
            } else if (param == 2) {
                v->dim = 1; v->bold = 0;
            } else if (param == 3) {
                v->italic = 1;
            } else if (param == 4) {
                v->underline = 1;
            } else if (param == 5 || param == 6) {
                v->blink = 1;
            } else if (param == 7) {
                v->reverse = 1;
            } else if (param == 22) {
                v->bold = 0; v->dim = 0;
            } else if (param == 23) {
                v->italic = 0;
            } else if (param == 24) {
                v->underline = 0;
            } else if (param == 25) {
                v->blink = 0;
            } else if (param == 27) {
                v->reverse = 0;
            } else if (param == 39) {
                v->fg = TTY_WHITE;
            } else if (param == 49) {
                v->bg = TTY_BLACK;
            } else if (param >= 30 && param <= 37) {
                v->fg = (tty_color_t)(ansi_to_vga[param - 30] + (v->bold ? 8 : 0));
            } else if (param >= 40 && param <= 47) {
                v->bg = (tty_color_t)ansi_to_vga[param - 40];
            } else if (param >= 90 && param <= 97) {
                v->fg = (tty_color_t)(ansi_to_vga[param - 90] + 8);
            } else if (param >= 100 && param <= 107) {
                v->bg = (tty_color_t)(ansi_to_vga[param - 100] + 0);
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
        case '\b':   /* BS: cursor left only; it must not erase the cell
                       * (busybox lineedit uses BS to move back, then
                       * redraws; erasing here made characters vanish) */
            if (v->col > 0) v->col--;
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
        v->state = TTY_STATE_NORMAL;
        switch (c) {
        case '[':
            v->state = TTY_STATE_CSI;
            v->param_count = 0;
            v->current_param = 0;
            v->priv = 0;
            for (int i = 0; i < 8; i++) v->params[i] = 0;
            break;
        case '7':   /* DECSC save cursor */
            v->saved_col = v->col; v->saved_row = v->row;
            v->saved_fg = (uint8_t)v->fg; v->saved_bg = (uint8_t)v->bg;
            v->saved_valid = 1;
            break;
        case '8':   /* DECRC restore cursor */
            if (v->saved_valid) {
                v->col = v->saved_col; v->row = v->saved_row;
                v->fg = (tty_color_t)v->saved_fg; v->bg = (tty_color_t)v->saved_bg;
            }
            break;
        case 'M':   /* RI reverse index: move up, scroll down at top */
            if (v->row == v->top_margin)
                vt_scroll_down(v, v->top_margin, v->bottom_margin, 1);
            else if (v->row > 0)
                v->row--;
            break;
        case 'D':   /* IND index */
            if (v->row == v->bottom_margin)
                vt_scroll_up(v, v->top_margin, v->bottom_margin, 1);
            else if (v->row < v->rows - 1)
                v->row++;
            break;
        case 'E':   /* NEL next line */
            v->col = 0;
            if (v->row == v->bottom_margin)
                vt_scroll_up(v, v->top_margin, v->bottom_margin, 1);
            else if (v->row < v->rows - 1)
                v->row++;
            break;
        case 'c':   /* RIS full reset */
            vt_clear(v);
            v->fg = TTY_WHITE; v->bg = TTY_BLACK; v->bold = 0; v->reverse = 0;
            v->top_margin = 0; v->bottom_margin = v->rows - 1;
            v->cursor_visible = 1;
            break;
        default:
            break;
        }
        break;
    case TTY_STATE_CSI:
        if (c >= '0' && c <= '9') {
            v->current_param = v->current_param * 10 + (c - '0');
        } else if (c == ';') {
            if (v->param_count < 8)
                v->params[v->param_count++] = v->current_param;
            v->current_param = 0;
        } else if (c == '?' && v->param_count == 0 && v->priv == 0) {
            v->priv = 1;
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

    /* IXON software output flow control: ^S stops output, ^Q restarts. */
    if ((iflag & IXON) && v->termios.c_cc[VSTOP] && c == v->termios.c_cc[VSTOP]) {
        v->out_stopped = 1;
        return;
    }
    if ((iflag & IXON) && v->termios.c_cc[VSTART] && c == v->termios.c_cc[VSTART]) {
        v->out_stopped = 0;
        return;
    }
    if (v->out_stopped && !(iflag & IXON))
        v->out_stopped = 0;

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
    if (vt_raw_append(v, (char)c) == 0) {
        if (v->termios.c_lflag & ECHO)
            vt_echo_char(v, c);
    }
}

/* Drain keyboard bytes into the active VT.  In raw mode stop while the raw
 * queue is full: the bytes stay in the keyboard ring until the reader has
 * consumed some, instead of being dropped. */
static void vt_pump(void)
{
    vt_t *v = &vts[active_vt];
    while (char_poll(3, 0)) {
        if (!(v->termios.c_lflag & ICANON) && !vt_raw_has_space(v))
            break;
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
                        vt_raw_append(v, (char)c);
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
                    vt_raw_append(v, (char)c);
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
    if (v->out_stopped)
        return 0;   /* IXON: output paused until VSTART (^Q) */
    if ((v->termios.c_oflag & OPOST) && (v->termios.c_oflag & ONLCR) && c == '\n') {
        vt_putchar(v, '\r');
        vt_putchar(v, '\n');
    } else {
        vt_putchar(v, c);
    }
    return 0;
}

/* Convert kernel termios <-> legacy termio (4.3BSD-style). */
static void termios_to_termio(const struct linux_termios *t,
                              struct linux_termio *to)
{
    static const uint8_t idx[TERMIO_NCC] = {
        VINTR, VQUIT, VERASE, VKILL, VEOF, VEOL, VMIN, VTIME
    };
    to->c_iflag = (uint16_t)t->c_iflag;
    to->c_oflag = (uint16_t)t->c_oflag;
    to->c_cflag = (uint16_t)t->c_cflag;
    to->c_lflag = (uint16_t)t->c_lflag;
    to->c_line  = t->c_line;
    for (int i = 0; i < TERMIO_NCC; i++)
        to->c_cc[i] = t->c_cc[idx[i]];
}

static void termio_to_termios(struct linux_termios *t,
                              const struct linux_termio *to)
{
    static const uint8_t idx[TERMIO_NCC] = {
        VINTR, VQUIT, VERASE, VKILL, VEOF, VEOL, VMIN, VTIME
    };
    t->c_iflag = to->c_iflag;
    t->c_oflag = to->c_oflag;
    t->c_cflag = to->c_cflag;
    t->c_lflag = to->c_lflag;
    t->c_line  = to->c_line;
    /* Preserve the modern c_cc entries not covered by termio. */
    for (int i = 0; i < TERMIO_NCC; i++)
        t->c_cc[idx[i]] = to->c_cc[i];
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
    case TCGETA: {
        struct linux_termio to;
        memset(&to, 0, sizeof(to));
        termios_to_termio(&v->termios, &to);
        if (copy_to_user((void *)arg, &to, sizeof(to)) < 0)
            return -EFAULT;
        return 0;
    }
    case TCSETA:
    case TCSETAW:
    case TCSETAF: {
        struct linux_termio to;
        if (copy_from_user(&to, (void *)arg, sizeof(to)) < 0)
            return -EFAULT;
        termio_to_termios(&v->termios, &to);
        if (command == TCSETAF)
            vt_reset_input(v);
        return 0;
    }
    case TIOCGWINSZ: {
        struct linux_winsize ws = { (uint16_t)v->rows, (uint16_t)v->cols, 0, 0 };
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
    case TCFLSH: {
        /* flush input/output queues */
        if (arg == TCIFLUSH || arg == TCIOFLUSH) {
            v->line_len = v->line_pos = v->line_ready = 0;
            v->raw_len = v->raw_pos = 0;
        }
        if (arg == TCOFLUSH || arg == TCIOFLUSH) {
            v->out_stopped = 0;
        }
        return 0;
    }
    case TCSBRK:    /* tcdrain / break: nothing to drain (synchronous write) */
        return 0;
    case TCXONC:    /* tcflow: software/hardware output and input control */
        if (arg == TCOOFF) { v->out_stopped = 1; return 0; }
        if (arg == TCOON)  { v->out_stopped = 0; return 0; }
        if (arg == TCIOFF || arg == TCION) {
            /* ring the input flow-control character */
            unsigned ch = (arg == TCIOFF) ? v->termios.c_cc[VSTOP]
                                          : v->termios.c_cc[VSTART];
            if (ch && !(v->termios.c_iflag & IXON)) {
                /* without IXON the peer ignores it; accepted as no-op */
            }
            return 0;
        }
        return -EINVAL;
    case TIOCINQ: /* == FIONREAD */ {
        int avail = 0;
        if (v->line_ready) avail = v->line_len - v->line_pos;
        else if (v->raw_pos < v->raw_len) avail = v->raw_len - v->raw_pos;
        if (copy_to_user((void *)arg, &avail, sizeof(avail)) < 0)
            return -EFAULT;
        return 0;
    }
    case TIOCOUTQ:
        return 0;
    case TIOCSWINSZ: {
        struct linux_winsize ws;
        if (copy_from_user(&ws, (void *)arg, sizeof(ws)) < 0)
            return -EFAULT;
        if (ws.ws_row == 0 || ws.ws_col == 0)
            return -EINVAL;
        vt_resize(v, ws.ws_col, ws.ws_row);
        if (v == &vts[active_vt] && tty_be_ready) {
            tty_be.clear();
            for (int r = 0; r < v->rows; r++)
                for (int c = 0; c < v->cols; c++) {
                    uint16_t cell = v->cells ? v->cells[r * v->cols + c] : (uint16_t)(' ' | (0x07 << 8));
                    uint8_t attr = (uint8_t)(cell >> 8);
                    tty_be.write_cell(c, r, (char)(cell & 0xFF), attr & 0x0F, (attr >> 4) & 0x0F);
                }
        }
        if (v->foreground_pgid > 0)
            send_signal_group(v->foreground_pgid, SIGWINCH);
        return 0;
    }
    case TIOCMGET: {
        int bits = TIOCM_DTR | TIOCM_RTS | TIOCM_CTS | TIOCM_CAR | TIOCM_DSR;
        if (copy_to_user((void *)arg, &bits, sizeof(bits)) < 0)
            return -EFAULT;
        return 0;
    }
    case TIOCMSET:
    case TIOCMBIS:
    case TIOCMBIC: {
        int bits;
        if (copy_from_user(&bits, (void *)arg, sizeof(bits)) < 0)
            return -EFAULT;
        /* No real modem control lines on the virtual console: accept and
         * ignore (keep CLOCAL semantics). */
        return 0;
    }
    case TIOCGSOFTCAR: {
        int soft = (v->termios.c_cflag & CLOCAL) ? 1 : 0;
        if (copy_to_user((void *)arg, &soft, sizeof(soft)) < 0)
            return -EFAULT;
        return 0;
    }
    case TIOCSSOFTCAR: {
        int soft;
        if (copy_from_user(&soft, (void *)arg, sizeof(soft)) < 0)
            return -EFAULT;
        if (soft) v->termios.c_cflag |= CLOCAL; else v->termios.c_cflag &= ~CLOCAL;
        return 0;
    }
    case TIOCGSID: {
        int sid = v->session;
        if (copy_to_user((void *)arg, &sid, sizeof(sid)) < 0)
            return -EFAULT;
        return 0;
    }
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
            for (int c = 0; c < v->cols; c++)
                vt_draw_cell(v, c, r);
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
        v->cursor_visible = 1;
        v->top_margin = 0;
        v->bottom_margin = 0;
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
