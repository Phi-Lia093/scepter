#ifndef KERNEL_SIGNAL_H
#define KERNEL_SIGNAL_H
#include "linux/signal.h"

#include <stdint.h>
#include "kernel/syscall.h"

/* =========================================================================
 * Signal numbers (standard Linux values)
 * ========================================================================= */

#define SIGHUP    1
#define SIGINT    2
#define SIGQUIT   3
#define SIGILL    4
#define SIGTRAP   5
#define SIGABRT   6
#define SIGBUS    7
#define SIGFPE    8
#define SIGKILL   9
#define SIGUSR1   10
#define SIGSEGV   11
#define SIGUSR2   12
#define SIGPIPE   13
#define SIGALRM   14
#define SIGTERM   15
#define SIGSTKFLT 16
#define SIGCHLD   17
#define SIGCONT   18
#define SIGSTOP   19
#define SIGTSTP   20
#define SIGTTIN   21
#define SIGTTOU   22
#define SIGURG    23
#define SIGXCPU   24
#define SIGXFSZ   25
#define SIGVTALRM 26
#define SIGPROF   27
#define SIGWINCH  28
#define SIGIO     29
#define SIGPWR    30
#define SIGSYS    31

#define NSIG 65
/* Default RLIMIT_SIGPENDING and per-real-UID queued-signal budget. */
#define SIGQUEUE_MAX 32
#define SIGEV_THREAD_ID 4
#define SIGRTMIN 32
#define SIGRTMAX 64
#define SIG_BIT(sig) (1ULL << ((sig) - 1))

/* Disposition values (user handler slot in task_struct) */
#define SIG_DFL 0
#define SIG_IGN 1

/* sigaction() flags (Linux i386 values) */
#define SA_NOCLDSTOP 0x00000001   /* do not generate SIGCHLD on child stop  */
#define SA_NOCLDWAIT 0x00000002   /* do not turn children into zombies      */
#define SA_SIGINFO   0x00000004   /* handler takes (sig, siginfo, ucontext) */
#define SA_RESTORER  0x04000000   /* sa_restorer is valid                   */
#define SA_ONSTACK   0x08000000   /* run handler on an alternate stack      */
#define SA_RESTART   0x10000000   /* restart interrupted syscalls (accepted,
                                     not yet fully honoured)                */
#define SA_NODEFER   0x40000000   /* do not block the signal in its handler */
#define SA_RESETHAND 0x80000000   /* reset handler to SIG_DFL on delivery   */

/* sigprocmask() how values */
#define SIG_BLOCK   0
#define SIG_UNBLOCK 1
#define SIG_SETMASK 2

/* sigaltstack() flags; Linux i386 MINSIGSTKSZ is 2048. */
#define SS_ONSTACK  1
#define SS_DISABLE  2
#define MINSIGSTKSZ 2048

/* A signal mask (sigset_t on the user ABI is a plain 32-bit bitmask). */
typedef uint32_t sigset_t;

/* Fallback restorers for callers that do not supply sa_restorer.  Modern
 * musl always supplies one with SA_RESTORER, so these are only used by
 * hand-written/legacy rt_sigaction callers.  They live in the top user-stack
 * page (always mapped):
 *   SIGNAL_TRAMPOLINE_VA:    popl %eax; mov $119,%eax; int $0x80
 *   SIGNAL_RT_TRAMPOLINE_VA: mov $173,%eax; int $0x80
 */
#define SIGNAL_TRAMPOLINE_VA 0xBFFFFFE0U
#define SIGNAL_RT_TRAMPOLINE_VA 0xBFFFFFF0U

/* =========================================================================
 * Signal API
 * ========================================================================= */

/* Linux i386 rt_sigaction(2). */
int sys_rt_sigaction(int signum, const void *user_new, void *user_old,
                     uint32_t sigsetsize);

/* Linux i386 rt_sigreturn(2), restoring the frame at the user stack. */
int sys_rt_sigreturn(registers_t *regs);

