#include "driver/char/kbd.h"
#include "driver/char/tty.h"
#include "driver/char/char.h"
#include "errno.h"
#include "irq.h"
#include "kernel/signal.h"
#include "fs/devfs.h"
#include "io.h"
#include "lib/printk.h"
#include "lib/string.h"

/* =========================================================================
 * PS/2 Keyboard - scan set 1 (translated set 2) with E0 extended-key prefix
 *
 * Produces ASCII/control bytes for the TTY line discipline plus ANSI escape
 * sequences for navigation/edit keys (arrows, Home/End, PgUp/PgDn,
 * Insert/Delete), and F1-F12.  Modifier state covers both Shift keys, Control,
 * both Alt keys and CapsLock.  Ctrl+Alt+F1..F12 are intercepted to switch
 * virtual terminals (tty_switch_vt).  Every make/break is also queued as an
 * input_event for /dev/input0 (Linux evdev-style read).
 * ========================================================================= */

#define KBD_DATA_PORT    0x60
#define KBD_STATUS_PORT  0x64
#define KBD_BUFFER_SIZE  256
#define INPUT_QUEUE      128
#define IRQ1             1

/* input_event ABI (Linux evdev subset) */
#define EV_SYN 0x00
#define EV_KEY 0x01
#define KEY_RELEASE 0
#define KEY_PRESS   1
#define KEY_REPEAT  2

struct input_event {
    uint32_t tv_sec;
    uint32_t tv_usec;
    uint16_t type;
    uint16_t code;
    int32_t  value;
};

/* Linux input key codes used for the event device (subset). */
#define K_ESC 1
#define K_MINUS 12
#define K_EQUAL 13
#define K_BACKSPACE 14
#define K_TAB 15
#define K_ENTER 28
#define K_LEFTCTRL 29
#define K_LEFTSHIFT 42
#define K_SPACE 57
#define K_LEFTALT 56
#define K_CAPSLOCK 58
#define K_F1 59
#define K_RIGHTSHIFT 54
#define K_RIGHTCTRL 97
#define K_RIGHTALT 100
#define K_UP 103
#define K_LEFT 105
#define K_RIGHT 106
#define K_DOWN 108
#define K_HOME 102
#define K_END 107
#define K_INSERT 110
#define K_DELETE 111
#define K_PAGEUP 104
#define K_PAGEDOWN 109

static struct {
    uint8_t buffer[KBD_BUFFER_SIZE];
    int read_pos, write_pos, count;
    struct input_event events[INPUT_QUEUE];
    int ev_read, ev_write, ev_count;
    uint8_t shift;
    uint8_t ctrl;
    uint8_t alt;
    uint8_t caps;
    uint8_t e0;          /* last byte was E0 prefix */
    uint8_t e1;          /* last byte was E1 prefix (Pause) */
    uint8_t fkeys_ctrlalt[12];  /* one-shot F-key tracking */
    uint32_t sec, usec;
} kbd;

static void kbd_push_char(int c)
{
    if (kbd.count < KBD_BUFFER_SIZE) {
        kbd.buffer[kbd.write_pos] = (uint8_t)c;
        kbd.write_pos = (kbd.write_pos + 1) % KBD_BUFFER_SIZE;
        kbd.count++;
    }
}

static void kbd_push_string(const char *s)
{
    while (*s)
        kbd_push_char((unsigned char)*s++);
}

static void input_push(uint16_t type, uint16_t code, int32_t value)
{
    if (kbd.ev_count >= INPUT_QUEUE)
        return;
    struct input_event *e = &kbd.events[kbd.ev_write];
    extern uint32_t timer_get_ticks(void);
    uint32_t t = timer_get_ticks();
    e->tv_sec = t / 100;
    e->tv_usec = (t % 100) * 10000;
    e->type = type;
    e->code = code;
    e->value = value;
    kbd.ev_write = (kbd.ev_write + 1) % INPUT_QUEUE;
    kbd.ev_count++;
}

