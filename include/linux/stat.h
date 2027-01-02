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
#define LINUX_S_IFSOCK 0140000

/* Linux i386 struct statx (256 bytes).  The kernel fills the basic-stat
 * subset; the spare area matches the unused tail of the UAPI structure. */
struct linux_statx_timestamp {
    int64_t  tv_sec;
    uint32_t tv_nsec;
    int32_t  __reserved;
} __attribute__((packed));

struct linux_statx {
    uint32_t stx_mask;
    uint32_t stx_blksize;
    uint64_t stx_attributes;
    uint32_t stx_nlink;
    uint32_t stx_uid;
    uint32_t stx_gid;
    uint16_t stx_mode;
    uint16_t __spare0;
    uint64_t stx_ino;
    uint64_t stx_size;
    uint64_t stx_blocks;
    uint64_t stx_attributes_mask;
    struct linux_statx_timestamp stx_atime;
    struct linux_statx_timestamp stx_btime;
    struct linux_statx_timestamp stx_ctime;
    struct linux_statx_timestamp stx_mtime;
    uint32_t stx_rdev_major;
    uint32_t stx_rdev_minor;
    uint32_t stx_dev_major;
    uint32_t stx_dev_minor;
    uint64_t __spare[14];
} __attribute__((packed));

#define LINUX_STATX_BASIC_STATS 0x000007ffu

#endif /* _LINUX_STAT_H */
