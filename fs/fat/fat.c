/* ============================================================================
 * FAT12/FAT16/FAT32 Filesystem Driver - Read-only VFS Integration
 *
 * The driver reads the BPB, walks the on-disk FAT for cluster chains, and
 * exposes files/directories through the Scepter VFS.  It never writes to the
 * volume: all block I/O goes through bread().
 * ============================================================================ */

#include "fs/fat.h"
#include "fs/fs.h"
#include "driver/block/block.h"
#include "mm/slab.h"
#include "lib/printk.h"
#include "lib/string.h"
#include "errno.h"

/* ============================================================================
 * On-disk constants
 * ============================================================================ */

#define FAT_SECTOR_SIZE   512
#define FAT_DENTRY_SIZE   32
#define FAT_MAX_NAME      255

#define FAT_ATTR_READ_ONLY 0x01
#define FAT_ATTR_HIDDEN    0x02
#define FAT_ATTR_SYSTEM    0x04
#define FAT_ATTR_VOLUME_ID 0x08
#define FAT_ATTR_DIRECTORY 0x10
#define FAT_ATTR_ARCHIVE   0x20
#define FAT_ATTR_LFN       0x0F   /* READ_ONLY | HIDDEN | SYSTEM | VOLUME_ID */

#define FAT_DIRENT_END     0x00
#define FAT_DIRENT_DELETED 0xE5

/* FAT32 cluster numbers are 28 bits; the last valid data cluster number is
 * 0x0FFFFFF5, so the largest possible data-cluster count is one less. */
#define FAT_MAX_CLUSTER_COUNT 0x0FFFFFF4u

/* Maximum number of directory levels we will track while resolving a path.
 * MAX_PATH_LEN (256) limits a path to at most 128 one-character components. */
#define FAT_MAX_PATH_DEPTH 128

/* ============================================================================
 * In-memory structures
 * ============================================================================ */

typedef struct fat_fs {
    int      device_id;
    int      partition_id;

    uint32_t bytes_per_sector;  /* always FAT_SECTOR_SIZE */
    uint32_t sectors_per_cluster;
    uint32_t cluster_size;      /* bytes per cluster */
    uint32_t reserved_sectors;
    uint32_t fat_count;
    uint32_t fat_sectors;       /* sectors per FAT */
    uint32_t root_entry_count;  /* FAT12/16: number of fixed root entries */
    uint32_t root_dir_sectors;  /* sectors occupied by the fixed root dir */
    uint32_t root_dir_start_sector;
    uint32_t root_cluster;      /* FAT32 root cluster, 0 for FAT12/16 */
    uint32_t total_sectors;
    uint32_t first_data_sector;
    uint32_t cluster_count;
    uint32_t fat_type;          /* 12, 16 or 32 */
    uint32_t volume_id;         /* 32-bit volume serial from the boot sector */
    uint32_t free_clusters;     /* counted once at mount time */
    char     label[64];         /* trimmed boot-sector volume label */
} fat_fs_t;

typedef struct fat_dirent {
    char     name[FAT_MAX_NAME + 1];
    uint8_t  attr;
    uint32_t first_cluster;
    uint32_t size;
} fat_dirent_t;

/* Directory iterator.  A cluster value of 0 denotes the fixed root directory
 * of a FAT12/FAT16 volume.  All other directories are cluster chains. */
typedef struct fat_dir_iter {
    fat_fs_t *fs;
    uint32_t  start_cluster;
    uint32_t  cluster;
    uint32_t  offset;           /* byte offset inside the current cluster */
    uint32_t  fixed_size;       /* bytes in the fixed root directory */
    uint32_t  clusters_walked;  /* cycle/runaway guard */
    uint64_t  pos;              /* logical byte position in the directory */
    int       eof;

    /* VFAT long-file-name assembly state. */
    int       lfn_active;
    int       lfn_done;
    int       lfn_expected;
    uint8_t   lfn_checksum;
    uint16_t  lfn_buf[260];     /* 20 LFN entries * 13 UTF-16 characters */
} fat_dir_iter_t;

typedef struct fat_file_info {
    fat_fs_t      *fs;
    uint32_t       first_cluster;
    uint32_t       size;
    uint8_t        attr;
    int            is_dir;
    int64_t        offset;
    uint32_t       flags;
    char           path[MAX_PATH_LEN + 2];  /* root-relative path for getpath */
    fat_dir_iter_t dir;
} fat_file_info_t;

/* ============================================================================
 * Small helpers
 * ============================================================================ */

static uint16_t fat_get_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t fat_get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* Copy an 11-byte FAT label into out, removing leading/trailing spaces and
 * stopping at the first NUL or at raw_len. */
static void fat_trim_label(char *out, size_t out_size,
                           const uint8_t *raw, uint32_t raw_len)
{
    uint32_t end = 0;
    uint32_t start = 0;

    if (out_size == 0)
        return;

    while (end < raw_len && raw[end] != 0)
        end++;
    while (end > 0 && raw[end - 1] == ' ')
        end--;
    while (start < end && raw[start] == ' ')
        start++;

    size_t n = (size_t)(end - start);
    if (n > out_size - 1)
        n = out_size - 1;
    memcpy(out, raw + start, n);
    out[n] = '\0';
}

/* ASCII case-insensitive string equality.  Non-ASCII bytes compare exactly,
 * which is sufficient for the 8.3 names and for UTF-8 long names produced by
 * the LFN converter. */
static int fat_ci_equal(const char *a, const char *b)
{
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;

        if (ca >= 'A' && ca <= 'Z')
            ca = (unsigned char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z')
            cb = (unsigned char)(cb - 'A' + 'a');
        if (ca != cb)
            return 0;
    }
    return *a == '\0' && *b == '\0';
}

