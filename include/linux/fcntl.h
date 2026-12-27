#ifndef _LINUX_FCNTL_H
#define _LINUX_FCNTL_H

/* Linux i386 open(2) flag values.  These are the userspace ABI; the kernel's
 * internal VFS flags remain in include/fs/fs.h and are translated at syscall
 * boundaries. */

#define LINUX_O_ACCMODE     0x00000003
#define LINUX_O_RDONLY      0x00000000
#define LINUX_O_WRONLY      0x00000001
#define LINUX_O_RDWR        0x00000002

#define LINUX_O_CREAT       0x00000040
#define LINUX_O_EXCL        0x00000080
#define LINUX_O_NOCTTY      0x00000100
#define LINUX_O_TRUNC       0x00000200
#define LINUX_O_APPEND      0x00000400
#define LINUX_O_NONBLOCK    0x00000800
#define LINUX_O_DSYNC       0x00001000
#define LINUX_O_DIRECT      0x00004000
#define LINUX_O_LARGEFILE   0x00008000
#define LINUX_O_DIRECTORY   0x00010000
#define LINUX_O_NOFOLLOW    0x00020000
#define LINUX_O_NOATIME     0x00040000
#define LINUX_O_CLOEXEC     0x00080000
#define LINUX_O_SYNC        0x00101000
#define LINUX_O_PATH        0x00200000
#define LINUX_O_TMPFILE     0x00410000

/* *at() path constants (i386 Linux). */
#define LINUX_AT_FDCWD            (-100)
#define LINUX_AT_SYMLINK_NOFOLLOW 0x100
#define LINUX_AT_REMOVEDIR        0x200
#define LINUX_AT_SYMLINK_FOLLOW   0x400
#define LINUX_AT_NO_AUTOMOUNT     0x800
#define LINUX_AT_EMPTY_PATH       0x1000

#endif /* _LINUX_FCNTL_H */
