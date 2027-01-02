/* ============================================================================
 * Signal Implementation
 *
 * A small, self-contained signal subsystem:
 *   - task_struct carries pending/blocked masks and a per-signal action table
 *   - rt_sigaction()/rt_sigprocmask() install dispositions and masks using
 *     the Linux i386 ABI, including SA_* flags and user restorers
 *   - sys_kill()/send_signal() set the pending bit on a task (or a whole
 *     process group); SIGCONT resumes a stopped task
 *   - do_signal() is called at syscall-return and interrupt-return to user
 *     mode; it delivers the lowest pending (unblocked) signal:
 *       * default action  -> terminate the task, STOP it (SIGSTOP/TSTP/...),
 *                            or ignore it (SIGCHLD, SIGCONT, ...)
 *       * user handler    -> run it on the user stack with a tiny trampoline
 *                            that returns via the sigreturn() syscall
 *   - wait4() reports stops (WUNTRACED) and continues (WCONTINUED)
 *
 * Signal delivery touches only the current task's kernel-stack register
 * frame (the same per-process-stack principle as the wait-queue fix): no
 * global state, so blocked/timer contexts are safe.
 * ============================================================================ */

#include "kernel/signal.h"
#include "kernel/sched.h"
#include "kernel/rseq.h"
#include "kernel/ptrace.h"
#include "kernel/pidns.h"
#include "kernel/process.h"
#include "kernel/fpu.h"
#include "cpu.h"
#include "linux/signal.h"
#include "linux/time.h"
#include "timer.h"
#include "lib/printk.h"
#include "errno.h"
#include "lib/string.h"
#include "mm/slab.h"

/* P3.3: protects pending/blocked/sigqueue/action-table state and wakeups
 * triggered by signal delivery.  Signal lock is outer to tasklist/sched and
 * waitqueue locks; allocations/frees are done outside it (or before it) so
 * allocator locks are never nested inside SIGNAL. */
static spinlock_t signal_lock = SPINLOCK_INITIALIZER("signal", LOCK_CLASS_SIGNAL);

unsigned long signal_lock_irqsave(void)
{
    return spin_lock_irqsave(&signal_lock);
}

void signal_unlock_irqrestore(unsigned long flags)
{
    spin_unlock_irqrestore(&signal_lock, flags);
}

/* ============================================================================
 * Default action tables
 * ============================================================================ */

/* Signals whose default action is to terminate the task. */
/* The kernel's masks use bit N for signal N, while Linux sigset_t uses
 * bit N-1.  Convert at the Linux syscall boundary. */
static uint64_t linux_mask_to_kernel(uint64_t mask)
{
    /* Kernel and Linux masks both use bit (signal - 1). */
    return mask & ~(SIG_BIT(SIGKILL) | SIG_BIT(SIGSTOP));
}

static uint64_t kernel_mask_to_linux(uint64_t mask)
{
    return mask;
}

static int sig_default_terminates(int sig)
{
    if (sig >= SIGRTMIN)
        return 1;
    switch (sig) {
        case SIGHUP:
        case SIGINT:
        case SIGQUIT:
        case SIGILL:
        case SIGTRAP:
        case SIGABRT:
        case SIGBUS:
        case SIGFPE:
        case SIGKILL:
        case SIGUSR1:
        case SIGSEGV:
        case SIGUSR2:
        case SIGPIPE:
        case SIGALRM:
        case SIGTERM:
        case SIGXCPU:
        case SIGXFSZ:
        case SIGVTALRM:
        case SIGPROF:
        case SIGIO:
        case SIGPWR:
        case SIGSYS:
            return 1;
        default:
            return 0;   /* others default to ignore/stop/continue */
    }
}

/* Signals whose default action is to ignore them.  Such a signal is
 * discarded before it is queued, so it must not interrupt a blocking
 * syscall (notably SIGCHLD while a parent is reading a child's pipe). */
static int sig_default_ignores(int sig)
{
    return sig == SIGCHLD || sig == SIGURG || sig == SIGWINCH;
}

/* Signals whose default action is to stop the task (until SIGCONT). */
static int sig_default_stops(int sig)
{
    return sig == SIGSTOP || sig == SIGTSTP ||
           sig == SIGTTIN || sig == SIGTTOU;
}

/* ============================================================================
 * Action installation
 * ============================================================================ */

/**
 * Linux i386 rt_sigaction(2).  musl installs SA_RESTORER and passes a
 * 20-byte k_sigaction; the mask is 64-bit in the syscall even though this
 * kernel currently represents 32 signals.
 */
int sys_rt_sigaction(int signum, const void *user_new, void *user_old,
                     uint32_t sigsetsize)
{
    if (signum < 1 || signum >= NSIG)
        return -EINVAL;
    if (signum == SIGKILL || signum == SIGSTOP)
        return -EINVAL;
    if (sigsetsize != 8)
        return -EINVAL;

    task_struct_t *task = current;

    if (user_old) {
        struct linux_sigaction old;
        if (!valid_user_pointer(user_old, sizeof(old)))
            return -EFAULT;
        unsigned long flags = signal_lock_irqsave();
        old.sa_handler  = task->sighand->handlers[signum];
        old.sa_flags    = task->sighand->hflags[signum];
        old.sa_restorer = task->sighand->restorer[signum];
        uint64_t km = kernel_mask_to_linux(task->sighand->hmask[signum]);
        old.sa_mask[0]  = (uint32_t)km;
        old.sa_mask[1]  = (uint32_t)(km >> 32);
        signal_unlock_irqrestore(flags);
        if (copy_to_user(user_old, &old, sizeof(old)) < 0)
            return -EFAULT;
    }

    if (user_new) {
        struct linux_sigaction n;
        if (!valid_user_pointer(user_new, sizeof(n)))
            return -EFAULT;
        if (copy_from_user(&n, user_new, sizeof(n)) < 0)
            return -EFAULT;
        unsigned long flags = signal_lock_irqsave();
        task->sighand->handlers[signum] = n.sa_handler;
        task->sighand->hflags[signum]   = n.sa_flags;
        task->sighand->restorer[signum] = n.sa_restorer;
        task->sighand->hmask[signum]    =
            linux_mask_to_kernel((uint64_t)n.sa_mask[0] |
                                 ((uint64_t)n.sa_mask[1] << 32));
        signal_unlock_irqrestore(flags);
    }
    return 0;
}

