/* ============================================================================
 * FAT12/FAT16/FAT32 Filesystem Driver - VFS Integration
 *
 * The driver reads the BPB, walks the on-disk FAT for cluster chains, and
 * exposes files/directories through the Scepter VFS.  Read and write paths
 * use bread()/bwrite(); cluster allocation, directory entry updates, FAT32
 * FSInfo, DOS timestamps and the read-only attribute are maintained in place.
 * ============================================================================ */

#include "fs/fat.h"
#include "fs/fs.h"
#include "driver/block/block.h"
#include "mm/slab.h"
#include "lib/printk.h"
#include "lib/string.h"
#include "errno.h"
#include "timer.h"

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
    uint32_t free_clusters;     /* maintained by cluster alloc/free */
    uint32_t fsinfo_sector;     /* FAT32 FSInfo sector, 0 if unavailable */
    uint32_t next_free_cluster; /* FSInfo allocation hint */
    int      fsinfo_valid;      /* signatures in the FSInfo sector are valid */
    char     label[64];         /* trimmed boot-sector volume label */
} fat_fs_t;

typedef struct fat_dirent {
    char     name[FAT_MAX_NAME + 1];
    uint8_t  attr;
    uint32_t first_cluster;
    uint32_t size;
    uint8_t  raw[FAT_DENTRY_SIZE];  /* short 8.3 entry */
    uint64_t short_pos;             /* byte position of raw[] in directory */
    uint64_t lfn_start_pos;         /* first LFN entry position, 0 if none */
    int      lfn_count;             /* number of LFN entries before raw[] */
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
    uint64_t  raw_pos;          /* position of the most recently read entry */
    int       eof;

    /* VFAT long-file-name assembly state. */
    int       lfn_active;
    int       lfn_done;
    int       lfn_expected;
    int       lfn_count;
    uint8_t   lfn_checksum;
    uint64_t  lfn_start_pos;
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
    uint32_t       parent_cluster;  /* dir containing the entry; 0=fixed root */
    uint64_t       short_pos;       /* short entry position in parent */
    int            has_entry;       /* directory entry can be written back */
    uint8_t        raw[FAT_DENTRY_SIZE];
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

static void fat_set_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

/* Civil date <-> days since 1970-01-01 (Howard Hinnant's algorithms). */
static int64_t fat_days_from_civil(int y, unsigned m, unsigned d)
{
    y -= (m <= 2);
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? (unsigned)-3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static void fat_civil_from_days(int64_t z, int *year, unsigned *month,
                                unsigned *day)
{
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int y = (int)yoe + (int)era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    unsigned d = doy - (153 * mp + 2) / 5 + 1;
    unsigned m = mp + (mp < 10 ? 3 : (unsigned)-9);
    y += (m <= 2);
    *year = y;
    *month = m;
    *day = d;
}

static uint32_t fat_dos_to_unix(uint16_t date, uint16_t time)
{
    unsigned day = date & 0x1F;
    unsigned month = (date >> 5) & 0x0F;
    unsigned year = ((date >> 9) & 0x7F) + 1980;
    unsigned hour = (time >> 11) & 0x1F;
    unsigned minute = (time >> 5) & 0x3F;
    unsigned second = (time & 0x1F) * 2;

    if (date == 0 || month < 1 || month > 12 || day < 1 || day > 31 ||
        hour > 23 || minute > 59)
        return 0;
    int64_t days = fat_days_from_civil((int)year, month, day);
    int64_t t = days * 86400 + (int64_t)hour * 3600 + minute * 60 + second;
    if (t < 0)
        return 0;
    if (t > 0xFFFFFFFFll)
        return 0xFFFFFFFFu;
    return (uint32_t)t;
}

static void fat_unix_to_dos(uint64_t unix_sec, uint16_t *date, uint16_t *time)
{
    int64_t min_days = fat_days_from_civil(1980, 1, 1);
    int64_t max_days = fat_days_from_civil(2107, 12, 31);
    uint64_t days_u = unix_sec / 86400u;
    uint32_t sod = (uint32_t)(unix_sec % 86400u);
    int64_t days;

    if (days_u > (uint64_t)(max_days + 1)) {
        days = max_days;
        sod = 86398;
    } else {
        days = (int64_t)days_u;
        if (days < min_days) {
            days = min_days;
            sod = 0;
        }
        if (days > max_days) {
            days = max_days;
            sod = 86398;
        }
    }
    int y;
    unsigned m, d;
    fat_civil_from_days(days, &y, &m, &d);
    unsigned hour = sod / 3600;
    unsigned minute = (sod % 3600) / 60;
    unsigned second = sod % 60;
    *date = (uint16_t)(((y - 1980) << 9) | (m << 5) | d);
    *time = (uint16_t)((hour << 11) | (minute << 5) | (second / 2));
}

static void fat_now_dos(uint16_t *date, uint16_t *time)
{
    fat_unix_to_dos((uint64_t)clock_realtime_sec(), date, time);
}

static void fat_stamp_new_entry(uint8_t raw[FAT_DENTRY_SIZE])
{
    uint16_t date, time;
    fat_now_dos(&date, &time);
    raw[13] = 0;
    raw[14] = (uint8_t)(time & 0xFF);
    raw[15] = (uint8_t)(time >> 8);
    raw[16] = (uint8_t)(date & 0xFF);
    raw[17] = (uint8_t)(date >> 8);
    raw[18] = (uint8_t)(date & 0xFF);
    raw[19] = (uint8_t)(date >> 8);
    raw[22] = (uint8_t)(time & 0xFF);
    raw[23] = (uint8_t)(time >> 8);
    raw[24] = (uint8_t)(date & 0xFF);
    raw[25] = (uint8_t)(date >> 8);
}

static void fat_touch_entry(uint8_t raw[FAT_DENTRY_SIZE])
{
    uint16_t date, time;
    fat_now_dos(&date, &time);
    raw[18] = (uint8_t)(date & 0xFF);
    raw[19] = (uint8_t)(date >> 8);
    raw[22] = (uint8_t)(time & 0xFF);
    raw[23] = (uint8_t)(time >> 8);
    raw[24] = (uint8_t)(date & 0xFF);
    raw[25] = (uint8_t)(date >> 8);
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

static int fat_write_sector_raw(int dev_id, int part_id, uint32_t sector,
                                const uint8_t *buf)
{
    if (bwrite(dev_id, part_id, buf, sector, 1) < 0)
        return -1;
    return 0;
}

static int fat_write_sector(fat_fs_t *fs, uint32_t sector, const uint8_t *buf)
{
    if (sector >= fs->total_sectors)
        return -1;
    return fat_write_sector_raw(fs->device_id, fs->partition_id, sector, buf);
}

/* FAT32 FSInfo: signatures, free-cluster count and next-free hint. */
static void fat_fsinfo_init(fat_fs_t *fs)
{
    uint8_t b[FAT_SECTOR_SIZE];
    uint32_t next;

    fs->fsinfo_valid = 0;
    fs->next_free_cluster = 2;
    if (fs->fat_type != 32 || fs->fsinfo_sector == 0)
        return;
    if (fat_read_sector(fs, fs->fsinfo_sector, b) < 0)
        return;
    if (fat_get_le32(b + 0) != 0x41615252u ||
        fat_get_le32(b + 484) != 0x61417272u ||
        fat_get_le32(b + 508) != 0xAA550000u)
        return;
    fs->fsinfo_valid = 1;
    next = fat_get_le32(b + 492);
    if (next >= 2 && next <= fs->cluster_count + 1)
        fs->next_free_cluster = next;
}

static void fat_fsinfo_update(fat_fs_t *fs)
{
    uint8_t b[FAT_SECTOR_SIZE];

    if (fs->fat_type != 32 || fs->fsinfo_sector == 0)
        return;
    if (fat_read_sector(fs, fs->fsinfo_sector, b) < 0)
        return;
    if (!fs->fsinfo_valid ||
        fat_get_le32(b + 0) != 0x41615252u ||
        fat_get_le32(b + 484) != 0x61417272u ||
        fat_get_le32(b + 508) != 0xAA550000u) {
        memset(b, 0, sizeof(b));
        fat_set_le32(b + 0, 0x41615252u);
        fat_set_le32(b + 484, 0x61417272u);
        fat_set_le32(b + 508, 0xAA550000u);
    }
    fat_set_le32(b + 488, fs->free_clusters);
    fat_set_le32(b + 492, fs->next_free_cluster);
    if (fat_write_sector(fs, fs->fsinfo_sector, b) == 0)
        fs->fsinfo_valid = 1;
}

/* Write len bytes into every FAT copy at byte_offset within the FAT area. */
static int fat_write_fat_bytes(fat_fs_t *fs, uint32_t byte_offset,
                               const uint8_t *in, uint32_t len)
{
    uint64_t fat_bytes = (uint64_t)fs->fat_sectors * FAT_SECTOR_SIZE;

    if ((uint64_t)byte_offset + len > fat_bytes)
        return -1;
    for (uint32_t copy = 0; copy < fs->fat_count; copy++) {
        uint32_t sector = fs->reserved_sectors + copy * fs->fat_sectors +
                          byte_offset / FAT_SECTOR_SIZE;
        uint32_t off = byte_offset % FAT_SECTOR_SIZE;
        const uint8_t *p = in;
        uint32_t remaining = len;

        while (remaining > 0) {
            uint8_t buf[FAT_SECTOR_SIZE];
            uint32_t chunk = FAT_SECTOR_SIZE - off;

            if (fat_read_sector(fs, sector, buf) < 0)
                return -1;
            if (chunk > remaining)
                chunk = remaining;
            memcpy(buf + off, p, chunk);
            if (fat_write_sector(fs, sector, buf) < 0)
                return -1;
            p += chunk;
            remaining -= chunk;
            sector++;
            off = 0;
        }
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

/* Write one FAT entry to all FAT copies. */
static int fat_write_entry(fat_fs_t *fs, uint32_t cluster, uint32_t value)
{
    uint8_t b[4];
    uint32_t offset;

    if (fs->fat_type == 12) {
        uint16_t raw;

        offset = cluster + cluster / 2;
        if (fat_read_fat_bytes(fs, offset, b, 2) < 0)
            return -1;
        raw = fat_get_le16(b);
        if (cluster & 1)
            raw = (uint16_t)((raw & 0x000F) | ((value & 0x0FFF) << 4));
        else
            raw = (uint16_t)((raw & 0xF000) | (value & 0x0FFF));
        b[0] = (uint8_t)(raw & 0xFF);
        b[1] = (uint8_t)((raw >> 8) & 0xFF);
        return fat_write_fat_bytes(fs, offset, b, 2);
    }
    if (fs->fat_type == 16) {
        uint16_t raw = (uint16_t)(value & 0xFFFF);
        b[0] = (uint8_t)(raw & 0xFF);
        b[1] = (uint8_t)((raw >> 8) & 0xFF);
        return fat_write_fat_bytes(fs, cluster * 2, b, 2);
    }
    {
        uint32_t old;
        offset = cluster * 4;
        if (fat_read_fat_bytes(fs, offset, b, 4) < 0)
            return -1;
        old = fat_get_le32(b) & 0xF0000000u;
        old |= value & 0x0FFFFFFFu;
        b[0] = (uint8_t)(old & 0xFF);
        b[1] = (uint8_t)((old >> 8) & 0xFF);
        b[2] = (uint8_t)((old >> 16) & 0xFF);
        b[3] = (uint8_t)((old >> 24) & 0xFF);
        return fat_write_fat_bytes(fs, offset, b, 4);
    }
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

static uint32_t fat_eoc_value(fat_fs_t *fs)
{
    if (fs->fat_type == 12)
        return 0x0FFFu;
    if (fs->fat_type == 16)
        return 0xFFFFu;
    return 0x0FFFFFFFu;
}

static int fat_zero_cluster(fat_fs_t *fs, uint32_t cluster)
{
    uint8_t zero[FAT_SECTOR_SIZE];
    uint32_t sector;

    memset(zero, 0, sizeof(zero));
    if (fat_cluster_to_sector(fs, cluster, &sector) < 0)
        return -1;
    for (uint32_t i = 0; i < fs->sectors_per_cluster; i++)
        if (fat_write_sector(fs, sector + i, zero) < 0)
            return -1;
    return 0;
}

/* Find and mark one free cluster.  The new cluster is zero-filled and marked
 * end-of-chain.  Returns 0 and sets *out on success. */
static int fat_alloc_cluster(fat_fs_t *fs, uint32_t *out)
{
    uint32_t start = fs->next_free_cluster;
    uint32_t last = fs->cluster_count + 1;

    if (start < 2 || start > last)
        start = 2;
    for (uint32_t i = 0; i < fs->cluster_count; i++) {
        uint32_t c = start + i;
        uint32_t value;

        if (c > last)
            c -= fs->cluster_count;
        if (fat_read_entry(fs, c, &value) < 0)
            return -1;
        if (value != 0)
            continue;
        if (fat_write_entry(fs, c, fat_eoc_value(fs)) < 0)
            return -1;
        if (fat_zero_cluster(fs, c) < 0) {
            (void)fat_write_entry(fs, c, 0);
            return -1;
        }
        if (fs->free_clusters > 0)
            fs->free_clusters--;
        fs->next_free_cluster = (c + 1 > last) ? 2 : c + 1;
        fat_fsinfo_update(fs);
        *out = c;
        return 0;
    }
    return -1;
}

/* Free an entire cluster chain. */
static void fat_free_chain(fat_fs_t *fs, uint32_t first)
{
    uint32_t cluster = first;
    uint32_t guard = 0;
    uint32_t lowest = 0xFFFFFFFFu;
    int changed = 0;

    while (fat_cluster_valid(fs, cluster) &&
           guard++ <= fs->cluster_count) {
        uint32_t value;
        if (fat_read_entry(fs, cluster, &value) < 0)
            break;
        if (fat_write_entry(fs, cluster, 0) < 0)
            break;
        if (fs->free_clusters < fs->cluster_count)
            fs->free_clusters++;
        if (cluster < lowest)
            lowest = cluster;
        changed = 1;
        if (fs->fat_type == 12 ? value >= 0x0FF8 :
            fs->fat_type == 16 ? value >= 0xFFF8 : value >= 0x0FFFFFF8)
            break;
        if (value < 2 || value > fs->cluster_count + 1)
            break;
        cluster = value;
    }
    if (changed) {
        uint32_t last = fs->cluster_count + 1;
        if (fs->next_free_cluster < 2 || fs->next_free_cluster > last ||
            lowest < fs->next_free_cluster)
            fs->next_free_cluster = lowest;
        fat_fsinfo_update(fs);
    }
}

/* Find the cluster at *index* in a chain, allocating/linking new clusters as
 * needed.  *first_cluster is updated when the file had no cluster yet. */
static int fat_ensure_cluster(fat_fs_t *fs, uint32_t *first_cluster,
                              uint32_t index, uint32_t *out)
{
    uint32_t cluster;

    if (*first_cluster == 0) {
        if (fat_alloc_cluster(fs, &cluster) < 0)
            return -1;
        *first_cluster = cluster;
    }
    cluster = *first_cluster;
    for (uint32_t i = 0; i < index; i++) {
        uint32_t next;
        int r = fat_next_cluster(fs, cluster, &next);
        if (r == 1) {
            if (fat_alloc_cluster(fs, &next) < 0)
                return -1;
            if (fat_write_entry(fs, cluster, next) < 0)
                return -1;
            cluster = next;
        } else if (r == 0) {
            cluster = next;
        } else {
            return -1;
        }
    }
    *out = cluster;
    return 0;
}

/* Find the cluster at *index* without allocating.  Returns 0 when found,
 * 1 when the chain ends before *index*, -1 on error. */
static int fat_chain_at(fat_fs_t *fs, uint32_t first_cluster,
                        uint32_t index, uint32_t *out)
{
    uint32_t cluster = first_cluster;

    if (cluster == 0 || !fat_cluster_valid(fs, cluster))
        return 1;
    for (uint32_t i = 0; i < index; i++) {
        uint32_t next;
        int r = fat_next_cluster(fs, cluster, &next);
        if (r != 0)
            return (r == 1) ? 1 : -1;
        cluster = next;
    }
    *out = cluster;
    return 0;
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
    uint32_t fsinfo_sector = 0;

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
        fsinfo_sector = fat_get_le16(boot + 48);
        if (fsinfo_sector >= reserved || fsinfo_sector >= total)
            fsinfo_sector = 0;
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
    fs->fsinfo_sector = fsinfo_sector;
    fs->next_free_cluster = 2;
    fs->fsinfo_valid = 0;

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
    it->lfn_count = 0;
    it->lfn_start_pos = 0;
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
        it->lfn_count = 1;
        it->lfn_start_pos = it->raw_pos;
    } else {
        if (!it->lfn_active || it->lfn_done ||
            seq != it->lfn_expected || e[13] != it->lfn_checksum) {
            fat_lfn_reset(it);
            return;
        }
        it->lfn_expected = seq - 1;
        if (seq == 1)
            it->lfn_done = 1;
        it->lfn_count++;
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
    it->raw_pos = it->pos;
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

        int use_lfn = (it->lfn_done && it->lfn_active &&
                       it->lfn_checksum == fat_short_checksum(e));
        uint64_t lfn_start = use_lfn ? it->lfn_start_pos : 0;
        int lfn_count = use_lfn ? it->lfn_count : 0;
        memcpy(out->raw, e, FAT_DENTRY_SIZE);
        out->short_pos = it->raw_pos;
        out->lfn_start_pos = lfn_start;
        out->lfn_count = lfn_count;

        if (use_lfn) {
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
 * Directory mutation helpers
 * ============================================================================ */

static int fat_dir_position(fat_fs_t *fs, uint32_t dir_cluster, uint64_t pos,
                            uint32_t *sector_out, uint32_t *off_out)
{
    uint64_t slots;
    uint32_t cluster;
    uint32_t sector;

    if (dir_cluster == 0) {
        if (fs->fat_type == 32 || fs->root_entry_count == 0)
            return -1;
        slots = (uint64_t)fs->root_entry_count * FAT_DENTRY_SIZE;
        if (pos >= slots)
            return -1;
        *sector_out = fs->root_dir_start_sector +
                      (uint32_t)(pos / FAT_SECTOR_SIZE);
        *off_out = (uint32_t)(pos % FAT_SECTOR_SIZE);
        return 0;
    }

    if (!fat_cluster_valid(fs, dir_cluster))
        return -1;
    uint32_t idx = (uint32_t)(pos / fs->cluster_size);
    if ((uint64_t)idx * fs->cluster_size >=
        (uint64_t)fs->cluster_count * fs->cluster_size)
        return -1;
    if (fat_chain_at(fs, dir_cluster, idx, &cluster) != 0)
        return -1;
    if (fat_cluster_to_sector(fs, cluster, &sector) < 0)
        return -1;
    uint32_t rem = (uint32_t)(pos % fs->cluster_size);
    *sector_out = sector + rem / FAT_SECTOR_SIZE;
    *off_out = rem % FAT_SECTOR_SIZE;
    return 0;
}

static int fat_dir_read_raw_at(fat_fs_t *fs, uint32_t dir_cluster,
                               uint64_t pos, uint8_t out[FAT_DENTRY_SIZE])
{
    uint32_t sector, off;
    uint8_t buf[FAT_SECTOR_SIZE];

    if (fat_dir_position(fs, dir_cluster, pos, &sector, &off) < 0)
        return -1;
    if (fat_read_sector(fs, sector, buf) < 0)
        return -1;
    memcpy(out, buf + off, FAT_DENTRY_SIZE);
    return 0;
}

static int fat_dir_write_raw_at(fat_fs_t *fs, uint32_t dir_cluster,
                                uint64_t pos, const uint8_t raw[FAT_DENTRY_SIZE])
{
    uint32_t sector, off;
    uint8_t buf[FAT_SECTOR_SIZE];

    if (fat_dir_position(fs, dir_cluster, pos, &sector, &off) < 0)
        return -1;
    if (fat_read_sector(fs, sector, buf) < 0)
        return -1;
    memcpy(buf + off, raw, FAT_DENTRY_SIZE);
    return fat_write_sector(fs, sector, buf);
}

static int fat_dir_capacity(fat_fs_t *fs, uint32_t dir_cluster,
                            uint64_t *slots_out)
{
    if (dir_cluster == 0) {
        if (fs->fat_type == 32)
            return -1;
        *slots_out = (uint64_t)fs->root_entry_count;
        return 0;
    }
    if (!fat_cluster_valid(fs, dir_cluster))
        return -1;

    uint64_t clusters = 1;
    uint32_t cluster = dir_cluster;
    while (clusters <= fs->cluster_count) {
        uint32_t next;
        int r = fat_next_cluster(fs, cluster, &next);
        if (r == 1)
            break;
        if (r < 0)
            return -1;
        cluster = next;
        clusters++;
    }
    *slots_out = clusters * (fs->cluster_size / FAT_DENTRY_SIZE);
    return 0;
}

static int fat_dir_extend_chain(fat_fs_t *fs, uint32_t dir_cluster)
{
    uint32_t last, next, newc;

    if (dir_cluster == 0 || !fat_cluster_valid(fs, dir_cluster))
        return -1;
    last = dir_cluster;
    for (uint32_t guard = 0; guard <= fs->cluster_count; guard++) {
        int r = fat_next_cluster(fs, last, &next);
        if (r == 1)
            break;
        if (r < 0)
            return -1;
        last = next;
    }
    if (fat_alloc_cluster(fs, &newc) < 0)
        return -1;
    if (fat_write_entry(fs, last, newc) < 0) {
        (void)fat_write_entry(fs, newc, 0);
        return -1;
    }
    return 0;
}

static int fat_dir_alloc_slots(fat_fs_t *fs, uint32_t dir_cluster,
                               uint32_t need, uint64_t *start_out)
{
    uint64_t slots, i;
    uint64_t run = 0, run_start = 0;
    int seen_end = 0;
    uint8_t raw[FAT_DENTRY_SIZE];

    if (need == 0 || fat_dir_capacity(fs, dir_cluster, &slots) < 0)
        return -1;

    for (i = 0; i < slots; i++) {
        if (fat_dir_read_raw_at(fs, dir_cluster, i * FAT_DENTRY_SIZE,
                                raw) < 0)
            return -1;
        int free_slot = (raw[0] == FAT_DIRENT_END ||
                         raw[0] == FAT_DIRENT_DELETED || seen_end);
        if (raw[0] == FAT_DIRENT_END)
            seen_end = 1;
        if (free_slot) {
            if (run == 0)
                run_start = i * FAT_DENTRY_SIZE;
            run++;
            if (run >= need) {
                *start_out = run_start;
                return 0;
            }
        } else {
            run = 0;
            run_start = 0;
        }
    }

    if (dir_cluster == 0)
        return -1;
    while (run < need) {
        uint64_t before = slots, after;
        if (fat_dir_extend_chain(fs, dir_cluster) < 0)
            return -1;
        if (fat_dir_capacity(fs, dir_cluster, &after) < 0)
            return -1;
        if (after <= before)
            return -1;
        if (run == 0)
            run_start = before * FAT_DENTRY_SIZE;
        run += after - before;
        slots = after;
    }
    *start_out = run_start;
    return 0;
}

static int fat_short_exists(fat_fs_t *fs, uint32_t dir_cluster,
                            const uint8_t short11[11])
{
    fat_dir_iter_t it;
    uint8_t e[FAT_DENTRY_SIZE];

    if (fat_dir_iter_init(&it, fs, dir_cluster) < 0)
        return 1;
    for (;;) {
        int r = fat_dir_raw_next(&it, e);
        if (r <= 0)
            return 0;
        if (e[0] == FAT_DIRENT_END)
            return 0;
        if (e[0] == FAT_DIRENT_DELETED)
            continue;
        if ((e[11] & 0x0F) == FAT_ATTR_LFN)
            continue;
        if (memcmp(e, short11, 11) == 0)
            return 1;
    }
}

static int fat_is_short_char(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '_' || c == '-' || c == '~' || c == '!' || c == '#' ||
           c == '$' || c == '%' || c == '&' || c == '\'' || c == '(' ||
           c == ')' || c == '@' || c == '^';
}

static int fat_name_is_simple_833(const char *name)
{
    size_t len = strlen(name);
    size_t dot = len;
    size_t base_len, ext_len;

    if (len == 0 || len > 12)
        return 0;
    for (size_t i = 0; i < len; i++) {
        if (name[i] == '.') {
            if (dot != len)
                return 0;
            dot = i;
        } else if (!fat_is_short_char(name[i])) {
            return 0;
        }
    }
    base_len = (dot == len) ? len : dot;
    ext_len = (dot == len) ? 0 : len - dot - 1;
    if (base_len == 0 || base_len > 8 || ext_len > 3)
        return 0;
    return 1;
}

static void fat_make_short_candidate(const char *base, const char *ext,
                                     int tail, uint8_t short11[11])
{
    char b[9];
    char suffix[8];
    size_t bl = 0, sl = 0;
    int t = tail;

    memset(b, 0, sizeof(b));
    memset(short11, ' ', 11);

    size_t base_len = strlen(base);
    if (base_len > 8)
        base_len = 8;
    memcpy(b, base, base_len);
    b[base_len] = '\0';
    bl = base_len;
    /* remove any spaces we introduced */
    while (bl > 0 && b[bl - 1] == ' ')
        b[--bl] = '\0';

    if (tail > 0) {
        suffix[sl++] = '~';
        char digits[8];
        int nl = 0;
        while (t > 0 && nl < 7) {
            digits[nl++] = (char)('0' + (t % 10));
            t /= 10;
        }
        for (int i = 0; i < nl && sl < sizeof(suffix) - 1; i++)
            suffix[sl++] = digits[nl - 1 - i];
        suffix[sl] = '\0';
        if (sl >= 8)
            sl = 7;
        size_t keep = 8 - sl;
        if (bl > keep)
            bl = keep;
        memcpy(short11, b, bl);
        memcpy(short11 + bl, suffix, sl);
    } else {
        if (bl > 8)
            bl = 8;
        memcpy(short11, b, bl);
    }
    size_t el = strlen(ext);
    if (el > 3)
        el = 3;
    memcpy(short11 + 8, ext, el);
}

static int fat_make_short_name(fat_fs_t *fs, uint32_t dir_cluster,
                               const char *name, uint8_t short11[11],
                               char *display, size_t display_size)
{
    char base[64], ext[16];
    const char *dot = strrchr(name, '.');
    size_t blen;

    if (!dot) {
        blen = strlen(name);
        if (blen >= sizeof(base))
            blen = sizeof(base) - 1;
        memcpy(base, name, blen);
        base[blen] = '\0';
        ext[0] = '\0';
    } else {
        blen = (size_t)(dot - name);
        if (blen >= sizeof(base))
            blen = sizeof(base) - 1;
        memcpy(base, name, blen);
        base[blen] = '\0';
        strncpy(ext, dot + 1, sizeof(ext) - 1);
        ext[sizeof(ext) - 1] = '\0';
    }
    for (size_t i = 0; base[i]; i++) {
        char c = base[i];
        if (c >= 'a' && c <= 'z')
            c = (char)(c - 'a' + 'A');
        if (!fat_is_short_char(c))
            c = '_';
        base[i] = c;
    }
    for (size_t i = 0; ext[i]; i++) {
        char c = ext[i];
        if (c >= 'a' && c <= 'z')
            c = (char)(c - 'a' + 'A');
        if (!fat_is_short_char(c))
            c = '_';
        ext[i] = c;
    }
    if (base[0] == '\0')
        strcpy(base, "FILE");

    for (int tail = 0; tail < 1000000; tail++) {
        fat_make_short_candidate(base, ext, tail, short11);
        if (!fat_short_exists(fs, dir_cluster, short11))
            break;
        if (tail == 999999)
            return -1;
    }

    if (display && display_size > 0) {
        size_t o = 0;
        for (int i = 0; i < 8 && short11[i] != ' '; i++)
            if (o + 1 < display_size)
                display[o++] = (char)short11[i];
        int have_ext = (short11[8] != ' ' || short11[9] != ' ' ||
                        short11[10] != ' ');
        if (have_ext && o + 1 < display_size)
            display[o++] = '.';
        for (int i = 8; i < 11 && short11[i] != ' '; i++)
            if (o + 1 < display_size)
                display[o++] = (char)short11[i];
        display[o] = '\0';
    }
    return 0;
}

static int fat_utf8_to_utf16(const char *s, uint16_t *out, int max_units)
{
    const unsigned char *p = (const unsigned char *)s;
    int n = 0;

    while (*p && n < max_units) {
        uint32_t cp;

        if (*p < 0x80) {
            cp = *p++;
        } else if ((*p & 0xE0) == 0xC0 && p[1]) {
            cp = ((uint32_t)(p[0] & 0x1F) << 6) | (p[1] & 0x3F);
            p += 2;
        } else if ((*p & 0xF0) == 0xE0 && p[1] && p[2]) {
            cp = ((uint32_t)(p[0] & 0x0F) << 12) |
                 ((uint32_t)(p[1] & 0x3F) << 6) | (p[2] & 0x3F);
            p += 3;
        } else if ((*p & 0xF8) == 0xF0 && p[1] && p[2] && p[3]) {
            cp = ((uint32_t)(p[0] & 0x07) << 18) |
                 ((uint32_t)(p[1] & 0x3F) << 12) |
                 ((uint32_t)(p[2] & 0x3F) << 6) | (p[3] & 0x3F);
            p += 4;
        } else {
            cp = 0xFFFD;
            p++;
        }

        if (cp <= 0xFFFF) {
            out[n++] = (uint16_t)cp;
        } else {
            cp -= 0x10000;
            if (n + 2 > max_units)
                break;
            out[n++] = (uint16_t)(0xD800 + (cp >> 10));
            out[n++] = (uint16_t)(0xDC00 + (cp & 0x3FF));
        }
    }
    return n;
}

static void fat_build_short_entry(uint8_t raw[FAT_DENTRY_SIZE],
                                  const uint8_t short11[11], uint8_t attr,
                                  uint32_t first_cluster, uint32_t size)
{
    memset(raw, 0, FAT_DENTRY_SIZE);
    memcpy(raw, short11, 11);
    raw[11] = attr;
    raw[12] = 0;                    /* NTRes */
    raw[20] = (uint8_t)((first_cluster >> 16) & 0xFF);
    raw[21] = (uint8_t)((first_cluster >> 24) & 0xFF);
    raw[26] = (uint8_t)(first_cluster & 0xFF);
    raw[27] = (uint8_t)((first_cluster >> 8) & 0xFF);
    raw[28] = (uint8_t)(size & 0xFF);
    raw[29] = (uint8_t)((size >> 8) & 0xFF);
    raw[30] = (uint8_t)((size >> 16) & 0xFF);
    raw[31] = (uint8_t)((size >> 24) & 0xFF);
    fat_stamp_new_entry(raw);
}

/* Build a VFAT LFN entry for one 13-character segment. */
static void fat_build_lfn_entry(uint8_t raw[FAT_DENTRY_SIZE],
                                const uint16_t *units, int units_count,
                                int seq, uint8_t checksum)
{
    static const uint8_t char_offsets[13] = {
        1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30
    };

    memset(raw, 0, FAT_DENTRY_SIZE);
    raw[0] = (uint8_t)(seq | ((seq == 1) ? 0 : 0)); /* 0x40 set by caller */
    raw[11] = FAT_ATTR_LFN;
    raw[12] = 0;
    raw[13] = checksum;
    raw[26] = 0;
    raw[27] = 0;
    for (int i = 0; i < 13; i++) {
        int idx = (seq - 1) * 13 + i;
        uint16_t v;
        if (idx < units_count)
            v = units[idx];
        else if (idx == units_count)
            v = 0x0000;
        else
            v = 0xFFFF;
        raw[char_offsets[i]] = (uint8_t)(v & 0xFF);
        raw[char_offsets[i] + 1] = (uint8_t)(v >> 8);
    }
}

static int fat_write_lfn_entries(fat_fs_t *fs, uint32_t dir_cluster,
                                 uint64_t start_pos, const char *name,
                                 const uint8_t short11[11], int lfn_count)
{
    uint16_t units[260];
    int count = fat_utf8_to_utf16(name, units, 255);
    uint8_t checksum = fat_short_checksum(short11);
    uint8_t raw[FAT_DENTRY_SIZE];

    if (count <= 0)
        return -1;
    for (int k = 0; k < lfn_count; k++) {
        int seq = lfn_count - k;
        fat_build_lfn_entry(raw, units, count, seq, checksum);
        if (k == 0)
            raw[0] |= 0x40;
        if (fat_dir_write_raw_at(fs, dir_cluster,
                                 start_pos + (uint64_t)k * FAT_DENTRY_SIZE,
                                 raw) < 0)
            return -1;
    }
    return 0;
}

/* Create a new directory entry (with VFAT LFN entries when needed). */
static int fat_create_entry(fat_fs_t *fs, uint32_t dir_cluster,
                            const char *name, uint8_t attr,
                            uint32_t first_cluster, uint32_t size,
                            fat_dirent_t *out)
{
    uint8_t short11[11], raw[FAT_DENTRY_SIZE];
    char display[16];
    uint16_t units[260];
    int units_count, lfn_count, need_lfn;
    uint64_t start;

    if (!name || name[0] == '\0' || strlen(name) > FAT_MAX_NAME)
        return -1;
    if (fat_make_short_name(fs, dir_cluster, name, short11,
                            display, sizeof(display)) < 0)
        return -1;
    units_count = fat_utf8_to_utf16(name, units, 255);
    need_lfn = !(fat_name_is_simple_833(name) &&
                 strcmp(name, display) == 0);
    lfn_count = need_lfn ? (units_count + 12) / 13 : 0;
    if (lfn_count > 20)
        return -1;
    if (fat_dir_alloc_slots(fs, dir_cluster, (uint32_t)(lfn_count + 1),
                            &start) < 0)
        return -1;
    if (lfn_count > 0 &&
        fat_write_lfn_entries(fs, dir_cluster, start, name, short11,
                              lfn_count) < 0)
        return -1;
    fat_build_short_entry(raw, short11, attr, first_cluster, size);
    if (fat_dir_write_raw_at(fs, dir_cluster,
                             start + (uint64_t)lfn_count * FAT_DENTRY_SIZE,
                             raw) < 0)
        return -1;

    memset(out, 0, sizeof(*out));
    strncpy(out->name, name, FAT_MAX_NAME);
    out->attr = attr;
    out->first_cluster = first_cluster;
    out->size = size;
    memcpy(out->raw, raw, FAT_DENTRY_SIZE);
    out->short_pos = start + (uint64_t)lfn_count * FAT_DENTRY_SIZE;
    out->lfn_start_pos = lfn_count ? start : 0;
    out->lfn_count = lfn_count;
    return 0;
}

static int fat_delete_entry(fat_fs_t *fs, uint32_t dir_cluster,
                            const fat_dirent_t *e)
{
    uint64_t start = e->lfn_count ? e->lfn_start_pos : e->short_pos;
    uint32_t count = (uint32_t)e->lfn_count + 1;
    uint8_t raw[FAT_DENTRY_SIZE];

    for (uint32_t i = 0; i < count; i++) {
        if (fat_dir_read_raw_at(fs, dir_cluster,
                                start + (uint64_t)i * FAT_DENTRY_SIZE,
                                raw) < 0)
            return -1;
        raw[0] = FAT_DIRENT_DELETED;
        if (fat_dir_write_raw_at(fs, dir_cluster,
                                 start + (uint64_t)i * FAT_DENTRY_SIZE,
                                 raw) < 0)
            return -1;
    }
    return 0;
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

/* Split a root-relative path into its parent directory path and leaf name.
 * Returns leaf == "" when the path refers to the root directory. */
static int fat_split_path(const char *path, char *parent, size_t parent_size,
                          char *leaf, size_t leaf_size)
{
    char tmp[MAX_PATH_LEN];
    const char *p = path ? path : "";
    size_t len;
    char *slash;

    while (*p == '/')
        p++;
    len = strlen(p);
    if (len >= sizeof(tmp))
        return -1;
    memcpy(tmp, p, len + 1);
    while (len > 0 && tmp[len - 1] == '/')
        tmp[--len] = '\0';

    if (len == 0) {
        if (parent_size < 2 || leaf_size < 1)
            return -1;
        parent[0] = '/';
        parent[1] = '\0';
        leaf[0] = '\0';
        return 0;
    }

    slash = strrchr(tmp, '/');
    if (!slash) {
        if (parent_size < 2 || leaf_size < len + 1)
            return -1;
        parent[0] = '/';
        parent[1] = '\0';
        memcpy(leaf, tmp, len + 1);
        return 0;
    }
    *slash = '\0';
    const char *par = tmp[0] ? tmp : "/";
    if (strlen(par) + 1 > parent_size || strlen(slash + 1) + 1 > leaf_size)
        return -1;
    strcpy(parent, par);
    strcpy(leaf, slash + 1);
    return 0;
}

static int fat_resolve_parent(fat_fs_t *fs, const char *parent_path,
                              uint32_t *parent_cluster)
{
    fat_dirent_t pe;
    int is_root = 0;

    if (fat_resolve_path(fs, parent_path, &pe, &is_root) < 0)
        return -1;
    if (!(pe.attr & FAT_ATTR_DIRECTORY))
        return -1;
    if (is_root && fs->fat_type == 32)
        *parent_cluster = fs->root_cluster;
    else if (is_root)
        *parent_cluster = 0;
    else
        *parent_cluster = pe.first_cluster;
    if (fs->fat_type == 32 && !fat_cluster_valid(fs, *parent_cluster))
        return -1;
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

/* Write count bytes at offset, extending/allocating clusters as needed.
 * *first_cluster is updated when the file gains its first cluster. */
static int fat_write_file_data(fat_fs_t *fs, uint32_t *first_cluster,
                               uint32_t offset, const uint8_t *buf,
                               uint32_t count)
{
    uint32_t cluster_size = fs->cluster_size;
    uint32_t bytes = 0;

    if (count == 0)
        return 0;
    if ((uint64_t)offset + count > 0xFFFFFFFFu)
        return -1;

    while (bytes < count) {
        uint64_t pos = (uint64_t)offset + bytes;
        uint32_t cluster_index = (uint32_t)(pos / cluster_size);
        uint32_t cluster_off = (uint32_t)(pos % cluster_size);
        uint32_t cluster, sector, sec_off, chunk;
        uint8_t sec[FAT_SECTOR_SIZE];

        if (cluster_index >= fs->cluster_count)
            return bytes ? (int)bytes : -1;
        if (fat_ensure_cluster(fs, first_cluster, cluster_index,
                               &cluster) < 0)
            return bytes ? (int)bytes : -1;
        if (fat_cluster_to_sector(fs, cluster, &sector) < 0)
            return bytes ? (int)bytes : -1;
        sector += cluster_off / FAT_SECTOR_SIZE;
        sec_off = cluster_off % FAT_SECTOR_SIZE;
        chunk = count - bytes;
        if (chunk > FAT_SECTOR_SIZE - sec_off)
            chunk = FAT_SECTOR_SIZE - sec_off;
        if (chunk > cluster_size - cluster_off)
            chunk = cluster_size - cluster_off;
        if (fat_read_sector(fs, sector, sec) < 0)
            return bytes ? (int)bytes : -1;
        memcpy(sec + sec_off, buf + bytes, chunk);
        if (fat_write_sector(fs, sector, sec) < 0)
            return bytes ? (int)bytes : -1;
        bytes += chunk;
    }
    return (int)bytes;
}

/* Zero a byte range, allocating clusters as needed. */
static int fat_zero_file_range(fat_fs_t *fs, uint32_t *first_cluster,
                               uint32_t offset, uint32_t count)
{
    uint8_t zeros[FAT_SECTOR_SIZE];
    uint32_t done = 0;

    memset(zeros, 0, sizeof(zeros));
    while (done < count) {
        uint32_t chunk = count - done;
        if (chunk > sizeof(zeros))
            chunk = sizeof(zeros);
        if (fat_write_file_data(fs, first_cluster, offset + done,
                                zeros, chunk) < 0)
            return -1;
        done += chunk;
    }
    return 0;
}

/* Change a file's size, freeing or zero-allocating clusters as needed. */
static int fat_resize_file(fat_fs_t *fs, uint32_t *first_cluster,
                           uint32_t *size, uint32_t new_size)
{
    uint32_t old_size = *size;
    uint32_t cluster_size = fs->cluster_size;

    if (new_size > old_size) {
        if (fat_zero_file_range(fs, first_cluster, old_size,
                                new_size - old_size) < 0)
            return -1;
        *size = new_size;
        return 0;
    }
    if (new_size == old_size)
        return 0;

    if (new_size == 0) {
        if (fat_cluster_valid(fs, *first_cluster))
            fat_free_chain(fs, *first_cluster);
        *first_cluster = 0;
        *size = 0;
        return 0;
    }

    uint32_t keep = (new_size + cluster_size - 1) / cluster_size;
    uint32_t cluster = *first_cluster;
    if (!fat_cluster_valid(fs, cluster))
        return -1;
    for (uint32_t i = 0; i + 1 < keep; i++) {
        uint32_t next;
        int r = fat_next_cluster(fs, cluster, &next);
        if (r != 0)
            return -1;
        cluster = next;
    }
    uint32_t next;
    int r = fat_next_cluster(fs, cluster, &next);
    if (r == 0) {
        fat_free_chain(fs, next);
        if (fat_write_entry(fs, cluster, fat_eoc_value(fs)) < 0)
            return -1;
    } else if (r < 0) {
        return -1;
    }
    *size = new_size;
    return 0;
}

static void fat_fill_stat(uint8_t attr, uint32_t size, uint32_t inode,
                          const uint8_t *raw, stat_t *st)
{
    memset(st, 0, sizeof(*st));
    st->inode = inode;
    st->uid = 0;
    st->gid = 0;
    st->ctime = 0;
    st->atime = 0;
    st->mtime = 0;

    if (raw) {
        st->ctime = fat_dos_to_unix(fat_get_le16(raw + 16),
                                    fat_get_le16(raw + 14));
        st->atime = fat_dos_to_unix(fat_get_le16(raw + 18), 0);
        st->mtime = fat_dos_to_unix(fat_get_le16(raw + 24),
                                    fat_get_le16(raw + 22));
    }
    if (attr & FAT_ATTR_DIRECTORY) {
        st->type = DT_DIR;
        st->size = 0;
        st->mode = (attr & FAT_ATTR_READ_ONLY) ? 0555 : 0755;
    } else {
        st->type = DT_REG;
        st->size = size;
        st->mode = (attr & FAT_ATTR_READ_ONLY) ? 0444 : 0644;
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
    fat_fsinfo_init(fs);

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

static void fat_patch_dir_raw(fat_fs_t *fs, uint8_t raw[FAT_DENTRY_SIZE],
                              uint32_t first_cluster, uint32_t size)
{
    uint16_t hi = (fs->fat_type == 32)
                  ? (uint16_t)((first_cluster >> 16) & 0xFFFF) : 0;
    raw[20] = (uint8_t)(hi & 0xFF);
    raw[21] = (uint8_t)((hi >> 8) & 0xFF);
    raw[26] = (uint8_t)(first_cluster & 0xFF);
    raw[27] = (uint8_t)((first_cluster >> 8) & 0xFF);
    raw[28] = (uint8_t)(size & 0xFF);
    raw[29] = (uint8_t)((size >> 8) & 0xFF);
    raw[30] = (uint8_t)((size >> 16) & 0xFF);
    raw[31] = (uint8_t)((size >> 24) & 0xFF);
}

static int fat_sync_file_entry(fat_file_info_t *file)
{
    if (!file || !file->has_entry)
        return 0;
    fat_touch_entry(file->raw);
    fat_patch_dir_raw(file->fs, file->raw, file->first_cluster, file->size);
    return fat_dir_write_raw_at(file->fs, file->parent_cluster,
                                file->short_pos, file->raw);
}

static int fat_vfs_open(void *fs_private, const char *path, int flags,
                        uint32_t mode, void **file_private)
{
    fat_fs_t *fs = (fat_fs_t *)fs_private;
    fat_file_info_t *file;
    fat_dirent_t e;
    char parent_path[MAX_PATH_LEN];
    char leaf[FAT_MAX_NAME + 1];
    uint32_t parent_cluster = 0;
    int is_root = 0;

    (void)mode;

    if (!fs || !path || !file_private)
        return -1;
    if (fat_split_path(path, parent_path, sizeof(parent_path),
                       leaf, sizeof(leaf)) < 0)
        return -1;

    memset(&e, 0, sizeof(e));
    if (leaf[0] == '\0') {
        is_root = 1;
        e.attr = FAT_ATTR_DIRECTORY;
        e.first_cluster = (fs->fat_type == 32) ? fs->root_cluster : 0;
        e.size = 0;
        parent_cluster = e.first_cluster;
    } else {
        if (strcmp(leaf, ".") == 0 || strcmp(leaf, "..") == 0)
            return -1;
        if (fat_resolve_parent(fs, parent_path, &parent_cluster) < 0)
            return -1;
        if (fat_dir_lookup(fs, parent_cluster, leaf, &e) < 0) {
            if (!(flags & O_CREAT) || (flags & O_DIRECTORY))
                return -1;
            if (fat_create_entry(fs, parent_cluster, leaf, FAT_ATTR_ARCHIVE,
                                 0, 0, &e) < 0)
                return -1;
        } else {
            if ((flags & O_DIRECTORY) &&
                !(e.attr & FAT_ATTR_DIRECTORY))
                return -1;
            if ((e.attr & FAT_ATTR_DIRECTORY) &&
                (flags & O_ACCMODE) != O_RDONLY)
                return -1;
            if ((flags & O_ACCMODE) != O_RDONLY &&
                (e.attr & FAT_ATTR_READ_ONLY))
                return -1;
            if (flags & O_TRUNC) {
                if (e.attr & FAT_ATTR_DIRECTORY)
                    return -1;
                if (e.attr & FAT_ATTR_READ_ONLY)
                    return -1;
                if (fat_resize_file(fs, &e.first_cluster, &e.size, 0) < 0)
                    return -1;
                fat_touch_entry(e.raw);
                fat_patch_dir_raw(fs, e.raw, e.first_cluster, e.size);
                if (fat_dir_write_raw_at(fs, parent_cluster, e.short_pos,
                                         e.raw) < 0)
                    return -1;
            }
        }
    }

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
    file->parent_cluster = parent_cluster;
    file->short_pos = e.short_pos;
    file->has_entry = !is_root;
    if (!is_root)
        memcpy(file->raw, e.raw, FAT_DENTRY_SIZE);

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

static int fat_vfs_write(void *file_private, const void *buf, size_t count)
{
    fat_file_info_t *file = (fat_file_info_t *)file_private;
    uint64_t offset;
    uint32_t want;
    int r;

    if (!file || !buf)
        return -1;
    if (file->is_dir)
        return -1;
    if (file->attr & FAT_ATTR_READ_ONLY)
        return -1;
    if ((file->flags & O_ACCMODE) == O_RDONLY)
        return -1;
    if (file->offset < 0)
        return -1;
    if (count == 0)
        return 0;
    if (count > 0x7FFFFFFF)
        count = 0x7FFFFFFF;
    offset = (uint64_t)file->offset;
    if (offset + count > 0xFFFFFFFFu)
        return -1;

    if (offset > file->size) {
        if (fat_zero_file_range(file->fs, &file->first_cluster,
                                file->size, (uint32_t)(offset - file->size)) < 0)
            return -1;
        file->size = (uint32_t)offset;
    }
    want = (uint32_t)count;
    r = fat_write_file_data(file->fs, &file->first_cluster,
                            (uint32_t)offset, (const uint8_t *)buf, want);
    if (r < 0)
        return r;
    if ((uint64_t)offset + (uint32_t)r > file->size)
        file->size = (uint32_t)(offset + (uint32_t)r);
    file->offset += r;
    if (fat_sync_file_entry(file) < 0)
        return -1;
    return r;
}

static int fat_vfs_truncate(void *file_private, uint32_t length)
{
    fat_file_info_t *file = (fat_file_info_t *)file_private;

    if (!file || file->is_dir)
        return -1;
    if (file->attr & FAT_ATTR_READ_ONLY)
        return -1;
    if ((uint32_t)((file->flags & O_ACCMODE)) == O_RDONLY)
        return -1;
    if (fat_resize_file(file->fs, &file->first_cluster, &file->size,
                        length) < 0)
        return -1;
    if (fat_sync_file_entry(file) < 0)
        return -1;
    return 0;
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
    fat_fill_stat(e.attr, e.size, e.first_cluster, e.raw, st);
    return 0;
}

static int fat_vfs_fstat(void *file_private, stat_t *st)
{
    fat_file_info_t *file = (fat_file_info_t *)file_private;

    if (!file || !st)
        return -1;

    fat_fill_stat(file->attr, file->size, file->first_cluster, file->raw, st);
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
static int fat_dir_is_empty(fat_fs_t *fs, uint32_t dir_cluster)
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
            return 1;
        if (strcmp(e.name, ".") == 0 || strcmp(e.name, "..") == 0)
            continue;
        return 0;
    }
}

static int fat_dir_set_parent(fat_fs_t *fs, uint32_t dir_cluster,
                              uint32_t new_parent)
{
    fat_dir_iter_t it;
    uint8_t e[FAT_DENTRY_SIZE];

    if (fat_dir_iter_init(&it, fs, dir_cluster) < 0)
        return -1;
    for (;;) {
        int r = fat_dir_raw_next(&it, e);
        if (r <= 0)
            return -1;
        if (e[0] == FAT_DIRENT_END)
            return -1;
        if (e[0] == FAT_DIRENT_DELETED)
            continue;
        if ((e[11] & 0x0F) == FAT_ATTR_LFN)
            continue;
        if (e[0] == '.' && e[1] == '.') {
            e[20] = (uint8_t)((new_parent >> 16) & 0xFF);
            e[21] = (uint8_t)((new_parent >> 24) & 0xFF);
            e[26] = (uint8_t)(new_parent & 0xFF);
            e[27] = (uint8_t)((new_parent >> 8) & 0xFF);
            return fat_dir_write_raw_at(fs, dir_cluster, it.raw_pos, e);
        }
    }
}

static int fat_vfs_unlink(void *fs_private, const char *path)
{
    fat_fs_t *fs = (fat_fs_t *)fs_private;
    fat_dirent_t e;
    char parent_path[MAX_PATH_LEN];
    char leaf[FAT_MAX_NAME + 1];
    uint32_t parent_cluster;

    if (!fs || !path)
        return -1;
    if (fat_split_path(path, parent_path, sizeof(parent_path),
                       leaf, sizeof(leaf)) < 0 || leaf[0] == '\0' ||
        strcmp(leaf, ".") == 0 || strcmp(leaf, "..") == 0)
        return -1;
    if (fat_resolve_parent(fs, parent_path, &parent_cluster) < 0)
        return -1;
    if (fat_dir_lookup(fs, parent_cluster, leaf, &e) < 0)
        return -1;
    if (e.attr & FAT_ATTR_DIRECTORY)
        return -1;
    if (e.attr & FAT_ATTR_READ_ONLY)
        return -1;
    if (fat_delete_entry(fs, parent_cluster, &e) < 0)
        return -1;
    if (fat_cluster_valid(fs, e.first_cluster))
        fat_free_chain(fs, e.first_cluster);
    return 0;
}

static int fat_vfs_mkdir(void *fs_private, const char *path, uint32_t mode)
{
    fat_fs_t *fs = (fat_fs_t *)fs_private;
    fat_dirent_t e;
    char parent_path[MAX_PATH_LEN];
    char leaf[FAT_MAX_NAME + 1];
    uint32_t parent_cluster, new_cluster;
    uint8_t raw[FAT_DENTRY_SIZE], name11[11];

    (void)mode;
    if (!fs || !path)
        return -1;
    if (fat_split_path(path, parent_path, sizeof(parent_path),
                       leaf, sizeof(leaf)) < 0 || leaf[0] == '\0' ||
        strcmp(leaf, ".") == 0 || strcmp(leaf, "..") == 0)
        return -1;
    if (fat_resolve_parent(fs, parent_path, &parent_cluster) < 0)
        return -1;
    if (fat_dir_lookup(fs, parent_cluster, leaf, &e) == 0)
        return -1;
    if (fat_alloc_cluster(fs, &new_cluster) < 0)
        return -1;
    if (fat_create_entry(fs, parent_cluster, leaf, FAT_ATTR_DIRECTORY,
                         new_cluster, 0, &e) < 0) {
        fat_free_chain(fs, new_cluster);
        return -1;
    }
    memset(name11, ' ', sizeof(name11));
    name11[0] = '.';
    fat_build_short_entry(raw, name11, FAT_ATTR_DIRECTORY, new_cluster, 0);
    if (fat_dir_write_raw_at(fs, new_cluster, 0, raw) < 0)
        return -1;
    memset(name11, ' ', sizeof(name11));
    name11[0] = '.';
    name11[1] = '.';
    fat_build_short_entry(raw, name11, FAT_ATTR_DIRECTORY, parent_cluster, 0);
    if (fat_dir_write_raw_at(fs, new_cluster, FAT_DENTRY_SIZE, raw) < 0)
        return -1;
    return 0;
}

static int fat_vfs_rmdir(void *fs_private, const char *path)
{
    fat_fs_t *fs = (fat_fs_t *)fs_private;
    fat_dirent_t e;
    char parent_path[MAX_PATH_LEN];
    char leaf[FAT_MAX_NAME + 1];
    uint32_t parent_cluster;

    if (!fs || !path)
        return -1;
    if (fat_split_path(path, parent_path, sizeof(parent_path),
                       leaf, sizeof(leaf)) < 0 || leaf[0] == '\0' ||
        strcmp(leaf, ".") == 0 || strcmp(leaf, "..") == 0)
        return -1;
    if (fat_resolve_parent(fs, parent_path, &parent_cluster) < 0)
        return -1;
    if (fat_dir_lookup(fs, parent_cluster, leaf, &e) < 0)
        return -1;
    if (!(e.attr & FAT_ATTR_DIRECTORY))
        return -1;
    if (e.attr & FAT_ATTR_READ_ONLY)
        return -1;
    if (fat_dir_is_empty(fs, e.first_cluster) != 1)
        return -1;
    if (fat_delete_entry(fs, parent_cluster, &e) < 0)
        return -1;
    if (fat_cluster_valid(fs, e.first_cluster))
        fat_free_chain(fs, e.first_cluster);
    return 0;
}

static int fat_vfs_rename(void *fs_private, const char *old_path,
                          const char *new_path)
{
    fat_fs_t *fs = (fat_fs_t *)fs_private;
    fat_dirent_t olde, newe;
    char old_parent_path[MAX_PATH_LEN], new_parent_path[MAX_PATH_LEN];
    char old_leaf[FAT_MAX_NAME + 1], new_leaf[FAT_MAX_NAME + 1];
    uint32_t old_parent, new_parent;

    if (!fs || !old_path || !new_path)
        return -1;
    if (fat_split_path(old_path, old_parent_path, sizeof(old_parent_path),
                       old_leaf, sizeof(old_leaf)) < 0 ||
        fat_split_path(new_path, new_parent_path, sizeof(new_parent_path),
                       new_leaf, sizeof(new_leaf)) < 0)
        return -1;
    if (old_leaf[0] == '\0' || new_leaf[0] == '\0' ||
        strcmp(old_leaf, ".") == 0 || strcmp(old_leaf, "..") == 0 ||
        strcmp(new_leaf, ".") == 0 || strcmp(new_leaf, "..") == 0)
        return -1;
    if (fat_resolve_parent(fs, old_parent_path, &old_parent) < 0 ||
        fat_resolve_parent(fs, new_parent_path, &new_parent) < 0)
        return -1;
    if (fat_dir_lookup(fs, old_parent, old_leaf, &olde) < 0)
        return -1;
    if (olde.attr & FAT_ATTR_READ_ONLY)
        return -1;

    if (old_parent == new_parent && strcmp(old_leaf, new_leaf) == 0)
        return 0;

    if (fat_dir_lookup(fs, new_parent, new_leaf, &newe) == 0) {
        if (old_parent == new_parent &&
            newe.short_pos == olde.short_pos)
            return 0;
        if (newe.attr & FAT_ATTR_READ_ONLY)
            return -1;
        if (newe.attr & FAT_ATTR_DIRECTORY) {
            if (!(olde.attr & FAT_ATTR_DIRECTORY))
                return -1;
            if (fat_dir_is_empty(fs, newe.first_cluster) != 1)
                return -1;
        } else if (olde.attr & FAT_ATTR_DIRECTORY) {
            return -1;
        }
        if (fat_delete_entry(fs, new_parent, &newe) < 0)
            return -1;
        if (fat_cluster_valid(fs, newe.first_cluster))
            fat_free_chain(fs, newe.first_cluster);
    }

    if (fat_create_entry(fs, new_parent, new_leaf, olde.attr,
                         olde.first_cluster, olde.size, &newe) < 0)
        return -1;
    /* Rename must preserve creation/access/modification timestamps. */
    memcpy(newe.raw + 13, olde.raw + 13, 7);
    memcpy(newe.raw + 22, olde.raw + 22, 4);
    if (fat_dir_write_raw_at(fs, new_parent, newe.short_pos, newe.raw) < 0)
        return -1;
    if ((olde.attr & FAT_ATTR_DIRECTORY) && old_parent != new_parent) {
        if (fat_dir_set_parent(fs, olde.first_cluster, new_parent) < 0)
            return -1;
    }
    if (fat_delete_entry(fs, old_parent, &olde) < 0)
        return -1;
    return 0;
}

static int fat_vfs_chmod(void *fs_private, const char *path, uint32_t mode)
{
    fat_fs_t *fs = (fat_fs_t *)fs_private;
    fat_dirent_t e;
    char parent_path[MAX_PATH_LEN];
    char leaf[FAT_MAX_NAME + 1];
    uint32_t parent_cluster;

    if (!fs || !path)
        return -1;
    if (fat_split_path(path, parent_path, sizeof(parent_path),
                       leaf, sizeof(leaf)) < 0 || leaf[0] == '\0')
        return -1;
    if (fat_resolve_parent(fs, parent_path, &parent_cluster) < 0)
        return -1;
    if (fat_dir_lookup(fs, parent_cluster, leaf, &e) < 0)
        return -1;
    if ((mode & 0222) == 0)
        e.raw[11] |= FAT_ATTR_READ_ONLY;
    else
        e.raw[11] &= (uint8_t)~FAT_ATTR_READ_ONLY;
    return fat_dir_write_raw_at(fs, parent_cluster, e.short_pos, e.raw);
}

static int fat_vfs_fchmod(void *file_private, uint32_t mode)
{
    fat_file_info_t *file = (fat_file_info_t *)file_private;

    if (!file || !file->has_entry)
        return -1;
    if ((mode & 0222) == 0) {
        file->attr |= FAT_ATTR_READ_ONLY;
        file->raw[11] |= FAT_ATTR_READ_ONLY;
    } else {
        file->attr &= (uint8_t)~FAT_ATTR_READ_ONLY;
        file->raw[11] &= (uint8_t)~FAT_ATTR_READ_ONLY;
    }
    return fat_dir_write_raw_at(file->fs, file->parent_cluster,
                                file->short_pos, file->raw);
}

static void fat_set_entry_times(uint8_t raw[FAT_DENTRY_SIZE],
                                uint64_t atime, uint64_t mtime)
{
    uint16_t adate, mdate, mtime_dos, unused_time;

    fat_unix_to_dos(atime, &adate, &unused_time);
    fat_unix_to_dos(mtime, &mdate, &mtime_dos);
    raw[18] = (uint8_t)(adate & 0xFF);
    raw[19] = (uint8_t)(adate >> 8);
    raw[22] = (uint8_t)(mtime_dos & 0xFF);
    raw[23] = (uint8_t)(mtime_dos >> 8);
    raw[24] = (uint8_t)(mdate & 0xFF);
    raw[25] = (uint8_t)(mdate >> 8);
}

static int fat_vfs_utime(void *fs_private, const char *path,
                         uint64_t atime, uint64_t mtime)
{
    fat_fs_t *fs = (fat_fs_t *)fs_private;
    fat_dirent_t e;
    char parent_path[MAX_PATH_LEN];
    char leaf[FAT_MAX_NAME + 1];
    uint32_t parent_cluster;

    if (!fs || !path)
        return -1;
    if (fat_split_path(path, parent_path, sizeof(parent_path),
                       leaf, sizeof(leaf)) < 0 || leaf[0] == '\0')
        return -1;
    if (fat_resolve_parent(fs, parent_path, &parent_cluster) < 0)
        return -1;
    if (fat_dir_lookup(fs, parent_cluster, leaf, &e) < 0)
        return -1;
    if (e.attr & FAT_ATTR_READ_ONLY)
        return -1;
    fat_set_entry_times(e.raw, atime, mtime);
    return fat_dir_write_raw_at(fs, parent_cluster, e.short_pos, e.raw);
}

static int fat_vfs_futime(void *file_private, uint64_t atime, uint64_t mtime)
{
    fat_file_info_t *file = (fat_file_info_t *)file_private;

    if (!file || !file->has_entry)
        return -1;
    if (file->attr & FAT_ATTR_READ_ONLY)
        return -1;
    fat_set_entry_times(file->raw, atime, mtime);
    return fat_dir_write_raw_at(file->fs, file->parent_cluster,
                                file->short_pos, file->raw);
}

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
    .write    = fat_vfs_write,
    .seek     = fat_vfs_seek,
    .truncate = fat_vfs_truncate,
    .readdir  = fat_vfs_readdir,
    .mkdir    = fat_vfs_mkdir,
    .rmdir    = fat_vfs_rmdir,
    .unlink   = fat_vfs_unlink,
    .rename   = fat_vfs_rename,
    .chmod    = fat_vfs_chmod,
    .fchmod   = fat_vfs_fchmod,
    .utime    = fat_vfs_utime,
    .futime   = fat_vfs_futime,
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
