#ifndef KERNEL_MEMFD_H
#define KERNEL_MEMFD_H
#include <stdint.h>
#include "fs/fs.h"
int sys_memfd_create(const char *name, unsigned int flags);
int memfd_write_allowed(open_file_t *file);
int memfd_truncate_allowed(open_file_t *file, int fd, uint32_t length);
int memfd_mmap_allowed(open_file_t *file, int flags, int prot);
int memfd_add_seals(open_file_t *file, uint32_t seals);
int memfd_get_seals(open_file_t *file);
#endif