/* Simple set-1 unshifted/shifted ASCII tables for 0x00..0x39. */
static const char map_norm[] =
    "\0\x1b" "1234567890-=" "\b\t" "qwertyuiop[]" "\n\0" "asdfghjkl;'`"
    "\0\\" "zxcvbnm,./" "\0*" "\0 ";
static const char map_shift[] =
    "\0\x1b" "!@#$%^&*()_+" "\b\t" "QWERTYUIOP{}" "\n\0" "ASDFGHJKL:\"~"
    "\0|" "ZXCVBNM<>?" "\0*" "\0 ";

/* Map a set-1 non-E0 scancode to a Linux keycode (for EV_KEY). */
static uint16_t sc_to_keycode(uint8_t sc)
{
    static const uint16_t tbl[] = {
        0, K_ESC, 2, 3, 4, 5, 6, 7, 8, 9, 10, K_MINUS, K_EQUAL,
        K_BACKSPACE, K_TAB, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26,
        27, K_ENTER, K_LEFTCTRL, 30, 31, 32, 33, 34, 35, 36, 37, 38,
        K_RIGHTALT, // placeholder; real 39 = space in Linux (57)
        40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 54,
        55, 56, K_CAPSLOCK, K_F1, K_F1 + 1, K_F1 + 2, K_F1 + 3, K_F1 + 4,
        K_F1 + 5, K_F1 + 6, K_F1 + 7, K_F1 + 8, K_F1 + 9, 64, 65, 66,
        67, 68, 69, 70, 71, 72, 73, 74, 75, 76, 77, 78, 79, 80, 81, 82,
        83, 84, 85, 86, 87, K_SPACE
    };
    if (sc < sizeof(tbl) / sizeof(tbl[0]))
        return tbl[sc];
    return 0;
}

static void kbd_logical_event(const char *seq, int ascii)
{
    if (seq) {
        kbd_push_string(seq);
    } else if (ascii > 0) {
        /* Control characters (^C, ^\, ^Z) may be consumed by the tty line
         * discipline as terminal signals (ISIG).  If they are not consumed
         * they go into the input buffer like any other byte. */
        extern int tty_handle_control(int ascii);
        if (!tty_handle_control(ascii))
            kbd_push_char(ascii);
    }
    char_wakeup(3);
}

static void kbd_report_key(uint8_t sc, int pressed, int extended)
{
    uint16_t code = 0;

    if (extended) {
        switch (sc) {
        case 0x47: code = K_HOME; break;
        case 0x48: code = K_UP; break;
        case 0x49: code = K_PAGEUP; break;
        case 0x4B: code = K_LEFT; break;
        case 0x4D: code = K_RIGHT; break;
        case 0x4F: code = K_END; break;
        case 0x50: code = K_DOWN; break;
        case 0x51: code = K_PAGEDOWN; break;
        case 0x52: code = K_INSERT; break;
        case 0x53: code = K_DELETE; break;
        case 0x1C: code = 96; break;  /* KP enter */
        case 0x35: code = 98; break;  /* KP slash */
        default: code = 0; break;
        }
    } else {
        code = sc_to_keycode(sc);
        if (code == K_RIGHTALT)  /* fix placeholder: sc 39 is space */
            code = K_SPACE;
    }
    if (code)
        input_push(EV_KEY, code, pressed ? KEY_PRESS : KEY_RELEASE);
}

