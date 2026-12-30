#include "driver/block/part_mbr.h"
#include "driver/block/part_gpt.h"
#include "driver/driver.h"
#include "fs/fs.h"
#include "fs/devfs.h"
#include "mm/slab.h"
#include "lib/printk.h"
#include "lib/string.h"
#include <stddef.h>
#include <stdint.h>

/* =========================================================================
 * MBR / EBR Partition Support
 *
 * One partition block device is registered per disk (prim_id =
 * base_prim + 4 + disk_idx).  Its scnd_id selects the partition:
 * primary 1-4 and logical partitions numbered from 5 up the EBR chain.
 * Partition metadata is a dynamically allocated linked list per disk.
 * ========================================================================= */

#define MBR_MAX_LOGICAL 128

typedef struct mbr_part_node {
    partition_info_t info;
    struct mbr_part_node *next;
} mbr_part_node_t;

static mbr_part_node_t *partitions[MBR_MAX_DISKS];

/* =========================================================================
 * Registered Disk Table
 * ========================================================================= */

typedef struct {
    bool         present;
    char         name[8];       /* "hda", "sda", ... */
    int          base_prim;     /* first prim_id of the disk family */
    int          disk_idx;      /* index within the family */
    uint32_t     sectors;       /* total sectors on the disk (0 = unknown) */
    disk_read_fn read;
    disk_write_fn write;
} mbr_disk_t;

static mbr_disk_t mbr_disks[MBR_MAX_DISKS];
static int mbr_disk_count = 0;

void mbr_register_disk(const char *name, int base_prim, int disk_idx,
                       uint32_t sectors, disk_read_fn read,
                       disk_write_fn write)
{
    mbr_disk_t *d;

    if (mbr_disk_count >= MBR_MAX_DISKS || !read || !write)
        return;

    d = &mbr_disks[mbr_disk_count];
    memset(d, 0, sizeof(*d));
    d->present = true;
    strncpy(d->name, name, sizeof(d->name) - 1);
    d->base_prim = base_prim;
    d->disk_idx = disk_idx;
    d->sectors = sectors;
    d->read = read;
    d->write = write;
    mbr_disk_count++;
}

/* =========================================================================
 * Partition list helpers
 * ========================================================================= */

static mbr_part_node_t *mbr_find_part(int disk_index, int partition_num)
{
    if (disk_index < 0 || disk_index >= MBR_MAX_DISKS ||
        partition_num < 1 || partition_num > 255)
        return NULL;
    for (mbr_part_node_t *p = partitions[disk_index]; p; p = p->next) {
        if (p->info.partition_num == partition_num)
            return p;
    }
    return NULL;
}

static int mbr_add_partition(int disk_index, const partition_info_t *info)
{
    mbr_part_node_t *node;

    if (disk_index < 0 || disk_index >= MBR_MAX_DISKS || !info)
        return -1;
    node = (mbr_part_node_t *)kalloc(sizeof(*node));
    if (!node)
        return -1;
    memset(node, 0, sizeof(*node));
    node->info = *info;

    /* Append so scnd_id order matches discovery order. */
    if (!partitions[disk_index]) {
        partitions[disk_index] = node;
    } else {
        mbr_part_node_t *tail = partitions[disk_index];
        while (tail->next)
            tail = tail->next;
        tail->next = node;
    }
    return 0;
}

static void mbr_free_disk_partitions(int disk_index)
{
    mbr_part_node_t *p = partitions[disk_index];

    partitions[disk_index] = NULL;
    while (p) {
        mbr_part_node_t *next = p->next;
        kfree(p);
        p = next;
    }
}

static bool mbr_is_extended_type(uint8_t type)
{
    return type == PART_TYPE_EXTENDED ||
           type == PART_TYPE_EXTENDED_LBA ||
           type == PART_TYPE_LINUX_EXTENDED;
}

/*
 * Walk the EBR chain rooted at ext_base.  Standard MBR conventions:
 *   - entry[0] describes a logical partition relative to the current EBR
 *   - entry[1] points to the next EBR relative to the extended base
 *
 * Safety (malicious/looping tables):
 *   - the extended container has a size (ext_sectors); every EBR and logical
 *     extent must fit inside it and inside the disk;
 *   - chain links must be strictly forward (next > current), are checked
 *     against a visited list, and the chain is capped at MBR_MAX_LOGICAL;
 *   - a self-loop, back-link or link to an already visited EBR terminates
 *     the chain (the partitions found before the loop are kept);
 *   - logical entries with zero/overflowing extents or overlapping an
 *     earlier logical partition are ignored.
 */
