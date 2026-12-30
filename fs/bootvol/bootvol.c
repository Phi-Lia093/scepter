/* ============================================================================
 * Boot volume filesystem ("bootvol") - VFS integration
 *
 * The boot volume has fixed files bcb, kernel.img and initrd.img.  Existing
 * files may be overwritten within their fixed size (self-update), but the
 * driver refuses creation, deletion, directories and any size change.
 * initrd.img is a regular in-place read/write file (the current gzip-cpio
 * initramfs image); bcb and kernel.img are likewise overwritable only inside
 * their fixed capacities.
 * ============================================================================ */

#include "fs/bootvol.h"
#include "fs/fs.h"
#include "bootfs.h"
#include "boot_control_block.h"
#include "driver/block/block.h"
#include "mm/slab.h"
#include "lib/printk.h"
#include "lib/string.h"
#include "errno.h"
#include <stddef.h>

typedef struct {
    int dev_id;
    int part_id;
    uint32_t total_sectors;
    bootfs_file_t files[BOOTFS_MAX_FILES];
    int bcb_idx;
    int kernel_idx;
    int initrd_idx;
} bootvol_fs_t;

typedef struct {
    bootvol_fs_t *fs;
    int file_idx;       /* -1 for the root directory */
    int is_dir;
    int flags;
    uint32_t offset;
    uint32_t dir_index;
    char path[MAX_PATH_LEN];
} bootvol_file_t;

static int bootvol_read_sector(bootvol_fs_t *fs, uint32_t sector, void *buf)
{
    int r = bread(fs->dev_id, fs->part_id, buf, sector, 1);
    return (r >= 0) ? 0 : -1;
}

static int bootvol_name_eq(const char *a, const char *b)
{
    for (unsigned i = 0; i < BOOTFS_NAME_LEN; i++) {
        if (a[i] != b[i])
            return 0;
        if (a[i] == '\0')
            return 1;
    }
    return 1;
}

static int bootvol_probe(int dev_id, int part_id, fs_volume_info_t *info)
{
    uint8_t sector[BOOTFS_BLOCK_SIZE];
    bootfs_super_t *sup = (bootfs_super_t *)sector;

    if (!info)
        return -1;
    if (bread(dev_id, part_id, sector, 0, 1) < 0)
        return -1;
    if (sup->magic != BOOTFS_MAGIC || sup->version != BOOTFS_VERSION ||
        sup->block_size != BOOTFS_BLOCK_SIZE ||
        sup->file_count != BOOTFS_MAX_FILES ||
        sup->total_sectors == 0)
        return -1;
    info->label[0] = '\0';
    info->uuid[0] = '\0';
    info->has_uuid = 0;
    return 0;
}

static int bootvol_mount(int dev_id, int part_id, void **out)
{
    uint8_t sector[BOOTFS_BLOCK_SIZE];
    bootfs_super_t *sup = (bootfs_super_t *)sector;
    bootvol_fs_t *fs;
    int bcb = -1, kernel = -1, initrd = -1;

    if (!out)
        return -1;
    if (bread(dev_id, part_id, sector, 0, 1) < 0)
        return -1;
    if (sup->magic != BOOTFS_MAGIC || sup->version != BOOTFS_VERSION ||
        sup->block_size != BOOTFS_BLOCK_SIZE ||
        sup->file_count != BOOTFS_MAX_FILES ||
        sup->total_sectors == 0)
        return -1;

    for (int i = 0; i < (int)BOOTFS_MAX_FILES; i++) {
        bootfs_file_t *f = &sup->files[i];
        if (f->size == 0 || f->start_sector >= sup->total_sectors)
            return -1;
        uint32_t secs = (f->size + 511u) / 512u;
        if (secs > sup->total_sectors - f->start_sector)
            return -1;
        if (bootvol_name_eq(f->name, "bcb"))
            bcb = i;
        else if (bootvol_name_eq(f->name, "kernel.img"))
            kernel = i;
        else if (bootvol_name_eq(f->name, "initrd.img"))
            initrd = i;
        else
            return -1;
    }
    if (bcb < 0 || kernel < 0 || initrd < 0)
        return -1;
    if (sup->files[bcb].size < BOOT_CONTROL_BLOCK_SIZE)
        return -1;

    fs = (bootvol_fs_t *)kalloc(sizeof(*fs));
    if (!fs)
        return -1;
    memset(fs, 0, sizeof(*fs));
    fs->dev_id = dev_id;
    fs->part_id = part_id;
    fs->total_sectors = sup->total_sectors;
    fs->bcb_idx = bcb;
    fs->kernel_idx = kernel;
    fs->initrd_idx = initrd;
    for (int i = 0; i < (int)BOOTFS_MAX_FILES; i++)
        fs->files[i] = sup->files[i];
    *out = fs;
    return 0;
}

