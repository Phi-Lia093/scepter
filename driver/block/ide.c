#include "driver/block/ide.h"
#include "driver/block/block.h"
#include "driver/block/part_mbr.h"
#include "driver/pci/pci.h"
#include "fs/devfs.h"
#include "io.h"
#include "lib/printk.h"
#include "lib/string.h"
#include "mm/buddy.h"
#include "paging.h"
#include <stddef.h>

/* =========================================================================
 * Global IDE state
 * ========================================================================= */

ide_disk_t  ide_disks[IDE_MAX_DISKS] = {0};
ide_atapi_t ide_atapi[IDE_MAX_DISKS] = {0};

/* 32 KiB physically contiguous DMA staging buffer and PRD table. */
static uint8_t *ide_dma_buf;
typedef struct __attribute__((packed)) {
    uint32_t base;
    uint16_t count;
    uint16_t flags;
} ide_prd_t;
static ide_prd_t ide_prdt __attribute__((aligned(4)));

static int g_disk_index = 0;
static int g_pci_ide_found = 0;
static int g_cd_atapi_idx = -1;

#define IDE_BM_STATUS_ACTIVE 0x01
#define IDE_BM_STATUS_ERROR  0x02
#define IDE_BM_STATUS_IRQ    0x04
#define IDE_BM_CMD_START     0x01
#define IDE_BM_CMD_READ      0x08

/* =========================================================================
 * Low-level helpers
 * ========================================================================= */

static int ide_wait_bsy(uint16_t base_port)
{
    int timeout = 1000000;
    while ((inb(base_port + IDE_REG_STATUS) & IDE_STATUS_BSY) && timeout > 0)
        timeout--;
    return timeout > 0 ? 0 : -1;
}

static int ide_wait_drq(uint16_t base_port)
{
    int timeout = 1000000;
    while (timeout-- > 0) {
        uint8_t status = inb(base_port + IDE_REG_STATUS);
        if (!(status & IDE_STATUS_BSY) && (status & IDE_STATUS_DRQ))
            return 0;
        if (status & (IDE_STATUS_ERR | IDE_STATUS_DF))
            return -1;
    }
    return -1;
}

static void ide_select_drive(uint16_t base_port, uint16_t ctrl_port,
                             uint8_t drive)
{
    outb(base_port + IDE_REG_DRIVE,
         drive == 0 ? IDE_DRIVE_MASTER : IDE_DRIVE_SLAVE);
    for (int i = 0; i < 4; i++)
        inb(ctrl_port + IDE_REG_ALTSTATUS);
}

static void ide_parse_model(const uint16_t *id, char *model)
{
    for (int i = 0; i < 20; i++) {
        model[i * 2]     = (char)(id[27 + i] >> 8);
        model[i * 2 + 1] = (char)(id[27 + i] & 0xFF);
    }
    model[40] = '\0';
    for (int i = 39; i >= 0; i--) {
        if (model[i] == ' ')
            model[i] = '\0';
        else
            break;
    }
}

/* Program the ATA task file for a read/write (command is issued separately). */
static void ide_program_lba(const ide_disk_t *disk, uint32_t lba, uint8_t count,
                            int use48)
{
    uint16_t base = disk->base_port;
    uint8_t drive_bits = (disk->drive ? 0xF0 : 0xE0);
    if (!use48)
        drive_bits |= (uint8_t)((lba >> 24) & 0x0F);
    outb(base + IDE_REG_DRIVE, drive_bits);
    for (int i = 0; i < 4; i++)
        inb(disk->ctrl_port + IDE_REG_ALTSTATUS);

    if (use48) {
        uint64_t l = lba;
        outb(base + IDE_REG_SECCOUNT, 0);
        outb(base + IDE_REG_LBA_LOW,  (uint8_t)(l >> 24));
        outb(base + IDE_REG_LBA_MID,  (uint8_t)(l >> 32));
        outb(base + IDE_REG_LBA_HIGH, (uint8_t)(l >> 40));
    }
    outb(base + IDE_REG_SECCOUNT, count);
    outb(base + IDE_REG_LBA_LOW,  (uint8_t)(lba & 0xFF));
    outb(base + IDE_REG_LBA_MID,  (uint8_t)((lba >> 8) & 0xFF));
    outb(base + IDE_REG_LBA_HIGH, (uint8_t)((lba >> 16) & 0xFF));
}