/* Format the 32-bit FAT volume serial as the canonical "XXXX-XXXX". */
static void fat_format_serial(uint32_t serial, char *out)
{
    static const char hex[] = "0123456789ABCDEF";
    uint16_t hi = (uint16_t)(serial >> 16);
    uint16_t lo = (uint16_t)(serial & 0xFFFF);

    out[0] = hex[(hi >> 12) & 0x0F];
    out[1] = hex[(hi >> 8) & 0x0F];
    out[2] = hex[(hi >> 4) & 0x0F];
    out[3] = hex[hi & 0x0F];
    out[4] = '-';
    out[5] = hex[(lo >> 12) & 0x0F];
    out[6] = hex[(lo >> 8) & 0x0F];
    out[7] = hex[(lo >> 4) & 0x0F];
    out[8] = hex[lo & 0x0F];
    out[9] = '\0';
}

/* ============================================================================
 * Block and FAT access
 * ============================================================================ */

static int fat_read_sector_raw(int dev_id, int part_id, uint32_t sector,
                               uint8_t *buf)
{
    if (bread(dev_id, part_id, buf, sector, 1) < 0)
        return -1;
    return 0;
}

static int fat_read_sector(fat_fs_t *fs, uint32_t sector, uint8_t *buf)
{
    if (sector >= fs->total_sectors)
        return -1;
    return fat_read_sector_raw(fs->device_id, fs->partition_id, sector, buf);
}

static int fat_cluster_valid(const fat_fs_t *fs, uint32_t cluster)
{
    return cluster >= 2 && cluster <= fs->cluster_count + 1;
}

/* Convert a data-cluster number to its first sector. */
static int fat_cluster_to_sector(const fat_fs_t *fs, uint32_t cluster,
                                 uint32_t *sector_out)
{
    if (!fat_cluster_valid(fs, cluster))
        return -1;

    uint64_t s = (uint64_t)fs->first_data_sector +
                 (uint64_t)(cluster - 2) * fs->sectors_per_cluster;
    if (s + fs->sectors_per_cluster > fs->total_sectors)
        return -1;
    *sector_out = (uint32_t)s;
    return 0;
}

/* Read len bytes starting at byte_offset inside the FAT area.  A FAT12 entry
 * may straddle a sector boundary, so this loops over sectors instead of
 * assuming both bytes are in the same sector. */
static int fat_read_fat_bytes(fat_fs_t *fs, uint32_t byte_offset,
                              uint8_t *out, uint32_t len)
{
    uint64_t fat_bytes = (uint64_t)fs->fat_sectors * FAT_SECTOR_SIZE;
    uint32_t sector;
    uint32_t off;
    uint8_t  buf[FAT_SECTOR_SIZE];

    if ((uint64_t)byte_offset + len > fat_bytes)
        return -1;

    sector = fs->reserved_sectors + byte_offset / FAT_SECTOR_SIZE;
    off    = byte_offset % FAT_SECTOR_SIZE;

    while (len > 0) {
        uint32_t chunk = FAT_SECTOR_SIZE - off;

        if (fat_read_sector(fs, sector, buf) < 0)
            return -1;
        if (chunk > len)
            chunk = len;
        memcpy(out, buf + off, chunk);
        out += chunk;
        len -= chunk;
        sector++;
        off = 0;
    }
    return 0;
}

/* Read one raw FAT entry for a cluster. */
static int fat_read_entry(fat_fs_t *fs, uint32_t cluster, uint32_t *value)
{
    uint8_t b[4];

    if (fs->fat_type == 12) {
        uint16_t raw;

        if (fat_read_fat_bytes(fs, cluster + cluster / 2, b, 2) < 0)
            return -1;
        raw = fat_get_le16(b);
        *value = (cluster & 1) ? (uint32_t)(raw >> 4)
                               : (uint32_t)(raw & 0x0FFF);
    } else if (fs->fat_type == 16) {
        if (fat_read_fat_bytes(fs, cluster * 2, b, 2) < 0)
            return -1;
        *value = (uint32_t)fat_get_le16(b);
    } else {
        if (fat_read_fat_bytes(fs, cluster * 4, b, 4) < 0)
            return -1;
        *value = fat_get_le32(b) & 0x0FFFFFFF;
    }
    return 0;
}

/* Follow one link of a cluster chain.
 * Returns 1 at end-of-chain, 0 with *next set to a valid data cluster, and
 * -1 for a free/reserved/bad/out-of-range entry (i.e. corruption). */
static int fat_next_cluster(fat_fs_t *fs, uint32_t cluster, uint32_t *next)
{
    uint32_t value;

    if (cluster < 2 || cluster > fs->cluster_count + 1)
        return -1;
    if (fat_read_entry(fs, cluster, &value) < 0)
        return -1;

    if (fs->fat_type == 12) {
        if (value >= 0x0FF8)
            return 1;
    } else if (fs->fat_type == 16) {
        if (value >= 0xFFF8)
            return 1;
    } else {
        if (value >= 0x0FFFFFF8)
            return 1;
    }

    if (value < 2 || value > fs->cluster_count + 1)
        return -1;

    *next = value;
    return 0;
}

/* Count free clusters once at mount time so statfs can report real values.
 * The loop is bounded by the volume's cluster count. */
static uint32_t fat_count_free_clusters(fat_fs_t *fs)
{
    uint32_t free_count = 0;

    for (uint32_t c = 2; c <= fs->cluster_count + 1; c++) {
        uint32_t value;

        if (fat_read_entry(fs, c, &value) < 0)
            return 0;
        if (value == 0)
            free_count++;
    }
    return free_count;
}

/* ============================================================================
 * Boot sector parsing / validation
 * ============================================================================ */

/**
 * Parse and validate a FAT boot sector into fs.  This is stateless: the
 * caller supplies the 512-byte sector and fs is filled only on success.
 * Rejects exFAT and any geometry that cannot describe a FAT12/16/32 volume.
 */