int sys_rt_sigprocmask(int how, void *user_new, void *user_old,
                       uint32_t sigsetsize)
{
    task_struct_t *task = current;

    if (sigsetsize != 8)
        return -EINVAL;

    if (user_old) {
        unsigned long flags = signal_lock_irqsave();
        uint64_t old = kernel_mask_to_linux(task->blocked);
        signal_unlock_irqrestore(flags);
        if (copy_to_user(user_old, &old, sizeof(old)) < 0)
            return -EFAULT;
    }

    if (!user_new)
        return 0;

    uint64_t new64;
    if (copy_from_user(&new64, user_new, sizeof(new64)) < 0)
        return -EFAULT;

    uint64_t new = linux_mask_to_kernel(new64);
    unsigned long flags = signal_lock_irqsave();
    switch (how) {
        case SIG_BLOCK:
            task->blocked |= new;
            break;
        case SIG_UNBLOCK:
            task->blocked &= ~new;
            break;
        case SIG_SETMASK:
            task->blocked = new;
            break;
        default:
            signal_unlock_irqrestore(flags);
            return -EINVAL;
    }
    signal_unlock_irqrestore(flags);
    return 0;
}

int sys_rt_sigpending(void *user_set, uint32_t sigsetsize)
{
    if (sigsetsize != 8)
        return -EINVAL;
    if (!user_set || !valid_user_pointer(user_set, 8))
        return -EFAULT;

    unsigned long flags = signal_lock_irqsave();
    uint64_t set = kernel_mask_to_linux(current->pending & current->blocked);
    signal_unlock_irqrestore(flags);
    if (copy_to_user(user_set, &set, sizeof(set)) < 0)
        return -EFAULT;
    return 0;
}

/*
 * sys_pause - sleep until a signal is deliverable, then return -EINTR.
 * The signal itself is delivered by do_signal on the syscall return path.
 */
int sys_pause(void)
{
    task_struct_t *task = current;
    for (;;) {
        unsigned long flags = signal_lock_irqsave();
        int pending = (task->pending & ~task->blocked) != 0;
        signal_unlock_irqrestore(flags);
        if (pending)
            break;
        sleep_on(&task->wait);
    }
    return -EINTR;
}

static void sigsuspend_finish(task_struct_t *task)
{
    unsigned long flags = signal_lock_irqsave();
    if (task->sigsuspend_active) {
        task->blocked = task->sigsuspend_saved_mask;
        task->sigsuspend_active = 0;
    }
    signal_unlock_irqrestore(flags);
}

static int sigsuspend_mask(uint64_t mask)
{
    task_struct_t *task = current;
    unsigned long flags = signal_lock_irqsave();
    task->sigsuspend_saved_mask = task->blocked;
    task->sigsuspend_active = 1;
    task->blocked = mask & ~(SIG_BIT(SIGKILL) | SIG_BIT(SIGSTOP));
    signal_unlock_irqrestore(flags);

    for (;;) {
        flags = signal_lock_irqsave();
        int pending = (task->pending & ~task->blocked) != 0;
        signal_unlock_irqrestore(flags);
        if (pending)
            break;
        sleep_on(&task->wait);
    }
    return -EINTR;
}

int sys_rt_sigsuspend(void *user_mask, uint32_t sigsetsize)
{
    if (sigsetsize != 8)
        return -EINVAL;
    if (!user_mask || !valid_user_pointer(user_mask, 8))
        return -EFAULT;

    uint64_t mask64;
    if (copy_from_user(&mask64, user_mask, sizeof(mask64)) < 0)
        return -EFAULT;
    return sigsuspend_mask(linux_mask_to_kernel(mask64));
}

static int send_signal_info_locked(uint32_t pid, int signum,
                                   const struct linux_siginfo *info,
                                   sigqueue_node_t *prealloc, int *node_used);

static void send_sigchld_info_locked(task_struct_t *parent, task_struct_t *child,
                                     int code, int status)
{
    if (!parent || parent == child || !parent->sighand) return;
    if (parent->sighand->hflags[SIGCHLD] & SA_NOCLDSTOP) return;
    struct linux_siginfo si;
    memset(&si, 0, sizeof(si));
    si.si_signo = SIGCHLD; si.si_errno = 0; si.si_code = code;
    uint32_t *fx = (uint32_t *)si._sifields;
    fx[0] = child->pid; fx[1] = child->uid; fx[2] = (uint32_t)status;
    fx[3] = child->uticks; fx[4] = child->sticks;
    (void)send_signal_info_locked(parent->pid, SIGCHLD, &si, NULL, NULL);
}

static void send_sigchld_info(task_struct_t *parent, task_struct_t *child,
                               int code, int status)
{
    unsigned long flags = signal_lock_irqsave();
    send_sigchld_info_locked(parent, child, code, status);
    signal_unlock_irqrestore(flags);
}

/* Queued siginfo support.  Standard signals (1..31) do not queue multiple
 * instances; every queued record is consumed by do_signal/sigtimedwait. */
int signal_pending_deliverable(struct task_struct *task)
{
    if (!task) return 0;
    unsigned long flags = signal_lock_irqsave();
    int r = (task->pending & ~task->blocked) != 0;
    signal_unlock_irqrestore(flags);
    return r;
}

void signal_queue_flush(struct task_struct *task)
{
    if (!task) return;
    list_head_t doomed;
    INIT_LIST_HEAD(&doomed);
    unsigned long flags = signal_lock_irqsave();
    list_head_t *pos, *tmp;
    list_for_each_safe(pos, tmp, &task->sigqueue) {
        sigqueue_node_t *n = list_entry(pos, sigqueue_node_t, node);
        list_del(&n->node);
        list_add_tail(&n->node, &doomed);
    }
    signal_unlock_irqrestore(flags);
    list_for_each_safe(pos, tmp, &doomed) {
        sigqueue_node_t *n = list_entry(pos, sigqueue_node_t, node);
        list_del(&n->node);
        kfree(n);
    }
}

static int signal_dequeue_siginfo_locked(task_struct_t *task, int sig,
                                         struct linux_siginfo *out,
                                         sigqueue_node_t **victim)
{
    list_head_t *pos, *tmp;
    *victim = NULL;
    list_for_each_safe(pos, tmp, &task->sigqueue) {
        sigqueue_node_t *n = list_entry(pos, sigqueue_node_t, node);
        if (n->info.si_signo == sig) {
            if (out) *out = n->info;
            list_del(&n->node);
            *victim = n;
            /* Multiple queued instances of a real-time signal keep the
             * pending bit asserted until the final instance is consumed. */
            list_for_each(pos, &task->sigqueue) {
                sigqueue_node_t *rest = list_entry(pos, sigqueue_node_t, node);
                if (rest->info.si_signo == sig) {
                    task->pending |= SIG_BIT(sig);
                    break;
                }
            }
            return 1;
        }
    }
    return 0;
}

int signal_dequeue_siginfo(task_struct_t *task, int sig, struct linux_siginfo *out)
{
    sigqueue_node_t *victim = NULL;
    unsigned long flags = signal_lock_irqsave();
    int found = signal_dequeue_siginfo_locked(task, sig, out, &victim);
    signal_unlock_irqrestore(flags);
    if (victim)
        kfree(victim);
    return found;
}