static int bootvol_unmount(void *fs_private)
{
    kfree(fs_private);
    return 0;
}

static int bootvol_lookup(bootvol_fs_t *fs, const char *path)
{
    if (!path)
        return -1;
    if (path[0] == '/')
        path++;
    if (path[0] == '\0' || strcmp(path, ".") == 0)
        return -1;     /* root: handled by the caller */
    if (strchr(path, '/'))
        return -1;
    if (strcmp(path, "bcb") == 0)
        return fs->bcb_idx;
    if (strcmp(path, "kernel.img") == 0)
        return fs->kernel_idx;
    if (strcmp(path, "initrd.img") == 0)
        return fs->initrd_idx;
    return -1;
}

static int bootvol_normalize_path(const char *path, int file_idx,
                                  char *out, size_t outsz)
{
    const char *p = path ? path : "";
    while (*p == '/')
        p++;
    if (file_idx < 0) {
        if (outsz < 2)
            return -1;
        out[0] = '/';
        out[1] = '\0';
        return 0;
    }
    if ((size_t)strlen(p) + 2 > outsz)
        return -1;
    out[0] = '/';
    strcpy(out + 1, p);
    return 0;
}

static int bootvol_vfs_open(void *fs_private, const char *path, int flags,
                            uint32_t mode, void **file_private)
{
    bootvol_fs_t *fs = (bootvol_fs_t *)fs_private;
    bootvol_file_t *file;
    int idx;

    (void)mode;
    if (!fs || !file_private || !path)
        return -1;
    file = (bootvol_file_t *)kalloc(sizeof(*file));
    if (!file)
        return -1;
    memset(file, 0, sizeof(*file));
    file->fs = fs;
    file->flags = flags;

    const char *p = path;
    while (*p == '/')
        p++;
    if (*p == '\0' || strcmp(p, ".") == 0) {
        /* Root directory. */
        if ((flags & O_ACCMODE) != O_RDONLY) {
            kfree(file);
            return -1;
        }
        if (flags & O_TRUNC) {
            kfree(file);
            return -1;
        }
        file->file_idx = -1;
        file->is_dir = 1;
        bootvol_normalize_path(path, -1, file->path, sizeof(file->path));
        *file_private = file;
        return 0;
    }

    idx = bootvol_lookup(fs, path);
    if (idx < 0) {
        /* Creation is never allowed. */
        kfree(file);
        return -1;
    }
    if (flags & O_DIRECTORY) {
        kfree(file);
        return -1;
    }
    if (flags & O_TRUNC) {
        /* Truncate would change the fixed file size. */
        kfree(file);
        return -1;
    }
    file->file_idx = idx;
    file->is_dir = 0;
    if ((flags & O_APPEND) != 0)
        file->offset = fs->files[idx].size;
    if (bootvol_normalize_path(path, idx, file->path,
                               sizeof(file->path)) < 0) {
        kfree(file);
        return -1;
    }
    *file_private = file;
    return 0;
}

static int bootvol_vfs_close(void *file_private)
{
    if (!file_private)
        return -1;
    kfree(file_private);
    return 0;
}

