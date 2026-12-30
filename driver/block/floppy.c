/* ============================================================================
 * PC floppy driver (drives A and B) with format detection
 *
 * Supports the common 3.5" and 5.25" MFM formats (512-byte sectors):
 *   3.5"  1.44 MB (80/2/18), 720 KB (80/2/9), 2.88 MB (80/2/36)
 *   5.25" 1.2 MB (80/2/15), 360 KB (40/2/9), 320 KB (40/2/8),
 *         180 KB (40/1/9), 160 KB (40/1/8)
 * Uses DMA channel 2 with a bounce buffer below 16 MiB and polls the FDC
 * instead of requiring an IRQ6 handler.  The controller is initialised on
 * first use; media presence and format are probed lazily per drive by
 * trying the candidate geometries at their data rates (media type detect).
 * ============================================================================ */

#include "driver/block/floppy.h"
#include "driver/block/block.h"
#include "fs/devfs.h"
#include "io.h"
#include "lib/printk.h"
#include "lib/string.h"
#include "mm/dma.h"
#include "timer.h"
#include <stdint.h>
#include <stddef.h>

#define FDC_DOR       0x3F2
#define FDC_MSR       0x3F4
#define FDC_FIFO      0x3F5
#define FDC_DIR       0x3F7

#define FDC_MSR_RQM   0x80
#define FDC_MSR_DIO   0x40

#define FLOPPY_DRIVES            2
#define FLOPPY_BLOCK_BASE        17
#define FLOPPY_MAX_FORMATS       8

#define FDC_DOR_RESET        0x00
#define FDC_DOR_NORMAL       0x0C
#define FDC_DOR_BOTH_MOTORS  0x3C   /* normal + DMA + motor A and B enable */
/* Data rate select register (DSR, write to 0x3F4): bits 0-1 */
#define FDC_RATE_500K        0x00
#define FDC_RATE_300K        0x01
#define FDC_RATE_250K        0x02
#define FDC_RATE_1M          0x03

typedef struct {
    const char *name;
    uint8_t  cyls;
    uint8_t  heads;
    uint8_t  spt;
    uint8_t  rate;       /* DOR rate bits */
    uint32_t total_sectors;
} floppy_format_t;

/* Ordered by likelihood a 3.5" 1.44 MB drive is fitted first. */
static const floppy_format_t floppy_formats[] = {
    { "1.44MB 3.5in", 80, 2, 18, FDC_RATE_500K, 2880 },
    { "1.2MB  5.25in", 80, 2, 15, FDC_RATE_500K, 2400 },
    { "720KB  3.5in",  80, 2,  9, FDC_RATE_250K, 1440 },
    { "360KB  5.25in", 40, 2,  9, FDC_RATE_300K, 720 },
    { "320KB  5.25in", 40, 2,  8, FDC_RATE_250K, 640 },
    { "180KB  5.25in", 40, 1,  9, FDC_RATE_300K, 360 },
    { "160KB  5.25in", 40, 1,  8, FDC_RATE_300K, 320 },
    { "2.88MB 3.5in",  80, 2, 36, FDC_RATE_1M,   5760 },
};

static uint8_t *floppy_buf;         /* 512-byte DMA bounce buffer */
static uint32_t floppy_buf_phys;
static int floppy_present;
static int controller_ready;
static int current_drive = -1;
static int current_cyl[FLOPPY_DRIVES] = { -1, -1 };
static int media_known[FLOPPY_DRIVES];
static int media_present[FLOPPY_DRIVES];
static int drive_format[FLOPPY_DRIVES];      /* index into floppy_formats */
static uint8_t drive_rate[FLOPPY_DRIVES];    /* DOR rate bits */

/* ------------------------------------------------------------------------- */
/* Timing / port helpers                                                     */
/* ------------------------------------------------------------------------- */

static void floppy_delay_ms(uint32_t ms)
{
    /* PIT channel 0 counter decrements by 2 per input clock. */
    uint32_t need = ms * 1193182u / 2000u;
    if (need == 0)
        need = 1;
    uint16_t prev = timer_read_count();
    uint32_t got = 0;
    while (got < need) {
        uint16_t cur = timer_read_count();
        got += (uint16_t)(prev - cur);
        prev = cur;
    }
}