static void ide_flush_cache(ide_disk_t *disk)
{
    if (ide_wait_bsy(disk->base_port) != 0)
        return;
    outb(disk->base_port + IDE_REG_COMMAND, IDE_CMD_FLUSH_CACHE);
    (void)ide_wait_bsy(disk->base_port);
}

/* =========================================================================
 * Device identification (ATA and ATAPI)
 * Returns 1 = ATA, 2 = ATAPI, 0 = no device.
 * ========================================================================= */

static int ide_read_identify_words(uint16_t base_port, uint16_t *out)
{
    if (ide_wait_bsy(base_port) != 0)
        return -1;
    if (ide_wait_drq(base_port) != 0)
        return -1;
    for (int i = 0; i < 256; i++)
        out[i] = inw(base_port + IDE_REG_DATA);
    return 0;
}

static void ide_fill_ata_ident(ide_disk_t *disk, const uint16_t *id)
{
    uint64_t lba28 = (uint32_t)id[60] | ((uint64_t)id[61] << 16);
    uint64_t lba48 = (uint64_t)id[100] | ((uint64_t)id[101] << 16) |
                     ((uint64_t)id[102] << 32) | ((uint64_t)id[103] << 48);
    disk->lba48 = (id[83] & 0x0400) != 0;
    disk->sectors64 = (disk->lba48 && lba48 != 0) ? lba48 : lba28;
    disk->sectors = disk->sectors64 > 0xFFFFFFFFULL
                    ? 0xFFFFFFFFu : (uint32_t)disk->sectors64;
}

static void ide_fill_atapi_ident(ide_atapi_t *dev, const uint16_t *id)
{
    for (int i = 0; i < 20; i++)
        dev->model[i * 2]     = (char)(id[27 + i] >> 8);
    for (int i = 0; i < 20; i++)
        dev->model[i * 2 + 1] = (char)(id[27 + i] & 0xFF);
    dev->model[40] = '\0';
    for (int i = 39; i >= 0; i--) {
        if (dev->model[i] == ' ')
            dev->model[i] = '\0';
        else
            break;
    }
}

static int ide_detect_device(uint16_t base_port, uint16_t ctrl_port,
                             uint8_t drive, uint8_t channel,
                             uint16_t bmide_base,
                             ide_disk_t *disk, ide_atapi_t *atapi)
{
    uint16_t id[256];
    uint8_t status;

    /* First ask for a normal ATA IDENTIFY. */
    ide_select_drive(base_port, ctrl_port, drive);
    outb(base_port + IDE_REG_SECCOUNT, 0);
    outb(base_port + IDE_REG_LBA_LOW, 0);
    outb(base_port + IDE_REG_LBA_MID, 0);
    outb(base_port + IDE_REG_LBA_HIGH, 0);
    outb(base_port + IDE_REG_COMMAND, IDE_CMD_IDENTIFY);
    status = inb(base_port + IDE_REG_STATUS);
    if (status == 0 || status == 0xFF)
        return 0;
    if (ide_wait_bsy(base_port) != 0)
        return 0;
    status = inb(base_port + IDE_REG_STATUS);
    if (status & IDE_STATUS_ERR) {
        uint8_t mid = inb(base_port + IDE_REG_LBA_MID);
        uint8_t high = inb(base_port + IDE_REG_LBA_HIGH);
        if (mid != 0x14 || high != 0xEB)
            return 0;

        /* ATAPI: ask for the packet-device identify data. */
        ide_select_drive(base_port, ctrl_port, drive);
        outb(base_port + IDE_REG_SECCOUNT, 0);
        outb(base_port + IDE_REG_LBA_LOW, 0);
        outb(base_port + IDE_REG_LBA_MID, 0);
        outb(base_port + IDE_REG_LBA_HIGH, 0);
        outb(base_port + IDE_REG_COMMAND, IDE_CMD_IDENTIFY_PACKET);
        if (ide_read_identify_words(base_port, id) != 0)
            return 0;
        if (!atapi)
            return 0;
        memset(atapi, 0, sizeof(*atapi));
        atapi->exists = true;
        atapi->base_port = base_port;
        atapi->ctrl_port = ctrl_port;
        atapi->drive = drive;
        atapi->channel = channel;
        atapi->bmide_base = bmide_base;
        ide_fill_atapi_ident(atapi, id);
        return 2;
    }

    if (ide_read_identify_words(base_port, id) != 0)
        return 0;
    if (!disk)
        return 0;
    memset(disk, 0, sizeof(*disk));
    disk->exists = true;
    disk->base_port = base_port;
    disk->ctrl_port = ctrl_port;
    disk->drive = drive;
    disk->channel = channel;
    disk->bmide_base = bmide_base;
    ide_parse_model(id, disk->model);
    ide_fill_ata_ident(disk, id);
    return 1;
}

