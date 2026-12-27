#ifndef KERNEL_LINUX_ABI_H
#define KERNEL_LINUX_ABI_H

/* Convert Linux i386 userspace flag values to the kernel's internal values and
 * back.  The internal VFS keeps its existing compact flag set; all user-facing
 * syscalls translate here. */

int linux_open_flags_to_kernel(int flags);
int kernel_open_flags_to_linux(int flags);

#include "linux/stat.h"
#include "fs/fs.h"

/* Linux stat64/dirent64 conversions from the compact internal VFS records. */
void linux_stat64_from_stat(struct linux_stat64 *dst, const stat_t *src);
void linux_statx_from_stat(struct linux_statx *dst, const stat_t *src);
int linux_dtype_from_vfs(int vfs_type);

#endif /* KERNEL_LINUX_ABI_H */