static int fat_parse_bpb(fat_fs_t *fs, const uint8_t *boot)
{
    uint32_t bps;
    uint32_t spc;
    uint32_t reserved;
    uint32_t fats;
    uint32_t root_entries;
    uint32_t total;
    uint32_t fat_sz16;
    uint32_t fat_sz32;
    uint32_t fat_sectors;
    uint64_t root_dir_sectors;
    uint64_t data_start;
    uint64_t data_sectors;
    uint64_t clusters;
    uint64_t fat_bytes;
    uint32_t fat_type;
    uint32_t root_cluster = 0;

    /* A FAT boot sector starts with a short or near jump and ends with the
     * 0x55AA signature. */
    if (boot[0] != 0xEB && boot[0] != 0xE9)
        return -1;
    if (boot[510] != 0x55 || boot[511] != 0xAA)
        return -1;

    /* exFAT uses the same jump/signature and OEM field layout. */
    if (memcmp(boot + 3, "EXFAT   ", 8) == 0)
        return -1;

    bps = fat_get_le16(boot + 11);
    if (bps != FAT_SECTOR_SIZE)
        return -1;

    spc = boot[13];
    if (spc == 0 || spc > 128 || (spc & (spc - 1)) != 0)
        return -1;

    reserved = fat_get_le16(boot + 14);
    if (reserved == 0)
        return -1;

    fats = boot[16];
    if (fats < 1 || fats > 2)
        return -1;

    root_entries = fat_get_le16(boot + 17);

    total = fat_get_le16(boot + 19);
    if (total == 0)
        total = fat_get_le32(boot + 32);
    if (total == 0)
        return -1;

    fat_sz16 = fat_get_le16(boot + 22);
    fat_sz32 = fat_get_le32(boot + 36);
    fat_sectors = fat_sz16 ? fat_sz16 : fat_sz32;
    if (fat_sectors == 0)
        return -1;

    root_dir_sectors = ((uint64_t)root_entries * 32 +
                        (FAT_SECTOR_SIZE - 1)) / FAT_SECTOR_SIZE;
    data_start = (uint64_t)reserved + (uint64_t)fats * fat_sectors +
                 root_dir_sectors;
    if (data_start >= total)
        return -1;

    data_sectors = (uint64_t)total - data_start;
    clusters = data_sectors / spc;
    if (clusters == 0 || clusters > 0xFFFFFFFFu)
        return -1;
    if (clusters > FAT_MAX_CLUSTER_COUNT)
        return -1;

    /* The type is defined solely by the data-cluster count. */
    if (clusters < 4085)
        fat_type = 12;
    else if (clusters < 65525)
        fat_type = 16;
    else
        fat_type = 32;

    if (fat_type == 32) {
        /* FAT32 must use the 32-bit FAT size and root-cluster fields. */
        if (fat_sz16 != 0 || root_entries != 0)
            return -1;
        root_cluster = fat_get_le32(boot + 44) & 0x0FFFFFFF;
        if (root_cluster < 2 ||
            (uint64_t)root_cluster > clusters + 1)
            return -1;
        fs->volume_id = fat_get_le32(boot + 67);
        fat_trim_label(fs->label, sizeof(fs->label), boot + 71, 11);
    } else {
        /* FAT12/FAT16 have a fixed root directory and a 16-bit FAT size. */
        if (fat_sz16 == 0)
            return -1;
        if (root_entries == 0 || root_dir_sectors == 0)
            return -1;
        fs->volume_id = fat_get_le32(boot + 39);
        fat_trim_label(fs->label, sizeof(fs->label), boot + 43, 11);
    }

    /* The FAT must be large enough to hold entries for every data cluster
     * plus the two reserved entries.  This rejects plausible-looking but
     * inconsistent random sectors. */
    fat_bytes = (uint64_t)fat_sectors * FAT_SECTOR_SIZE;
    if (fat_type == 12) {
        if ((clusters + 2) * 3 > fat_bytes * 2)
            return -1;
    } else if (fat_type == 16) {
        if ((clusters + 2) * 2 > fat_bytes)
            return -1;
    } else {
        if ((clusters + 2) * 4 > fat_bytes)
            return -1;
    }

    fs->bytes_per_sector = bps;
    fs->sectors_per_cluster = spc;
    fs->cluster_size = spc * FAT_SECTOR_SIZE;
    fs->reserved_sectors = reserved;
    fs->fat_count = fats;
    fs->fat_sectors = fat_sectors;
    fs->root_entry_count = root_entries;
    fs->root_dir_sectors = (uint32_t)root_dir_sectors;
    fs->root_dir_start_sector = (uint32_t)(data_start - root_dir_sectors);
    fs->root_cluster = root_cluster;
    fs->total_sectors = total;
    fs->first_data_sector = (uint32_t)data_start;
    fs->cluster_count = (uint32_t)clusters;
    fs->fat_type = fat_type;
    fs->free_clusters = 0;

    return 0;
}

/* ============================================================================
 * Short-name and VFAT long-name handling
 * ============================================================================ */

/* The LFN checksum of the 11-byte short name as stored in the directory. */
static uint8_t fat_short_checksum(const uint8_t *name)
{
    uint8_t sum = 0;

    for (int i = 0; i < 11; i++) {
        sum = (uint8_t)(((sum >> 1) | ((sum & 1) ? 0x80 : 0)) + name[i]);
    }
    return sum;
}

/* Render an 8.3 short name, honouring the NTRes lowercase flags. */
static void fat_short_to_name(const uint8_t *e, char *out, size_t out_size)
{
    uint8_t ntres = e[12];
    int lower_base = (ntres & 0x08) != 0;
    int lower_ext  = (ntres & 0x10) != 0;
    size_t o = 0;
    int have_ext = 0;

    if (out_size == 0)
        return;

    for (int i = 0; i < 8; i++) {
        uint8_t c = e[i];

        if (c == ' ')
            break;
        if (i == 0 && c == 0x05)
            c = 0xE5;   /* 0x05 encodes a leading 0xE5 in 8.3 names */
        if (lower_base && c >= 'A' && c <= 'Z')
            c = (uint8_t)(c - 'A' + 'a');
        if (o + 1 < out_size)
            out[o++] = (char)c;
    }

    for (int i = 8; i < 11; i++) {
        if (e[i] != ' ') {
            have_ext = 1;
            break;
        }
    }

    if (have_ext && o + 1 < out_size) {
        out[o++] = '.';
        for (int i = 8; i < 11; i++) {
            uint8_t c = e[i];

            if (c == ' ')
                break;
            if (lower_ext && c >= 'A' && c <= 'Z')
                c = (uint8_t)(c - 'A' + 'a');
            if (o + 1 < out_size)
                out[o++] = (char)c;
        }
    }

    out[o] = '\0';
}

