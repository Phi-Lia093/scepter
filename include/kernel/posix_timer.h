#ifndef KERNEL_POSIX_TIMER_H
#define KERNEL_POSIX_TIMER_H
#include <stdint.h>
int sys_timer_create(int clockid, void *sigevent, void *timerid);
int sys_timer_settime(int timerid, int flags, void *new_value, void *old_value);
int sys_timer_gettime(int timerid, void *value);
int sys_timer_settime64(int timerid, int flags, void *new_value, void *old_value);
int sys_timer_gettime64(int timerid, void *value);
int sys_timer_getoverrun(int timerid);
int sys_timer_delete(int timerid);
void posix_timer_tick(void);
void posix_timer_cleanup_tgid(uint32_t tgid);
#endif