uint64_t signal_pending_mask(task_struct_t *task, uint64_t mask)
{
    if (!task) return 0;
    unsigned long flags = signal_lock_irqsave();
    uint64_t v = task->pending & mask;
    signal_unlock_irqrestore(flags);
    return v;
}

void signal_raise_pending(task_struct_t *task, int sig)
{
    if (!task || sig < 1 || sig >= NSIG) return;
    unsigned long flags = signal_lock_irqsave();
    task->pending |= SIG_BIT(sig);
    signal_unlock_irqrestore(flags);
}

int signal_take_pending(task_struct_t *task, int sig, struct linux_siginfo *out)
{
    if (!task || sig < 1 || sig >= NSIG) return 0;
    sigqueue_node_t *victim = NULL;
    unsigned long flags = signal_lock_irqsave();
    task->pending &= ~SIG_BIT(sig);
    int found = signal_dequeue_siginfo_locked(task, sig, out, &victim);
    signal_unlock_irqrestore(flags);
    if (victim)
        kfree(victim);
    return found;
}

/* Returns -1 if sig is not pending+unblocked (caller continues scanning),
 * 0 if taken with no queued siginfo (caller fills a default siginfo),
 * 1 if taken with queued siginfo copied into out. */
int signal_take_deliverable(task_struct_t *task, int sig,
                            struct linux_siginfo *out)
{
    if (!task || sig < 1 || sig >= NSIG) return -1;
    uint64_t mask = SIG_BIT(sig);
    sigqueue_node_t *victim = NULL;
    unsigned long flags = signal_lock_irqsave();
    if (!(task->pending & mask) || (task->blocked & mask)) {
        signal_unlock_irqrestore(flags);
        return -1;
    }
    task->pending &= ~mask;
    int found = signal_dequeue_siginfo_locked(task, sig, out, &victim);
    signal_unlock_irqrestore(flags);
    if (victim)
        kfree(victim);
    return found ? 1 : 0;
}

static int signal_queue_info_locked(task_struct_t *task, int sig,
                                    const struct linux_siginfo *info,
                                    sigqueue_node_t *n, int *node_used)
{
    if (sig < SIGRTMIN && (task->pending & SIG_BIT(sig)))
        return 0;
    struct linux_siginfo def;
    if (!info) {
        if (sig < SIGRTMIN) return 0;
        memset(&def, 0, sizeof(def));
        def.si_signo = sig;
        def.si_code = 0;
        info = &def;
    }
    uint32_t queued = 0;
    extern list_head_t *task_list_head(void);
    list_head_t *tl = task_list_head(), *tp;
    unsigned long tl_flags = tasklist_lock_irqsave();
    list_for_each(tp, tl) {
        task_struct_t *t = list_entry(tp, task_struct_t, task_list);
        if (t->pid == 0 || t->uid != task->uid) continue;
        list_head_t *qp;
        list_for_each(qp, &t->sigqueue) queued++;
    }
    tasklist_unlock_irqrestore(tl_flags);
    uint32_t lim = task->rlimit_cur[RLIMIT_SIGPENDING];
    if (lim != RLIM_INFINITY && queued >= lim)
        return -EAGAIN;
    if (!n)
        return -ENOMEM;
    n->info = *info;
    n->info.si_signo = sig;
    INIT_LIST_HEAD(&n->node);
    list_add_tail(&n->node, &task->sigqueue);
    if (node_used) *node_used = 1;
    return 0;
}

/**
 * send_signal - Set the pending bit on a task (no delivery here).
 * Safe from interrupt context: only touches task fields + wake_up().
 */
static int send_signal_info_locked(uint32_t pid, int signum,
                                   const struct linux_siginfo *info,
                                   sigqueue_node_t *prealloc, int *node_used)
{
    if (signum < 1 || signum >= NSIG)
        return -EINVAL;

    task_struct_t *task = find_task_by_pid(pid);
    if (!task || task->state == TASK_ZOMBIE || !task->sighand)
        return -ESRCH;

    if (task->pid == task->tgid && task->pid_ns != pidns_root_id() &&
        pidns_tgid_in(task, task->pid_ns) == 1) {
        uint32_t h = task->sighand->handlers[signum];
        int handled = (h != SIG_DFL && h != SIG_IGN);
        int from_ancestor = current &&
            current->pid_ns != task->pid_ns &&
            pidns_is_ancestor(current->pid_ns, task->pid_ns);
        if (!handled && !(from_ancestor &&
                          (signum == SIGKILL || signum == SIGSTOP))) {
            wake_up(&timer_wq);
            if (task->state == TASK_BLOCKED)
                wake_up(&task->wait);
            return 0;
        }
    }

    uint32_t handler = task->sighand->handlers[signum];
    if (handler == SIG_IGN ||
        (handler == SIG_DFL && sig_default_ignores(signum) &&
         !(task->blocked & SIG_BIT(signum)))) {
        wake_up(&timer_wq);
        if (task->state == TASK_BLOCKED)
            wake_up(&task->wait);
        return 0;
    }

    int qr = signal_queue_info_locked(task, signum, info, prealloc, node_used);
    if (qr < 0) {
        if (signum >= SIGRTMIN && signum != SIGKILL && signum != SIGSTOP)
            return qr;
    }
    task->pending |= SIG_BIT(signum);
    wake_up(&timer_wq);

    if (signum == SIGCONT) {
        if (task->state == TASK_STOPPED) {
            sched_set_state(task, TASK_READY);
            task->stop_sig = 0;
            task->stop_reported = 0;
            task->continued = 1;
            task_struct_t *parent = find_task_by_pid(task->ppid);
            if (parent && parent != task) {
                send_sigchld_info_locked(parent, task, 6, SIGCONT);
                wake_up(&parent->wait);
            }
        } else if (task->state == TASK_BLOCKED) {
            wake_up(&task->wait);
        }
        return 0;
    }

    if (task->state == TASK_STOPPED && sig_default_terminates(signum)) {
        sched_set_state(task, TASK_READY);
        task->stop_sig = 0;
        task->stop_reported = 0;
    }

    if (task->state == TASK_BLOCKED)
        wake_up(&task->wait);

    return 0;
}

int send_signal_info(uint32_t pid, int signum, const struct linux_siginfo *info)
{
    if (signum < 1 || signum >= NSIG)
        return -EINVAL;
    sigqueue_node_t *pre = NULL;
    if (signum >= SIGRTMIN) {
        pre = (sigqueue_node_t *)kalloc(sizeof(*pre));
        if (!pre)
            return -ENOMEM;
    }
    int used = 0;
    unsigned long flags = signal_lock_irqsave();
    int r = send_signal_info_locked(pid, signum, info, pre, &used);
    signal_unlock_irqrestore(flags);
    if (pre && !used)
        kfree(pre);
    return r;
}

