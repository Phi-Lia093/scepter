#ifndef _LINUX_FCNTL_H
#define _LINUX_FCNTL_H

/* *at() path constants (i386 Linux).  Open flags (O_*) are defined in
 * include/fs/fs.h using the Linux i386 values directly. */

#define LINUX_AT_FDCWD            (-100)
#define LINUX_AT_SYMLINK_NOFOLLOW 0x100
#define LINUX_AT_REMOVEDIR        0x200
#define LINUX_AT_EACCESS          0x200
#define LINUX_AT_EACCESS          0x200
#define LINUX_AT_SYMLINK_FOLLOW   0x400
#define LINUX_AT_NO_AUTOMOUNT     0x800
#define LINUX_AT_EMPTY_PATH       0x1000

#endif /* _LINUX_FCNTL_H */