static int mbr_scan_extended(mbr_disk_t *d, int disk_index,
                             uint32_t ext_base, uint32_t ext_sectors,
                             int *next_logical)
{
    uint32_t ebr_lba = ext_base;
    uint32_t visited[MBR_MAX_LOGICAL];
    int nvisited = 0;
    int found = 0;

    if (ext_sectors == 0 || ext_base >= d->sectors)
        return 0;
    if (ext_sectors > d->sectors - ext_base)
        ext_sectors = d->sectors - ext_base;

    for (int depth = 0; depth < MBR_MAX_LOGICAL; depth++) {
        uint8_t ebr_buffer[512];
        mbr_t *ebr = (mbr_t *)ebr_buffer;
        mbr_partition_entry_t *entry, *next;
        partition_info_t info;

        if (*next_logical > 255)
            break;
        if (ebr_lba < ext_base ||
            ebr_lba - ext_base >= ext_sectors)
            break;
        /* Visit check: if this EBR was already seen we have a loop. */
        for (int v = 0; v < nvisited; v++) {
            if (visited[v] == ebr_lba)
                return found;
        }
        visited[nvisited++] = ebr_lba;

        if (d->read(d->disk_idx, ebr_lba, 1, ebr_buffer) != 0)
            break;
        if (ebr->signature != MBR_SIGNATURE)
            break;

        entry = &ebr->partitions[0];
        if (entry->type != PART_TYPE_EMPTY && entry->lba_count > 0) {
            uint32_t rel = entry->lba_start;
            int ok = 1;
            if (rel >= ext_sectors || entry->lba_count > ext_sectors - rel)
                ok = 0;
            if (rel < ext_sectors) {
                uint32_t start = ext_base + rel;
                if (start < ext_base || start >= d->sectors ||
                    entry->lba_count > d->sectors - start)
                    ok = 0;
                if (ok) {
                    /* Reject logical partitions overlapping the EBR sector
                     * itself or an already discovered logical partition. */
                    if (start <= ebr_lba && ebr_lba < start + entry->lba_count)
                        ok = 0;
                    for (mbr_part_node_t *q = partitions[disk_index]; q; q = q->next) {
                        if (!q->info.valid || mbr_is_extended_type(q->info.type))
                            continue;
                        if (start < q->info.lba_start + q->info.lba_count &&
                            q->info.lba_start < start + entry->lba_count &&
                            q->info.lba_count > 0)
                            ok = 0;
                    }
                }
                if (ok) {
                    memset(&info, 0, sizeof(info));
                    info.valid = true;
                    info.disk_id = (uint8_t)disk_index;
                    info.partition_num = (uint8_t)(*next_logical);
                    info.type = entry->type;
                    info.bootable = (entry->status == 0x80);
                    info.lba_start = start;
                    info.lba_count = entry->lba_count;
                    if (mbr_add_partition(disk_index, &info) == 0) {
                        (*next_logical)++;
                        found++;
                    }
                }
            }
        }

        next = &ebr->partitions[1];
        if (next->lba_start == 0 || next->lba_count == 0)
            break;
        {
            /* The next EBR must be strictly forward relative to the extended
             * base and inside the container: reject back-links and loops. */
            if (next->type != PART_TYPE_EXTENDED &&
                next->type != PART_TYPE_EXTENDED_LBA &&
                next->type != PART_TYPE_LINUX_EXTENDED)
                break;
            if (next->lba_start >= ext_sectors)
                break;
            uint32_t next_lba = ext_base + next->lba_start;
            if (next_lba <= ebr_lba)
                break;                  /* backward/self link: loop guard */
            ebr_lba = next_lba;
        }
    }
    return found;
}

/* =========================================================================
 * MBR parsing
 * ========================================================================= */

/* GPT callback adapter: add a GPT partition to the per-disk list. */
static int mbr_gpt_add(void *ctx, const gpt_partition_t *gp)
{
    int disk_index = *(int *)ctx;
    partition_info_t info;

    memset(&info, 0, sizeof(info));
    info.valid = true;
    info.disk_id = (uint8_t)disk_index;
    info.partition_num = gp->partition_num;
    info.type = gp->type;
    info.bootable = gp->bootable;
    info.lba_start = gp->lba_start;
    info.lba_count = gp->lba_count;
    return mbr_add_partition(disk_index, &info);
}