static int fdc_wait(int dio)
{
    int timeout = 2000000;
    while (timeout-- > 0) {
        uint8_t msr = inb(FDC_MSR);
        if (msr == 0xFF)
            return -1;
        if ((msr & FDC_MSR_RQM) &&
            (((msr & FDC_MSR_DIO) != 0) == (dio != 0)))
            return 0;
    }
    return -1;
}

static int fdc_send(uint8_t b)
{
    if (fdc_wait(0) != 0)
        return -1;
    outb(FDC_FIFO, b);
    return 0;
}

static int fdc_read_result(uint8_t *out, int n)
{
    for (int i = 0; i < n; i++) {
        if (fdc_wait(1) != 0)
            return -1;
        out[i] = inb(FDC_FIFO);
    }
    return 0;
}

static void fdc_sense_interrupt(uint8_t result[2])
{
    uint8_t r[2] = { 0, 0 };
    if (fdc_send(0x08) == 0)
        (void)fdc_read_result(r, 2);
    if (result) {
        result[0] = r[0];
        result[1] = r[1];
    }
}

static void fdc_select_drive(int drive)
{
    if (drive < 0 || drive >= FLOPPY_DRIVES)
        return;
    outb(FDC_DOR, (uint8_t)(FDC_DOR_BOTH_MOTORS | (drive & 3)));
    if (current_drive != drive) {
        /* The controller's current-cylinder state is shared between drives;
         * force a seek on the next access. */
        current_drive = drive;
        current_cyl[drive] = -1;
    }
}

/* Program the FDC data rate (DSR at 0x3F4 write); 0/1/2/3 = 500/300/250/
 * 1000 kbps.  Required for 300 kbps media (720K/360K/320K/180K/160K). */
static void fdc_set_rate(int drive, uint8_t rate)
{
    if (drive < 0 || drive >= FLOPPY_DRIVES)
        return;
    drive_rate[drive] = rate;
    outb(0x3F4, (uint8_t)(rate & 3));
    fdc_select_drive(drive);
}

/* ------------------------------------------------------------------------- */
/* DMA channel 2                                                             */
/* ------------------------------------------------------------------------- */

static void dma2_mask(int mask)
{
    outb(0x0A, (uint8_t)(0x02 | (mask ? 0x04 : 0x00)));
}

static void dma2_program(uint32_t phys, uint16_t count, int to_disk)
{
    /* Mode: single transfer, address increment, channel 2.
     * 0x46 = write transfer (I/O -> memory); 0x4A = read transfer
     * (memory -> I/O) in 8237 terminology. */
    uint8_t mode = to_disk ? 0x4A : 0x46;
    dma2_mask(1);
    outb(0x0C, 0xFF);                   /* clear byte flip-flop */
    outb(0x04, (uint8_t)(phys & 0xFF));
    outb(0x04, (uint8_t)((phys >> 8) & 0xFF));
    outb(0x81, (uint8_t)((phys >> 16) & 0xFF));
    outb(0x05, (uint8_t)((count - 1) & 0xFF));
    outb(0x05, (uint8_t)(((count - 1) >> 8) & 0xFF));
    outb(0x0B, mode);
    dma2_mask(0);
}

/* ------------------------------------------------------------------------- */
/* FDC commands                                                              */
/* ------------------------------------------------------------------------- */

static int fdc_recalibrate(int drive)
{
    uint8_t r[2] = { 0, 0 };
    fdc_select_drive(drive);
    fdc_send(0x07);
    fdc_send((uint8_t)drive);
    floppy_delay_ms(25);
    /* A failed READ DATA/READ ID leaves aborted interrupt results pending.
     * Drain up to 8 stale results; the recalibrate command itself is
     * accepted as soon as it was sent (QEMU and real 82077 differ in how
     * many stale interrupts remain), so do not fail the caller on status. */
    for (int i = 0; i < 8; i++)
        fdc_sense_interrupt(r);
    current_cyl[drive] = 0;
    return 0;
}