/* =========================================================================
 * PIO transfer (LBA28 and LBA48)
 * ========================================================================= */

static int ide_pio_read(ide_disk_t *disk, uint32_t lba, uint8_t count,
                        void *buffer)
{
    uint16_t *buf = (uint16_t *)buffer;
    int use48 = disk->lba48 ? 1 : 0;

    if (ide_wait_bsy(disk->base_port) != 0)
        return -1;
    ide_program_lba(disk, lba, count, use48);
    outb(disk->base_port + IDE_REG_COMMAND,
         use48 ? IDE_CMD_READ_PIO_EXT : IDE_CMD_READ_PIO);

    for (uint8_t sector = 0; sector < count; sector++) {
        if (ide_wait_drq(disk->base_port) != 0)
            return -1;
        for (int i = 0; i < 256; i++)
            buf[sector * 256 + i] = inw(disk->base_port + IDE_REG_DATA);
        uint8_t st = inb(disk->base_port + IDE_REG_STATUS);
        if (st & (IDE_STATUS_ERR | IDE_STATUS_DF))
            return -1;
    }
    return 0;
}

static int ide_pio_write(ide_disk_t *disk, uint32_t lba, uint8_t count,
                         const void *buffer)
{
    const uint16_t *buf = (const uint16_t *)buffer;
    int use48 = disk->lba48 ? 1 : 0;

    if (ide_wait_bsy(disk->base_port) != 0)
        return -1;
    ide_program_lba(disk, lba, count, use48);
    outb(disk->base_port + IDE_REG_COMMAND,
         use48 ? IDE_CMD_WRITE_PIO_EXT : IDE_CMD_WRITE_PIO);

    for (uint8_t sector = 0; sector < count; sector++) {
        if (ide_wait_drq(disk->base_port) != 0)
            return -1;
        for (int i = 0; i < 256; i++)
            outw(disk->base_port + IDE_REG_DATA,
                 buf[sector * 256 + i]);
    }
    if (ide_wait_bsy(disk->base_port) != 0)
        return -1;
    uint8_t st = inb(disk->base_port + IDE_REG_STATUS);
    if (st & (IDE_STATUS_ERR | IDE_STATUS_DF))
        return -1;
    ide_flush_cache(disk);
    return 0;
}

/* =========================================================================
 * Bus-master DMA transfer
 * ========================================================================= */

static int ide_dma_transfer(ide_disk_t *disk, uint32_t lba, uint8_t count,
                            void *buffer, int is_write)
{
    uint16_t bm = disk->bmide_base;
    uint8_t *buf = (uint8_t *)buffer;
    int use48 = disk->lba48 ? 1 : 0;

    if (!bm || !ide_dma_buf)
        return -1;
    if (count == 0)
        return -1;

    for (uint8_t done = 0; done < count; ) {
        uint32_t chunk = count - done;
        if (chunk > 64)
            chunk = 64;             /* 32 KiB buffer */
        uint32_t bytes = chunk * 512u;

        if (is_write)
            memcpy(ide_dma_buf, buf + (uint32_t)done * 512u, bytes);

        ide_prdt.base = VIRT_TO_PHYS((uintptr_t)ide_dma_buf);
        ide_prdt.count = (uint16_t)bytes;
        ide_prdt.flags = 0x8000;    /* end of table */

        if (ide_wait_bsy(disk->base_port) != 0)
            return -1;
        ide_program_lba(disk, lba + done, (uint8_t)chunk, use48);

        /* Program the bus-master channel. */
        outb(bm + 0, 0x00);
        outb(bm + 2, IDE_BM_STATUS_ERROR | IDE_BM_STATUS_IRQ);
        outl(bm + 4, VIRT_TO_PHYS((uintptr_t)&ide_prdt));
        outb(bm + 0, IDE_BM_CMD_START | (is_write ? 0 : IDE_BM_CMD_READ));

        outb(disk->base_port + IDE_REG_COMMAND,
             is_write ? (use48 ? IDE_CMD_WRITE_DMA_EXT : IDE_CMD_WRITE_DMA)
                      : (use48 ? IDE_CMD_READ_DMA_EXT : IDE_CMD_READ_DMA));

        int timeout = 2000000;
        uint8_t bst = 0;
        while (timeout-- > 0) {
            bst = inb(bm + 2);
            if (bst & IDE_BM_STATUS_ERROR)
                break;
            if (bst & IDE_BM_STATUS_IRQ)
                break;
        }
        if (timeout <= 0) {
            outb(bm + 0, 0x00);
            outb(bm + 2, IDE_BM_STATUS_ERROR | IDE_BM_STATUS_IRQ);
            return -1;
        }
        outb(bm + 2, IDE_BM_STATUS_ERROR | IDE_BM_STATUS_IRQ);
        outb(bm + 0, 0x00);

        if (bst & IDE_BM_STATUS_ERROR) {
            uint8_t st = inb(disk->base_port + IDE_REG_STATUS);
            if (st & (IDE_STATUS_ERR | IDE_STATUS_DF))
                return -1;
        }
        if (ide_wait_bsy(disk->base_port) != 0)
            return -1;

        if (!is_write)
            memcpy(buf + (uint32_t)done * 512u, ide_dma_buf, bytes);
        done = (uint8_t)(done + chunk);
    }

    if (is_write)
        ide_flush_cache(disk);
    return 0;
}