/* Read callback bridge for gpt_parse: the GPT parser passes the disk index
 * from mbr_disks[]; use that entry's raw read function. */
static int gpt_read_bridge(uint32_t disk_idx, uint32_t lba, uint8_t count,
                           void *buffer)
{
    if (disk_idx >= (uint32_t)mbr_disk_count)
        return -1;
    return mbr_disks[disk_idx].read(mbr_disks[disk_idx].disk_idx,
                                    lba, count, buffer);
}

static int mbr_parse_disk(int disk_index)
{
    uint8_t mbr_buffer[512];
    mbr_t *mbr = (mbr_t *)mbr_buffer;
    mbr_disk_t *d = &mbr_disks[disk_index];
    int partition_count = 0;
    int next_logical = 5;

    if (d->read(d->disk_idx, 0, 1, mbr_buffer) != 0) {
        printk("[MBR] Failed to read MBR from %s\n", d->name);
        return 0;
    }
    if (mbr->signature != MBR_SIGNATURE) {
        printk("[MBR] Invalid MBR signature on %s (0x%04x)\n",
               d->name, mbr->signature);
        return 0;
    }

    /* Protective MBR (type 0xEE) -> try GPT. */
    {
        int is_protective = 0;
        for (int i = 0; i < MBR_PARTITION_COUNT; i++) {
            if (mbr->partitions[i].type == 0xEE) {
                is_protective = 1;
                break;
            }
        }
        if (is_protective) {
            int gpt_count = gpt_parse((uint32_t)disk_index, d->sectors,
                                      gpt_read_bridge, mbr_gpt_add,
                                      &disk_index);
            if (gpt_count >= 0) {
                printk("[GPT] %s: %d partition%s parsed\n",
                       d->name, gpt_count, gpt_count != 1 ? "s" : "");
                return gpt_count;
            }
            printk("[GPT] %s: invalid GPT header/entries, trying MBR entries\n",
                   d->name);
        }
    }

    for (int i = 0; i < MBR_PARTITION_COUNT; i++) {
        mbr_partition_entry_t *entry = &mbr->partitions[i];
        partition_info_t info;

        if (entry->type == PART_TYPE_EMPTY || entry->lba_count == 0)
            continue;

        /* Bounds: the extent must lie inside the disk. */
        if (entry->lba_start >= d->sectors ||
            entry->lba_count > d->sectors - entry->lba_start)
            continue;
        memset(&info, 0, sizeof(info));
        info.valid = true;
        info.disk_id = (uint8_t)disk_index;
        info.partition_num = (uint8_t)(i + 1);
        info.type = entry->type;
        info.bootable = (entry->status == 0x80);
        info.lba_start = entry->lba_start;
        info.lba_count = entry->lba_count;
        if (mbr_add_partition(disk_index, &info) == 0)
            partition_count++;

        if (mbr_is_extended_type(entry->type))
            partition_count += mbr_scan_extended(d, disk_index,
                                                 entry->lba_start,
                                                 entry->lba_count,
                                                 &next_logical);
    }
    return partition_count;
}

static const char *mbr_get_type_name(uint8_t type)
{
    switch (type) {
        case PART_TYPE_EMPTY:           return "Empty";
        case PART_TYPE_FAT16_LBA:       return "FAT16-LBA";
        case PART_TYPE_FAT32_LBA:       return "FAT32-LBA";
        case PART_TYPE_BOOTFS:          return "Scepter boot";
        case PART_TYPE_NTFS:            return "NTFS";
        case PART_TYPE_MINIX:           return "Minix";
        case PART_TYPE_LINUX:           return "Linux";
        case PART_TYPE_LINUX_SWAP:      return "Linux Swap";
        case PART_TYPE_EXTENDED:        return "Extended";
        case PART_TYPE_EXTENDED_LBA:    return "Extended-LBA";
        case PART_TYPE_LINUX_EXTENDED:  return "Linux Extended";
        default:                        return "Unknown";
    }
}

/* =========================================================================
 * Block Device Callbacks for Partitions
 * ========================================================================= */

static int mbr_find_partition_disk(int prim_id)
{
    for (int i = 0; i < mbr_disk_count; i++) {
        if (mbr_disks[i].base_prim + 4 + mbr_disks[i].disk_idx == prim_id)
            return i;
    }
    return -1;
}