int send_signal(uint32_t pid, int signum)
{
    return send_signal_info(pid, signum, NULL);
}
int send_user_signal(uint32_t pid, int signum, int si_code)
{
    struct linux_siginfo si;
    memset(&si, 0, sizeof(si));
    si.si_signo = signum; si.si_errno = 0; si.si_code = si_code;
    uint32_t *fx = (uint32_t *)si._sifields;
    fx[0] = current ? current->pid : 0;
    fx[1] = current ? current->uid : 0;
    return send_signal_info(pid, signum, &si);
}

/**
 * send_signal_group - Send a signal to every member of a process group.
 */
#define SIGNAL_TARGET_MAX 1024

int send_signal_group(int pgid, int signum)
{
    uint32_t targets[SIGNAL_TARGET_MAX];
    int n = 0, matched = 0;
    unsigned long flags = tasklist_lock_irqsave();
    list_head_t *pos, *tl = task_list_head();
    list_for_each(pos, tl) {
        task_struct_t *t = list_entry(pos, task_struct_t, task_list);
        if (t->pid == 0 || (int)t->pgid != pgid)
            continue;
        matched = 1;
        if (n < SIGNAL_TARGET_MAX)
            targets[n++] = t->pid;
    }
    tasklist_unlock_irqrestore(flags);
    for (int i = 0; i < n; i++)
        send_user_signal(targets[i], signum, 0);
    return matched;
}

/**
 * send_signal_all - Send a signal to every user process except PID 0.
 */
int send_signal_all(int signum)
{
    uint32_t targets[SIGNAL_TARGET_MAX];
    int n = 0, matched = 0;
    unsigned long flags = tasklist_lock_irqsave();
    list_head_t *pos, *tl = task_list_head();
    list_for_each(pos, tl) {
        task_struct_t *t = list_entry(pos, task_struct_t, task_list);
        if (t->pid == 0)
            continue;
        matched = 1;
        if (n < SIGNAL_TARGET_MAX)
            targets[n++] = t->pid;
    }
    tasklist_unlock_irqrestore(flags);
    for (int i = 0; i < n; i++)
        send_user_signal(targets[i], signum, 0);
    return matched;
}

/* POSIX signal permission: the sender may signal a process with the same
 * real or effective UID, or root may signal anything.  SIGCONT is permitted
 * within the same session. */
static int kill_permitted(task_struct_t *t, int signum)
{
    if (task_capable(current, CAP_KILL))
        return 1;
    if (current->euid == t->uid || current->uid == t->uid ||
        current->euid == t->euid)
        return 1;
    if (signum == SIGCONT && t->sid != 0 && t->sid == current->sid)
        return 1;
    return 0;
}

/**
 * sys_kill - kill() syscall: send a signal to a process or process group.
 */
int sys_kill(int pid, int signum)
{
    if (signum == 0) {
        /* kill(pid, 0) is an existence check: signal 0 never delivered. */
        if (pid > 0) {
            task_struct_t *t = pidns_find_tgid(current->pid_ns, pid);
            if (!t)
                return -ESRCH;
            return kill_permitted(t, signum) ? 0 : -EPERM;
        }
        return 0;
    }
    if (signum < 1 || signum >= NSIG)
        return -EINVAL;

    /* Snapshot the target pids under the tasklist lock; send only after
     * dropping it (send_signal() looks up the task and wakes wait queues). */
    uint32_t targets[SIGNAL_TARGET_MAX];
    int n = 0;

    if (pid > 0) {
        task_struct_t *t = pidns_find_tgid(current->pid_ns, pid);
        if (!t)
            return -ESRCH;
        if (!kill_permitted(t, signum))
            return -EPERM;
        unsigned long flags = tasklist_lock_irqsave();
        list_head_t *kp, *kt = task_list_head();
        list_for_each(kp, kt) {
            task_struct_t *u = list_entry(kp, task_struct_t, task_list);
            if (u->pid == 0 || u->tgid != t->tgid ||
                u->state == TASK_ZOMBIE)
                continue;
            if (n < SIGNAL_TARGET_MAX)
                targets[n++] = u->pid;
        }
        tasklist_unlock_irqrestore(flags);
        int delivered = 0;
        for (int i = 0; i < n; i++)
            if (send_user_signal(targets[i], signum, 0) >= 0)
                delivered = 1;
        return delivered ? 0 : -ESRCH;
    }

    if (pid == 0) {
        int eperm = 0;
        unsigned long flags = tasklist_lock_irqsave();
        list_head_t *pos, *tl = task_list_head();
        list_for_each(pos, tl) {
            task_struct_t *t = list_entry(pos, task_struct_t, task_list);
            if (t->pid == 0 || (int)t->pgid != (int)current->pgid)
                continue;
            if (pidns_nr_in(t, current->pid_ns) == 0)
                continue;
            if (!kill_permitted(t, signum)) { eperm = 1; break; }
            if (n < SIGNAL_TARGET_MAX)
                targets[n++] = t->pid;
        }
        tasklist_unlock_irqrestore(flags);
        if (eperm)
            return -EPERM;
        for (int i = 0; i < n; i++)
            send_user_signal(targets[i], signum, 0);
        return n ? 0 : -ESRCH;
    }

    if (pid == -1) {
        unsigned long flags = tasklist_lock_irqsave();
        list_head_t *pos, *tl = task_list_head();
        list_for_each(pos, tl) {
            task_struct_t *t = list_entry(pos, task_struct_t, task_list);
            if (t->pid == 0 || t->pid == 1)
                continue;
            if (pidns_nr_in(t, current->pid_ns) == 0)
                continue;
            if (!task_capable(current, CAP_KILL) && !kill_permitted(t, signum))
                continue;
            if (n < SIGNAL_TARGET_MAX)
                targets[n++] = t->pid;
        }
        tasklist_unlock_irqrestore(flags);
        for (int i = 0; i < n; i++)
            send_user_signal(targets[i], signum, 0);
        return n ? 0 : -ESRCH;
    }

    /* pid < -1: process group -pid */
    {
        int eperm = 0;
        unsigned long flags = tasklist_lock_irqsave();
        list_head_t *pos, *tl = task_list_head();
        list_for_each(pos, tl) {
            task_struct_t *t = list_entry(pos, task_struct_t, task_list);
            if (t->pid == 0 || (int)t->pgid != -pid)
                continue;
            if (pidns_nr_in(t, current->pid_ns) == 0)
                continue;
            if (!kill_permitted(t, signum)) { eperm = 1; break; }
            if (n < SIGNAL_TARGET_MAX)
                targets[n++] = t->pid;
        }
        tasklist_unlock_irqrestore(flags);
        if (eperm)
            return -EPERM;
        for (int i = 0; i < n; i++)
            send_user_signal(targets[i], signum, 0);
        return n ? 0 : -ESRCH;
    }
}

