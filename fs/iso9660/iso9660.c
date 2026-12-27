/* ============================================================================
 * ISO 9660 (ECMA-119) Filesystem Driver - VFS Integration
 *
 * Read-only support for the basic Primary Volume Descriptor format:
 *   - volume descriptors at logical sector 16 (always 2048-byte sectors)
 *   - logical block sizes from 512 to 2048 in multiples of 512
 *   - directories spanning multiple logical blocks
 *   - ASCII identifiers with the ";N" version suffix and a trailing "."
 *     removed, looked up case-insensitively
 *
 * Supplementary volume descriptors (Joliet), Rock Ridge / SUSP system-use
 * data and multi-extent files are not interpreted.  An extended attribute
 * record is skipped by advancing the extent by its recorded block count.
 * ============================================================================ */

#include "fs/iso9660.h"
#include "fs/fs.h"
#include "driver/block/block.h"
#include "mm/slab.h"
#include "lib/printk.h"
#include "lib/string.h"
#include "errno.h"

/* ============================================================================
 * On-disk format constants
 * ============================================================================ */

/* Volume descriptors are always recorded in 2048-byte logical sectors. */
#define ISO9660_VD_SECTOR_SIZE      2048u
#define ISO9660_VD_FIRST_SECTOR     16u
/* Bound on how many descriptors are scanned before giving up. */
#define ISO9660_VD_MAX_COUNT        32u

#define ISO9660_LOGICAL_BLOCK_MIN   512u
#define ISO9660_LOGICAL_BLOCK_MAX   2048u
#define ISO9660_NAME_MAX            255u

/* Cap a single read() so its int return value cannot overflow. */
#define ISO9660_READ_MAX            0x7FFFFFFFu

/* Primary Volume Descriptor field offsets (bytes from its start). */
#define ISO9660_PVD_VOLUME_ID       40u
#define ISO9660_PVD_VOLUME_SPACE    80u
#define ISO9660_PVD_BLOCK_SIZE      128u
#define ISO9660_PVD_ROOT_RECORD     156u

#define ISO9660_VD_TYPE_PRIMARY     1u
#define ISO9660_VD_TYPE_TERMINATOR  255u

/* Directory record file flags. */
#define ISO9660_FLAG_DIR            0x02u

/* Linux's ISOFS_SUPER_MAGIC, used for statfs. */
#define ISO9660_SUPER_MAGIC         0x9660u

/* ============================================================================
 * In-memory structures
 * ============================================================================ */

/* One parsed directory record.  `name` points into the block buffer that
 * was used to parse it and is only valid while that buffer is alive. */
typedef struct {
    uint32_t extent;       /* first logical block of the file data */
    uint32_t size;         /* data length in bytes */
    uint32_t record_len;   /* total on-disk record length */
    uint32_t name_len;     /* length of the raw file identifier */
    uint8_t  flags;        /* ISO 9660 file flags */
    const uint8_t *name;   /* raw file identifier */
} iso9660_entry_t;

/* Parsed Primary Volume Descriptor. */
typedef struct {
    uint32_t block_size;
    uint32_t volume_blocks;
    uint32_t root_extent;
    uint32_t root_size;
    uint8_t  root_flags;
    char     label[33];
} iso9660_pvd_t;

/* Per-mount state. */
typedef struct {
    int      dev_id;
    int      part_id;
    uint32_t block_size;
    uint32_t volume_blocks;
    uint32_t root_extent;
    uint32_t root_size;
    uint8_t  root_flags;
    char     label[33];
} iso9660_fs_t;

/* Per-open-file state.  The block cache is kept here (rather than on the
 * kernel stack) so readdir() can resume between calls without re-reading. */
typedef struct {
    iso9660_fs_t *fs;
    uint32_t extent;       /* first logical block of the file data */
    uint32_t size;         /* data length in bytes */
    uint8_t  flags;        /* ISO 9660 file flags */
    int64_t  offset;       /* current byte offset for regular files */
    uint64_t dir_pos;      /* current byte offset into directory data */
    uint32_t cache_lba;    /* logical block number held in cache[] */
    int      cache_valid;
    char     path[MAX_PATH_LEN];                 /* relative path for getpath */
    uint8_t  cache[ISO9660_LOGICAL_BLOCK_MAX];   /* cached logical block */
} iso9660_file_t;

