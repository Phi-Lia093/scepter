#ifndef KERNEL_EVENT_H
#define KERNEL_EVENT_H

#include <stdint.h>
#include <stddef.h>

#define EVENT_TYPE_EVENTFD 1
#define EVENT_TYPE_EPOLL   2
#define EVENT_TYPE_TIMERFD 3
#define EVENT_TYPE_SIGNALFD 4
#define EVENT_TYPE_MQ 5
#define EVENT_TYPE_INOTIFY 6
#define EVENT_TYPE_FANOTIFY 7
#define EVENT_TYPE_PERF 8
#define EVENT_TYPE_BPF 9
#define EVENT_TYPE_PIDFD 10
#define EVENT_TYPE_IO_URING 11
int bpf_close_obj(void *obj);

int event_read(void *obj, int type, void *buf, size_t count, int nonblock);
int event_write(void *obj, int type, const void *buf, size_t count, int nonblock);
int event_poll_obj(void *obj, int type, int flags);
void event_close_obj(void *obj, int type);
int event_ioctl(void *obj, int type, uint32_t cmd, uint32_t arg);
int event_mmap(void *obj, int type, uint32_t length, uint32_t *phys, uint32_t offset);
int io_uring_mmap(void *obj, uint32_t length, uint32_t offset, uint32_t *phys);
int io_uring_poll_obj(void *obj);
void io_uring_close_obj(void *obj);
void perf_timer_tick(void);
int perf_read(void *obj, int type, void *buf, size_t count);

int sys_eventfd(unsigned int initval, int flags);
int event_signal_fd(int fd, uint64_t val);
int sys_eventfd2(unsigned int initval, int flags);
int sys_epoll_create(int size);
int sys_epoll_create1(int flags);
int sys_epoll_ctl(int epfd, int op, int fd, void *event);
int sys_epoll_wait(int epfd, void *events, int maxevents, int timeout);
int sys_epoll_pwait(int epfd, void *events, int maxevents, int timeout,
                    const void *sigmask);
int sys_timerfd_create(int clockid, int flags);
int sys_timerfd_settime(int fd, int flags, void *new_value, void *old_value);
int sys_timerfd_gettime(int fd, void *value);
int sys_timerfd_settime64(int fd, int flags, void *new_value, void *old_value);
int sys_timerfd_gettime64(int fd, void *value);
int sys_signalfd(int fd, void *mask, size_t sigsetsize);
int sys_signalfd4(int fd, void *mask, size_t sigsetsize, int flags);
int sys_perf_event_open_legacy(void *attr, int pid, int cpu, int group_fd, unsigned long flags);

/* pidfd objects used by clone3(CLONE_PIDFD) and waitid(P_PIDFD). */
struct task_struct;
int pidfd_create_for(struct task_struct *target, int cloexec);
int pidfd_get_tgid(int fd, uint32_t *tgid);

#endif