static int altstack_on(task_struct_t *task, uint32_t esp)
{
    return task->altstack_size != 0 &&
           esp >= task->altstack_sp &&
           esp < task->altstack_sp + task->altstack_size;
}

static void fill_altstack(task_struct_t *task, struct linux_stack_t *ss,
                          uint32_t user_esp)
{
    if (!task->altstack_size) {
        ss->ss_sp = 0;
        ss->ss_flags = SS_DISABLE;
        ss->ss_size = 0;
    } else {
        ss->ss_sp = task->altstack_sp;
        ss->ss_flags = altstack_on(task, user_esp) ? SS_ONSTACK : 0;
        ss->ss_size = task->altstack_size;
    }
}

static int apply_altstack(task_struct_t *task, const struct linux_stack_t *ss)
{
    if (ss->ss_flags & ~SS_DISABLE)
        return -EINVAL;
    if (ss->ss_flags & SS_DISABLE) {
        task->altstack_sp = 0;
        task->altstack_size = 0;
        return 0;
    }
    if (ss->ss_size < MINSIGSTKSZ)
        return -ENOMEM;
    task->altstack_sp = ss->ss_sp;
    task->altstack_size = ss->ss_size;
    return 0;
}

int sys_sigaltstack(void *user_new, void *user_old, uint32_t user_esp)
{
    task_struct_t *task = current;

    if (user_old) {
        struct linux_stack_t old;
        if (!valid_user_pointer(user_old, sizeof(old)))
            return -EFAULT;
        fill_altstack(task, &old, user_esp);
        if (copy_to_user(user_old, &old, sizeof(old)) < 0)
            return -EFAULT;
    }
    if (user_new) {
        struct linux_stack_t ss;
        if (!valid_user_pointer(user_new, sizeof(ss)))
            return -EFAULT;
        if (copy_from_user(&ss, user_new, sizeof(ss)) < 0)
            return -EFAULT;
        int r = apply_altstack(task, &ss);
        if (r < 0)
            return r;
    }
    return 0;
}

static void fill_sigcontext(struct linux_sigcontext *sc, registers_t *regs,
                            uint32_t oldmask)
{
    memset(sc, 0, sizeof(*sc));
    sc->gs = (uint16_t)regs->gs;
    sc->fs = (uint16_t)regs->fs;
    sc->es = (uint16_t)regs->es;
    sc->ds = (uint16_t)regs->ds;
    sc->edi = regs->edi;
    sc->esi = regs->esi;
    sc->ebp = regs->ebp;
    sc->esp = REGS_USER_SP(regs);
    sc->ebx = regs->ebx;
    sc->edx = regs->edx;
    sc->ecx = regs->ecx;
    sc->eax = regs->eax;
    sc->eip = REGS_IP(regs);
    sc->cs = (uint16_t)REGS_CS(regs);
    sc->eflags = REGS_FLAGS(regs);
    sc->esp_at_signal = REGS_USER_SP(regs);
    sc->ss = (uint16_t)REGS_SS(regs);
    sc->oldmask = (uint32_t)kernel_mask_to_linux(oldmask);
}

/* Only user data selectors may be loaded from a sigcontext: the plain user
 * data segment (GDT index 4 -> 0x23) and the per-task TLS slots (indices
 * 6..8 -> 0x33/0x3b/0x43).  Anything else falls back to the user data
 * selector.  Restoring GS matters: musl i386 keeps its thread pointer and
 * syscall entry in the TLS block selected by GS; forcing GS to 0x23 on
 * sigreturn breaks the next syscall made by a signal handler (e.g. busybox
 * ash's SIGCHLD handler). */
static uint16_t restore_user_ds(uint16_t sel)
{
    if ((sel & 3u) != 3u || (sel & 4u) != 0u)
        return 0x23;
    uint32_t idx = (uint32_t)(sel >> 3);
    if (idx == 4u || idx == 6u || idx == 7u || idx == 8u)
        return sel;
    return 0x23;
}

static int restore_sigcontext(registers_t *regs,
                              const struct linux_sigcontext *sc)
{
    /* Security: never trust CS/SS selectors or EFLAGS from the user-supplied
     * sigcontext.  Force ring-3 selectors and a safe EFLAGS (no IOPL, VM,
     * NT, RF), otherwise a crafted rt_sigreturn frame could iret to ring 0
     * or install I/O privilege level 3.  Data segment selectors are restored
     * only if they name the user data or TLS GDT slots. */
    regs->gs = restore_user_ds(sc->gs);
    regs->fs = restore_user_ds(sc->fs);
    regs->es = restore_user_ds(sc->es);
    regs->ds = restore_user_ds(sc->ds);
    regs->edi = sc->edi;
    regs->esi = sc->esi;
    regs->ebp = sc->ebp;
    regs->ebx = sc->ebx;
    regs->edx = sc->edx;
    regs->ecx = sc->ecx;
    REGS_IP(regs) = sc->eip;
    REGS_CS(regs) = 0x1B;                 /* user code selector only */
    REGS_FLAGS(regs) = (uint32_t)((sc->eflags & 0x00000DD5u) | 0x2u);
    REGS_USER_SP(regs) = sc->esp;
    REGS_SS(regs) = 0x23;                 /* user data selector only */
    /* The saved EAX is restored by the sigreturn callers as their syscall
     * return value.  A negative saved EAX (for example -EINTR from the
     * interrupted syscall) is a valid return value, not a restore error. */
    return 0;
}

/* Build the Linux i386 _fpstate_32.  For FXSR CPUs the 512-byte FXSAVE
 * image follows the 112-byte legacy header; otherwise the legacy header is
 * filled from the FNSAVE image and magic stays 0xffff. */
static void fill_fpstate32(struct linux_fpstate32 *fp)
{
    fpu_save_task(current);
    memset(fp, 0, sizeof(*fp));
    const uint8_t *r = current->fpu_state;

    fp->cw = *(const uint16_t *)(r + 0);
    fp->sw = *(const uint16_t *)(r + 2);
    fp->tag = *(const uint16_t *)(r + 4);
    fp->ipoff = *(const uint32_t *)(r + 8);
    fp->cssel = *(const uint16_t *)(r + 12);
    fp->dataoff = *(const uint32_t *)(r + 16);
    fp->datasel = *(const uint16_t *)(r + 20);
    fp->status = (uint16_t)fp->sw;

    if (cpu_has_feature(CPU_FEAT_FXSR)) {
        for (int i = 0; i < 8; i++)
            memcpy(&fp->_st[i], r + 32 + i * 16, sizeof(fp->_st[i]));
        fp->magic = 0;
        memcpy((uint8_t *)fp + 112, r, 512);
    } else {
        for (int i = 0; i < 8; i++)
            memcpy(&fp->_st[i], r + 28 + i * 10, sizeof(fp->_st[i]));
        fp->magic = 0xffff;
    }
    fpu_restore_task(current);
}