/* =========================================================================
 * ATAPI CD-ROM
 * ========================================================================= */

/* Select the ATAPI drive, set up the byte-count limit and send the 12-byte
 * packet.  dma=1 sets the PACKET Features.DMA bit for bus-master transfers. */
static int ide_atapi_send_packet(ide_atapi_t *dev, const uint8_t *pkt, int dma)
{
    uint16_t base = dev->base_port;

    ide_select_drive(base, dev->ctrl_port, dev->drive);
    if (ide_wait_bsy(base) != 0)
        return -1;
    outb(base + IDE_REG_FEATURES, dma ? 0x01 : 0x00);
    outb(base + IDE_REG_SECCOUNT, 0);
    outb(base + IDE_REG_LBA_LOW, 0);
    outb(base + IDE_REG_LBA_MID, 0xFF);
    outb(base + IDE_REG_LBA_HIGH, 0xFF);
    outb(base + IDE_REG_COMMAND, IDE_CMD_PACKET);

    if (ide_wait_drq(base) != 0)
        return -1;
    for (int i = 0; i < 6; i++) {
        uint16_t w = (uint16_t)pkt[i * 2] |
                     ((uint16_t)pkt[i * 2 + 1] << 8);
        outw(base + IDE_REG_DATA, w);
    }
    return 0;
}

static int ide_atapi_packet(ide_atapi_t *dev, const uint8_t *pkt,
                            uint8_t *data, uint32_t len)
{
    uint16_t base = dev->base_port;
    uint32_t got = 0;

    if (ide_atapi_send_packet(dev, pkt, 0) != 0)
        return -1;
    int timeout;
    while (got < len) {
        uint8_t st;
        timeout = 2000000;
        for (;;) {
            st = inb(base + IDE_REG_STATUS);
            if (st & IDE_STATUS_BSY) {
                if (--timeout <= 0)
                    return -1;
                continue;
            }
            if (st & (IDE_STATUS_ERR | IDE_STATUS_DF))
                return -1;
            if (st & IDE_STATUS_DRQ)
                break;
            /* No DRQ: either the command finished early or the device is
             * still preparing data.  For a short result such as READ
             * CAPACITY, the byte count may be zero. */
            if (--timeout <= 0)
                return -1;
        }
        if (!(st & IDE_STATUS_DRQ))
            break;

        uint32_t bc = (uint16_t)inb(base + IDE_REG_LBA_MID) |
                      ((uint16_t)inb(base + IDE_REG_LBA_HIGH) << 8);
        if (bc == 0)
            bc = 65536;
        uint32_t remain = len - got;
        uint32_t take = bc;
        if (take > remain)
            take = remain;
        for (uint32_t j = 0; j < take; j += 2) {
            uint16_t w = inw(base + IDE_REG_DATA);
            if (j < take)
                data[got + j] = (uint8_t)(w & 0xFF);
            if (j + 1 < take)
                data[got + j + 1] = (uint8_t)(w >> 8);
        }
        got += take;
    }

    timeout = 2000000;
    while (timeout-- > 0) {
        uint8_t st = inb(base + IDE_REG_STATUS);
        if (!(st & IDE_STATUS_BSY)) {
            if (st & (IDE_STATUS_ERR | IDE_STATUS_DF))
                return -1;
            break;
        }
    }
    return (got == len) ? 0 : -1;
}