static int fdc_seek(int drive, int cylinder)
{
    uint8_t r[2] = { 0, 0 };
    if (current_cyl[drive] == cylinder)
        return 0;
    fdc_select_drive(drive);
    if (fdc_send(0x0F) != 0 ||
        fdc_send((uint8_t)(drive | 0)) != 0 ||
        fdc_send((uint8_t)cylinder) != 0)
        return -1;
    floppy_delay_ms(25);
    fdc_sense_interrupt(r);
    current_cyl[drive] = cylinder;
    return (r[0] & 0xC0) == 0 ? 0 : -1;
}

static int fdc_read_id(int drive, uint8_t *st0)
{
    uint8_t r[7];
    fdc_select_drive(drive);
    if (fdc_send(0x4A) != 0 || fdc_send((uint8_t)(drive | 0)) != 0)
        return -1;
    if (fdc_read_result(r, 7) != 0)
        return -1;
    if (st0)
        *st0 = r[0];
    if ((r[0] & 0xC0) != 0 || (r[1] & 0xC0) != 0)
        return -1;
    return 0;
}

/* forward declaration */
static int floppy_probe_format(int drive);

/* Probe media presence and format for a drive.  Returns 0 when a media is
 * present and a supported format was identified. */
static int fdc_probe_drive(int drive)
{
    media_known[drive] = 1;
    media_present[drive] = 0;
    if (floppy_probe_format(drive) == 0) {
        media_present[drive] = 1;
        return 0;
    }
    return -1;
}

static int fdc_controller_init(void)
{
    uint8_t r[2];

    if (controller_ready)
        return 0;

    outb(FDC_DOR, FDC_DOR_RESET);
    floppy_delay_ms(5);
    outb(FDC_DOR, FDC_DOR_NORMAL);
    floppy_delay_ms(5);
    outb(FDC_DOR, FDC_DOR_BOTH_MOTORS);
    floppy_delay_ms(100);

    /* After reset the controller reports up to four pending sense
     * interrupts (one per drive).  Drain whatever is ready. */
    for (int i = 0; i < 4; i++)
        fdc_sense_interrupt(r);

    /* SPECIFY: SRT/HUT and HLT/ND (DMA mode, ND=0). */
    if (fdc_send(0x03) != 0 || fdc_send(0xDF) != 0 || fdc_send(0x02) != 0)
        return -1;

    controller_ready = 1;
    current_drive = -1;
    for (int i = 0; i < FLOPPY_DRIVES; i++) {
        current_cyl[i] = -1;
        media_known[i] = 0;
        media_present[i] = 0;
        drive_format[i] = 0;
        drive_rate[i] = FDC_RATE_500K;
    }
    return 0;
}

/* Issue a single-sector READ DATA / WRITE DATA command using explicit
 * geometry (used both for normal I/O and for format probing).  Returns 0 on
 * success; on failure the FDC status is not interpreted as media absence. */
static int floppy_raw_xfer(int drive, uint8_t cyl, uint8_t head,
                           uint8_t sector, uint8_t spt, int is_write,
                           void *buf)
{
    uint8_t cmd[9];
    uint8_t r[7];
    uint8_t st0;

    if (!floppy_present || drive < 0 || drive >= FLOPPY_DRIVES)
        return -1;
    if (fdc_controller_init() != 0)
        return -1;
    if ((int)cyl != current_cyl[drive]) {
        if (fdc_seek(drive, (int)cyl) != 0)
            return -1;
    }
    if (is_write)
        memcpy(floppy_buf, buf, 512);
    dma2_program(floppy_buf_phys, 512, is_write);

    fdc_select_drive(drive);
    cmd[0] = is_write ? 0x45 : 0x46;          /* WRITE/READ DATA, MFM */
    cmd[1] = (uint8_t)((drive & 3) | (head << 2));
    cmd[2] = cyl;
    cmd[3] = head;
    cmd[4] = sector;
    cmd[5] = 2;                               /* 512-byte sectors */
    cmd[6] = spt;                             /* EOT */
    cmd[7] = 0x1B;                            /* gap length */
    cmd[8] = 0xFF;
    for (int i = 0; i < 9; i++) {
        if (fdc_send(cmd[i]) != 0) {
            dma2_mask(1);
            return -1;
        }
    }
    if (fdc_read_result(r, 7) != 0) {
        dma2_mask(1);
        return -1;
    }
    dma2_mask(1);
    outb(0x0C, 0xFF);
    st0 = r[0];
    if ((st0 & 0xC0) != 0 || (r[1] & 0xC0) != 0)
        return -1;
    if (is_write)
        floppy_delay_ms(5);
    else
        memcpy(buf, floppy_buf, 512);
    return 0;
}