static void restore_fpstate32(const struct linux_fpstate32 *fp)
{
    uint8_t r[512];
    memset(r, 0, sizeof(r));

    if (cpu_has_feature(CPU_FEAT_FXSR)) {
        memcpy(r, (const uint8_t *)fp + 112, 512);
    } else {
        *(uint16_t *)(r + 0) = (uint16_t)fp->cw;
        *(uint16_t *)(r + 2) = (uint16_t)fp->sw;
        *(uint16_t *)(r + 4) = (uint16_t)fp->tag;
        *(uint32_t *)(r + 8) = fp->ipoff;
        *(uint16_t *)(r + 12) = (uint16_t)fp->cssel;
        *(uint32_t *)(r + 16) = fp->dataoff;
        *(uint16_t *)(r + 20) = (uint16_t)fp->datasel;
        for (int i = 0; i < 8; i++)
            memcpy(r + 28 + i * 10, &fp->_st[i], sizeof(fp->_st[i]));
    }
    memcpy(current->fpu_state, r, sizeof(r));
    fpu_restore_task(current);
}

static void restore_signal_fpu(const struct linux_sigcontext *sc)
{
    if (!cpu_has_feature(CPU_FEAT_FPU) || sc->fpstate == 0)
        return;
    if (!valid_user_pointer((void *)sc->fpstate,
                            sizeof(struct linux_fpstate32)))
        return;
    struct linux_fpstate32 fp;
    if (copy_from_user(&fp, (void *)sc->fpstate, sizeof(fp)) < 0)
        return;
    restore_fpstate32(&fp);
}

static void fill_siginfo(struct linux_siginfo *si, int sig)
{
    memset(si, 0, sizeof(*si));
    si->si_signo = sig;
    si->si_errno = 0;
    si->si_code = LINUX_SI_USER;
}

/* Linux rt_sigtimedwait(2) and rt_sigtimedwait_time64(2).  consume one
 * pending signal from the requested set; a timeout of NULL waits forever. */
static int sigtimedwait_common(uint64_t waitmask, struct linux_siginfo *info,
                               int have_timeout, uint64_t sec, uint64_t nsec)
{
    task_struct_t *task = current;
    uint64_t ticks = 0;
    uint32_t start;

    waitmask &= ~(SIG_BIT(SIGKILL) | SIG_BIT(SIGSTOP));

    if (have_timeout) {
        if (sec > 0x7fffffffffffffffULL || nsec >= 1000000000ULL)
            return -EINVAL;
        ticks = sec * 100ULL + (nsec + 9999999ULL) / 10000000ULL;
        if (ticks > 0xFFFFFFFEULL)
            ticks = 0xFFFFFFFEULL;
    }

    start = timer_get_ticks();
    for (;;) {
        unsigned long flags = signal_lock_irqsave();
        uint64_t set = task->pending & waitmask;
        if (set) {
            int sig = __builtin_ctzll(set) + 1;
            task->pending &= ~SIG_BIT(sig);
            sigqueue_node_t *victim = NULL;
            int got = signal_dequeue_siginfo_locked(task, sig, info, &victim);
            signal_unlock_irqrestore(flags);
            if (victim)
                kfree(victim);
            if (!got)
                fill_siginfo(info, sig);
            return sig;
        }
        int deliverable = (task->pending & ~task->blocked) != 0;
        signal_unlock_irqrestore(flags);
        if (have_timeout) {
            if (ticks == 0)
                return -EAGAIN;
            if ((uint32_t)(timer_get_ticks() - start) >= ticks)
                return -EAGAIN;
        }
        if (deliverable)
            return -EINTR;
        sleep_on(&timer_wq);
    }
}

int sys_rt_sigtimedwait(void *user_these, void *user_info,
                        void *user_timeout, uint32_t sigsetsize)
{
    uint64_t these;
    struct linux_siginfo info;
    timespec_t ts;
    int have_timeout = user_timeout != 0;

    if (sigsetsize != 8)
        return -EINVAL;
    if (!user_these || !valid_user_pointer(user_these, 8))
        return -EFAULT;
    if (copy_from_user(&these, user_these, sizeof(these)) < 0)
        return -EFAULT;
    if (user_info && !valid_user_pointer(user_info, sizeof(info)))
        return -EFAULT;
    if (have_timeout) {
        if (!valid_user_pointer(user_timeout, sizeof(ts)))
            return -EFAULT;
        if (copy_from_user(&ts, user_timeout, sizeof(ts)) < 0)
            return -EFAULT;
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000L)
            return -EINVAL;
    }

    int r = sigtimedwait_common(linux_mask_to_kernel(these), &info,
                                have_timeout, (uint64_t)ts.tv_sec,
                                (uint64_t)ts.tv_nsec);
    if (r >= 0 && user_info &&
        copy_to_user(user_info, &info, sizeof(info)) < 0)
        return -EFAULT;
    return r;
}

int sys_rt_sigtimedwait_time64(void *user_these, void *user_info,
                               void *user_timeout, uint32_t sigsetsize)
{
    uint64_t these;
    struct linux_siginfo info;
    struct linux_timespec64 ts;
    int have_timeout = user_timeout != 0;

    if (sigsetsize != 8)
        return -EINVAL;
    if (!user_these || !valid_user_pointer(user_these, 8))
        return -EFAULT;
    if (copy_from_user(&these, user_these, sizeof(these)) < 0)
        return -EFAULT;
    if (user_info && !valid_user_pointer(user_info, sizeof(info)))
        return -EFAULT;
    if (have_timeout) {
        if (!valid_user_pointer(user_timeout, sizeof(ts)))
            return -EFAULT;
        if (copy_from_user(&ts, user_timeout, sizeof(ts)) < 0)
            return -EFAULT;
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 ||
            ts.tv_nsec >= 1000000000LL)
            return -EINVAL;
    }

    int r = sigtimedwait_common(linux_mask_to_kernel(these), &info,
                                have_timeout, (uint64_t)ts.tv_sec,
                                (uint64_t)ts.tv_nsec);
    if (r >= 0 && user_info &&
        copy_to_user(user_info, &info, sizeof(info)) < 0)
        return -EFAULT;
    return r;
}

static void fill_ucontext(struct linux_ucontext *uc, registers_t *regs,
                          uint32_t oldmask, task_struct_t *task)
{
    memset(uc, 0, sizeof(*uc));
    { uint64_t km = kernel_mask_to_linux(oldmask); uc->uc_sigmask[0] = (uint32_t)km; uc->uc_sigmask[1] = (uint32_t)(km >> 32); }
    fill_altstack(task, &uc->uc_stack, REGS_USER_SP(regs));
    fill_sigcontext(&uc->uc_mcontext, regs, oldmask);
}