static int ide_atapi_read_capacity(ide_atapi_t *dev)
{
    uint8_t pkt[12] = { 0 };
    uint8_t cap[8];
    pkt[0] = 0x25;              /* READ CAPACITY(10) */

    if (ide_atapi_packet(dev, pkt, cap, sizeof(cap)) != 0)
        return -1;
    uint32_t last = ((uint32_t)cap[0] << 24) | ((uint32_t)cap[1] << 16) |
                    ((uint32_t)cap[2] << 8) | cap[3];
    uint32_t blk = ((uint32_t)cap[4] << 24) | ((uint32_t)cap[5] << 16) |
                   ((uint32_t)cap[6] << 8) | cap[7];
    if (blk != 2048)
        return -1;
    dev->sectors = last + 1;
    return 0;
}

static void ide_atapi_read10_pkt(uint8_t *pkt, uint32_t lba, uint32_t count)
{
    memset(pkt, 0, 12);
    pkt[0] = 0x28;              /* READ(10) */
    pkt[2] = (uint8_t)(lba >> 24);
    pkt[3] = (uint8_t)(lba >> 16);
    pkt[4] = (uint8_t)(lba >> 8);
    pkt[5] = (uint8_t)lba;
    pkt[7] = (uint8_t)(count >> 8);
    pkt[8] = (uint8_t)count;
}

static int ide_atapi_read_pio_chunk(ide_atapi_t *dev, uint32_t lba,
                                    uint32_t count, void *buffer)
{
    uint8_t pkt[12];
    ide_atapi_read10_pkt(pkt, lba, count);
    return ide_atapi_packet(dev, pkt, (uint8_t *)buffer, count * 2048u);
}

static int ide_atapi_read_dma_chunk(ide_atapi_t *dev, uint32_t lba,
                                    uint32_t count, void *buffer)
{
    uint16_t bm = dev->bmide_base;
    uint16_t base = dev->base_port;
    uint32_t bytes = count * 2048u;
    uint8_t pkt[12];
    uint8_t bst = 0;
    int timeout;

    if (!bm || !ide_dma_buf || bytes == 0 || bytes > 32768u)
        return -1;

    ide_prdt.base = VIRT_TO_PHYS((uintptr_t)ide_dma_buf);
    ide_prdt.count = (uint16_t)bytes;
    ide_prdt.flags = 0x8000;    /* end of table */

    /* Start the bus-master channel before issuing the ATAPI packet. */
    outb(bm + 0, 0x00);
    outb(bm + 2, IDE_BM_STATUS_ERROR | IDE_BM_STATUS_IRQ);
    outl(bm + 4, VIRT_TO_PHYS((uintptr_t)&ide_prdt));
    outb(bm + 0, IDE_BM_CMD_START | IDE_BM_CMD_READ);

    ide_atapi_read10_pkt(pkt, lba, count);
    if (ide_atapi_send_packet(dev, pkt, 1) != 0) {
        outb(bm + 0, 0x00);
        outb(bm + 2, IDE_BM_STATUS_ERROR | IDE_BM_STATUS_IRQ);
        return -1;
    }

    timeout = 2000000;
    while (timeout-- > 0) {
        bst = inb(bm + 2);
        if (bst & (IDE_BM_STATUS_ERROR | IDE_BM_STATUS_IRQ))
            break;
    }
    if (timeout <= 0) {
        outb(bm + 0, 0x00);
        outb(bm + 2, IDE_BM_STATUS_ERROR | IDE_BM_STATUS_IRQ);
        return -1;
    }
    outb(bm + 2, IDE_BM_STATUS_ERROR | IDE_BM_STATUS_IRQ);
    outb(bm + 0, 0x00);
    if (bst & IDE_BM_STATUS_ERROR)
        return -1;
    if (ide_wait_bsy(base) != 0)
        return -1;
    {
        uint8_t st = inb(base + IDE_REG_STATUS);
        if (st & (IDE_STATUS_ERR | IDE_STATUS_DF))
            return -1;
    }
    memcpy(buffer, ide_dma_buf, bytes);

    static int reported;
    if (!reported) {
        printk("[IDE] cd0: ATAPI DMA read active (%u bytes)\n", bytes);
        reported = 1;
    }
    return 0;
}

