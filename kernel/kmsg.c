#include "kernel/kmsg.h"
#include "driver/char/char.h"
#include "fs/devfs.h"
#include "cpu.h"
#include "kernel/spinlock.h"
#include "kernel/lockdep.h"
#include "lib/printk.h"
#include <stdint.h>

/* =========================================================================
 * Kernel message ring buffer (/dev/kmsg)
 *
 * printk() appends every emitted character here (see lib/printk.c).  The
 * buffer is a fixed circular byte ring; reads hand out whole lines so the
 * dmesg utility gets line-aligned output even when the ring has wrapped.
 *
 * IRQ safety: printk can run in interrupt context, so every ring access
 * happens with interrupts disabled (cli/sti).  All state is static — no
 * allocation, safe from the very first boot printk.
 * ========================================================================= */

#define KMSG_BUFSIZE 8192

static char kmsg_buf[KMSG_BUFSIZE];
int kmsg_console_level = 7;     /* 0=off; normal printk uses level 4 */

/* Next position to write. */
static volatile uint32_t kmsg_write_pos;
/* Position where the next (partial) line starts. */
static volatile uint32_t kmsg_read_pos;
static spinlock_t kmsg_lock = SPINLOCK_INITIALIZER("kmsg", LOCK_CLASS_KMSG);

void kmsg_putchar(char c)
{
    unsigned long flags = spin_lock_irqsave(&kmsg_lock);

    kmsg_buf[kmsg_write_pos] = c;
    uint32_t next = (kmsg_write_pos + 1) % KMSG_BUFSIZE;
    if (next == kmsg_read_pos) {
        /* Ring full: drop the oldest byte.  read_pos stays line-start-ish;
         * a dropped partial line simply resumes at whatever byte follows. */
        kmsg_read_pos = (kmsg_read_pos + 1) % KMSG_BUFSIZE;
    }
    kmsg_write_pos = next;

    spin_unlock_irqrestore(&kmsg_lock, flags);
}

int kmsg_poll(void)
{
    unsigned long flags = spin_lock_irqsave(&kmsg_lock);
    uint32_t pos = kmsg_read_pos;
    int found = 0;
    while (pos != kmsg_write_pos) {
        if (kmsg_buf[pos] == '\n') { found = 1; break; }
        pos = (pos + 1) % KMSG_BUFSIZE;
    }
    spin_unlock_irqrestore(&kmsg_lock, flags);
    return found;
}

int kmsg_read(char *buf, int max)
{
    if (!buf || max <= 0)
        return 0;

    unsigned long flags = spin_lock_irqsave(&kmsg_lock);

    /* Measure the distance to the next '\n' (or the write cursor). */
    uint32_t pos = kmsg_read_pos;
    int len = 0;
    int has_nl = 0;
    while (pos != kmsg_write_pos) {
        char c = kmsg_buf[pos];
        pos = (pos + 1) % KMSG_BUFSIZE;
        len++;
        if (c == '\n') {
            has_nl = 1;
            break;
        }
        if (len >= max)
            break;
    }

    if (!has_nl) {
        spin_unlock_irqrestore(&kmsg_lock, flags);
        return 0;   /* no complete line yet */
    }

    /* Copy the line out. */
    int copied = 0;
    pos = kmsg_read_pos;
    while (copied < len && copied < max) {
        buf[copied++] = kmsg_buf[pos];
        pos = (pos + 1) % KMSG_BUFSIZE;
    }
    kmsg_read_pos = pos;

    spin_unlock_irqrestore(&kmsg_lock, flags);
    return copied;
}

int kmsg_peek_all(char *buf, int max)
{
    if (!buf || max <= 0) return 0;
    unsigned long flags = spin_lock_irqsave(&kmsg_lock);
    uint32_t pos = kmsg_read_pos;
    uint32_t avail = (kmsg_write_pos >= pos) ? (kmsg_write_pos - pos)
                                              : (KMSG_BUFSIZE - pos + kmsg_write_pos);
    int n = (avail < (uint32_t)max) ? (int)avail : max;
    for (int i = 0; i < n; i++) {
        buf[i] = kmsg_buf[pos];
        pos = (pos + 1) % KMSG_BUFSIZE;
    }
    spin_unlock_irqrestore(&kmsg_lock, flags);
    return n;
}

void kmsg_clear(void)
{
    unsigned long flags = spin_lock_irqsave(&kmsg_lock);
    kmsg_read_pos = kmsg_write_pos;
    spin_unlock_irqrestore(&kmsg_lock, flags);
}

int kmsg_unread_bytes(void)
{
    unsigned long flags = spin_lock_irqsave(&kmsg_lock);
    uint32_t pos = kmsg_read_pos;
    uint32_t avail = (kmsg_write_pos >= pos) ? (kmsg_write_pos - pos)
                                              : (KMSG_BUFSIZE - pos + kmsg_write_pos);
    spin_unlock_irqrestore(&kmsg_lock, flags);
    return (int)avail;
}

int kmsg_buffer_size(void)
{
    return KMSG_BUFSIZE;
}

void kmsg_console_set(int level)
{
    if (level < 0) level = 0;
    if (level > 8) level = 8;
    kmsg_console_level = level;
}

/* -------------------------------------------------------------------------
 * Character device (/dev/kmsg)
 * ------------------------------------------------------------------------- */

static int kmsg_dev_read(int scnd_id)
{
    (void)scnd_id;
    return 0;   /* devfs_read special-cases CHAR_DEV_KMSG for bulk lines */
}

static int kmsg_dev_write(int scnd_id, char c)
{
    (void)scnd_id;
    (void)c;
    return -1;  /* read-only */
}

static int kmsg_dev_poll(int scnd_id)
{
    (void)scnd_id;
    return kmsg_poll();
}

static int kmsg_dev_ioctl(int prim_id, int scnd_id, unsigned int command,
                          uint32_t arg)
{
    (void)prim_id;
    (void)scnd_id;
    (void)command;
    (void)arg;
    return -1;
}

void kmsg_init(void)
{
    kmsg_write_pos = 0;
    kmsg_read_pos  = 0;

    char_ops_t ops = {
        .read  = kmsg_dev_read,
        .write = kmsg_dev_write,
        .poll  = kmsg_dev_poll,
        .ioctl = kmsg_dev_ioctl,
    };
    register_char_device(CHAR_DEV_KMSG, &ops);
    devfs_register_device("kmsg", DT_CHRDEV, CHAR_DEV_KMSG, 0);

    printk("[KMSG] /dev/kmsg registered (kernel log ring buffer)\n");
}