static void fat_lfn_reset(fat_dir_iter_t *it)
{
    it->lfn_active = 0;
    it->lfn_done = 0;
    it->lfn_expected = 0;
    it->lfn_checksum = 0;
}

/* Feed one LFN directory entry into the iterator's assembly buffer. */
static void fat_lfn_entry(fat_dir_iter_t *it, const uint8_t *e)
{
    static const uint8_t char_offsets[13] = {
        1, 3, 5, 7, 9,
        14, 16, 18, 20, 22, 24,
        28, 30
    };
    uint8_t seq_byte = e[0];
    uint8_t seq = (uint8_t)(seq_byte & 0x1F);
    uint32_t base;

    if (seq == 0 || seq > 20) {
        fat_lfn_reset(it);
        return;
    }

    if (seq_byte & 0x40) {
        /* Physical first entry: highest sequence number and "last" flag. */
        memset(it->lfn_buf, 0, sizeof(it->lfn_buf));
        it->lfn_active = 1;
        it->lfn_expected = seq - 1;
        it->lfn_checksum = e[13];
        it->lfn_done = (seq == 1);
    } else {
        if (!it->lfn_active || it->lfn_done ||
            seq != it->lfn_expected || e[13] != it->lfn_checksum) {
            fat_lfn_reset(it);
            return;
        }
        it->lfn_expected = seq - 1;
        if (seq == 1)
            it->lfn_done = 1;
    }

    base = (uint32_t)(seq - 1) * 13;
    for (int i = 0; i < 13; i++) {
        uint32_t off = char_offsets[i];
        it->lfn_buf[base + (uint32_t)i] =
            (uint16_t)((uint16_t)e[off] | ((uint16_t)e[off + 1] << 8));
    }
}

/* Convert an assembled UTF-16 LFN into UTF-8 for dirent_t. */
static void fat_lfn_to_utf8(const uint16_t *src, int max_units,
                            char *dst, size_t dst_size)
{
    size_t o = 0;

    if (dst_size == 0)
        return;

    for (int i = 0; i < max_units; i++) {
        uint32_t cp = src[i];
        uint8_t enc[4];
        int n;

        if (cp == 0x0000 || cp == 0xFFFF)
            break;

        if (cp >= 0xD800 && cp <= 0xDBFF) {
            if (i + 1 < max_units &&
                src[i + 1] >= 0xDC00 && src[i + 1] <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) +
                     (uint32_t)(src[i + 1] - 0xDC00);
                i++;
            } else {
                cp = 0xFFFD;
            }
        } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
            cp = 0xFFFD;
        }

        if (cp < 0x80) {
            enc[0] = (uint8_t)cp;
            n = 1;
        } else if (cp < 0x800) {
            enc[0] = (uint8_t)(0xC0 | (cp >> 6));
            enc[1] = (uint8_t)(0x80 | (cp & 0x3F));
            n = 2;
        } else if (cp < 0x10000) {
            enc[0] = (uint8_t)(0xE0 | (cp >> 12));
            enc[1] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
            enc[2] = (uint8_t)(0x80 | (cp & 0x3F));
            n = 3;
        } else {
            enc[0] = (uint8_t)(0xF0 | (cp >> 18));
            enc[1] = (uint8_t)(0x80 | ((cp >> 12) & 0x3F));
            enc[2] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
            enc[3] = (uint8_t)(0x80 | (cp & 0x3F));
            n = 4;
        }

        if (o + (size_t)n >= dst_size)
            break;
        memcpy(dst + o, enc, (size_t)n);
        o += (size_t)n;
    }

    dst[o] = '\0';
}

/* ============================================================================
 * Directory iteration
 * ============================================================================ */

/* Read the next raw 32-byte directory entry.
 * Returns 1 for an entry, 0 at end-of-directory, -1 on corruption/I/O error. */
static int fat_dir_raw_next(fat_dir_iter_t *it, uint8_t out[FAT_DENTRY_SIZE])
{
    fat_fs_t *fs = it->fs;
    uint8_t  buf[FAT_SECTOR_SIZE];
    uint32_t sector;
    uint32_t off;

    if (it->eof)
        return 0;

    if (it->cluster == 0) {
        /* Fixed FAT12/FAT16 root directory. */
        if (it->offset + FAT_DENTRY_SIZE > it->fixed_size) {
            it->eof = 1;
            return 0;
        }
        sector = fs->root_dir_start_sector + it->offset / FAT_SECTOR_SIZE;
        off    = it->offset % FAT_SECTOR_SIZE;
    } else {
        while (it->offset >= fs->cluster_size) {
            uint32_t next;
            int r = fat_next_cluster(fs, it->cluster, &next);

            if (r == 1) {
                it->eof = 1;
                return 0;
            }
            if (r < 0)
                return -1;

            it->clusters_walked++;
            if (it->clusters_walked > fs->cluster_count)
                return -1;   /* cycle in a corrupt chain */

            it->cluster = next;
            it->offset = 0;
        }

        if (fat_cluster_to_sector(fs, it->cluster, &sector) < 0)
            return -1;
        sector += it->offset / FAT_SECTOR_SIZE;
        off = it->offset % FAT_SECTOR_SIZE;
    }

    if (fat_read_sector(fs, sector, buf) < 0)
        return -1;

    memcpy(out, buf + off, FAT_DENTRY_SIZE);
    it->offset += FAT_DENTRY_SIZE;
    it->pos += FAT_DENTRY_SIZE;
    return 1;
}