int ide_atapi_read(int atapi_id, uint32_t lba, uint32_t count, void *buffer)
{
    ide_atapi_t *dev;
    uint8_t *out = (uint8_t *)buffer;
    uint32_t done = 0;

    if (atapi_id < 0 || atapi_id >= IDE_MAX_DISKS)
        return -1;
    dev = &ide_atapi[atapi_id];
    if (!dev->exists || lba >= dev->sectors ||
        count > dev->sectors - lba)
        return -1;

    while (done < count) {
        uint32_t chunk = count - done;
        if (chunk > 16)
            chunk = 16;         /* 16 * 2048 = 32 KiB DMA staging limit */
        uint8_t *dst = out + done * 2048u;
        int rc = -1;

        if (dev->bmide_base && ide_dma_buf) {
            rc = ide_atapi_read_dma_chunk(dev, lba + done, chunk, dst);
            if (rc != 0)
                printk("[IDE] ATAPI DMA read failed; falling back to PIO\n");
        }
        if (rc != 0)
            rc = ide_atapi_read_pio_chunk(dev, lba + done, chunk, dst);
        if (rc != 0)
            return -1;
        done += chunk;
    }
    return 0;
}

static uint8_t cd_cache[2048];
static uint32_t cd_cache_lba;
static int cd_cache_valid;

static int cd_block_read(int prim_id, int scnd_id, void *buf,
                         uint32_t offset, size_t count)
{
    uint8_t *out = (uint8_t *)buf;
    (void)scnd_id;

    if (prim_id != 16 || g_cd_atapi_idx < 0)
        return -1;
    for (size_t i = 0; i < count; i++) {
        uint32_t sec512 = offset + (uint32_t)i;
        uint32_t lba = sec512 / 4u;
        uint32_t slice = (sec512 % 4u) * 512u;
        if (!cd_cache_valid || cd_cache_lba != lba) {
            if (ide_atapi_read(g_cd_atapi_idx, lba, 1, cd_cache) != 0)
                return -1;
            cd_cache_lba = lba;
            cd_cache_valid = 1;
        }
        memcpy(out + i * 512u, cd_cache + slice, 512u);
    }
    return (int)(count * 512u);
}

/* =========================================================================
 * Block device callbacks
 * ========================================================================= */

static int ide_block_read(int prim_id, int scnd_id, void *buf,
                          uint32_t offset, size_t count)
{
    (void)scnd_id;
    if (prim_id < 0 || prim_id >= IDE_MAX_DISKS || count == 0 || count > 256)
        return -1;

    /* Split large reads into <=64 KiB chunks for the DMA staging buffer. */
    size_t done = 0;
    while (done < count) {
        uint8_t chunk = (uint8_t)((count - done > 64) ? 64 : (count - done));
        if (ide_read_sectors((uint8_t)prim_id, offset + (uint32_t)done,
                             chunk, (uint8_t *)buf + done * 512u) != 0)
            return -1;
        done += chunk;
    }
    return (int)(count * 512u);
}

static int ide_block_write(int prim_id, int scnd_id, const void *buf,
                           uint32_t offset, size_t count)
{
    (void)scnd_id;
    if (prim_id < 0 || prim_id >= IDE_MAX_DISKS || count == 0 || count > 256)
        return -1;

    size_t done = 0;
    while (done < count) {
        uint8_t chunk = (uint8_t)((count - done > 64) ? 64 : (count - done));
        if (ide_write_sectors((uint8_t)prim_id, offset + (uint32_t)done,
                              chunk, (const uint8_t *)buf + done * 512u) != 0)
            return -1;
        done += chunk;
    }
    return (int)(count * 512u);
}

/* =========================================================================
 * Public sector API: try DMA, then PIO
 * ========================================================================= */

int ide_read_sectors(int disk_id, uint32_t lba, uint8_t count, void *buffer)
{
    if (disk_id < 0 || disk_id >= IDE_MAX_DISKS || !ide_disks[disk_id].exists)
        return -1;
    if (count == 0)
        count = 1;
    ide_disk_t *disk = &ide_disks[disk_id];

    if (disk->bmide_base && ide_dma_buf) {
        if (ide_dma_transfer(disk, lba, count, buffer, 0) == 0)
            return 0;
        printk("[IDE] DMA read failed on disk %d; falling back to PIO\n",
               disk_id);
    }
    if (ide_pio_read(disk, lba, count, buffer) == 0)
        return 0;
    return -1;
}

