#ifndef KERNEL_LINUX_ABI_H
#define KERNEL_LINUX_ABI_H

/* Convert Linux i386 userspace flag values to the kernel's internal values and
 * back.  The internal VFS keeps its existing compact flag set; all user-facing
 * syscalls translate here. */

int linux_open_flags_to_kernel(int flags);
int kernel_open_flags_to_linux(int flags);

#endif /* KERNEL_LINUX_ABI_H */
