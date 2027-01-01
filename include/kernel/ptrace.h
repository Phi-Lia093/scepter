/* ============================================================================
 * ptrace(2) support for i386 Linux 2.6.32 semantics
 * ============================================================================ */
#ifndef KERNEL_PTRACE_H
#define KERNEL_PTRACE_H

#include <stdint.h>
#include "abi.h"

struct task_struct;
struct linux_siginfo;

/* Stop kinds recorded while a tracee is stopped for its tracer. */
#define PTRACE_STOP_NONE    0
#define PTRACE_STOP_SIGNAL  1
#define PTRACE_STOP_SYSCALL 2
#define PTRACE_STOP_EVENT   3

int sys_ptrace(int request, int pid, void *addr, void *data);

/* Called from signal delivery before a caught/default action is performed. */
int ptrace_signal_stop(struct task_struct *task, int sig,
                       const struct linux_siginfo *info, registers_t *regs);

/* Called for a user-mode #DB while the task is traced (single-step). */
void ptrace_trap_stop(struct task_struct *task, registers_t *regs);

/* Single-block helper: returns 1 to keep stepping, 0 when a branch stop is due. */
int ptrace_singleblock_step(struct task_struct *task, registers_t *regs);

/* Called at syscall entry/exit while PTRACE_SYSCALL mode is active. */
void ptrace_syscall_entry(struct task_struct *task, registers_t *regs);
void ptrace_syscall_exit(struct task_struct *task, registers_t *regs);

/* Called after a successful execve before entering the new image. */
void ptrace_exec_stop(struct task_struct *task, uint32_t *entry, uint32_t *esp);

/* Called from do_exit before the task is torn down. */
void ptrace_exit_stop(struct task_struct *task, int exit_code);

/* Called from fork_common after the child has been linked into the task list. */
void ptrace_fork_event(struct task_struct *parent, struct task_struct *child,
                       uint32_t clone_flags, registers_t *regs);

/* Detach a tracee when its tracer exits. */
void ptrace_tracer_exit(struct task_struct *tracer, struct task_struct *tracee);

#endif