static int fat_dir_iter_init(fat_dir_iter_t *it, fat_fs_t *fs,
                             uint32_t first_cluster)
{
    memset(it, 0, sizeof(*it));
    it->fs = fs;
    it->start_cluster = first_cluster;

    if (first_cluster == 0) {
        /* Only FAT12/FAT16 have a fixed root; FAT32 root is a cluster. */
        if (fs->fat_type == 32)
            return -1;
        if (fs->root_entry_count == 0)
            return -1;
        it->fixed_size = fs->root_entry_count * FAT_DENTRY_SIZE;
    } else {
        if (!fat_cluster_valid(fs, first_cluster))
            return -1;
        it->clusters_walked = 1;
    }

    it->cluster = first_cluster;
    it->offset = 0;
    it->pos = 0;
    it->eof = 0;
    return 0;
}

/* Reposition a directory iterator to a logical byte offset (used by seek).
 * Only 32-byte-aligned offsets are accepted. */
static int fat_dir_iter_seek(fat_dir_iter_t *it, uint64_t target)
{
    fat_fs_t *fs = it->fs;
    uint32_t cluster;
    uint32_t walked;
    uint64_t cluster_index;
    uint32_t rem;

    if ((target % FAT_DENTRY_SIZE) != 0)
        return -1;

    if (it->start_cluster == 0) {
        if (target > it->fixed_size)
            target = it->fixed_size;
        it->offset = (uint32_t)target;
        it->pos = target;
        it->eof = (target >= it->fixed_size);
        fat_lfn_reset(it);
        return 0;
    }

    cluster_index = target / fs->cluster_size;
    rem = (uint32_t)(target % fs->cluster_size);
    cluster = it->start_cluster;
    walked = 1;

    if (cluster_index >= fs->cluster_count) {
        /* Past any possible directory; behave like end-of-directory. */
        it->cluster = cluster;
        it->offset = 0;
        it->pos = target;
        it->eof = 1;
        it->clusters_walked = walked;
        fat_lfn_reset(it);
        return 0;
    }

    for (uint64_t i = 0; i < cluster_index; i++) {
        uint32_t next;
        int r = fat_next_cluster(fs, cluster, &next);

        if (r == 1) {
            it->cluster = cluster;
            it->offset = 0;
            it->pos = target;
            it->eof = 1;
            it->clusters_walked = walked;
            fat_lfn_reset(it);
            return 0;
        }
        if (r < 0)
            return -1;

        walked++;
        if (walked > fs->cluster_count)
            return -1;
        cluster = next;
    }

    it->cluster = cluster;
    it->offset = rem;
    it->pos = target;
    it->eof = 0;
    it->clusters_walked = walked;
    fat_lfn_reset(it);
    return 0;
}

/* Return the next real directory entry.  LFN entries are consumed and the
 * reconstructed long name is returned instead of the 8.3 name.  Deleted
 * entries, LFN records and (unless want_labels is set) volume-label entries
 * are skipped. */
static int fat_dir_next(fat_dir_iter_t *it, int want_labels,
                        fat_dirent_t *out)
{
    fat_fs_t *fs = it->fs;

    for (;;) {
        uint8_t e[FAT_DENTRY_SIZE];
        uint8_t attr;
        int r = fat_dir_raw_next(it, e);

        if (r <= 0)
            return r;

        attr = e[11];

        if (e[0] == FAT_DIRENT_END) {
            it->eof = 1;
            fat_lfn_reset(it);
            return 0;
        }
        if (e[0] == FAT_DIRENT_DELETED) {
            fat_lfn_reset(it);
            continue;
        }
        if ((attr & 0x0F) == FAT_ATTR_LFN) {
            fat_lfn_entry(it, e);
            continue;
        }

        if ((attr & (FAT_ATTR_VOLUME_ID | FAT_ATTR_DIRECTORY)) ==
            FAT_ATTR_VOLUME_ID) {
            if (!want_labels) {
                fat_lfn_reset(it);
                continue;
            }
            fat_trim_label(out->name, sizeof(out->name), e, 11);
            out->attr = attr;
            out->first_cluster = 0;
            out->size = 0;
            fat_lfn_reset(it);
            if (out->name[0] == '\0')
                continue;
            return 1;
        }

        out->attr = attr;
        out->size = fat_get_le32(e + 28);
        if (fs->fat_type == 32) {
            uint32_t hi = fat_get_le16(e + 20);
            uint32_t lo = fat_get_le16(e + 26);
            out->first_cluster = ((hi << 16) | lo) & 0x0FFFFFFF;
        } else {
            /* FAT12/16 directory entries only use the low cluster word. */
            out->first_cluster = fat_get_le16(e + 26);
        }

        if (it->lfn_done && it->lfn_active &&
            it->lfn_checksum == fat_short_checksum(e)) {
            fat_lfn_to_utf8(it->lfn_buf, FAT_MAX_NAME,
                            out->name, sizeof(out->name));
            if (out->name[0] == '\0')
                fat_short_to_name(e, out->name, sizeof(out->name));
        } else {
            fat_short_to_name(e, out->name, sizeof(out->name));
        }
        fat_lfn_reset(it);

        if (out->name[0] == '\0')
            continue;
        return 1;
    }
}

/* Find a name in a directory (case-insensitive). */
static int fat_dir_lookup(fat_fs_t *fs, uint32_t dir_cluster,
                          const char *name, fat_dirent_t *out)
{
    fat_dir_iter_t it;
    fat_dirent_t e;

    if (fat_dir_iter_init(&it, fs, dir_cluster) < 0)
        return -1;

    for (;;) {
        int r = fat_dir_next(&it, 0, &e);

        if (r < 0)
            return -1;
        if (r == 0)
            return -1;
        if (fat_ci_equal(e.name, name)) {
            *out = e;
            return 0;
        }
    }
}

/* ============================================================================
 * Path resolution
 * ============================================================================ */

/**
 * Resolve a mounted-root-relative path to a directory entry.  Leading '/'
 * and repeated slashes are accepted.  "." is ignored and ".." pops the
 * directory stack, so the filesystem root is reached without consulting a
 * ".." entry (the FAT12/16 root has none).
 *
 * @param is_root_out set to 1 when the target is the mounted root directory.
 */