/* ============================================================================
 * Small helpers
 * ============================================================================ */

static uint16_t iso9660_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t iso9660_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static int iso9660_is_digit(unsigned char c)
{
    return c >= '0' && c <= '9';
}

/*
 * Remove the ISO 9660 version suffix (";1", ";2", ...) and one trailing
 * ".".  The self/parent identifiers "." and ".." are left untouched.
 * The string is modified in place.
 */
static void iso9660_normalize_name(char *name)
{
    size_t len = strlen(name);
    char *semi = strrchr(name, ';');

    if (semi) {
        size_t pos = (size_t)(semi - name);
        int suffix_ok = (pos + 1 < len);

        if (suffix_ok) {
            for (size_t i = pos + 1; i < len; i++) {
                if (!iso9660_is_digit((unsigned char)name[i])) {
                    suffix_ok = 0;
                    break;
                }
            }
        }
        if (suffix_ok) {
            len = pos;
            name[len] = '\0';
        }
    }

    if ((len == 1 && name[0] == '.') ||
        (len == 2 && name[0] == '.' && name[1] == '.'))
        return;

    if (len > 1 && name[len - 1] == '.')
        name[--len] = '\0';
}

/*
 * Convert a raw file identifier to the displayed/looked-up name.
 * ISO 9660 encodes "." as one 0x00 byte and ".." as one 0x01 byte; both
 * forms and their ASCII spellings are accepted.
 * Returns the decoded length, or 0 if there is no usable name.
 */
static uint32_t iso9660_decode_name(const uint8_t *raw, uint32_t raw_len,
                                    char *out, size_t out_size)
{
    size_t n;

    if (!raw || !out || raw_len == 0 || out_size < 2)
        return 0;

    if (raw_len == 1 && raw[0] == 0x00) {
        out[0] = '.';
        out[1] = '\0';
        return 1;
    }
    if (raw_len == 1 && raw[0] == 0x01) {
        if (out_size < 3)
            return 0;
        out[0] = '.';
        out[1] = '.';
        out[2] = '\0';
        return 2;
    }

    n = raw_len;
    if (n > out_size - 1)
        n = out_size - 1;
    memcpy(out, raw, n);
    out[n] = '\0';

    iso9660_normalize_name(out);
    return (uint32_t)strlen(out);
}

