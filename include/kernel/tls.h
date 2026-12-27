#ifndef KERNEL_TLS_H
#define KERNEL_TLS_H

#include <stdint.h>

struct task_struct;

/* Linux i386 set_thread_area(2) / get_thread_area(2). */
int sys_set_thread_area(void *user_desc);
int sys_get_thread_area(void *user_desc);

/* Make the current task's TLS descriptor visible in the shared GDT entry. */
void tls_switch(struct task_struct *task);

#endif /* KERNEL_TLS_H */
