#ifndef KERNEL_IO_URING_H
#define KERNEL_IO_URING_H
#include <stdint.h>
#include <stddef.h>
int sys_io_uring_setup(unsigned entries, void *params);
int sys_io_uring_enter(int fd, unsigned to_submit, unsigned min_complete,
                       unsigned flags, void *sig, size_t sigsz);
int sys_io_uring_register(int fd, unsigned opcode, void *arg, unsigned nr_args);
int io_uring_mmap(void *obj, uint32_t length, uint32_t offset, uint32_t *phys);
int io_uring_poll_obj(void *obj);
void io_uring_close_obj(void *obj);
#endif
