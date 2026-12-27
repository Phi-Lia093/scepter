#ifndef _LINUX_STAT_H
#define _LINUX_STAT_H

#include <stdint.h>

/* Linux i386 struct stat64 (96 bytes).  The explicit padding and packed
 * attribute preserve the exact 32-bit ABI alignment used by musl's kstat. */
struct linux_stat64 {
    uint64_t st_dev;
    uint8_t  __st_dev_padding[4];
    uint32_t __st_ino_truncated;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_rdev;
    uint8_t  __st_rdev_padding[4];
    int64_t  st_size;
    uint32_t st_blksize;
    uint64_t st_blocks;
    uint32_t st_atime_sec;
    uint32_t st_atime_nsec;
    uint32_t st_mtime_sec;
    uint32_t st_mtime_nsec;
    uint32_t st_ctime_sec;
    uint32_t st_ctime_nsec;
    uint64_t st_ino;
} __attribute__((packed));

#define LINUX_S_IFMT   0170000
#define LINUX_S_IFIFO  0010000
#define LINUX_S_IFCHR  0020000
#define LINUX_S_IFDIR  0040000
#define LINUX_S_IFBLK  0060000
#define LINUX_S_IFREG  0100000
#define LINUX_S_IFLNK  0120000

#endif /* _LINUX_STAT_H */
