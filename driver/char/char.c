#include "driver/char/char.h"
#include "driver/char/vga.h"
#include "driver/char/tty.h"
#include "timer.h"
#include "driver/char/kbd.h"
#include "kernel/sched.h"
#include "mm/slab.h"
#include "lib/string.h"
#include "errno.h"
#include <stdint.h>
#include <stddef.h>

/* =========================================================================
 * Character device registry
 *
 * Dynamic list: there is no fixed 32-device table.  The early serial-tty
 * registration runs after mm_init(), so kalloc() is available.
 * ========================================================================= */

typedef struct char_device {
    int               prim_id;
    char_ops_t        ops;
    wait_queue_head_t read_wq;   /* waiters blocked in char_read_block() */
    int               block_read; /* 1 = char_read_block() may sleep       */
    struct char_device *next;
} char_device_t;

static char_device_t *char_devices;

/* Early registrations (vga0, serial0-3) happen before slab_init().  Use a
 * small bootstrap pool for those; once the slab is ready the list grows
 * dynamically without the old 32-device cap. */
#define EARLY_CHAR_DEVICES 16
static char_device_t early_char_devices[EARLY_CHAR_DEVICES];
static uint32_t early_char_used;

/* -------------------------------------------------------------------------
 * Internal lookup
 * ------------------------------------------------------------------------- */

static char_device_t *find_char_device(int prim_id)
{
    for (char_device_t *d = char_devices; d; d = d->next) {
        if (d->prim_id == prim_id)
            return d;
    }
    return NULL;
}

/* =========================================================================
 * Public API – registration
 * ========================================================================= */

int register_char_device(int prim_id, char_ops_t *ops)
{
    if (!ops || prim_id < 0 || prim_id > 255)
        return -1;

    if (find_char_device(prim_id))
        return -1;   /* already registered */

    char_device_t *dev = NULL;
    if (slab_allocator_ready())
        dev = (char_device_t *)kalloc(sizeof(*dev));
    if (!dev) {
        for (int i = 0; i < EARLY_CHAR_DEVICES; i++) {
            if (!(early_char_used & (1u << i))) {
                early_char_used |= (1u << i);
                dev = &early_char_devices[i];
                break;
            }
        }
    }
    if (!dev)
        return -1;
    memset(dev, 0, sizeof(*dev));
    dev->prim_id = prim_id;
    dev->ops = *ops;
    init_waitqueue_head(&dev->read_wq);
    dev->block_read = 0;
    dev->next = char_devices;
    char_devices = dev;
    return 0;
}

/* =========================================================================
 * Public API – I/O
 * ========================================================================= */

int cread(int prim_id, int scnd_id)
{
    char_device_t *dev = find_char_device(prim_id);
    if (!dev || !dev->ops.read)
        return 0;
    return dev->ops.read(scnd_id);
}

int char_read_block(int prim_id, int scnd_id)
{
    char_device_t *dev = find_char_device(prim_id);
    if (!dev || !dev->ops.read)
        return 0;

    /* Loop until a character is available. For blocking devices this
     * sleeps on the device's wait queue; the driver wakes us (e.g. the
     * keyboard IRQ) when data arrives. Must run with IF=0 (syscall
     * context) so the empty-check → sleep sequence has no missed wakeup.
     * A pending signal (e.g. Ctrl-C) aborts the read with -EINTR. */
    while (1) {
        int c = dev->ops.read(scnd_id);
        if (c)
            return c;
        if (!dev->block_read)
            return 0;   /* non-blocking device: report empty */
        if (current->pending)
            return -EINTR;
        sleep_on(&dev->read_wq);
    }
}

void char_wakeup(int prim_id)
{
    char_device_t *dev = find_char_device(prim_id);
    if (!dev)
        return;
    wake_up(&dev->read_wq);
    /* Also wake select()/poll() waiters so they re-check readiness. */
    extern void vfs_poll_wakeup(void);
    vfs_poll_wakeup();
}

int char_poll(int prim_id, int scnd_id)
{
    char_device_t *dev = find_char_device(prim_id);
    if (!dev || !dev->ops.poll)
        return 1;   /* no poll callback: assume always ready */
    return dev->ops.poll(scnd_id);
}

void char_set_blocking(int prim_id, int enable)
{
    char_device_t *dev = find_char_device(prim_id);
    if (!dev)
        return;
    dev->block_read = enable ? 1 : 0;
}

int cwrite(int prim_id, int scnd_id, char c)
{
    char_device_t *dev = find_char_device(prim_id);
    if (!dev || !dev->ops.write)
        return -1;
    return dev->ops.write(scnd_id, c);
}

int char_ioctl(int prim_id, int scnd_id, unsigned int command, uint32_t arg)
{
    char_device_t *dev = find_char_device(prim_id);
    if (!dev || !dev->ops.ioctl)
        return -ENOTTY;
    return dev->ops.ioctl(prim_id, scnd_id, command, arg);
}

int char_mmap(int prim_id, int scnd_id, uint32_t length, uint32_t *phys)
{
    char_device_t *dev = find_char_device(prim_id);
    if (!dev || !dev->ops.mmap || !phys)
        return -1;
    return dev->ops.mmap(scnd_id, length, phys);
}

/* =========================================================================
 * Aggregator – initialise all character devices in dependency order
 *
 * Each xxx_init() call handles its own driver registration and devfs node
 * creation internally.  Early registrations use the small bootstrap pool in
 * register_char_device(); after mm_init() the list grows dynamically.  Devfs
 * registration uses its own static node array.
 * ========================================================================= */

void char_init(void)
{
    vga_init();     /* VGA text mode: hw init + register char dev 0  */
    tty_init();     /* TTY emulator:  hw init + register char dev 2  */
    timer_init(100);  /* system timer @ 100 Hz: hw init + register char dev 1  */
    kbd_init();     /* PS/2 kbd:      hw init + register char dev 3  */
    miscdev_init(); /* /dev/null, /dev/zero: char devs 5, 6          */
}