int ide_write_sectors(int disk_id, uint32_t lba, uint8_t count,
                      const void *buffer)
{
    if (disk_id < 0 || disk_id >= IDE_MAX_DISKS || !ide_disks[disk_id].exists)
        return -1;
    if (count == 0)
        count = 1;
    ide_disk_t *disk = &ide_disks[disk_id];

    if (disk->bmide_base && ide_dma_buf) {
        if (ide_dma_transfer(disk, lba, count, (void *)buffer, 1) == 0)
            return 0;
        printk("[IDE] DMA write failed on disk %d; falling back to PIO\n",
               disk_id);
    }
    if (ide_pio_write(disk, lba, count, buffer) == 0)
        return 0;
    return -1;
}

/* =========================================================================
 * Informational helpers
 * ========================================================================= */

void ide_print_disks(void)
{
    static const char *position[] = {
        "Primary Master", "Primary Slave",
        "Secondary Master", "Secondary Slave"
    };

    for (int i = 0; i < IDE_MAX_DISKS; i++) {
        if (ide_disks[i].exists) {
            uint32_t size_mb = ide_disks[i].sectors / 2048;
            printk("[IDE] Disk %d (%s): %s, %u MB (%u sectors)%s\n",
                   i, position[i], ide_disks[i].model,
                   size_mb, ide_disks[i].sectors,
                   ide_disks[i].lba48 ? " LBA48" : "");
        }
        if (ide_atapi[i].exists) {
            printk("[IDE] ATAPI %d (%s): %s, %u sectors of 2048 B\n",
                   i, position[i], ide_atapi[i].model,
                   ide_atapi[i].sectors);
        }
    }
}

/* =========================================================================
 * Channel detection / PCI IDE controller
 * ========================================================================= */

static void ide_detect_channel(uint16_t base_port, uint16_t ctrl_port,
                               uint16_t bmide_base, uint8_t channel,
                               const char *name)
{
    printk("[IDE] Scanning %s channel (base=0x%03x, ctrl=0x%03x, bm=0x%03x)...\n",
           name, base_port, ctrl_port, bmide_base);

    for (int drive = 0; drive < 2; drive++) {
        int atapi_slot = (int)channel * 2 + drive;
        ide_atapi_t *atapi = (atapi_slot < IDE_MAX_DISKS)
                             ? &ide_atapi[atapi_slot] : NULL;
        ide_disk_t *disk = (g_disk_index < IDE_MAX_DISKS)
                           ? &ide_disks[g_disk_index] : NULL;
        int r = ide_detect_device(base_port, ctrl_port, (uint8_t)drive,
                                  channel, bmide_base, disk, atapi);
        if (r == 1 && disk) {
            printk("[IDE]   %s: %s\n", drive == 0 ? "Master" : "Slave",
                   disk->model);
            g_disk_index++;
        } else if (r == 2 && atapi) {
            if (ide_atapi_read_capacity(atapi) != 0) {
                printk("[IDE]   %s: ATAPI %s (capacity probe failed)\n",
                       drive == 0 ? "Master" : "Slave", atapi->model);
                atapi->exists = false;
            } else {
                printk("[IDE]   %s: ATAPI %s, %u x 2048 B\n",
                       drive == 0 ? "Master" : "Slave", atapi->model,
                       atapi->sectors);
            }
        }
    }
}

static void ide_pci_callback(pci_device_t *pci_dev)
{
    g_pci_ide_found = 1;
    printk("[IDE] Found PCI IDE controller: %04x:%04x (prog_if=0x%02x)\n",
           pci_dev->vendor_id, pci_dev->device_id, pci_dev->prog_if);
    pci_enable_device(pci_dev->bus, pci_dev->slot, pci_dev->func,
                      PCI_COMMAND_IO | PCI_COMMAND_MASTER);

    uint16_t primary_cmd = 0, primary_ctrl = 0;
    uint16_t secondary_cmd = 0, secondary_ctrl = 0;
    uint16_t bmide = 0;

    if (pci_dev->prog_if & PCI_IDE_PRIMARY_NATIVE) {
        if (pci_dev->bar[0] & PCI_BAR_IO)
            primary_cmd = pci_dev->bar[0] & 0xFFFC;
        if (pci_dev->bar[1] & PCI_BAR_IO)
            primary_ctrl = pci_dev->bar[1] & 0xFFFC;
    } else {
        primary_cmd = IDE_PRIMARY_BASE;
        primary_ctrl = IDE_PRIMARY_CTRL;
    }
    if (pci_dev->prog_if & PCI_IDE_SECONDARY_NATIVE) {
        if (pci_dev->bar[2] & PCI_BAR_IO)
            secondary_cmd = pci_dev->bar[2] & 0xFFFC;
        if (pci_dev->bar[3] & PCI_BAR_IO)
            secondary_ctrl = pci_dev->bar[3] & 0xFFFC;
    } else {
        secondary_cmd = IDE_SECONDARY_BASE;
        secondary_ctrl = IDE_SECONDARY_CTRL;
    }
    if (pci_dev->bar[4] & PCI_BAR_IO)
        bmide = pci_dev->bar[4] & 0xFFFC;

    printk("[IDE]   Primary:   base=0x%03x, ctrl=0x%03x %s\n",
           primary_cmd, primary_ctrl,
           (pci_dev->prog_if & PCI_IDE_PRIMARY_NATIVE) ? "(native)" : "(legacy)");
    printk("[IDE]   Secondary: base=0x%03x, ctrl=0x%03x %s\n",
           secondary_cmd, secondary_ctrl,
           (pci_dev->prog_if & PCI_IDE_SECONDARY_NATIVE) ? "(native)" : "(legacy)");
    printk("[IDE]   Bus master: base=0x%03x\n", bmide);

    if (primary_cmd && primary_ctrl)
        ide_detect_channel(primary_cmd, primary_ctrl, bmide, 0, "Primary");
    if (secondary_cmd && secondary_ctrl)
        ide_detect_channel(secondary_cmd, secondary_ctrl,
                           bmide ? (uint16_t)(bmide + 8) : 0, 1, "Secondary");
}