/* Linux i386 rt_sigprocmask(2): the user sigset is 64 bits wide. */
int sys_rt_sigprocmask(int how, void *user_new, void *user_old,
                       uint32_t sigsetsize);
int sys_rt_sigpending(void *user_set, uint32_t sigsetsize);
int sys_rt_sigtimedwait(void *user_these, void *user_info,
                        void *user_timeout, uint32_t sigsetsize);
int sys_rt_sigtimedwait_time64(void *user_these, void *user_info,
                               void *user_timeout, uint32_t sigsetsize);
int sys_rt_sigsuspend(void *user_mask, uint32_t sigsetsize);

/* Linux i386 sigaltstack(2).  user_esp is the caller's user stack pointer. */
int sys_sigaltstack(void *user_new, void *user_old, uint32_t user_esp);

int sys_pause(void);

/**
 * sys_kill - Send a signal to a process.
 * @param pid    >0: PID; 0: caller's process group; -1: all user processes;
 *              < -1: process group -pid
 * @param signum Signal number
 * @return 0 on success, -errno on error
 */
int sys_kill(int pid, int signum);

/**
 * sys_sigreturn - Return from a signal handler (called via trampoline).
 * Restores the user context saved when the signal was delivered.
 * @param regs The int 0x80 register frame (modified in place)
 * @return 0 (never actually returned to user; regs are rewritten)
 */
int sys_sigreturn(registers_t *regs);

/**
 * sys_nice - Adjust the calling process's scheduling priority.
 * @param inc Increment (negative = higher priority; clamped to [0,20])
 * @return The new priority value
 */
int sys_nice(int inc);

/**
 * do_signal - Deliver pending signals to the current task.
 * Called at syscall return and at interrupt return to user mode.
 * May modify regs (catchable handler) or kill the task (default action);
 * in the latter case it never returns.
 * @param regs Interrupt/syscall register frame (eip/esp/eflags/eax slots)
 */
void do_signal(registers_t *regs);
int signal_pending_deliverable(struct task_struct *task);
void signal_queue_flush(struct task_struct *task);

/* P3.3 global signal-state lock (send/pending/sigqueue/signal syscalls).
 * Class SIGNAL=112; safe to nest tasklist/waitqueue/scheduler locks inside. */
unsigned long signal_lock_irqsave(void);
void signal_unlock_irqrestore(unsigned long flags);

/* Locked pending-mask helpers for signal consumers outside signal.c. */
uint64_t signal_pending_mask(struct task_struct *task, uint64_t mask);
void signal_raise_pending(struct task_struct *task, int sig);
int signal_take_pending(struct task_struct *task, int sig, struct linux_siginfo *out);
int signal_take_deliverable(struct task_struct *task, int sig,
                            struct linux_siginfo *out);

/**
 * send_signal - Set the pending bit on a task (no delivery here).
 * Safe to call from interrupt context (IF=0).
 * Handles the special cases: SIGCONT resumes a stopped task; a stopped
 * task is woken to handle terminating signals.
 * @param pid    Target PID
 * @param signum Signal number
 * @return 0 on success, -1 if no such process or bad signal
 */
int send_signal(uint32_t pid, int signum);
int send_signal_info(uint32_t pid, int signum, const struct linux_siginfo *info);
int send_user_signal(uint32_t pid, int signum, int si_code);
int signal_dequeue_siginfo(struct task_struct *task, int sig, struct linux_siginfo *out);

/**
 * send_signal_group - Send a signal to every member of a process group
 * (excluding the kernel task PID 0).
 * @param pgid    Process group id
 * @param signum  Signal number
 * @return 1 if at least one process matched, 0 otherwise
 */
int send_signal_group(int pgid, int signum);

/**
 * send_signal_all - Send a signal to every user process except PID 0.
 * @param signum  Signal number
 * @return 1 if at least one process matched, 0 otherwise
 */
int send_signal_all(int signum);

#endif /* KERNEL_SIGNAL_H */