/* Probe read helper: recalibrate the FDC after a failed read so that the
 * next probe command starts from a clean state. */
static int floppy_probe_read(int drive, uint8_t cyl, uint8_t head,
                             uint8_t sector, uint8_t spt, void *buf)
{
    int r = floppy_raw_xfer(drive, cyl, head, sector, spt, 0, buf);
    if (r != 0)
        fdc_recalibrate(drive);
    return r;
}

/* Try to identify a media format: for each candidate geometry set the data
 * rate and attempt to read sector 1 of track 0; additionally verify the
 * distinguishing geometry boundaries (sector count / head count / cylinder
 * count) so 1.44M is not confused with 1.2M, 720K with 360K, etc. */
static int floppy_probe_format(int drive)
{
    uint8_t buf[512];
    uint8_t st0;

    if (!floppy_present || drive < 0 || drive >= FLOPPY_DRIVES)
        return -1;
    if (fdc_controller_init() != 0)
        return -1;

    for (unsigned f = 0; f < sizeof(floppy_formats) / sizeof(floppy_formats[0]); f++) {
        const floppy_format_t *fmt = &floppy_formats[f];
        int ok = 1;

        fdc_set_rate(drive, fmt->rate);
        if (fdc_recalibrate(drive) != 0) {
            continue;
        }
        if (fdc_read_id(drive, &st0) != 0) {
            /* No media or wrong rate - keep trying other formats. */
            continue;
        }
        /* Probe first sector at cylinder 0 head 0 with this format's EOT. */
        if (floppy_probe_read(drive, 0, 0, 1, fmt->spt, buf) != 0) {
            continue;
        }
        /* Distinguish same-rate formats by their last sector (R = spt) and
         * head 1 / cylinder boundaries. */
        if (fmt->spt > 1 &&
            floppy_probe_read(drive, 0, 0, fmt->spt, fmt->spt, buf) != 0) {
            ok = 0;
        }
        if (ok && fmt->spt < 18 && fmt->spt >= 9) {
            /* 1.44M has 18 spt; verify sector spt+1 is invalid so a 1.44M
             * media is not misdetected as 1.2M. */
            if (floppy_probe_read(drive, 0, 0, (uint8_t)(fmt->spt + 1),
                                fmt->spt + 1, buf) == 0) {
                ok = 0;
            }
        }
        if (ok && fmt->heads > 1 &&
            floppy_probe_read(drive, 0, 1, 1, fmt->spt, buf) != 0) {
            ok = 0;
        }
        if (ok && fmt->cyls > 40 &&
            floppy_probe_read(drive, 41, 0, 1, fmt->spt, buf) != 0) {
            ok = 0;
        }
        if (ok && fmt->cyls <= 40 &&
            floppy_probe_read(drive, 41, 0, 1, fmt->spt, buf) == 0) {
            ok = 0;
        }
        if (ok) {
            drive_format[drive] = (int)f;
            current_cyl[drive] = -1;   /* probing moved the head */
            printk("[FDC] fd%d: %s detected (%u sectors)\n",
                   drive, fmt->name, fmt->total_sectors);
            return 0;
        }
    }
    return -1;
}