/* =========================================================================
 * Initialisation
 * ========================================================================= */

void ide_init(void)
{
    printk("[IDE] Initializing IDE driver...\n");
    g_disk_index = 0;
    g_pci_ide_found = 0;
    g_cd_atapi_idx = -1;
    memset(ide_disks, 0, sizeof(ide_disks));
    memset(ide_atapi, 0, sizeof(ide_atapi));

    if (!ide_dma_buf) {
        ide_dma_buf = (uint8_t *)page_alloc(32768);
        if (!ide_dma_buf)
            printk("[IDE] warning: no DMA staging buffer, using PIO only\n");
    }

    printk("[IDE] Scanning PCI bus for IDE controllers...\n");
    pci_scan_devices(PCI_CLASS_STORAGE, PCI_SUBCLASS_IDE, ide_pci_callback);

    if (!g_pci_ide_found) {
        printk("[IDE] No PCI IDE found, trying legacy ports...\n");
        ide_detect_channel(IDE_PRIMARY_BASE, IDE_PRIMARY_CTRL, 0, 0, "Primary");
        ide_detect_channel(IDE_SECONDARY_BASE, IDE_SECONDARY_CTRL, 0, 1,
                           "Secondary");
    }

    printk("[IDE] Found %d disk(s)\n", g_disk_index);

    static const char *names[] = { "hda", "hdb", "hdc", "hdd" };
    block_ops_t ops = { .read = ide_block_read, .write = ide_block_write,
                        .ioctl = NULL, .mmap = NULL };
    for (int i = 0; i < g_disk_index && i < IDE_MAX_DISKS; i++) {
        if (!ide_disks[i].exists)
            continue;
        uint32_t size_mb = ide_disks[i].sectors / 2048;
        printk("[IDE] %s: %s, %u MB (%u sectors), %s\n",
               names[i], ide_disks[i].model, size_mb, ide_disks[i].sectors,
               ide_disks[i].bmide_base ? "DMA+fallback" : "PIO");
        if (register_block_device(i, &ops) == 0)
            printk("[IDE] Registered %s as block device %d\n", names[i], i);
        else
            printk("[IDE] Failed to register %s\n", names[i]);
        devfs_register_device(names[i], DT_BLKDEV, i, 0);
        mbr_register_disk(names[i], 0, i, ide_disks[i].sectors,
                          ide_read_sectors, ide_write_sectors);
    }

    for (int i = 0; i < IDE_MAX_DISKS; i++) {
        if (!ide_atapi[i].exists)
            continue;
        if (g_cd_atapi_idx < 0) {
            g_cd_atapi_idx = i;
            block_ops_t cdops = { .read = cd_block_read, .write = NULL,
                                  .ioctl = NULL, .mmap = NULL };
            if (register_block_device(16, &cdops) == 0) {
                printk("[IDE] Registered cd0 (ATAPI %d) as block device 16, "
                       "%u sectors\n", i, ide_atapi[i].sectors);
                devfs_register_device("cd0", DT_BLKDEV, 16, 0);
            } else {
                printk("[IDE] Failed to register cd0\n");
            }
        }
    }

    ide_print_disks();
}
