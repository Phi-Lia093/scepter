#ifndef KERNEL_NSFS_H
#define KERNEL_NSFS_H
#include <stdint.h>
int sys_setns(int fd, int nstype);
int procfs_ns_file_info(void *file_private, int *type, uint32_t *id, void **uts);
#endif
