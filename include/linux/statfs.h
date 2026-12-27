#ifndef _LINUX_STATFS_H
#define _LINUX_STATFS_H

#include <stdint.h>

/* Linux i386 struct statfs64 (84 bytes). */
struct linux_statfs64 {
    uint32_t f_type;
    uint32_t f_bsize;
    uint64_t f_blocks;
    uint64_t f_bfree;
    uint64_t f_bavail;
    uint64_t f_files;
    uint64_t f_ffree;
    struct {
        int32_t __val[2];
    } f_fsid;
    uint32_t f_namelen;
    uint32_t f_frsize;
    uint32_t f_flags;
    uint32_t f_spare[4];
} __attribute__((packed));

#endif /* _LINUX_STATFS_H */
