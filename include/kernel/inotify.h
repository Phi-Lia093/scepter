#ifndef KERNEL_INOTIFY_H
#define KERNEL_INOTIFY_H
#include <stdint.h>
#include <stddef.h>
#define IN_ACCESS 0x00000001u
#define IN_MODIFY 0x00000002u
#define IN_ATTRIB 0x00000004u
#define IN_CLOSE_WRITE 0x00000008u
#define IN_CLOSE_NOWRITE 0x00000010u
#define IN_OPEN 0x00000020u
#define IN_MOVED_FROM 0x00000040u
#define IN_MOVED_TO 0x00000080u
#define IN_CREATE 0x00000100u
#define IN_DELETE 0x00000200u
#define IN_ONLYDIR 0x01000000u
#define IN_DONT_FOLLOW 0x02000000u
#define IN_EXCL_UNLINK 0x04000000u
#define IN_MASK_ADD 0x20000000u
#define IN_ONESHOT 0x80000000u
#define IN_Q_OVERFLOW 0x00004000u
#define IN_IGNORED 0x00008000u
int sys_inotify_init(void);
int sys_inotify_init1(int flags);
int sys_inotify_add_watch(int fd, const char *path, uint32_t mask);
int sys_inotify_rm_watch(int fd, int wd);
int sys_fanotify_init(unsigned flags, unsigned event_f_flags);
int sys_fanotify_mark(int fd, unsigned flags, uint64_t mask, int dirfd, const char *path);
void inotify_notify(const char *path, uint32_t mask, const char *name);
void inotify_notify_move(const char *old_path, const char *new_path);
int inotify_read_obj(void *obj, void *buf, size_t count);
int inotify_poll_obj(void *obj);
void inotify_close_obj(void *obj);
#endif