static int fat_resolve_path(fat_fs_t *fs, const char *path,
                            fat_dirent_t *out, int *is_root_out)
{
    uint32_t root;
    uint32_t stack[FAT_MAX_PATH_DEPTH];
    uint32_t depth = 1;
    const char *p = path;
    fat_dirent_t target;
    int have_target = 0;
    char name[FAT_MAX_NAME + 1];

    if (!fs || !path || !out || !is_root_out)
        return -1;
    if (strlen(path) >= MAX_PATH_LEN)
        return -1;

    root = (fs->fat_type == 32) ? fs->root_cluster : 0;
    stack[0] = root;

    while (*p) {
        const char *start;
        const char *q;
        size_t len;
        int is_last;
        fat_dirent_t e;

        while (*p == '/')
            p++;
        if (*p == '\0')
            break;

        start = p;
        while (*p && *p != '/')
            p++;
        len = (size_t)(p - start);

        q = p;
        while (*q == '/')
            q++;
        is_last = (*q == '\0');

        if (len == 1 && start[0] == '.')
            continue;

        if (len == 2 && start[0] == '.' && start[1] == '.') {
            if (depth > 1)
                depth--;
            continue;
        }

        if (len > FAT_MAX_NAME)
            return -1;
        memcpy(name, start, len);
        name[len] = '\0';

        if (fat_dir_lookup(fs, stack[depth - 1], name, &e) < 0)
            return -1;

        if (is_last) {
            target = e;
            have_target = 1;
            break;
        }

        if (!(e.attr & FAT_ATTR_DIRECTORY))
            return -1;
        if (!fat_cluster_valid(fs, e.first_cluster))
            return -1;
        if (depth >= FAT_MAX_PATH_DEPTH)
            return -1;
        stack[depth++] = e.first_cluster;
    }

    if (!have_target) {
        memset(&target, 0, sizeof(target));
        target.attr = FAT_ATTR_DIRECTORY;
        target.first_cluster = stack[depth - 1];
        target.size = 0;
        target.name[0] = (depth == 1) ? '/' : '.';
        target.name[1] = '\0';
        *is_root_out = (depth == 1);
    } else {
        *is_root_out = 0;
        if ((target.attr & FAT_ATTR_DIRECTORY) &&
            !fat_cluster_valid(fs, target.first_cluster))
            return -1;
    }

    *out = target;
    return 0;
}

/* Build the root-relative path stored in file_private for getpath(). */
static int fat_store_path(char *dst, size_t dst_size,
                          const char *path, int is_root)
{
    size_t len;
    size_t o = 0;

    if (is_root) {
        if (dst_size < 2)
            return -1;
        dst[0] = '/';
        dst[1] = '\0';
        return 0;
    }

    if (dst_size < 2)
        return -1;

    len = strlen(path);
    dst[o++] = '/';
    for (size_t i = 0; i < len; i++) {
        char c = path[i];

        if (c == '/') {
            if (o > 1 && dst[o - 1] != '/') {
                if (o + 1 >= dst_size)
                    return -1;
                dst[o++] = '/';
            }
            continue;
        }
        if (o + 1 >= dst_size)
            return -1;
        dst[o++] = c;
    }

    while (o > 1 && dst[o - 1] == '/')
        o--;
    dst[o] = '\0';
    return 0;
}

/* ============================================================================
 * File data and stat helpers
 * ============================================================================ */

/**
 * Read count bytes at a byte offset from a file whose data starts at
 * first_cluster.  Returns bytes read or -1.
 */
static int fat_read_file_data(fat_fs_t *fs, uint32_t first_cluster,
                              uint32_t file_size, uint32_t offset,
                              uint8_t *buf, uint32_t count)
{
    uint32_t cluster_size;
    uint32_t cluster_index;
    uint32_t cluster;
    uint32_t cluster_off;
    uint32_t bytes = 0;
    uint8_t  sec[FAT_SECTOR_SIZE];

    if (offset >= file_size)
        return 0;
    if (count > file_size - offset)
        count = file_size - offset;
    if (count == 0)
        return 0;

    if (!fat_cluster_valid(fs, first_cluster))
        return -1;

    cluster_size = fs->cluster_size;
    cluster_index = offset / cluster_size;
    cluster = first_cluster;

    if (cluster_index >= fs->cluster_count)
        return -1;

    /* Skip whole clusters from the start of the file. */
    for (uint32_t i = 0; i < cluster_index; i++) {
        uint32_t next;
        int r = fat_next_cluster(fs, cluster, &next);

        if (r != 0)
            return -1;
        cluster = next;
    }

    cluster_off = offset % cluster_size;

    while (bytes < count) {
        uint32_t sector;
        uint32_t sec_off;
        uint32_t chunk;
        uint32_t cluster_left;

        if (cluster_off >= cluster_size) {
            uint32_t next;
            int r = fat_next_cluster(fs, cluster, &next);

            if (r != 0)
                return -1;
            cluster = next;
            cluster_off = 0;
        }

        if (fat_cluster_to_sector(fs, cluster, &sector) < 0)
            return -1;
        sector += cluster_off / FAT_SECTOR_SIZE;
        sec_off = cluster_off % FAT_SECTOR_SIZE;

        chunk = count - bytes;
        if (chunk > FAT_SECTOR_SIZE - sec_off)
            chunk = FAT_SECTOR_SIZE - sec_off;
        cluster_left = cluster_size - cluster_off;
        if (chunk > cluster_left)
            chunk = cluster_left;

        if (fat_read_sector(fs, sector, sec) < 0)
            return -1;

        memcpy(buf + bytes, sec + sec_off, chunk);
        bytes += chunk;
        cluster_off += chunk;
    }

    return (int)bytes;
}

static void fat_fill_stat(uint8_t attr, uint32_t size, uint32_t inode,
                          stat_t *st)
{
    memset(st, 0, sizeof(*st));
    st->inode = inode;
    st->uid = 0;
    st->gid = 0;
    st->ctime = 0;
    st->atime = 0;
    st->mtime = 0;

    if (attr & FAT_ATTR_DIRECTORY) {
        st->type = DT_DIR;
        st->size = 0;
        st->mode = 0755;
    } else {
        st->type = DT_REG;
        st->size = size;
        st->mode = 0644;
    }
}