/* PS/2 set-1 scancode handler (called from IRQ1). */
static void kbd_handle_scancode(uint8_t sc)
{
    extern void random_add_entropy(uint32_t bits);
    extern uint32_t timer_get_ticks(void);
    random_add_entropy((uint32_t)sc ^ timer_get_ticks());

    if (sc == 0xE0) {
        kbd.e0 = 1;
        return;
    }
    if (sc == 0xE1) {
        kbd.e1 = 1;
        return;
    }
    int extended = kbd.e0;
    kbd.e0 = 0;
    if (kbd.e1) {
        /* Pause make sequence E1 1D 45 E1 9D C5 - ignore until complete */
        kbd.e1 = 0;
        return;
    }
    if (extended && (sc & 0x7F) == 0x2E) {
        /* E0 2E / E0 AE: fake shift for Print Screen / Pause sequences */
        return;
    }

    int released = (sc & 0x80) != 0;
    uint8_t code = (uint8_t)(sc & 0x7F);

    kbd_report_key(code, !released, extended);

    /* Modifier tracking (both normal and E0 variants). */
    if (!extended) {
        if (code == 0x2A || code == 0x36) { kbd.shift = !released; return; }
        if (code == 0x1D) { kbd.ctrl = !released; return; }
        if (code == 0x38) { kbd.alt = !released; return; }
        if (code == 0x3A && !released) { kbd.caps = !kbd.caps; return; }
    } else {
        if (code == 0x1D) { kbd.ctrl = !released; return; }
        if (code == 0x38) { kbd.alt = !released; return; }
    }

    if (released)
        return;

    /* Ctrl+Alt+F1..F12 switches VT (F1..F10: 0x3B..0x44; F11/F12:
     * 0x57, 0x58).  F-key modifier state must be clean (not E0 tracked). */
    if (kbd.ctrl && kbd.alt) {
        int fn = -1;
        if (!extended) {
            if (code >= 0x3B && code <= 0x44)
                fn = code - 0x3B + 1;        /* F1..F10 */
            else if (code == 0x57)
                fn = 11;
            else if (code == 0x58)
                fn = 12;
        }
        if (fn > 0) {
            extern void tty_switch_vt(int vt);
            tty_switch_vt(fn - 1);
            return;
        }
        return;
    }

    /* Navigation/edit keys as ANSI escape sequences. */
    if (extended) {
        const char *seq = 0;
        switch (code) {
        case 0x48: seq = "\033[A"; break;   /* Up */
        case 0x50: seq = "\033[B"; break;   /* Down */
        case 0x4D: seq = "\033[C"; break;   /* Right */
        case 0x4B: seq = "\033[D"; break;   /* Left */
        case 0x47: seq = "\033[H"; break;   /* Home */
        case 0x4F: seq = "\033[F"; break;   /* End */
        case 0x52: seq = "\033[2~"; break;  /* Insert */
        case 0x53: seq = "\033[3~"; break;  /* Delete */
        case 0x49: seq = "\033[5~"; break;  /* PageUp */
        case 0x51: seq = "\033[6~"; break;  /* PageDown */
        default: break;
        }
        if (seq) {
            kbd_logical_event(seq, 0);
            return;
        }
        return;
    }

    /* F1..F12 (without Ctrl/Alt) produce xterm-style sequences. */
    if (code >= 0x3B && code <= 0x44) {
        int n = code - 0x3B + 1;
        char seq[8];
        if (n <= 4) {
            seq[0] = '\033'; seq[1] = 'O'; seq[2] = (char)('P' + n - 1);
            seq[3] = 0;
        } else {
            seq[0] = '\033'; seq[1] = '['; seq[2] = '1';
            seq[3] = '5' + (n - 5);
            seq[4] = '~'; seq[5] = 0;
        }
        kbd_logical_event(seq, 0);
        return;
    }

    /* Normal printable / control byte (keycode 0x2E is 'C'). */
    if (code < sizeof(map_norm) - 1) {
        char ascii = kbd.shift ? map_shift[code] : map_norm[code];
        if (kbd.caps && ascii >= 'a' && ascii <= 'z')
            ascii = (char)(ascii - 'a' + 'A');
        else if (kbd.caps && ascii >= 'A' && ascii <= 'Z')
            ascii = (char)(ascii - 'A' + 'a');
        if (kbd.ctrl && ascii >= 'a' && ascii <= 'z')
            ascii = (char)(ascii - 'a' + 1);
        else if (kbd.ctrl && ascii >= 'A' && ascii <= 'Z')
            ascii = (char)(ascii - 'A' + 1);
        if (ascii != 0)
            kbd_logical_event(NULL, (uint8_t)ascii);
    }
}