static int part_block_read(int prim_id, int scnd_id, void *buf,
                           uint32_t offset, size_t count)
{
    int d_idx = mbr_find_partition_disk(prim_id);
    mbr_part_node_t *node;

    if (d_idx < 0)
        return -1;
    node = mbr_find_part(d_idx, scnd_id);
    if (!node || !node->info.valid)
        return -1;
    if (offset >= node->info.lba_count ||
        count > (size_t)(node->info.lba_count - offset))
        return -1;

    return bread(mbr_disks[d_idx].base_prim + mbr_disks[d_idx].disk_idx, 0,
                 buf, node->info.lba_start + offset, count);
}

static int part_block_write(int prim_id, int scnd_id, const void *buf,
                            uint32_t offset, size_t count)
{
    int d_idx = mbr_find_partition_disk(prim_id);
    mbr_part_node_t *node;

    if (d_idx < 0)
        return -1;
    node = mbr_find_part(d_idx, scnd_id);
    if (!node || !node->info.valid)
        return -1;
    if (offset >= node->info.lba_count ||
        count > (size_t)(node->info.lba_count - offset))
        return -1;

    return bwrite(mbr_disks[d_idx].base_prim + mbr_disks[d_idx].disk_idx, 0,
                  buf, node->info.lba_start + offset, count);
}

/* =========================================================================
 * Public API
 * ========================================================================= */

static void mbr_make_node_name(const char *disk, int part_num,
                               char *out, size_t out_size)
{
    size_t n = 0;
    char digits[4];
    int d = 0;

    while (disk[n] && n + 4 < out_size) {
        out[n] = disk[n];
        n++;
    }
    if (part_num <= 0)
        part_num = 1;
    while (part_num > 0 && d < 3) {
        digits[d++] = (char)('0' + (part_num % 10));
        part_num /= 10;
    }
    while (d > 0 && n + 1 < out_size)
        out[n++] = digits[--d];
    out[n] = '\0';
}

int mbr_partition_numbers_for_prim(int prim_id, int *nums, int max)
{
    int d_idx = mbr_find_partition_disk(prim_id);
    int n = 0;

    if (d_idx < 0 || !nums || max <= 0)
        return 0;
    for (mbr_part_node_t *p = partitions[d_idx]; p && n < max; p = p->next) {
        if (p->info.valid)
            nums[n++] = p->info.partition_num;
    }
    return n;
}

/* Re-probe all registered disks: drop old partition lists/devfs nodes and
 * parse the current on-disk partition tables (MBR/EBR or GPT).  Returns the
 * total number of partitions discovered. */
int mbr_reprobe(void)
{
    block_ops_t part_ops = {
        .read = part_block_read,
        .write = part_block_write,
        .ioctl = NULL
    };
    int total = 0;

    for (int d_idx = 0; d_idx < mbr_disk_count; d_idx++) {
        mbr_disk_t *d = &mbr_disks[d_idx];
        int prim_id = d->base_prim + 4 + d->disk_idx;

        /* Remove devfs nodes of the partitions that existed before. */
        for (mbr_part_node_t *p = partitions[d_idx]; p; p = p->next) {
            if (!p->info.valid)
                continue;
            char node[16];
            mbr_make_node_name(d->name, p->info.partition_num, node,
                               sizeof(node));
            devfs_unregister_device(node);
        }
        mbr_free_disk_partitions(d_idx);

        int count = mbr_parse_disk(d_idx);
        if (count > 0) {
            if (!block_device_present(prim_id))
                (void)register_block_device(prim_id, &part_ops);
            for (mbr_part_node_t *p = partitions[d_idx]; p; p = p->next) {
                if (!p->info.valid)
                    continue;
                char node[16];
                mbr_make_node_name(d->name, p->info.partition_num, node,
                                   sizeof(node));
                devfs_register_device(node, DT_BLKDEV, prim_id,
                                      p->info.partition_num);
            }
            printk("[PART] %s: %d partition%s re-probed\n", d->name, count,
                   count != 1 ? "s" : "");
            total += count;
        }
    }
    return total;
}

