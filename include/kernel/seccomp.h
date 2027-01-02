#ifndef KERNEL_SECCOMP_H
#define KERNEL_SECCOMP_H

#include <stdint.h>

struct task_struct;

/* Seccomp ABI constants (Linux i386). */
#define SECCOMP_SET_MODE_STRICT    0
#define SECCOMP_SET_MODE_FILTER    1
#define SECCOMP_GET_ACTION_AVAIL   2
#define SECCOMP_GET_NOTIF_SIZES    3

#define SECCOMP_MODE_DISABLED      0
#define SECCOMP_MODE_STRICT        1
#define SECCOMP_MODE_FILTER        2

#define SECCOMP_RET_KILL_THREAD    0x00000000u
#define SECCOMP_RET_KILL_PROCESS   0x80000000u
#define SECCOMP_RET_TRAP           0x00030000u
#define SECCOMP_RET_ERRNO          0x00050000u
#define SECCOMP_RET_USER_NOTIF     0x7fc00000u
#define SECCOMP_RET_TRACE          0x7ff00000u
#define SECCOMP_RET_LOG            0x7ffc0000u
#define SECCOMP_RET_ALLOW          0x7fff0000u
#define SECCOMP_RET_ACTION_FULL    0xffff0000u
#define SECCOMP_RET_DATA           0x0000ffffu

struct seccomp_data {
    int32_t  nr;
    uint32_t arch;
    uint64_t instruction_pointer;
    uint64_t args[6];
};

struct seccomp_filter;

int seccomp_fork(struct task_struct *child, struct task_struct *parent);
/* Returns 0 to execute the syscall.  Returns 1 when the syscall must be
 * skipped and *retval is the value to place in EAX (or the task exited). */
int seccomp_check_syscall(struct task_struct *t, int nr,
                          uint32_t a1, uint32_t a2, uint32_t a3,
                          uint32_t a4, uint32_t a5, uint32_t a6,
                          int *retval);
int sys_seccomp(unsigned int op, unsigned int flags, void *args);
int seccomp_prctl(int option, uint32_t arg2, uint32_t arg3,
                  uint32_t arg4, uint32_t arg5, int *handled);
void seccomp_release(struct task_struct *t);

#endif
