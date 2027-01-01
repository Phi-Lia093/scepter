#ifndef KERNEL_INOTIFY_H
#define KERNEL_INOTIFY_H
#include <stdint.h>
int sys_fanotify_init(unsigned flags, unsigned event_f_flags);
int sys_fanotify_mark(int fd, unsigned flags, uint64_t mask, int dirfd, const char *path);
int sys_inotify_init(void);
int sys_inotify_init1(int flags);
int sys_inotify_add_watch(int fd, const char *path, uint32_t mask);
int sys_inotify_rm_watch(int fd, int wd);
#endif