void mbr_init(void)
{
    printk("[MBR] Scanning partition tables...\n");

    block_ops_t part_ops = {
        .read = part_block_read,
        .write = part_block_write,
        .ioctl = NULL
    };
    int total_partitions = 0;

    for (int disk = 0; disk < MBR_MAX_DISKS; disk++)
        mbr_free_disk_partitions(disk);

    for (int d_idx = 0; d_idx < mbr_disk_count; d_idx++) {
        mbr_disk_t *d = &mbr_disks[d_idx];
        int part_count = mbr_parse_disk(d_idx);

        if (part_count > 0) {
            int prim_id = d->base_prim + 4 + d->disk_idx;

            if (register_block_device(prim_id, &part_ops) == 0) {
                printk("[MBR] Registered %sX (all partitions) as block device %d\n",
                       d->name, prim_id);
            }

            for (mbr_part_node_t *p = partitions[d_idx]; p; p = p->next) {
                if (!p->info.valid)
                    continue;
                char node[16];
                mbr_make_node_name(d->name, p->info.partition_num,
                                   node, sizeof(node));
                devfs_register_device(node, DT_BLKDEV, prim_id,
                                      p->info.partition_num);
            }

            printk("[MBR] Found %d partition%s on %s\n",
                   part_count, part_count > 1 ? "s" : "", d->name);
            total_partitions += part_count;
        } else {
            printk("[MBR] No valid partitions on %s\n", d->name);
        }
    }

    printk("[MBR] Total: %d partition%s\n",
           total_partitions, total_partitions != 1 ? "s" : "");
}

void mbr_print_partitions(void)
{
    printk("\n=== Partition Table ===\n");

    for (int d_idx = 0; d_idx < mbr_disk_count; d_idx++) {
        mbr_disk_t *d = &mbr_disks[d_idx];
        mbr_part_node_t *p = partitions[d_idx];

        if (!p)
            continue;
        printk("\n%s:\n", d->name);
        for (; p; p = p->next) {
            partition_info_t *part = &p->info;
            if (!part->valid)
                continue;
            uint32_t size_mb = part->lba_count / 2048;
            printk("  %s%d: %s%s, Start: %u, Size: %u MB (%u sectors)\n",
                   d->name, part->partition_num,
                   part->bootable ? "[BOOT] " : "",
                   mbr_get_type_name(part->type),
                   part->lba_start, size_mb, part->lba_count);
        }
    }
    printk("\n");
}

const partition_info_t *mbr_get_partition_info(int disk_id, int partition_num)
{
    mbr_part_node_t *p = mbr_find_part(disk_id, partition_num);
    if (!p || !p->info.valid)
        return NULL;
    return &p->info;
}

int mbr_read_partition(uint8_t disk_id, uint8_t partition_num,
                       uint32_t sector_offset, uint8_t count, void *buffer)
{
    mbr_part_node_t *node = mbr_find_part(disk_id, partition_num);
    partition_info_t *part;

    if (!node || !node->info.valid)
        return -1;
    part = &node->info;
    if (sector_offset >= part->lba_count) {
        printk("[MBR] ERROR: sector_offset %u >= partition size %u\n",
               sector_offset, part->lba_count);
        return -1;
    }
    if (count > part->lba_count - sector_offset) {
        printk("[MBR] ERROR: read would exceed partition bounds "
               "(offset=%u, count=%u, partition_size=%u)\n",
               sector_offset, count, part->lba_count);
        return -1;
    }
    return mbr_disks[disk_id].read(mbr_disks[disk_id].disk_idx,
                                   part->lba_start + sector_offset,
                                   count, buffer);
}

int mbr_write_partition(uint8_t disk_id, uint8_t partition_num,
                        uint32_t sector_offset, uint8_t count,
                        const void *buffer)
{
    mbr_part_node_t *node = mbr_find_part(disk_id, partition_num);
    partition_info_t *part;

    if (!node || !node->info.valid)
        return -1;
    part = &node->info;
    if (sector_offset >= part->lba_count) {
        printk("[MBR] ERROR: sector_offset %u >= partition size %u\n",
               sector_offset, part->lba_count);
        return -1;
    }
    if (count > part->lba_count - sector_offset) {
        printk("[MBR] ERROR: write would exceed partition bounds "
               "(offset=%u, count=%u, partition_size=%u)\n",
               sector_offset, count, part->lba_count);
        return -1;
    }
    return mbr_disks[disk_id].write(mbr_disks[disk_id].disk_idx,
                                    part->lba_start + sector_offset,
                                    count, buffer);
}
