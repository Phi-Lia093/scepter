#ifndef KERNEL_POSIX_MQ_H
#define KERNEL_POSIX_MQ_H
#include <stdint.h>
#include <stddef.h>
int sys_mq_open(const char *name, int oflag, int mode, void *attr);
int sys_mq_unlink(const char *name);
int sys_mq_timedsend(int mqd, const char *msg, size_t len, unsigned prio, void *timeout);
int sys_mq_timedreceive(int mqd, char *msg, size_t len, unsigned *prio, void *timeout);
int sys_mq_notify(int mqd, void *sigevent);
int sys_mq_getsetattr(int mqd, void *newattr, void *oldattr);
void posix_mq_close_handle(void *handle);
#endif
