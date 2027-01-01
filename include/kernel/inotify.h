#ifndef KERNEL_INOTIFY_H
#define KERNEL_INOTIFY_H
#include <stdint.h>
int sys_inotify_init(void);
int sys_inotify_init1(int flags);
int sys_inotify_add_watch(int fd, const char *path, uint32_t mask);
int sys_inotify_rm_watch(int fd, int wd);
#endif
