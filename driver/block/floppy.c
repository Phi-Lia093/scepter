/* ============================================================================
 * PC 3.5" 1.44 MB floppy driver
 *
 * 80 cylinders, 2 heads, 18 sectors/track, 512-byte sectors (2880 sectors).
 * Uses DMA channel 2 with a bounce buffer below 16 MiB and polls the FDC
 * instead of requiring an IRQ6 handler.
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

#define FLOPPY_SECTORS_PER_TRACK 18
#define FLOPPY_HEADS             2
#define FLOPPY_CYLINDERS         80
#define FLOPPY_TOTAL_SECTORS     (FLOPPY_CYLINDERS * FLOPPY_HEADS * \
                                  FLOPPY_SECTORS_PER_TRACK)

#define FDC_DOR_DRIVE0_MOTOR 0x1C   /* drive 0, reset normal, DMA/IRQ, motor A */
#define FDC_DOR_RESET        0x00
#define FDC_DOR_NORMAL       0x0C

static uint8_t *floppy_buf;         /* 512-byte DMA bounce buffer */
static uint32_t floppy_buf_phys;
static int floppy_present;
static int current_cyl = -1;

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

static int fdc_recalibrate(void)
{
    uint8_t r[2];
    fdc_send(0x07);
    fdc_send(0x00);
    floppy_delay_ms(25);
    fdc_sense_interrupt(r);
    current_cyl = 0;
    return (r[0] & 0xC0) == 0 ? 0 : -1;
}

static int fdc_seek(int cylinder)
{
    uint8_t r[2];
    if (cylinder == current_cyl)
        return 0;
    if (fdc_send(0x0F) != 0 ||
        fdc_send(0x00) != 0 ||              /* drive 0, head 0 */
        fdc_send((uint8_t)cylinder) != 0)
        return -1;
    floppy_delay_ms(25);
    fdc_sense_interrupt(r);
    current_cyl = cylinder;
    return (r[0] & 0xC0) == 0 ? 0 : -1;
}

static int fdc_read_id(uint8_t *st0)
{
    uint8_t r[7];
    if (fdc_send(0x4A) != 0 || fdc_send(0x00) != 0)
        return -1;
    if (fdc_read_result(r, 7) != 0)
        return -1;
    if (st0)
        *st0 = r[0];
    if ((r[0] & 0xC0) != 0 || (r[1] & 0xC0) != 0)
        return -1;
    return 0;
}

static int fdc_reset(void)
{
    uint8_t r[2];

    outb(FDC_DOR, FDC_DOR_RESET);
    floppy_delay_ms(5);
    outb(FDC_DOR, FDC_DOR_NORMAL);
    floppy_delay_ms(5);
    outb(FDC_DOR, FDC_DOR_DRIVE0_MOTOR);
    floppy_delay_ms(100);

    /* After reset the controller reports up to four pending sense
     * interrupts (one per drive).  Drain whatever is ready. */
    for (int i = 0; i < 4; i++)
        fdc_sense_interrupt(r);

    /* SPECIFY: SRT/HUT and HLT/ND (DMA mode, ND=0). */
    if (fdc_send(0x03) != 0 || fdc_send(0xDF) != 0 || fdc_send(0x02) != 0)
        return -1;

    fdc_recalibrate();
    return fdc_read_id(NULL);
}

/* Read/write one sector.  Returns 0 on success. */
static int floppy_xfer(uint32_t lba, void *buf, int is_write)
{
    uint32_t cyl, head, sector;
    uint8_t cmd[9];
    uint8_t r[7];
    uint8_t st0;

    if (!floppy_present || lba >= FLOPPY_TOTAL_SECTORS)
        return -1;
    cyl = lba / (FLOPPY_SECTORS_PER_TRACK * FLOPPY_HEADS);
    head = (lba / FLOPPY_SECTORS_PER_TRACK) % FLOPPY_HEADS;
    sector = (lba % FLOPPY_SECTORS_PER_TRACK) + 1;

    if ((int)cyl != current_cyl) {
        if (fdc_seek((int)cyl) != 0)
            return -1;
    }

    if (is_write)
        memcpy(floppy_buf, buf, 512);
    dma2_program(floppy_buf_phys, 512, is_write);

    outb(FDC_DOR, FDC_DOR_DRIVE0_MOTOR);
    if (!is_write)
        cmd[0] = 0x46;                  /* READ DATA, MFM */
    else
        cmd[0] = 0x45;                  /* WRITE DATA, MFM */
    cmd[1] = (uint8_t)(head << 2);      /* drive 0 + head */
    cmd[2] = (uint8_t)cyl;
    cmd[3] = (uint8_t)head;
    cmd[4] = (uint8_t)sector;
    cmd[5] = 2;                         /* 512-byte sectors */
    cmd[6] = (uint8_t)sector;           /* EOT: transfer this sector only */
    cmd[7] = 0x1B;                      /* gap length */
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
    if ((st0 & 0xC0) != 0 || (r[1] & 0xC0) != 0) {
        /* Recalibrate so a later access starts from a known state. */
        fdc_recalibrate();
        return -1;
    }
    if (is_write)
        floppy_delay_ms(5);
    else
        memcpy(buf, floppy_buf, 512);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Block device callbacks                                                    */
/* ------------------------------------------------------------------------- */

static int floppy_block_read(int prim_id, int scnd_id, void *buf,
                             uint32_t offset, size_t count)
{
    uint8_t *out = (uint8_t *)buf;
    (void)scnd_id;
    if (prim_id != 17 || !floppy_present)
        return -1;
    for (size_t i = 0; i < count; i++) {
        if (floppy_xfer(offset + (uint32_t)i, out + i * 512u, 0) != 0)
            return -1;
    }
    return (int)(count * 512u);
}

static int floppy_block_write(int prim_id, int scnd_id, const void *buf,
                              uint32_t offset, size_t count)
{
    const uint8_t *in = (const uint8_t *)buf;
    (void)scnd_id;
    if (prim_id != 17 || !floppy_present)
        return -1;
    for (size_t i = 0; i < count; i++) {
        if (floppy_xfer(offset + (uint32_t)i, (void *)(in + i * 512u), 1) != 0)
            return -1;
    }
    return (int)(count * 512u);
}

/* ------------------------------------------------------------------------- */
/* Initialisation                                                            */
/* ------------------------------------------------------------------------- */

void floppy_init(void)
{
    uint8_t msr;
    uint8_t st0 = 0;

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
    if (fdc_reset() == 0) {
        printk("[FDC] 1.44 MB floppy present (DMA channel 2)\n");
    } else {
        printk("[FDC] floppy drive/media not detected; reads will fail\n");
        (void)st0;
    }

    block_ops_t ops = { .read = floppy_block_read, .write = floppy_block_write,
                        .ioctl = NULL, .mmap = NULL };
    if (register_block_device(17, &ops) == 0)
        printk("[FDC] Registered fd0 as block device 17\n");
    else
        printk("[FDC] Failed to register fd0\n");
    devfs_register_device("fd0", DT_BLKDEV, 17, 0);
}
