#ifndef KERNEL_AIO_H
#define KERNEL_AIO_H
#include <stdint.h>
#include <stddef.h>
void aio_progress(void);
int sys_io_setup(unsigned nr, void *ctxp);
int sys_io_destroy(unsigned long ctx);
int sys_io_submit(unsigned long ctx, long nr, void *iocbpp);
int sys_io_getevents(unsigned long ctx, long min_nr, long nr, void *events, void *timeout);
int sys_io_cancel(unsigned long ctx, void *iocb, void *event);
#endif