/* ============================================================================
 * VFS callbacks: mount / unmount
 * ============================================================================ */

static int fat_mount(int dev_id, int part_id, void **fs_private)
{
    fat_fs_t *fs;
    uint8_t boot[FAT_SECTOR_SIZE];

    if (!fs_private)
        return -1;

    fs = (fat_fs_t *)kalloc(sizeof(fat_fs_t));
    if (!fs) {
        printk("[fat] Failed to allocate fs_info\n");
        return -1;
    }
    memset(fs, 0, sizeof(*fs));
    fs->device_id = dev_id;
    fs->partition_id = part_id;

    if (fat_read_sector_raw(dev_id, part_id, 0, boot) < 0) {
        printk("[fat] Failed to read boot sector\n");
        kfree(fs);
        return -1;
    }
    if (fat_parse_bpb(fs, boot) < 0) {
        printk("[fat] Not a valid FAT12/16/32 volume\n");
        kfree(fs);
        return -1;
    }

    fs->free_clusters = fat_count_free_clusters(fs);

    printk("[fat] FAT%u volume: %u clusters, %u sectors/cluster, "
           "%u FAT(s), %u free clusters\n",
           fs->fat_type, fs->cluster_count, fs->sectors_per_cluster,
           fs->fat_count, fs->free_clusters);

    *fs_private = fs;
    return 0;
}

static int fat_unmount(void *fs_private)
{
    if (!fs_private)
        return -1;
    kfree(fs_private);
    return 0;
}

/* ============================================================================
 * VFS callbacks: open / close
 * ============================================================================ */

static int fat_vfs_open(void *fs_private, const char *path, int flags,
                        uint32_t mode, void **file_private)
{
    fat_fs_t *fs = (fat_fs_t *)fs_private;
    fat_file_info_t *file;
    fat_dirent_t e;
    int is_root = 0;

    (void)mode;

    if (!fs || !path || !file_private)
        return -1;

    /* This driver is strictly read-only. */
    if (flags & O_TRUNC)
        return -1;

    if (fat_resolve_path(fs, path, &e, &is_root) < 0)
        return -1;

    if ((flags & O_DIRECTORY) && !(e.attr & FAT_ATTR_DIRECTORY))
        return -1;

    file = (fat_file_info_t *)kalloc(sizeof(fat_file_info_t));
    if (!file) {
        printk("[fat] Failed to allocate file info\n");
        return -1;
    }
    memset(file, 0, sizeof(*file));

    file->fs = fs;
    file->first_cluster = e.first_cluster;
    file->size = e.size;
    file->attr = e.attr;
    file->is_dir = (e.attr & FAT_ATTR_DIRECTORY) ? 1 : 0;
    file->offset = 0;
    file->flags = (uint32_t)flags;

    if (file->is_dir) {
        if (fat_dir_iter_init(&file->dir, fs, file->first_cluster) < 0) {
            kfree(file);
            return -1;
        }
    } else if (flags & O_APPEND) {
        file->offset = (int64_t)file->size;
    }

    if (fat_store_path(file->path, sizeof(file->path), path, is_root) < 0) {
        kfree(file);
        return -1;
    }

    *file_private = file;
    return 0;
}

static int fat_vfs_close(void *file_private)
{
    if (!file_private)
        return -1;
    kfree(file_private);
    return 0;
}

/* ============================================================================
 * VFS callbacks: read / seek
 * ============================================================================ */

static int fat_vfs_read(void *file_private, void *buf, size_t count)
{
    fat_file_info_t *file = (fat_file_info_t *)file_private;
    uint64_t avail;
    uint64_t want;
    uint32_t offset;
    int r;

    if (!file || !buf)
        return -1;
    if (file->attr & FAT_ATTR_DIRECTORY)
        return -1;
    if (file->offset < 0)
        return -1;

    if ((uint64_t)file->offset >= (uint64_t)file->size)
        return 0;

    offset = (uint32_t)file->offset;
    avail = (uint64_t)file->size - offset;
    want = count;
    if (want > avail)
        want = avail;
    if (want > 0x7FFFFFFF)
        want = 0x7FFFFFFF;   /* VFS read returns int */
    if (want == 0)
        return 0;

    r = fat_read_file_data(file->fs, file->first_cluster, file->size,
                           offset, (uint8_t *)buf, (uint32_t)want);
    if (r > 0)
        file->offset += r;
    return r;
}

static int fat_vfs_seek(void *file_private, int64_t offset, int whence,
                        int64_t *new_offset)
{
    fat_file_info_t *file = (fat_file_info_t *)file_private;
    int64_t target;

    if (!file || !new_offset)
        return -1;

    if (file->attr & FAT_ATTR_DIRECTORY) {
        /* Directory offsets are byte positions in the directory stream. */
        switch (whence) {
        case SEEK_SET:
            target = offset;
            break;
        case SEEK_CUR:
            target = (int64_t)file->dir.pos + offset;
            break;
        default:
            /* FAT directories have no authoritative size for SEEK_END. */
            return -1;
        }
        if (target < 0)
            return -1;
        if (fat_dir_iter_seek(&file->dir, (uint64_t)target) < 0)
            return -1;
        file->offset = target;
        *new_offset = target;
        return 0;
    }

    switch (whence) {
    case SEEK_SET:
        target = offset;
        break;
    case SEEK_CUR:
        target = file->offset + offset;
        break;
    case SEEK_END:
        target = (int64_t)file->size + offset;
        break;
    default:
        return -1;
    }

    if (target < 0)
        return -1;

    file->offset = target;
    *new_offset = target;
    return 0;
}

/* ============================================================================
 * VFS callbacks: readdir / stat / fstat / statfs / getpath
 * ============================================================================ */