void kbd_isr(uint32_t cs)
{
    (void)cs;
    /* Drain all pending bytes; IRQ1 may cover more than one scancode when
     * an E0 sequence is queued. */
    int guard = 16;
    while (guard-- > 0 && (inb(KBD_STATUS_PORT) & 1)) {
        uint8_t sc = inb(KBD_DATA_PORT);
        kbd_handle_scancode(sc);
    }
}

/* -------------------------------------------------------------------------
 * Device callbacks
 * ------------------------------------------------------------------------- */

static int kbd_read(int scnd_id)
{
    (void)scnd_id;
    if (kbd.count == 0)
        return 0;
    int c = (uint8_t)kbd.buffer[kbd.read_pos];
    kbd.read_pos = (kbd.read_pos + 1) % KBD_BUFFER_SIZE;
    kbd.count--;
    return c;
}

static int kbd_poll(int scnd_id)
{
    (void)scnd_id;
    return kbd.count > 0;
}

static int kbd_write(int scnd_id, char c)
{
    (void)scnd_id; (void)c;
    return -1;
}

static int kbd_ioctl(int prim_id, int scnd_id, unsigned int command, uint32_t arg)
{
    (void)prim_id; (void)scnd_id; (void)command; (void)arg;
    return -ENOTTY;
}

/* /dev/input0: byte-stream of Linux-style struct input_event records
 * (key press/release).  Userland reads sizeof(struct input_event) bytes. */
static uint8_t ev_cur[sizeof(struct input_event)];
static int ev_cur_off = sizeof(struct input_event);
static int ev_cur_len = 0;

static int input_read(int scnd_id)
{
    (void)scnd_id;
    if (ev_cur_off >= ev_cur_len) {
        if (kbd.ev_count == 0)
            return 0;
        struct input_event *e = &kbd.events[kbd.ev_read];
        memcpy(ev_cur, e, sizeof(*e));
        ev_cur_off = 0;
        ev_cur_len = (int)sizeof(*e);
        kbd.ev_read = (kbd.ev_read + 1) % INPUT_QUEUE;
        kbd.ev_count--;
    }
    return ev_cur[ev_cur_off++];
}

static int input_poll(int scnd_id)
{
    (void)scnd_id;
    return ev_cur_off < ev_cur_len || kbd.ev_count > 0;
}

static int input_write(int scnd_id, char c)
{
    (void)scnd_id; (void)c;
    return -1;
}

void kbd_init(void)
{
    kbd.read_pos = kbd.write_pos = kbd.count = 0;
    kbd.ev_read = kbd.ev_write = kbd.ev_count = 0;
    kbd.shift = kbd.ctrl = kbd.alt = kbd.caps = 0;
    kbd.e0 = kbd.e1 = 0;
    extern void random_add_entropy(uint32_t bits);
    (void)kbd.fkeys_ctrlalt;

    irq_register_named(IRQ1, kbd_isr, "ps2-kbd");

    char_ops_t ops = { .read = kbd_read, .write = kbd_write, .poll = kbd_poll,
                       .ioctl = kbd_ioctl };
    register_char_device(3, &ops);
    char_set_blocking(3, 1);
    devfs_register_device("kbd0", DT_CHRDEV, 3, 0);

    /* /dev/input0 event device (char dev 18) */
    char_ops_t iops = { .read = input_read, .write = input_write,
                        .poll = input_poll, .ioctl = kbd_ioctl };
    register_char_device(18, &iops);
    char_set_blocking(18, 1);
    devfs_register_device("input0", DT_CHRDEV, 18, 0);
}


