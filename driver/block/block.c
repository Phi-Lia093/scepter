#include "driver/block/block.h"
#include "driver/block/cache.h"
#include "driver/block/ide.h"
#include "driver/block/floppy.h"
#include "driver/block/ahci.h"
#include "driver/block/part_mbr.h"
#include "mm/slab.h"
#include "lib/string.h"
#include "lib/printk.h"
#include "kernel/sched.h"
#include <stdint.h>
#include <stddef.h>

/* =========================================================================
 * Block device registry
 *
 * Dynamic list: there is no fixed 32-device table.  Registration happens
 * after mm_init(), so kalloc() is available.
 * ========================================================================= */

typedef struct block_device {
    int         prim_id;
    block_ops_t ops;
    struct block_device *next;
} block_device_t;

static block_device_t *block_devices;

/* -------------------------------------------------------------------------
 * Internal lookup
 * ------------------------------------------------------------------------- */

static block_device_t *find_block_device(int prim_id)
{
    for (block_device_t *d = block_devices; d; d = d->next) {
        if (d->prim_id == prim_id)
            return d;
    }
    return NULL;
}

/* =========================================================================
 * Public API – registration
 * ========================================================================= */

int register_block_device(int prim_id, block_ops_t *ops)
{
    if (!ops || prim_id < 0 || prim_id > 255)
        return -1;

    if (find_block_device(prim_id))
        return -1;   /* already registered */

    block_device_t *dev = (block_device_t *)kalloc(sizeof(*dev));
    if (!dev)
        return -1;
    memset(dev, 0, sizeof(*dev));
    dev->prim_id = prim_id;
    dev->ops = *ops;
    dev->next = block_devices;
    block_devices = dev;
    return 0;
}

int block_get_ids(int *ids, int max)
{
    int n = 0;
    if (!ids)
        return 0;
    for (block_device_t *d = block_devices; d && n < max; d = d->next)
        ids[n++] = d->prim_id;
    return n;
}

int block_device_present(int prim_id)
{
    return find_block_device(prim_id) != NULL;
}

/* =========================================================================
 * I/O priority admission scheduler
 *
 * Synchronous PIO makes request queues hard to observe; Scepter therefore
 * uses a cooperative single-in-flight admission gate for multi-sector block
 * I/O.  A task with RT/BE/IDLE ioprio queues on the gate; the active request
 * yields between sectors when a higher-priority request arrives, so the
 * I/O priority class selects which request owns the device next.
 * ========================================================================= */
typedef struct blk_io_req {
    list_head_t node;
    task_struct_t *task;
    int prio;
    unsigned long seq;
    int nested;
    int queued;
} blk_io_req_t;

static LIST_HEAD(blk_io_waiters);
static blk_io_req_t *blk_io_active;
static unsigned long blk_io_seq;

static int blk_ioprio_rank(int ioprio)
{
    int cls = (ioprio >> 13) & 7;
    int data = ioprio & 0x1fff;
    if (cls == 1) return data;               /* RT */
    if (cls == 2) return 8 + data;           /* best-effort */
    if (cls == 0) return 8 + 4;              /* NONE == BE level 4 */
    if (cls == 3) return 16;                 /* IDLE */
    return 32;
}

static blk_io_req_t *blk_io_best(void)
{
    blk_io_req_t *best = NULL;
    list_head_t *pos;
    list_for_each(pos, &blk_io_waiters) {
        blk_io_req_t *r = list_entry(pos, blk_io_req_t, node);
        if (!best || r->prio < best->prio ||
            (r->prio == best->prio && r->seq < best->seq))
            best = r;
    }
    return best;
}

static void blk_io_enter(blk_io_req_t *req)
{
    memset(req, 0, sizeof(*req));
    req->task = current;
    req->prio = blk_ioprio_rank(current ? current->ioprio : 0);
    req->seq = ++blk_io_seq;
    if (blk_io_active && blk_io_active->task == current) {
        req->nested = 1;
        return;
    }
    list_add_tail(&req->node, &blk_io_waiters);
    req->queued = 1;
    for (;;) {
        if (!blk_io_active && blk_io_best() == req) {
            list_del(&req->node);
            req->queued = 0;
            blk_io_active = req;
            return;
        }
        current->state = TASK_BLOCKED;
        schedule();
    }
}

static void blk_io_leave(blk_io_req_t *req)
{
    if (!req || req->nested) return;
    if (blk_io_active == req) blk_io_active = NULL;
    if (req->queued) {
        list_del(&req->node);
        req->queued = 0;
    }
    list_head_t *pos;
    list_for_each(pos, &blk_io_waiters) {
        blk_io_req_t *r = list_entry(pos, blk_io_req_t, node);
        if (r->task && r->task->state == TASK_BLOCKED)
            r->task->state = TASK_READY;
    }
    if (!list_empty(&blk_io_waiters) && current && current->pid != 0)
        schedule();
}

/* Called between sectors while holding the gate. */
static void blk_io_yield_point(blk_io_req_t *req)
{
    if (!req || req->nested || blk_io_active != req) return;
    blk_io_req_t *best = blk_io_best();
    if (best && best->prio < req->prio) {
        blk_io_active = NULL;
        list_add_tail(&req->node, &blk_io_waiters);
        req->queued = 1;
        list_head_t *pos;
        list_for_each(pos, &blk_io_waiters) {
            blk_io_req_t *r = list_entry(pos, blk_io_req_t, node);
            if (r->task && r->task->state == TASK_BLOCKED)
                r->task->state = TASK_READY;
        }
        current->state = TASK_BLOCKED;
        schedule();
        for (;;) {
            if (!blk_io_active && blk_io_best() == req) {
                list_del(&req->node);
                req->queued = 0;
                blk_io_active = req;
                return;
            }
            current->state = TASK_BLOCKED;
            schedule();
        }
    }
    /* Voluntary preemption point: lets other READY tasks run and enqueue
     * an I/O request with a higher ioprio. */
    schedule();
}

