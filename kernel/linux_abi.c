/* ============================================================================
 * Linux i386 UAPI translations
 *
 * The kernel's internal VFS uses compact private flag values; userspace sees
 * the Linux i386 values.  Keep the translation at the syscall boundary so the
 * filesystem and drivers do not need to know about Linux's flag numbering.
 * ============================================================================ */

#include "kernel/linux_abi.h"
#include "linux/fcntl.h"
#include "fs/fs.h"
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

    /* Flag semantics that the VFS cannot currently provide.  Reject rather
     * than silently changing the program's requested behavior. */
    if (flags & (LINUX_O_PATH | LINUX_O_TMPFILE | LINUX_O_DIRECT |
                 LINUX_O_NOFOLLOW))
        return -EINVAL;

    /* O_LARGEFILE, O_NOCTTY, O_NOATIME, O_SYNC and O_DSYNC are accepted as
     * hints; the current 32-bit VFS has no separate behavior for them. */

    return kflags;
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