/* Read/write one sector.  Returns 0 on success. */
static int floppy_xfer(int drive, uint32_t lba, void *buf, int is_write)
{
    const floppy_format_t *fmt;
    uint32_t cyl, head, sector;

    if (!floppy_present || drive < 0 || drive >= FLOPPY_DRIVES)
        return -1;
    if (fdc_controller_init() != 0)
        return -1;
    if (!media_known[drive] || !media_present[drive]) {
        if (fdc_probe_drive(drive) != 0)
            return -1;
    }
    fmt = &floppy_formats[drive_format[drive]];
    if (lba >= fmt->total_sectors)
        return -1;

    cyl = lba / (fmt->spt * fmt->heads);
    head = (lba / fmt->spt) % fmt->heads;
    sector = (lba % fmt->spt) + 1;

    if (floppy_raw_xfer(drive, (uint8_t)cyl, (uint8_t)head,
                        (uint8_t)sector, fmt->spt, is_write, buf) != 0) {
        media_present[drive] = 0;
        media_known[drive] = 0;
        fdc_recalibrate(drive);
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Block device callbacks                                                    */
/* ------------------------------------------------------------------------- */

static int floppy_block_read(int prim_id, int scnd_id, void *buf,
                             uint32_t offset, size_t count)
{
    int drive = prim_id - FLOPPY_BLOCK_BASE;
    uint8_t *out = (uint8_t *)buf;
    (void)scnd_id;
    if (drive < 0 || drive >= FLOPPY_DRIVES || !floppy_present)
        return -1;
    for (size_t i = 0; i < count; i++) {
        if (floppy_xfer(drive, offset + (uint32_t)i, out + i * 512u, 0) != 0)
            return -1;
    }
    return (int)(count * 512u);
}

static int floppy_block_write(int prim_id, int scnd_id, const void *buf,
                              uint32_t offset, size_t count)
{
    int drive = prim_id - FLOPPY_BLOCK_BASE;
    const uint8_t *in = (const uint8_t *)buf;
    (void)scnd_id;
    if (drive < 0 || drive >= FLOPPY_DRIVES || !floppy_present)
        return -1;
    for (size_t i = 0; i < count; i++) {
        if (floppy_xfer(drive, offset + (uint32_t)i,
                        (void *)(in + i * 512u), 1) != 0)
            return -1;
    }
    return (int)(count * 512u);
}

/* ------------------------------------------------------------------------- */
/* Initialisation                                                            */
/* ------------------------------------------------------------------------- */

/* Re-probe media presence and format on all drives (media update). */
void floppy_reprobe_all(void)
{
    for (int drive = 0; drive < FLOPPY_DRIVES; drive++) {
        media_known[drive] = 0;
        media_present[drive] = 0;
        drive_format[drive] = 0;
        current_cyl[drive] = -1;
    }
    if (floppy_present)
        (void)floppy_probe_format(0);
}

int floppy_get_total_sectors(int drive)
{
    if (!floppy_present || drive < 0 || drive >= FLOPPY_DRIVES)
        return 0;
    if (!media_known[drive] || !media_present[drive]) {
        if (fdc_probe_drive(drive) != 0)
            return 0;
    }
    return (int)floppy_formats[drive_format[drive]].total_sectors;
}

const char *floppy_get_format_name(int drive)
{
    if (!floppy_present || drive < 0 || drive >= FLOPPY_DRIVES)
        return NULL;
    if (!media_known[drive] || !media_present[drive]) {
        if (fdc_probe_drive(drive) != 0)
            return NULL;
    }
    return floppy_formats[drive_format[drive]].name;
}

void floppy_init(void)
{
    uint8_t msr;

    printk("[FDC] Initializing floppy controller...\n");
    msr = inb(FDC_MSR);
    if (msr == 0xFF) {
        printk("[FDC] No floppy controller found\n");
        return;
    }

    floppy_buf = (uint8_t *)dma_bounce_alloc(512);
    if (!floppy_buf) {
        printk("[FDC] No ISA DMA bounce buffer available\n");
        return;
    }
    floppy_buf_phys = dma_bounce_phys(floppy_buf);
    floppy_present = 1;

    block_ops_t ops = { .read = floppy_block_read, .write = floppy_block_write,
                        .ioctl = NULL, .mmap = NULL };
    for (int drive = 0; drive < FLOPPY_DRIVES; drive++) {
        int id = FLOPPY_BLOCK_BASE + drive;
        char name[8] = { 'f', 'd', (char)('0' + drive), '\0' };
        if (register_block_device(id, &ops) == 0)
            printk("[FDC] Registered %s as block device %d\n", name, id);
        else
            printk("[FDC] Failed to register %s\n", name);
        devfs_register_device(name, DT_BLKDEV, id, 0);
    }
}
