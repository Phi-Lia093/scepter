#ifndef _LINUX_DIRENT_H
#define _LINUX_DIRENT_H

#include <stdint.h>

/* Linux getdents64(2) record header.  d_name follows immediately and the
 * record length is rounded up to a multiple of four. */
struct linux_dirent64 {
    uint64_t d_ino;
    int64_t  d_off;
    uint16_t d_reclen;
    uint8_t  d_type;
    char     d_name[];
} __attribute__((packed));

#define LINUX_DT_UNKNOWN 0
#define LINUX_DT_FIFO    1
#define LINUX_DT_CHR     2
#define LINUX_DT_DIR     4
#define LINUX_DT_BLK     6
#define LINUX_DT_REG     8
#define LINUX_DT_LNK     10
#define LINUX_DT_SOCK    12

#endif /* _LINUX_DIRENT_H */
