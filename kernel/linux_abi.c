/* ============================================================================
 * Linux i386 UAPI translations
 *
 * The kernel's internal VFS uses compact private flag values; userspace sees
 * the Linux i386 values.  Keep the translation at the syscall boundary so the
 * filesystem and drivers do not need to know about Linux's flag numbering.
 * ============================================================================ */

#include "kernel/linux_abi.h"
#include "linux/fcntl.h"
#include "linux/dirent.h"
#include "fs/fs.h"
#include "lib/string.h"
#include "errno.h"

int linux_open_flags_to_kernel(int flags)
{
    int kflags;

    switch (flags & LINUX_O_ACCMODE) {
        case LINUX_O_RDONLY:
            kflags = O_RDONLY;
            break;
        case LINUX_O_WRONLY:
            kflags = O_WRONLY;
            break;
        case LINUX_O_RDWR:
            kflags = O_RDWR;
            break;
        default:
            return -EINVAL;
    }

    if (flags & LINUX_O_CREAT)
        kflags |= O_CREAT;
    if (flags & LINUX_O_TRUNC)
        kflags |= O_TRUNC;
    if (flags & LINUX_O_APPEND)
        kflags |= O_APPEND;
    if (flags & LINUX_O_NONBLOCK)
        kflags |= O_NONBLOCK;
    if (flags & LINUX_O_DIRECTORY)
        kflags |= O_DIRECTORY;
    if (flags & LINUX_O_CLOEXEC)
        kflags |= O_CLOEXEC;
    if (flags & LINUX_O_NOFOLLOW)
        kflags |= O_NOFOLLOW;

    /* Flag semantics that the VFS cannot currently provide.  Reject rather
     * than silently changing the program's requested behavior.  O_TMPFILE
     * contains the O_DIRECTORY bit, so test the complete TMPFILE value. */
    /* O_NOFOLLOW is accepted: this VFS never follows symlinks. */
    if (flags & (LINUX_O_PATH | LINUX_O_DIRECT) ||
        (flags & LINUX_O_TMPFILE) == LINUX_O_TMPFILE)
        return -EINVAL;

    /* O_LARGEFILE, O_NOCTTY, O_NOATIME, O_SYNC and O_DSYNC are accepted as
     * hints; the current 32-bit VFS has no separate behavior for them. */

    return kflags;
}

void linux_stat64_from_stat(struct linux_stat64 *dst, const stat_t *src)
{
    if (!dst || !src)
        return;

    memset(dst, 0, sizeof(*dst));

    dst->st_dev = 0;
    dst->st_ino = src->inode;
    dst->st_nlink = (src->type == DT_DIR) ? 2 : 1;
    dst->st_uid = src->uid;
    dst->st_gid = src->gid;
    dst->st_rdev = 0;
    dst->st_size = (int64_t)src->size;
    dst->st_blksize = 4096;
    dst->st_blocks = ((uint64_t)src->size + 511u) / 512u;

    switch (src->type) {
        case DT_REG:    dst->st_mode = LINUX_S_IFREG; break;
        case DT_DIR:    dst->st_mode = LINUX_S_IFDIR; break;
        case DT_CHRDEV: dst->st_mode = LINUX_S_IFCHR; break;
        case DT_BLKDEV: dst->st_mode = LINUX_S_IFBLK; break;
        case DT_SYMLINK:dst->st_mode = LINUX_S_IFLNK; break;
        case DT_FIFO:   dst->st_mode = LINUX_S_IFIFO; break;
        default:        dst->st_mode = 0; break;
    }
    dst->st_mode |= (src->mode & 07777u);

    dst->st_atime_sec = (uint32_t)src->atime;
    dst->st_mtime_sec = (uint32_t)src->mtime;
    dst->st_ctime_sec = (uint32_t)src->ctime;
}

void linux_statx_from_stat(struct linux_statx *dst, const stat_t *src)
{
    if (!dst || !src)
        return;

    memset(dst, 0, sizeof(*dst));

    dst->stx_mask = LINUX_STATX_BASIC_STATS;
    dst->stx_blksize = 4096;
    dst->stx_nlink = (src->type == DT_DIR) ? 2 : 1;
    dst->stx_uid = src->uid;
    dst->stx_gid = src->gid;
    dst->stx_ino = src->inode;
    dst->stx_size = (uint64_t)src->size;
    dst->stx_blocks = ((uint64_t)src->size + 511u) / 512u;

    switch (src->type) {
        case DT_REG:    dst->stx_mode = LINUX_S_IFREG; break;
        case DT_DIR:    dst->stx_mode = LINUX_S_IFDIR; break;
        case DT_CHRDEV: dst->stx_mode = LINUX_S_IFCHR; break;
        case DT_BLKDEV: dst->stx_mode = LINUX_S_IFBLK; break;
        case DT_SYMLINK:dst->stx_mode = LINUX_S_IFLNK; break;
        case DT_FIFO:   dst->stx_mode = LINUX_S_IFIFO; break;
        default:        dst->stx_mode = 0; break;
    }
    dst->stx_mode |= (uint16_t)(src->mode & 07777u);

    dst->stx_atime.tv_sec = src->atime;
    dst->stx_mtime.tv_sec = src->mtime;
    dst->stx_ctime.tv_sec = src->ctime;
}

void linux_statfs64_from_statfs(struct linux_statfs64 *dst,
                                const fs_statfs_t *src)
{
    if (!dst || !src)
        return;

    memset(dst, 0, sizeof(*dst));
    dst->f_type = src->f_type;
    dst->f_bsize = src->f_bsize;
    dst->f_blocks = src->f_blocks;
    dst->f_bfree = src->f_bfree;
    dst->f_bavail = src->f_bavail;
    dst->f_files = src->f_files;
    dst->f_ffree = src->f_ffree;
    dst->f_fsid.__val[0] = (int32_t)src->f_fsid;
    dst->f_namelen = src->f_namelen;
    dst->f_frsize = src->f_frsize;
}

int linux_dtype_from_vfs(int vfs_type)
{
    switch (vfs_type) {
        case DT_REG:     return LINUX_DT_REG;
        case DT_DIR:     return LINUX_DT_DIR;
        case DT_CHRDEV:  return LINUX_DT_CHR;
        case DT_BLKDEV:  return LINUX_DT_BLK;
        case DT_SYMLINK: return LINUX_DT_LNK;
        case DT_FIFO:    return LINUX_DT_FIFO;
        default:         return LINUX_DT_UNKNOWN;
    }
}

int kernel_open_flags_to_linux(int flags)
{
    int lflags;

    switch (flags & O_ACCMODE) {
        case O_RDONLY:
            lflags = LINUX_O_RDONLY;
            break;
        case O_WRONLY:
            lflags = LINUX_O_WRONLY;
            break;
        case O_RDWR:
            lflags = LINUX_O_RDWR;
            break;
        default:
            lflags = 0;
            break;
    }

    if (flags & O_CREAT)
        lflags |= LINUX_O_CREAT;
    if (flags & O_TRUNC)
        lflags |= LINUX_O_TRUNC;
    if (flags & O_APPEND)
        lflags |= LINUX_O_APPEND;
    if (flags & O_NONBLOCK)
        lflags |= LINUX_O_NONBLOCK;
    if (flags & O_DIRECTORY)
        lflags |= LINUX_O_DIRECTORY;

    return lflags;
}