static int fat_vfs_readdir(void *file_private, dirent_t *dirent)
{
    fat_file_info_t *file = (fat_file_info_t *)file_private;
    fat_dirent_t e;
    int r;

    if (!file || !dirent)
        return -1;
    if (!(file->attr & FAT_ATTR_DIRECTORY))
        return -1;

    r = fat_dir_next(&file->dir, 0, &e);
    if (r <= 0)
        return r;

    strncpy(dirent->name, e.name, sizeof(dirent->name) - 1);
    dirent->name[sizeof(dirent->name) - 1] = '\0';
    dirent->inode = e.first_cluster;
    dirent->type = (e.attr & FAT_ATTR_DIRECTORY) ? DT_DIR : DT_REG;
    return 1;
}

static int fat_vfs_stat(void *fs_private, const char *path, stat_t *st)
{
    fat_fs_t *fs = (fat_fs_t *)fs_private;
    fat_dirent_t e;
    int is_root = 0;

    if (!fs || !path || !st)
        return -1;

    if (fat_resolve_path(fs, path, &e, &is_root) < 0)
        return -1;

    (void)is_root;
    fat_fill_stat(e.attr, e.size, e.first_cluster, st);
    return 0;
}

static int fat_vfs_fstat(void *file_private, stat_t *st)
{
    fat_file_info_t *file = (fat_file_info_t *)file_private;

    if (!file || !st)
        return -1;

    fat_fill_stat(file->attr, file->size, file->first_cluster, st);
    return 0;
}

static int fat_vfs_statfs(void *fs_private, fs_statfs_t *st)
{
    fat_fs_t *fs = (fat_fs_t *)fs_private;

    if (!fs || !st)
        return -1;

    memset(st, 0, sizeof(*st));
    st->f_type    = 0x4D44;   /* MSDOS_SUPER_MAGIC */
    st->f_bsize   = fs->cluster_size;
    st->f_frsize  = fs->cluster_size;
    st->f_blocks  = fs->cluster_count;
    st->f_bfree   = fs->free_clusters;
    st->f_bavail  = fs->free_clusters;
    st->f_files   = fs->cluster_count;   /* FAT has no inode table */
    st->f_ffree   = fs->free_clusters;
    st->f_namelen = FAT_MAX_NAME;
    st->f_fsid    = (uint32_t)(((uint32_t)fs->device_id << 16) |
                               (uint32_t)fs->partition_id);
    return 0;
}

static int fat_vfs_getpath(void *file_private, char *buf, size_t bufsize)
{
    fat_file_info_t *file = (fat_file_info_t *)file_private;
    size_t len;

    if (!file || !buf || bufsize == 0)
        return -1;

    len = strlen(file->path);
    if (len + 1 > bufsize)
        return -1;
    memcpy(buf, file->path, len + 1);
    return 0;
}

/* ============================================================================
 * VFS callback: probe (root=/UUID/LABEL discovery)
 * ============================================================================ */

/* Scan the root directory for a volume-label entry. */
static int fat_probe_root_label(fat_fs_t *fs, char *out, size_t out_size)
{
    fat_dir_iter_t it;
    uint32_t root = (fs->fat_type == 32) ? fs->root_cluster : 0;

    if (fat_dir_iter_init(&it, fs, root) < 0)
        return -1;

    for (;;) {
        fat_dirent_t e;
        int r = fat_dir_next(&it, 1, &e);

        if (r < 0)
            return -1;
        if (r == 0)
            return -1;
        if ((e.attr & (FAT_ATTR_VOLUME_ID | FAT_ATTR_DIRECTORY)) ==
            FAT_ATTR_VOLUME_ID) {
            if (e.name[0] == '\0')
                return -1;
            strncpy(out, e.name, out_size - 1);
            out[out_size - 1] = '\0';
            return 0;
        }
    }
}

static int fat_probe(int dev_id, int part_id, fs_volume_info_t *info)
{
    fat_fs_t tmp;
    uint8_t boot[FAT_SECTOR_SIZE];

    if (!info)
        return -1;

    info->label[0] = '\0';
    info->uuid[0] = '\0';
    info->has_uuid = 0;

    memset(&tmp, 0, sizeof(tmp));
    tmp.device_id = dev_id;
    tmp.partition_id = part_id;

    if (fat_read_sector_raw(dev_id, part_id, 0, boot) < 0)
        return -1;
    if (fat_parse_bpb(&tmp, boot) < 0)
        return -1;

    /* Fall back to the root-directory label when the boot-sector label is
     * empty (or the mkfs placeholder "NO NAME"). */
    if (tmp.label[0] == '\0' || fat_ci_equal(tmp.label, "NO NAME")) {
        char root_label[64];

        if (fat_probe_root_label(&tmp, root_label, sizeof(root_label)) == 0 &&
            root_label[0] != '\0') {
            strncpy(tmp.label, root_label, sizeof(tmp.label) - 1);
            tmp.label[sizeof(tmp.label) - 1] = '\0';
        }
    }

    if (info->fstype[0] == '\0') {
        strncpy(info->fstype, "fat", sizeof(info->fstype) - 1);
        info->fstype[sizeof(info->fstype) - 1] = '\0';
    }

    strncpy(info->label, tmp.label, sizeof(info->label) - 1);
    info->label[sizeof(info->label) - 1] = '\0';
    fat_format_serial(tmp.volume_id, info->uuid);
    info->has_uuid = 1;
    return 0;
}

/* ============================================================================
 * VFS operation table and registration
 * ============================================================================ */

static fs_ops_t fat_ops = {
    .mount    = fat_mount,
    .unmount  = fat_unmount,
    .open     = fat_vfs_open,
    .close    = fat_vfs_close,
    .read     = fat_vfs_read,
    .seek     = fat_vfs_seek,
    .readdir  = fat_vfs_readdir,
    .stat     = fat_vfs_stat,
    .fstat    = fat_vfs_fstat,
    .statfs   = fat_vfs_statfs,
    .getpath  = fat_vfs_getpath,
    .probe    = fat_probe,
};

void fat_init(void)
{
    if (register_filesystem("fat", &fat_ops) < 0) {
        printk("[fat] FAILED to register filesystem type\n");
        return;
    }
    printk("[fat] FAT12/FAT16/FAT32 filesystem driver registered\n");
}