/* ASCII case-insensitive string equality. */
static int iso9660_name_equal(const char *a, const char *b)
{
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a;
        unsigned char cb = (unsigned char)*b;

        if (ca >= 'a' && ca <= 'z')
            ca = (unsigned char)(ca - ('a' - 'A'));
        if (cb >= 'a' && cb <= 'z')
            cb = (unsigned char)(cb - ('a' - 'A'));
        if (ca != cb)
            return 0;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

/* Copy a 32-byte, space-padded volume identifier, trimming padding. */
static void iso9660_copy_label(char *dst, size_t dst_size,
                               const uint8_t *src, size_t src_len)
{
    size_t len = 0;
    size_t start = 0;
    size_t n;

    while (len < src_len && src[len] != '\0')
        len++;
    while (len > 0 && src[len - 1] == ' ')
        len--;
    while (start < len && src[start] == ' ')
        start++;

    n = len - start;
    if (n > dst_size - 1)
        n = dst_size - 1;
    if (n > 0)
        memcpy(dst, src + start, n);
    dst[n] = '\0';
}

/* Read one logical block.  Translates the ISO logical block number into
 * 512-byte block-device sectors and bounds-checks it against the volume. */
static int iso9660_read_block(iso9660_fs_t *fs, uint32_t lba, void *buf)
{
    uint32_t sectors_per_block;
    uint64_t sector64;
    int ret;

    if (!fs || !buf)
        return -1;
    if (fs->block_size < ISO9660_LOGICAL_BLOCK_MIN ||
        fs->block_size > ISO9660_LOGICAL_BLOCK_MAX ||
        (fs->block_size % 512u) != 0)
        return -1;
    if (lba >= fs->volume_blocks)
        return -1;

    sectors_per_block = fs->block_size / 512u;
    sector64 = (uint64_t)lba * sectors_per_block;
    if (sector64 > 0xFFFFFFFFu)
        return -1;

    ret = bread(fs->dev_id, fs->part_id, buf, (uint32_t)sector64,
                sectors_per_block);
    if (ret < 0)
        return -1;
    /* A zero return is treated as success for compatibility; a positive
     * short read is an error. */
    if (ret > 0 && (uint32_t)ret != fs->block_size)
        return -1;
    return 0;
}

/*
 * Parse the directory record at `off` inside buf.
 *
 * `block_limit` is the number of valid bytes in this logical block; a
 * record may not cross it.  `block_size` is the filesystem's logical block
 * size and is used to validate the data extent.
 *
 * Returns  1 for a parsed record,
 *          0 for a zero length byte (padding: skip the rest of the block),
 *         -1 for a corrupt record or out-of-range extent.
 */
static int iso9660_parse_record(const uint8_t *buf, uint32_t block_limit,
                                uint32_t block_size, uint32_t volume_blocks,
                                uint32_t off, iso9660_entry_t *out)
{
    uint32_t record_len;
    uint32_t name_len;
    uint32_t raw_extent;
    uint32_t ext_attr_len;
    uint32_t size;
    uint64_t data_start;

    if (!buf || !out || off >= block_limit)
        return -1;

    record_len = buf[off];
    if (record_len == 0)
        return 0;
    if (record_len < 34u || off + record_len > block_limit)
        return -1;

    name_len = buf[off + 32];
    if (name_len == 0 || name_len > record_len - 33u)
        return -1;

    raw_extent = iso9660_le32(buf + off + 2);
    ext_attr_len = buf[off + 1];
    size = iso9660_le32(buf + off + 10);

    /* The extended attribute record, when present, occupies the first
     * blocks of the extent; the file data follows it. */
    data_start = (uint64_t)raw_extent + ext_attr_len;
    if (data_start > 0xFFFFFFFFu)
        return -1;

    if (size > 0) {
        uint64_t data_blocks =
            ((uint64_t)size + block_size - 1) / block_size;

        if (data_start >= volume_blocks)
            return -1;
        if (data_start + data_blocks > volume_blocks)
            return -1;
    }

    out->extent = (uint32_t)data_start;
    out->size = size;
    out->record_len = record_len;
    out->name_len = name_len;
    out->flags = buf[off + 25];
    out->name = buf + off + 33;
    return 1;
}

/* ============================================================================
 * Primary Volume Descriptor
 * ============================================================================ */

static int iso9660_parse_pvd(const uint8_t *buf, iso9660_pvd_t *pvd)
{
    uint32_t block_size;
    uint32_t volume_blocks;
    iso9660_entry_t root;
    int ret;

    if (!buf || !pvd)
        return -1;
    if (buf[0] != ISO9660_VD_TYPE_PRIMARY)
        return -1;
    if (memcmp(buf + 1, "CD001", 5) != 0)
        return -1;

    block_size = iso9660_le16(buf + ISO9660_PVD_BLOCK_SIZE);
    if (block_size < ISO9660_LOGICAL_BLOCK_MIN ||
        block_size > ISO9660_LOGICAL_BLOCK_MAX ||
        (block_size % 512u) != 0)
        return -1;

    volume_blocks = iso9660_le32(buf + ISO9660_PVD_VOLUME_SPACE);
    if (volume_blocks == 0)
        return -1;

    ret = iso9660_parse_record(buf, ISO9660_VD_SECTOR_SIZE, block_size,
                               volume_blocks, ISO9660_PVD_ROOT_RECORD, &root);
    if (ret != 1)
        return -1;

    pvd->block_size = block_size;
    pvd->volume_blocks = volume_blocks;
    pvd->root_extent = root.extent;
    pvd->root_size = root.size;
    /* The root is a directory by definition; tolerate a PVD that omits the
     * directory flag in its root record. */
    pvd->root_flags = (uint8_t)(root.flags | ISO9660_FLAG_DIR);
    iso9660_copy_label(pvd->label, sizeof(pvd->label),
                       buf + ISO9660_PVD_VOLUME_ID, 32);
    return 0;
}

/*
 * Scan the volume descriptor set starting at logical sector 16.  Boot,
 * supplementary (Joliet) and partition descriptors are skipped; the first
 * Primary Volume Descriptor is parsed.  Reading stops at the terminator or
 * after ISO9660_VD_MAX_COUNT descriptors.
 */
static int iso9660_read_pvd(int dev_id, int part_id, iso9660_pvd_t *pvd)
{
    uint8_t buf[ISO9660_VD_SECTOR_SIZE];

    if (!pvd)
        return -1;

    for (uint32_t i = 0; i < ISO9660_VD_MAX_COUNT; i++) {
        uint32_t sector = ISO9660_VD_FIRST_SECTOR * 4u + i * 4u;
        int ret = bread(dev_id, part_id, buf, sector, 4);

        if (ret < 0)
            return -1;
        if (ret > 0 && (uint32_t)ret != ISO9660_VD_SECTOR_SIZE)
            return -1;
        if (memcmp(buf + 1, "CD001", 5) != 0)
            return -1;

        if (buf[0] == ISO9660_VD_TYPE_PRIMARY)
            return iso9660_parse_pvd(buf, pvd);
        if (buf[0] == ISO9660_VD_TYPE_TERMINATOR)
            break;
    }
    return -1;
}

/* ============================================================================
 * Directory lookup
 * ============================================================================ */

/*
 * Find `name` in the directory at dir_extent/dir_size.  The lookup is
 * case-insensitive and both the requested name and on-disk identifiers have
 * their version suffix / trailing dot normalized.  Self and parent records
 * are skipped unless the requested name is "." or "..".
 */
static int iso9660_find_entry(iso9660_fs_t *fs, uint32_t dir_extent,
                              uint32_t dir_size, const char *name,
                              iso9660_entry_t *out)
{
    char wanted[ISO9660_NAME_MAX + 1];
    uint64_t dir_bytes;
    uint32_t num_blocks;
    uint8_t buf[ISO9660_LOGICAL_BLOCK_MAX];
    int want_dot;
    size_t name_len;

    if (!fs || !name || !out || dir_size == 0)
        return -1;

    name_len = strlen(name);
    if (name_len == 0 || name_len >= sizeof(wanted))
        return -1;
    memcpy(wanted, name, name_len + 1);
    iso9660_normalize_name(wanted);
    if (wanted[0] == '\0')
        return -1;

    want_dot = (strcmp(wanted, ".") == 0 || strcmp(wanted, "..") == 0);

    dir_bytes = dir_size;
    num_blocks = (uint32_t)((dir_bytes + fs->block_size - 1) /
                            fs->block_size);

    for (uint32_t b = 0; b < num_blocks; b++) {
        uint64_t block_start = (uint64_t)b * fs->block_size;
        uint32_t block_limit = fs->block_size;
        uint64_t lba;
        uint32_t off = 0;

        if (block_start + block_limit > dir_bytes)
            block_limit = (uint32_t)(dir_bytes - block_start);
        if (block_limit == 0)
            break;

        lba = (uint64_t)dir_extent + b;
        if (lba > 0xFFFFFFFFu)
            return -1;
        if (iso9660_read_block(fs, (uint32_t)lba, buf) < 0)
            return -1;

        while (off < block_limit) {
            iso9660_entry_t rec;
            char decoded[ISO9660_NAME_MAX + 1];
            int ret;
            int is_dot;

            ret = iso9660_parse_record(buf, block_limit, fs->block_size,
                                       fs->volume_blocks, off, &rec);
            if (ret < 0)
                return -1;
            if (ret == 0)
                break;

            if (iso9660_decode_name(rec.name, rec.name_len, decoded,
                                    sizeof(decoded)) > 0) {
                is_dot = (strcmp(decoded, ".") == 0 ||
                          strcmp(decoded, "..") == 0);
                if ((is_dot == want_dot) &&
                    iso9660_name_equal(decoded, wanted)) {
                    *out = rec;
                    return 0;
                }
            }
            off += rec.record_len;
        }
    }
    return -1;   /* not found */
}

/*
 * Resolve a path relative to the ISO root, component by component.
 * "." stays in the current directory, ".." follows the directory's parent
 * record (and stays at the root), other components are looked up.
 */
static int iso9660_resolve_path(iso9660_fs_t *fs, const char *path,
                                iso9660_entry_t *out)
{
    iso9660_entry_t cur;
    char path_copy[MAX_PATH_LEN];
    size_t path_len;
    char *p;

    if (!fs || !path || !out)
        return -1;

    path_len = strlen(path);
    if (path_len >= sizeof(path_copy))
        return -1;
    memcpy(path_copy, path, path_len + 1);

    cur.extent = fs->root_extent;
    cur.size = fs->root_size;
    cur.flags = (uint8_t)(fs->root_flags | ISO9660_FLAG_DIR);
    cur.record_len = 0;
    cur.name_len = 0;
    cur.name = NULL;

    p = path_copy;
    while (*p) {
        char *comp;

        while (*p == '/')
            p++;
        if (*p == '\0')
            break;

        comp = p;
        while (*p && *p != '/')
            p++;
        if (*p == '/')
            *p++ = '\0';

        if ((cur.flags & ISO9660_FLAG_DIR) == 0)
            return -1;

        if (strcmp(comp, ".") == 0)
            continue;

        if (strcmp(comp, "..") == 0) {
            /* At the root, ".." refers to the root itself. */
            if (cur.extent == fs->root_extent &&
                cur.size == fs->root_size)
                continue;
        }

        iso9660_entry_t next;
        if (iso9660_find_entry(fs, cur.extent, cur.size, comp, &next) < 0)
            return -1;
        cur = next;
    }

    *out = cur;
    return 0;
}

/* ============================================================================
 * VFS callbacks: mount / unmount / probe
 * ============================================================================ */

static int iso9660_mount(int dev_id, int part_id, void **fs_private)
{
    iso9660_pvd_t pvd;
    iso9660_fs_t *fs;

    if (!fs_private)
        return -1;

    if (iso9660_read_pvd(dev_id, part_id, &pvd) != 0) {
        printk("[iso9660] Invalid or missing Primary Volume Descriptor\n");
        return -1;
    }

    fs = (iso9660_fs_t *)kalloc(sizeof(*fs));
    if (!fs) {
        printk("[iso9660] Failed to allocate fs_info\n");
        return -1;
    }
    memset(fs, 0, sizeof(*fs));

    fs->dev_id = dev_id;
    fs->part_id = part_id;
    fs->block_size = pvd.block_size;
    fs->volume_blocks = pvd.volume_blocks;
    fs->root_extent = pvd.root_extent;
    fs->root_size = pvd.root_size;
    fs->root_flags = pvd.root_flags;
    memcpy(fs->label, pvd.label, sizeof(fs->label));

    *fs_private = fs;

    printk("[iso9660] Mounted '%s': %u logical blocks of %u bytes\n",
           fs->label, fs->volume_blocks, fs->block_size);
    return 0;
}

static int iso9660_unmount(void *fs_private)
{
    if (!fs_private)
        return -1;
    kfree(fs_private);
    return 0;
}

static int iso9660_probe(int dev_id, int part_id, fs_volume_info_t *info)
{
    iso9660_pvd_t pvd;

    if (!info)
        return -1;
    if (iso9660_read_pvd(dev_id, part_id, &pvd) != 0)
        return -1;

    memset(info->fstype, 0, sizeof(info->fstype));
    strncpy(info->fstype, "iso9660", sizeof(info->fstype) - 1);

    memset(info->label, 0, sizeof(info->label));
    strncpy(info->label, pvd.label, sizeof(info->label) - 1);

    memset(info->uuid, 0, sizeof(info->uuid));
    info->has_uuid = 0;
    return 0;
}

/* ============================================================================
 * VFS callbacks: open / close / read / seek
 * ============================================================================ */

/* Store the path used to open the file, rooted at "/". */
static int iso9660_store_path(iso9660_file_t *file, const char *path)
{
    const char *p = path;
    size_t len;
    size_t total;

    while (*p == '/')
        p++;
    if (strcmp(p, ".") == 0)
        p++;

    len = strlen(p);
    if (len + 2 > sizeof(file->path))
        return -1;

    file->path[0] = '/';
    memcpy(file->path + 1, p, len + 1);

    total = len + 1;
    while (total > 1 && file->path[total - 1] == '/')
        file->path[--total] = '\0';
    return 0;
}

static int iso9660_vfs_open(void *fs_private, const char *path, int flags,
                            uint32_t mode, void **file_private)
{
    iso9660_fs_t *fs = (iso9660_fs_t *)fs_private;
    iso9660_entry_t entry;
    iso9660_file_t *file;
    int acc_mode;
    int is_dir;

    (void)mode;

    if (!fs || !path || !file_private)
        return -1;

    /* Read-only filesystem: no write access, creation or truncation. */
    acc_mode = flags & O_ACCMODE;
    if (acc_mode == O_WRONLY || acc_mode == O_RDWR)
        return -1;
    if (flags & (O_CREAT | O_TRUNC))
        return -1;

    if (iso9660_resolve_path(fs, path, &entry) < 0)
        return -1;

    is_dir = (entry.flags & ISO9660_FLAG_DIR) != 0;
    if ((flags & O_DIRECTORY) && !is_dir)
        return -1;

    file = (iso9660_file_t *)kalloc(sizeof(*file));
    if (!file) {
        printk("[iso9660] Failed to allocate file info\n");
        return -1;
    }
    memset(file, 0, sizeof(*file));

    file->fs = fs;
    file->extent = entry.extent;
    file->size = entry.size;
    file->flags = entry.flags;
    file->offset = 0;
    file->dir_pos = 0;
    file->cache_lba = 0;
    file->cache_valid = 0;

    if (iso9660_store_path(file, path) < 0) {
        kfree(file);
        return -1;
    }

    *file_private = file;
    return 0;
}

static int iso9660_vfs_close(void *file_private)
{
    if (!file_private)
        return -1;
    kfree(file_private);
    return 0;
}

static int iso9660_vfs_read(void *file_private, void *buf, size_t count)
{
    iso9660_file_t *file = (iso9660_file_t *)file_private;
    iso9660_fs_t *fs;
    uint8_t *out = (uint8_t *)buf;
    uint64_t remaining;
    size_t done = 0;

    if (!file || !buf)
        return -1;
    if (file->flags & ISO9660_FLAG_DIR)
        return -1;
    if (file->offset < 0)
        return -1;

    fs = file->fs;
    if ((uint64_t)file->offset >= (uint64_t)file->size)
        return 0;

    remaining = (uint64_t)file->size - (uint64_t)file->offset;
    if ((uint64_t)count > remaining)
        count = (size_t)remaining;
    if (count > ISO9660_READ_MAX)
        count = ISO9660_READ_MAX;
    if (count == 0)
        return 0;

    while (done < count) {
        uint64_t pos = (uint64_t)file->offset + done;
        uint32_t block_index = (uint32_t)(pos / fs->block_size);
        uint32_t in_block = (uint32_t)(pos % fs->block_size);
        uint64_t lba64 = (uint64_t)file->extent + block_index;
        uint32_t chunk;

        if (lba64 > 0xFFFFFFFFu) {
            if (done > 0) {
                file->offset += (int64_t)done;
                return (int)done;
            }
            return -1;
        }

        if (!file->cache_valid || file->cache_lba != block_index) {
            if (iso9660_read_block(fs, (uint32_t)lba64, file->cache) < 0) {
                /* Keep the driver offset consistent with the bytes already
                 * handed to the caller. */
                if (done > 0) {
                    file->offset += (int64_t)done;
                    return (int)done;
                }
                return -1;
            }
            file->cache_lba = block_index;
            file->cache_valid = 1;
        }

        chunk = fs->block_size - in_block;
        if ((size_t)chunk > count - done)
            chunk = (uint32_t)(count - done);
        memcpy(out + done, file->cache + in_block, chunk);
        done += chunk;
    }

    file->offset += (int64_t)done;
    return (int)done;
}

static int iso9660_vfs_seek(void *file_private, int64_t offset, int whence,
                            int64_t *new_offset)
{
    iso9660_file_t *file = (iso9660_file_t *)file_private;
    int64_t target;

    if (!file || !new_offset)
        return -1;

    if (file->flags & ISO9660_FLAG_DIR) {
        switch (whence) {
        case SEEK_SET: target = offset; break;
        case SEEK_CUR: target = (int64_t)file->dir_pos + offset; break;
        case SEEK_END: target = (int64_t)file->size + offset; break;
        default: return -1;
        }
        if (target < 0)
            return -1;
        file->dir_pos = (uint64_t)target;
        *new_offset = target;
        return 0;
    }

    switch (whence) {
    case SEEK_SET: target = offset; break;
    case SEEK_CUR: target = file->offset + offset; break;
    case SEEK_END: target = (int64_t)file->size + offset; break;
    default: return -1;
    }
    if (target < 0)
        return -1;

    file->offset = target;
    *new_offset = target;
    return 0;
}

/* ============================================================================
 * VFS callback: readdir
 *
 * dir_pos is a byte offset into the directory data.  Records are packed
 * with variable lengths; a zero length byte means the rest of the current
 * logical block is padding and the next block is read.  The block cache in
 * file_private is retained across calls.
 * ============================================================================ */

static int iso9660_vfs_readdir(void *file_private, dirent_t *dirent)
{
    iso9660_file_t *file = (iso9660_file_t *)file_private;
    iso9660_fs_t *fs;

    if (!file || !dirent)
        return -1;
    if ((file->flags & ISO9660_FLAG_DIR) == 0)
        return -1;

    fs = file->fs;

    for (;;) {
        uint64_t block_start;
        uint64_t lba64;
        uint32_t block_index;
        uint32_t off;
        uint32_t block_limit;
        iso9660_entry_t rec;
        char decoded[ISO9660_NAME_MAX + 1];
        int ret;

        if (file->dir_pos >= (uint64_t)file->size)
            return 0;   /* end of directory */

        block_index = (uint32_t)(file->dir_pos / fs->block_size);
        off = (uint32_t)(file->dir_pos % fs->block_size);
        block_start = (uint64_t)block_index * fs->block_size;

        block_limit = fs->block_size;
        if (block_start + block_limit > (uint64_t)file->size)
            block_limit = (uint32_t)((uint64_t)file->size - block_start);

        lba64 = (uint64_t)file->extent + block_index;
        if (lba64 > 0xFFFFFFFFu)
            return -1;

        if (!file->cache_valid || file->cache_lba != block_index) {
            if (iso9660_read_block(fs, (uint32_t)lba64, file->cache) < 0)
                return -1;
            file->cache_lba = block_index;
            file->cache_valid = 1;
        }

        ret = iso9660_parse_record(file->cache, block_limit, fs->block_size,
                                   fs->volume_blocks, off, &rec);
        if (ret < 0)
            return -1;
        if (ret == 0) {
            /* Padding: skip the remainder of this logical block. */
            uint64_t next = block_start + fs->block_size;

            if (next <= file->dir_pos)
                return -1;   /* defensive: never spin */
            file->dir_pos = next;
            continue;
        }

        /* Advance before any skipping/returning so errors cannot loop. */
        file->dir_pos += rec.record_len;

        if (iso9660_decode_name(rec.name, rec.name_len, decoded,
                                sizeof(decoded)) == 0)
            continue;

        /* Self and parent entries are not reported by readdir. */
        if (strcmp(decoded, ".") == 0 || strcmp(decoded, "..") == 0)
            continue;

        memset(dirent, 0, sizeof(*dirent));
        strcpy(dirent->name, decoded);
        dirent->inode = rec.extent;
        dirent->type = (rec.flags & ISO9660_FLAG_DIR) ? DT_DIR : DT_REG;
        return 1;
    }
}

/* ============================================================================
 * VFS callbacks: stat / fstat / statfs / getpath
 * ============================================================================ */

static void iso9660_fill_stat(uint32_t extent, uint32_t size, uint8_t flags,
                              stat_t *st)
{
    memset(st, 0, sizeof(*st));
    st->size = size;
    st->inode = extent;
    st->uid = 0;
    st->gid = 0;
    if (flags & ISO9660_FLAG_DIR) {
        st->type = DT_DIR;
        st->mode = 0755;
    } else {
        st->type = DT_REG;
        st->mode = 0644;
    }
}

static int iso9660_vfs_stat(void *fs_private, const char *path, stat_t *st)
{
    iso9660_fs_t *fs = (iso9660_fs_t *)fs_private;
    iso9660_entry_t entry;

    if (!fs || !path || !st)
        return -1;
    if (iso9660_resolve_path(fs, path, &entry) < 0)
        return -1;

    iso9660_fill_stat(entry.extent, entry.size, entry.flags, st);
    return 0;
}

static int iso9660_vfs_fstat(void *file_private, stat_t *st)
{
    iso9660_file_t *file = (iso9660_file_t *)file_private;

    if (!file || !st)
        return -1;
    iso9660_fill_stat(file->extent, file->size, file->flags, st);
    return 0;
}

static int iso9660_vfs_statfs(void *fs_private, fs_statfs_t *st)
{
    iso9660_fs_t *fs = (iso9660_fs_t *)fs_private;

    if (!fs || !st)
        return -1;

    memset(st, 0, sizeof(*st));
    st->f_type = ISO9660_SUPER_MAGIC;
    st->f_bsize = fs->block_size;
    st->f_frsize = fs->block_size;
    st->f_blocks = fs->volume_blocks;
    st->f_bfree = 0;      /* read-only medium */
    st->f_bavail = 0;
    st->f_files = 0;      /* ISO 9660 has no inode table */
    st->f_ffree = 0;
    st->f_namelen = ISO9660_NAME_MAX;
    st->f_fsid = (uint32_t)(((uint32_t)fs->dev_id << 16) |
                            (uint32_t)fs->part_id);
    return 0;
}

static int iso9660_vfs_getpath(void *file_private, char *buf, size_t bufsize)
{
    iso9660_file_t *file = (iso9660_file_t *)file_private;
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
 * VFS callback table
 *
 * All mutating operations (write, truncate, mkdir, rmdir, unlink, rename,
 * link, symlink, chmod, mknod, utime, chown, ...) are deliberately NULL.
 * ============================================================================ */

static fs_ops_t iso_ops = {
    .mount   = iso9660_mount,
    .unmount = iso9660_unmount,
    .open    = iso9660_vfs_open,
    .close   = iso9660_vfs_close,
    .read    = iso9660_vfs_read,
    .seek    = iso9660_vfs_seek,
    .readdir = iso9660_vfs_readdir,
    .stat    = iso9660_vfs_stat,
    .fstat   = iso9660_vfs_fstat,
    .statfs  = iso9660_vfs_statfs,
    .getpath = iso9660_vfs_getpath,
    .probe   = iso9660_probe,
};

/* ============================================================================
 * Initialisation
 * ============================================================================ */

void iso9660_init(void)
{
    if (register_filesystem("iso9660", &iso_ops) < 0) {
        printk("[iso9660] FAILED to register filesystem type\n");
        return;
    }
    printk("[iso9660] ISO9660 filesystem driver registered\n");
}