/* =========================================================================
 * Public API – I/O (with LRU cache)
 * ========================================================================= */

/**
 * Read count blocks starting at offset from block device prim_id.
 * count is in 512-byte blocks; each block is served from the LRU cache
 * when possible. Returns bytes read or -1 on error.
 */
int bread(int prim_id, int scnd_id, void *buf, uint32_t offset, size_t count)
{
    block_device_t *dev = find_block_device(prim_id);
    if (!dev || !dev->ops.read)
        return -1;

    uint8_t *out    = (uint8_t *)buf;
    uint8_t  tmp[CACHE_BLOCK_SIZE];
    blk_io_req_t io_req;
    blk_io_enter(&io_req);

    for (uint32_t i = 0; i < count; i++) {
        uint32_t sector = offset + i;
        uint8_t *dest   = out + i * CACHE_BLOCK_SIZE;

        if (cache_lookup(prim_id, scnd_id, sector, tmp) == 1) {
            for (int b = 0; b < CACHE_BLOCK_SIZE; b++)
                dest[b] = tmp[b];
        } else {
            int ret = dev->ops.read(prim_id, scnd_id, tmp, sector, 1);
            if (ret < 0) {
                blk_io_leave(&io_req);
                return (i > 0) ? (int)(i * CACHE_BLOCK_SIZE) : ret;
            }
            cache_insert(prim_id, scnd_id, sector, tmp);
            for (int b = 0; b < CACHE_BLOCK_SIZE; b++)
                dest[b] = tmp[b];
        }
        if (i + 1 < count) blk_io_yield_point(&io_req);
    }
    blk_io_leave(&io_req);
    return (int)(count * CACHE_BLOCK_SIZE);
}

/**
 * Write count blocks starting at offset to block device prim_id.
 * count is in 512-byte blocks. Writes through to the device and keeps
 * the cache coherent. Returns bytes written or -1 on error.
 */
int bwrite(int prim_id, int scnd_id, const void *buf,
           uint32_t offset, size_t count)
{
    block_device_t *dev = find_block_device(prim_id);
    if (!dev || !dev->ops.write)
        return -1;

    const uint8_t *in = (const uint8_t *)buf;
    blk_io_req_t io_req;
    blk_io_enter(&io_req);

    for (uint32_t i = 0; i < count; i++) {
        uint32_t sector = offset + i;
        const uint8_t *src = in + i * CACHE_BLOCK_SIZE;

        int ret = dev->ops.write(prim_id, scnd_id, src, sector, 1);
        if (ret < 0) {
            blk_io_leave(&io_req);
            return (i > 0) ? (int)(i * CACHE_BLOCK_SIZE) : ret;
        }

        /* Keep the cache coherent (write-through). */
        cache_insert(prim_id, scnd_id, sector, src);
        if (i + 1 < count) blk_io_yield_point(&io_req);
    }
    blk_io_leave(&io_req);
    return (int)(count * CACHE_BLOCK_SIZE);
}

int block_ioctl(int prim_id, int scnd_id, unsigned int command, uint32_t arg)
{
    block_device_t *dev = find_block_device(prim_id);

    /* Generic block-layer commands usable on any block device. */
    if (command == BLOCK_IOCTL_MEDIA_UPDATE)
        return block_media_update();
    if (command == BLOCK_IOCTL_GET_SECTORS) {
        if (prim_id >= 17 && prim_id <= 18)
            return floppy_get_total_sectors(prim_id - 17);
        return -1;
    }
    if (command == BLOCK_IOCTL_GET_MEDIA) {
        if (prim_id >= 17 && prim_id <= 18)
            return floppy_get_total_sectors(prim_id - 17) > 0 ? 1 : 0;
        return dev != NULL ? 1 : 0;
    }
    if (!dev || !dev->ops.ioctl)
        return -1;
    return dev->ops.ioctl(prim_id, scnd_id, command, arg);
}

int block_mmap(int prim_id, int scnd_id, uint32_t length, uint32_t *phys)
{
    block_device_t *dev = find_block_device(prim_id);
    if (!dev || !dev->ops.mmap || !phys)
        return -1;
    return dev->ops.mmap(scnd_id, length, phys);
}

/* =========================================================================
 * Aggregator – initialise all block devices
 *
 * ide_init() self-registers IDE disks as block devices and populates
 * devfs nodes.  mbr_init() parses MBR partition tables and registers
 * partition block devices; mbr_print_partitions() reports the result.
 * ========================================================================= */

int block_media_update(void)
{
    extern void cache_drop_all(void);
    int total;

    /* Media may have changed: drop any cached sectors first. */
    cache_drop_all();
    floppy_reprobe_all();
    total = mbr_reprobe();
    mbr_print_partitions();
    return total;
}

void block_init(void)
{
    ide_init();             /* detect, register, devfs: hda-hdd, cd0 */
    ahci_init();            /* detect SATA via PCI, register sda-sdd */
    floppy_init();          /* FDC, /dev/fd0 (block device 17) */
    mbr_init();             /* parse MBR, register partition devs */
    mbr_print_partitions(); /* print partition table summary      */
}