/*
 * A malformed signal frame (a sigreturn with an unmapped/truncated frame,
 * or a restore_sigcontext failure) is fatal to the faulting process on
 * Linux: force SIGSEGV instead of returning EFAULT to a restorer that would
 * then return to garbage.  The pending SIGSEGV is delivered by do_signal on
 * the way back to user mode.
 */
static int sigreturn_force_segv(registers_t *regs)
{
    (void)regs;
    unsigned long flags = signal_lock_irqsave();
    current->pending |= SIG_BIT(SIGSEGV);
    signal_unlock_irqrestore(flags);
    return -EFAULT;
}

/**
 * Linux i386 sigreturn(2): the old signal frame (SA_SIGINFO clear).  The
 * caller's restorer has already popped the signal number, so the frame is
 * eight bytes below the current user ESP.
 */
int sys_sigreturn(registers_t *regs)
{
    uint32_t frame_addr = REGS_USER_SP(regs) - 8;
    struct linux_sigframe frame;

    if (!valid_user_pointer((void *)frame_addr, sizeof(frame)))
        return sigreturn_force_segv(regs);
    if (copy_from_user(&frame, (void *)frame_addr, sizeof(frame)) < 0)
        return sigreturn_force_segv(regs);

    unsigned long sflags = signal_lock_irqsave();
    current->blocked = linux_mask_to_kernel((uint64_t)frame.sc.oldmask);
    signal_unlock_irqrestore(sflags);
    uint32_t saved_eax = frame.sc.eax;
    int r = restore_sigcontext(regs, &frame.sc);
    restore_signal_fpu(&frame.sc);
    if (r < 0)
        return sigreturn_force_segv(regs);
    return (int)saved_eax;
}

/**
 * Linux i386 rt_sigreturn(2): the SA_SIGINFO frame.  The restorer does not
 * pop a stack word, so the frame is four bytes below the current user ESP.
 */
int sys_rt_sigreturn(registers_t *regs)
{
    uint32_t frame_addr = REGS_USER_SP(regs) - 4;
    struct linux_rt_sigframe frame;

    if (!valid_user_pointer((void *)frame_addr, sizeof(frame)))
        return sigreturn_force_segv(regs);
    if (copy_from_user(&frame, (void *)frame_addr, sizeof(frame)) < 0)
        return sigreturn_force_segv(regs);

    unsigned long rflags = signal_lock_irqsave();
    current->blocked = linux_mask_to_kernel(
        (uint64_t)frame.uc.uc_sigmask[0] |
        ((uint64_t)frame.uc.uc_sigmask[1] << 32));
    apply_altstack(current, &frame.uc.uc_stack);
    signal_unlock_irqrestore(rflags);
    uint32_t saved_eax = frame.uc.uc_mcontext.eax;
    int r = restore_sigcontext(regs, &frame.uc.uc_mcontext);
    restore_signal_fpu(&frame.uc.uc_mcontext);
    if (r < 0)
        return sigreturn_force_segv(regs);
    return (int)saved_eax;
}

/**
 * sys_nice - Adjust the calling process's scheduling priority.
 * Linux semantics: lower nice value = higher priority.
 * @param inc Increment (negative = higher priority; clamped to [-20,19])
 * @return The new nice value
 */
int sys_nice(int inc)
{
    task_struct_t *task = current;
    int prio = task->priority + inc;
    if (prio < -20) prio = -20;
    if (prio > 19) prio = 19;
    if (!task_capable(task, CAP_SYS_NICE) && prio < task->priority) {
        uint32_t lim = task->rlimit_cur[RLIMIT_NICE];
        if (lim == RLIM_INFINITY) lim = 40;
        if ((uint32_t)(20 - prio) > lim) return -EACCES;
    }
    task->priority = prio;
    task->sched_slice_left = 0;
    return prio;
}

/**
 * do_signal - Deliver pending signals to the current task.
 *
 * Called from isr128 (syscall return) and from the IRQ stubs (return to
 * user mode).  regs points at a frame whose eip/cs/eflags/user_esp fields
 * live at offsets 52..68 -- the same layout as registers_t's IRET frame.
 *
 * A stop signal (default action) switches the task to TASK_STOPPED and
 * calls schedule(); the task resumes here (via SIGCONT) and re-scans the
 * pending mask, so a fatal signal delivered while stopped is then handled.
 */
/* Syscalls that Linux restarts when a caught signal has SA_RESTART. */
static int syscall_restartable(int nr)
{
    switch (nr) {
        case SYS_READ:
        case SYS_WRITE:
        case SYS_READV:
        case SYS_WRITEV:
        case SYS_WAITPID:
        case SYS_WAIT4:
        case SYS_IOCTL:
            return 1;
        default:
            return 0;
    }
}