static int bootvol_vfs_read(void *file_private, void *buf, size_t count)
{
    bootvol_file_t *file = (bootvol_file_t *)file_private;
    uint8_t sec[512];
    uint8_t *out = (uint8_t *)buf;
    uint32_t size, done = 0;

    if (!file || !buf || file->is_dir)
        return -1;
    size = file->fs->files[file->file_idx].size;
    if (file->offset >= size)
        return 0;
    if (count > (size_t)(size - file->offset))
        count = (size_t)(size - file->offset);
    if (count == 0)
        return 0;

    while (done < count) {
        uint32_t off = file->offset + done;
        uint32_t sector = file->fs->files[file->file_idx].start_sector +
                          off / 512u;
        uint32_t skip = off % 512u;
        uint32_t n = 512u - skip;
        if (n > count - done)
            n = (uint32_t)(count - done);
        if (bootvol_read_sector(file->fs, sector, sec) < 0)
            return done ? (int)done : -1;
        memcpy(out + done, sec + skip, n);
        done += n;
    }
    file->offset += done;
    return (int)done;
}

static int bootvol_vfs_write(void *file_private, const void *buf,
                             size_t count)
{
    bootvol_file_t *file = (bootvol_file_t *)file_private;
    const uint8_t *in = (const uint8_t *)buf;
    uint8_t sec[512];
    uint32_t size, done = 0;

    if (!file || !buf || file->is_dir)
        return -1;
    if ((file->flags & O_ACCMODE) == O_RDONLY)
        return -1;
    size = file->fs->files[file->file_idx].size;
    if (file->offset >= size)
        return -1;          /* deny size extension */
    if (count > (size_t)(size - file->offset))
        return -1;          /* deny size change, not just truncation */

    while (done < count) {
        uint32_t off = file->offset + done;
        uint32_t sector = file->fs->files[file->file_idx].start_sector +
                          off / 512u;
        uint32_t skip = off % 512u;
        uint32_t n = 512u - skip;
        if (n > count - done)
            n = (uint32_t)(count - done);
        if (bootvol_read_sector(file->fs, sector, sec) < 0)
            return done ? (int)done : -1;
        memcpy(sec + skip, in + done, n);
        int r = bwrite(file->fs->dev_id, file->fs->part_id, sec, sector, 1);
        if (r < 0)
            return done ? (int)done : -1;
        done += n;
    }
    file->offset += done;
    return (int)done;
}

static int bootvol_vfs_seek(void *file_private, int64_t offset, int whence,
                            int64_t *new_offset)
{
    bootvol_file_t *file = (bootvol_file_t *)file_private;
    int64_t target;

    if (!file || !new_offset)
        return -1;
    if (file->is_dir) {
        switch (whence) {
        case SEEK_SET: target = offset; break;
        case SEEK_CUR: target = (int64_t)file->dir_index + offset; break;
        case SEEK_END: target = BOOTFS_MAX_FILES + offset; break;
        default: return -1;
        }
        if (target < 0)
            return -1;
        file->dir_index = (uint32_t)target;
        *new_offset = target;
        return 0;
    }
    uint32_t size = file->fs->files[file->file_idx].size;
    switch (whence) {
    case SEEK_SET: target = offset; break;
    case SEEK_CUR: target = (int64_t)file->offset + offset; break;
    case SEEK_END: target = (int64_t)size + offset; break;
    default: return -1;
    }
    if (target < 0)
        return -1;
    file->offset = (uint32_t)target;
    *new_offset = target;
    return 0;
}

static int bootvol_vfs_readdir(void *file_private, dirent_t *dirent)
{
    bootvol_file_t *file = (bootvol_file_t *)file_private;

    if (!file || !dirent || !file->is_dir)
        return -1;
    if (file->dir_index >= BOOTFS_MAX_FILES)
        return 0;
    int idx;
    const char *name;
    if (file->dir_index == 0) {
        idx = file->fs->bcb_idx;
        name = "bcb";
    } else if (file->dir_index == 1) {
        idx = file->fs->kernel_idx;
        name = "kernel.img";
    } else {
        idx = file->fs->initrd_idx;
        name = "initrd.img";
    }
    memset(dirent, 0, sizeof(*dirent));
    strncpy(dirent->name, name, sizeof(dirent->name) - 1);
    dirent->type = DT_REG;
    dirent->inode = (uint32_t)idx + 1;
    file->dir_index++;
    return 1;
}

static int bootvol_fill_stat(bootvol_fs_t *fs, int idx, stat_t *st)
{
    memset(st, 0, sizeof(*st));
    if (idx < 0) {
        st->type = DT_DIR;
        st->mode = 0755;
        st->size = 0;
        return 0;
    }
    st->type = DT_REG;
    st->size = fs->files[idx].size;
    st->mode = 0644;
    st->inode = (uint32_t)idx + 1;
    return 0;
}

static int bootvol_vfs_stat(void *fs_private, const char *path, stat_t *st)
{
    bootvol_fs_t *fs = (bootvol_fs_t *)fs_private;
    const char *p = path ? path : "";
    int idx;

    if (!fs || !st)
        return -1;
    while (*p == '/')
        p++;
    if (*p == '\0' || strcmp(p, ".") == 0)
        return bootvol_fill_stat(fs, -1, st);
    idx = bootvol_lookup(fs, path);
    if (idx < 0)
        return -1;
    return bootvol_fill_stat(fs, idx, st);
}

static int bootvol_vfs_fstat(void *file_private, stat_t *st)
{
    bootvol_file_t *file = (bootvol_file_t *)file_private;
    if (!file || !st)
        return -1;
    return bootvol_fill_stat(file->fs, file->file_idx, st);
}

static int bootvol_vfs_statfs(void *fs_private, fs_statfs_t *st)
{
    bootvol_fs_t *fs = (bootvol_fs_t *)fs_private;
    if (!fs || !st)
        return -1;
    memset(st, 0, sizeof(*st));
    st->f_type = BOOTFS_MAGIC;
    st->f_bsize = BOOTFS_BLOCK_SIZE;
    st->f_frsize = BOOTFS_BLOCK_SIZE;
    st->f_blocks = fs->total_sectors;
    st->f_bfree = 0;
    st->f_bavail = 0;
    st->f_files = BOOTFS_MAX_FILES;
    st->f_ffree = 0;
    st->f_namelen = BOOTFS_NAME_LEN - 1;
    st->f_fsid = (uint32_t)((fs->dev_id << 16) | fs->part_id);
    return 0;
}

static int bootvol_vfs_getpath(void *file_private, char *buf, size_t bufsize)
{
    bootvol_file_t *file = (bootvol_file_t *)file_private;
    if (!file || !buf)
        return -1;
    size_t len = strlen(file->path);
    if (len + 1 > bufsize)
        return -1;
    memcpy(buf, file->path, len + 1);
    return 0;
}

static fs_ops_t bootvol_ops = {
    .mount   = bootvol_mount,
    .unmount = bootvol_unmount,
    .open    = bootvol_vfs_open,
    .close   = bootvol_vfs_close,
    .read    = bootvol_vfs_read,
    .write   = bootvol_vfs_write,
    .seek    = bootvol_vfs_seek,
    .readdir = bootvol_vfs_readdir,
    .stat    = bootvol_vfs_stat,
    .fstat   = bootvol_vfs_fstat,
    .statfs  = bootvol_vfs_statfs,
    .getpath = bootvol_vfs_getpath,
    .probe   = bootvol_probe,
    /* No truncate/mkdir/rmdir/unlink/rename/link/symlink/mknod/chmod/
     * chown/utime ops: all of those are denied by the VFS. */
};

void bootvol_init(void)
{
    if (register_filesystem("bootvol", &bootvol_ops) < 0) {
        printk("[bootvol] failed to register filesystem\n");
        return;
    }
    printk("[bootvol] boot volume filesystem registered\n");
}