void do_signal(registers_t *regs)
{
    task_struct_t *task = current;
    if (!task || task->pid == 0)
        return;
    rseq_notify_resume(regs);

    int was_syscall = task->syscall_active;
    task->syscall_active = 0;

    if (task->ptrace_traced)
        task->ptrace_orig_eax = was_syscall ? task->syscall_nr : 0xffffffffu;

restart_scan:
    if (signal_pending_mask(task, ~0ULL) == 0)
        return;

    for (int sig = 1; sig < NSIG; sig++) {
        uint64_t mask = SIG_BIT(sig);
        struct linux_siginfo sig_info;
        int tr = signal_take_deliverable(task, sig, &sig_info);
        if (tr < 0)
            continue;
        if (tr == 0)
            fill_siginfo(&sig_info, sig);

        /* Traced tasks report a signal-delivery-stop before disposition.
         * SIGKILL cannot be stopped by ptrace. */
        if (task->ptrace_traced && sig != SIGKILL) {
            int rs = ptrace_signal_stop(task, sig, &sig_info, regs);
            if (rs == 0) {
                sigsuspend_finish(task);
                continue;
            }
            if (rs != sig) {
                signal_raise_pending(task, rs);
                goto restart_scan;
            }
            memcpy(&sig_info, task->ptrace_siginfo, sizeof(sig_info));
        }

        unsigned long sflags = signal_lock_irqsave();
        uint32_t handler = task->sighand->handlers[sig];
        signal_unlock_irqrestore(sflags);

        /* Ignored? */
        if (handler == SIG_IGN) {
            sigsuspend_finish(task);
            continue;
        }

        /* Default action? */
        if (handler == SIG_DFL) {
            if (sig_default_terminates(sig)) {
                printk("[SIG] pid %d (%s): killed by signal %d\n",
                       task->pid, task->name, sig);
                do_exit(128 + sig);         /* never returns */
            }
            if (sig_default_stops(sig)) {
                /* Stop the task.  It resumes (here) when SIGCONT arrives. */
                sflags = signal_lock_irqsave();
                sched_set_state(task, TASK_STOPPED);
                task->stop_sig = sig;
                task->stop_reported = 0;
                task->continued = 0;
                signal_unlock_irqrestore(sflags);

                /* Notify/wake a parent waiting in waitpid(WUNTRACED). */
                task_struct_t *parent = find_task_by_pid(task->ppid);
                if (parent && parent != task) {
                    send_sigchld_info(parent, task, 5, sig);
                    wake_up(&parent->wait);
                }

                sigsuspend_finish(task);
                schedule();                 /* blocked until SIGCONT */
                continue;                   /* re-scan pending (e.g. SIGKILL) */
            }
            sigsuspend_finish(task);
            continue;                       /* default ignore: SIGCHLD, ... */
        }

        /* Catchable handler: snapshot mutable action/mask state under the
         * signal lock; user-frame preparation runs outside it. */
        sflags = signal_lock_irqsave();
        if (task->sighand->hflags[sig] & SA_RESETHAND)
            task->sighand->handlers[sig] = SIG_DFL;
        uint32_t flags = task->sighand->hflags[sig];
        uint64_t old_blocked = task->blocked;
        if (task->sigsuspend_active) {
            old_blocked = task->sigsuspend_saved_mask;
            task->sigsuspend_active = 0;
        }
        uint64_t add = task->sighand->hmask[sig];
        if (!(flags & SA_NODEFER))
            add |= mask;
        uint32_t restorer = task->sighand->restorer[sig];
        signal_unlock_irqrestore(sflags);

        uint32_t old_esp = REGS_USER_SP(regs);
        uint32_t signal_esp = old_esp;
        uint32_t stack_limit = task->mm->stack_start;
        /* Thread stacks are mmap allocations at the lower mmap region, not
         * the main stack just below USER_STACK_TOP.  Only require that a
         * thread signal frame stays in plausible user space. */
        if (task->pid != task->tgid)
            stack_limit = 0x1000u;
        if ((flags & SA_ONSTACK) && task->altstack_size &&
            !altstack_on(task, old_esp)) {
            signal_esp = task->altstack_sp + task->altstack_size;
            stack_limit = task->altstack_sp;
        }

        /* Linux SA_RESTART: the syscall returned -EINTR.  Rewind the saved
         * user instruction pointer to the 2-byte int 0x80 and restore the
         * syscall number; the handler's sigreturn then re-enters the kernel
         * with the original argument registers. */
        if (was_syscall && (flags & SA_RESTART) &&
            (int32_t)regs->eax == -EINTR &&
            syscall_restartable((int)task->syscall_nr)) {
            regs->eax = task->syscall_nr;
            REGS_IP(regs) = task->syscall_eip - 2;
        }

        uint32_t frame_addr, frame_size, fpu_addr = 0;
        uint32_t pinfo = 0, puc = 0;
        int have_fpu = cpu_has_feature(CPU_FEAT_FPU);

        if (flags & SA_SIGINFO) {
            struct linux_rt_sigframe rf;

            frame_size = sizeof(rf) +
                         (have_fpu ? sizeof(struct linux_fpstate32) : 0);
            frame_addr = signal_esp - frame_size;
            frame_addr = ((frame_addr + 4) & ~15u) - 4;
            if (frame_addr < stack_limit)
                continue;
            fpu_addr = frame_addr + sizeof(rf);

            if (!(flags & SA_RESTORER) || restorer == 0) {
                uint8_t tramp[7] = {
                    0xB8, 0xAD, 0x00, 0x00, 0x00, 0xCD, 0x80
                };   /* mov $173,%eax ; int $0x80 */
                if (copy_to_user((void *)SIGNAL_RT_TRAMPOLINE_VA,
                                 tramp, sizeof(tramp)) < 0)
                    continue;
                restorer = SIGNAL_RT_TRAMPOLINE_VA;
            }

            memset(&rf, 0, sizeof(rf));
            rf.pretcode = restorer;
            rf.sig = sig;
            rf.pinfo = frame_addr +
                       offsetof(struct linux_rt_sigframe, info);
            rf.puc = frame_addr +
                     offsetof(struct linux_rt_sigframe, uc);
            rf.info = sig_info;
            fill_ucontext(&rf.uc, regs, old_blocked, task);
            if (have_fpu)
                rf.uc.uc_mcontext.fpstate = fpu_addr;
            if (copy_to_user((void *)frame_addr, &rf, sizeof(rf)) < 0)
                continue;
            if (have_fpu) {
                struct linux_fpstate32 fp;
                fill_fpstate32(&fp);
                if (copy_to_user((void *)fpu_addr, &fp, sizeof(fp)) < 0)
                    continue;
            }

            pinfo = rf.pinfo;
            puc = rf.puc;
            regs->eax = (uint32_t)sig;
            regs->edx = pinfo;
            regs->ecx = puc;
        } else {
            struct linux_sigframe sf;

            frame_size = sizeof(sf) +
                         (have_fpu ? sizeof(struct linux_fpstate32) : 0);
            frame_addr = signal_esp - frame_size;
            frame_addr = ((frame_addr + 4) & ~15u) - 4;
            if (frame_addr < stack_limit)
                continue;
            fpu_addr = frame_addr + sizeof(sf);

            if (!(flags & SA_RESTORER) || restorer == 0) {
                uint8_t tramp[8] = {
                    0x58, 0xB8, 0x77, 0x00, 0x00, 0x00, 0xCD, 0x80
                };   /* popl %eax ; mov $119,%eax ; int $0x80 */
                if (copy_to_user((void *)SIGNAL_TRAMPOLINE_VA,
                                 tramp, sizeof(tramp)) < 0)
                    continue;
                restorer = SIGNAL_TRAMPOLINE_VA;
            }

            memset(&sf, 0, sizeof(sf));
            sf.pretcode = restorer;
            sf.sig = sig;
            fill_sigcontext(&sf.sc, regs, old_blocked);
            if (have_fpu)
                sf.sc.fpstate = fpu_addr;
            if (copy_to_user((void *)frame_addr, &sf, sizeof(sf)) < 0)
                continue;
            if (have_fpu) {
                struct linux_fpstate32 fp;
                fill_fpstate32(&fp);
                if (copy_to_user((void *)fpu_addr, &fp, sizeof(fp)) < 0)
                    continue;
            }

            regs->eax = (uint32_t)sig;
            regs->edx = 0;
            regs->ecx = 0;
        }

        sflags = signal_lock_irqsave();
        task->blocked |= add;
        signal_unlock_irqrestore(sflags);
        REGS_USER_SP(regs) = frame_addr;
        REGS_IP(regs) = handler;
        return;
    }
}
