/* ============================================================================
 * Signal Implementation
 *
 * A small, self-contained signal subsystem:
 *   - task_struct carries pending/blocked masks and a per-signal action table
 *   - sys_signal()/sys_sigaction() install dispositions (SIG_DFL/SIG_IGN or a
 *     user function), including the POSIX sa_mask / SA_* flags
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
#include "kernel/process.h"
#include "linux/signal.h"
#include "lib/printk.h"
#include "errno.h"
#include "lib/string.h"

/* ============================================================================
 * Default action tables
 * ============================================================================ */

/* Signals whose default action is to terminate the task. */
/* The kernel's masks use bit N for signal N, while Linux sigset_t uses
 * bit N-1.  Convert at the Linux syscall boundary. */
static uint32_t linux_mask_to_kernel(uint32_t mask)
{
    return (mask << 1) & 0xFFFFFFFEu;
}

static uint32_t kernel_mask_to_linux(uint32_t mask)
{
    return (mask >> 1) & 0x7FFFFFFFu;
}

static int sig_default_terminates(int sig)
{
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
 * sys_signal - Install a handler for a signal (or SIG_DFL/SIG_IGN).
 */
int sys_signal(int signum, uint32_t handler)
{
    if (signum < 1 || signum >= NSIG)
        return -EINVAL;
    /* SIGKILL and SIGSTOP can never be caught or ignored */
    if (signum == SIGKILL || signum == SIGSTOP)
        return -EINVAL;

    task_struct_t *task = current;
    uint32_t old = task->sig_handlers[signum];
    task->sig_handlers[signum] = handler;
    task->sig_hmask[signum]    = 0;
    task->sig_hflags[signum]   = 0;
    task->sig_restorer[signum] = 0;
    return (int)old;
}

/**
 * sys_sigaction - Install a signal handler with POSIX semantics.
 */
int sys_sigaction(int signum, sigaction_t *user_new, sigaction_t *user_old)
{
    if (signum < 1 || signum >= NSIG)
        return -EINVAL;
    if (signum == SIGKILL || signum == SIGSTOP)
        return -EINVAL;

    task_struct_t *task = current;

    /* Write the old action first (Linux semantics: old is filled even if
     * the new action turns out to be invalid). */
    if (user_old) {
        if (!valid_user_pointer(user_old, sizeof(sigaction_t)))
            return -EFAULT;
        sigaction_t old;
        old.sa_handler  = task->sig_handlers[signum];
        old.sa_mask     = task->sig_hmask[signum];
        old.sa_flags    = task->sig_hflags[signum];
        old.sa_restorer = task->sig_restorer[signum];
        if (copy_to_user(user_old, &old, sizeof(old)) < 0)
            return -EFAULT;
    }

    if (user_new) {
        if (!valid_user_pointer(user_new, sizeof(sigaction_t)))
            return -EFAULT;
        sigaction_t n;
        if (copy_from_user(&n, user_new, sizeof(n)) < 0)
            return -EFAULT;

        /* SIG_DFL/SIG_IGN or a valid user-space handler address. */
        task->sig_handlers[signum] = n.sa_handler;
        task->sig_hmask[signum]    = n.sa_mask;
        task->sig_hflags[signum]   = n.sa_flags;
        task->sig_restorer[signum] = n.sa_restorer;
    }
    return 0;
}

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
        old.sa_handler  = task->sig_handlers[signum];
        old.sa_flags    = task->sig_hflags[signum];
        old.sa_restorer = task->sig_restorer[signum];
        old.sa_mask[0]  = kernel_mask_to_linux(task->sig_hmask[signum]);
        old.sa_mask[1]  = 0;
        if (copy_to_user(user_old, &old, sizeof(old)) < 0)
            return -EFAULT;
    }

    if (user_new) {
        struct linux_sigaction n;
        if (!valid_user_pointer(user_new, sizeof(n)))
            return -EFAULT;
        if (copy_from_user(&n, user_new, sizeof(n)) < 0)
            return -EFAULT;

        task->sig_handlers[signum] = n.sa_handler;
        task->sig_hflags[signum]   = n.sa_flags;
        task->sig_restorer[signum] = n.sa_restorer;
        task->sig_hmask[signum]    = linux_mask_to_kernel(n.sa_mask[0]);
    }
    return 0;
}

/**
 * sys_sigprocmask - Examine / change the blocked signal mask.
 */
int sys_sigprocmask(int how, sigset_t *user_new, sigset_t *user_old)
{
    task_struct_t *task = current;

    if (user_old) {
        if (!valid_user_pointer(user_old, sizeof(sigset_t)))
            return -EFAULT;
        if (copy_to_user(user_old, &task->blocked, sizeof(sigset_t)) < 0)
            return -EFAULT;
    }

    if (!user_new)
        return 0;   /* query only */

    if (!valid_user_pointer(user_new, sizeof(sigset_t)))
        return -EFAULT;

    sigset_t new;
    if (copy_from_user(&new, user_new, sizeof(new)) < 0)
        return -EFAULT;

    /* SIGKILL and SIGSTOP can never be blocked. */
    new &= ~((1u << SIGKILL) | (1u << SIGSTOP));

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
            return -EINVAL;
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
        uint64_t old = (uint64_t)kernel_mask_to_linux(task->blocked);
        if (copy_to_user(user_old, &old, sizeof(old)) < 0)
            return -EFAULT;
    }

    if (!user_new)
        return 0;

    uint64_t new64;
    if (copy_from_user(&new64, user_new, sizeof(new64)) < 0)
        return -EFAULT;

    sigset_t new = linux_mask_to_kernel((uint32_t)new64);
    new &= ~((1u << SIGKILL) | (1u << SIGSTOP));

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
            return -EINVAL;
    }
    return 0;
}

/**
 * sys_sigpending - Examine pending (not-yet-delivered) signals.
 * POSIX: returns the set of signals that are pending AND blocked from
 * delivery (i.e. waiting for the block to be lifted).
 */
int sys_sigpending(sigset_t *user_set)
{
    if (!user_set || !valid_user_pointer(user_set, sizeof(sigset_t)))
        return -EFAULT;

    sigset_t set = current->pending & current->blocked;
    if (copy_to_user(user_set, &set, sizeof(set)) < 0)
        return -EFAULT;
    return 0;
}

int sys_rt_sigpending(void *user_set, uint32_t sigsetsize)
{
    if (sigsetsize != 8)
        return -EINVAL;
    if (!user_set || !valid_user_pointer(user_set, 8))
        return -EFAULT;

    uint64_t set = (uint64_t)kernel_mask_to_linux(current->pending &
                                                  current->blocked);
    if (copy_to_user(user_set, &set, sizeof(set)) < 0)
        return -EFAULT;
    return 0;
}

/**
 * sys_sigsuspend - Temporarily replace the signal mask and wait.
 * Returns -EINTR once a signal wakes us (the signal is delivered by
 * do_signal at the syscall return).
 */
int sys_pause(void)
{
    task_struct_t *task = current;
    while (!(task->pending & ~task->blocked))
        sleep_on(&task->wait);
    return -EINTR;
}

static void sigsuspend_finish(task_struct_t *task)
{
    if (task->sigsuspend_active) {
        task->blocked = task->sigsuspend_saved_mask;
        task->sigsuspend_active = 0;
    }
}

static int sigsuspend_mask(uint32_t mask)
{
    task_struct_t *task = current;
    task->sigsuspend_saved_mask = task->blocked;
    task->sigsuspend_active = 1;
    task->blocked = mask & ~((1u << SIGKILL) | (1u << SIGSTOP));

    /* Wait until a signal is actually deliverable under the temporary mask.
     * A wake-up for a blocked signal must not end sigsuspend.  Interrupts
     * are disabled during syscalls, so this check and sleep_on() are atomic
     * with respect to IRQ-driven wakeups. */
    while (!(task->pending & ~task->blocked))
        sleep_on(&task->wait);
    return -EINTR;
}

int sys_sigsuspend(sigset_t *user_mask)
{
    if (!user_mask || !valid_user_pointer(user_mask, sizeof(sigset_t)))
        return -EFAULT;

    sigset_t mask;
    if (copy_from_user(&mask, user_mask, sizeof(mask)) < 0)
        return -EFAULT;
    return sigsuspend_mask(mask);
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
    return sigsuspend_mask(linux_mask_to_kernel((uint32_t)mask64));
}

/**
 * send_signal - Set the pending bit on a task (no delivery here).
 * Safe from interrupt context: only touches task fields + wake_up().
 */
int send_signal(uint32_t pid, int signum)
{
    if (signum < 1 || signum >= NSIG)
        return -1;

    task_struct_t *task = find_task_by_pid(pid);
    if (!task)
        return -1;

    task->pending |= (1u << signum);

    /* SIGCONT: resume a stopped task and wake a blocked one. */
    if (signum == SIGCONT) {
        if (task->state == TASK_STOPPED) {
            task->state = TASK_READY;
            task->stop_sig = 0;
            task->stop_reported = 0;
            task->continued = 1;
            task_struct_t *parent = find_task_by_pid(task->ppid);
            if (parent && parent != task)
                wake_up(&parent->wait);
        } else if (task->state == TASK_BLOCKED) {
            wake_up(&task->wait);
        }
        return 0;
    }

    /* A stopped task must be woken so it can handle a terminating signal. */
    if (task->state == TASK_STOPPED && sig_default_terminates(signum)) {
        task->state = TASK_READY;
        task->stop_sig = 0;
        task->stop_reported = 0;
    }

    /* Wake a blocked task so it can notice the pending signal
     * (read()/nanosleep() return -EINTR; wait() re-scans). */
    if (task->state == TASK_BLOCKED)
        wake_up(&task->wait);

    return 0;
}

/**
 * send_signal_group - Send a signal to every member of a process group.
 */
int send_signal_group(int pgid, int signum)
{
    int matched = 0;
    list_head_t *pos;
    list_head_t *tl = task_list_head();
    list_for_each(pos, tl) {
        task_struct_t *t = list_entry(pos, task_struct_t, task_list);
        if (t->pid == 0)
            continue;
        if ((int)t->pgid != pgid)
            continue;
        send_signal(t->pid, signum);
        matched = 1;
    }
    return matched;
}

/**
 * send_signal_all - Send a signal to every user process except PID 0.
 */
int send_signal_all(int signum)
{
    int matched = 0;
    list_head_t *pos;
    list_head_t *tl = task_list_head();
    list_for_each(pos, tl) {
        task_struct_t *t = list_entry(pos, task_struct_t, task_list);
        if (t->pid == 0)
            continue;
        send_signal(t->pid, signum);
        matched = 1;
    }
    return matched;
}

/**
 * sys_kill - kill() syscall: send a signal to a process or process group.
 */
int sys_kill(int pid, int signum)
{
    if (signum == 0) {
        /* kill(pid, 0) is an existence check: signal 0 never delivered. */
        if (pid > 0)
            return find_task_by_pid((uint32_t)pid) ? 0 : -ESRCH;
        return 0;
    }
    if (signum < 1 || signum >= NSIG)
        return -EINVAL;

    if (pid > 0)
        return send_signal((uint32_t)pid, signum) < 0 ? -ESRCH : 0;

    if (pid == 0)
        return send_signal_group((int)current->pgid, signum) ? 0 : -ESRCH;

    if (pid == -1)
        return send_signal_all(signum) ? 0 : -ESRCH;

    /* pid < -1: process group -pid */
    return send_signal_group(-pid, signum) ? 0 : -ESRCH;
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
    sc->oldmask = kernel_mask_to_linux(oldmask);
}

static int restore_sigcontext(registers_t *regs,
                              const struct linux_sigcontext *sc)
{
    regs->gs = sc->gs;
    regs->fs = sc->fs;
    regs->es = sc->es;
    regs->ds = sc->ds;
    regs->edi = sc->edi;
    regs->esi = sc->esi;
    regs->ebp = sc->ebp;
    regs->ebx = sc->ebx;
    regs->edx = sc->edx;
    regs->ecx = sc->ecx;
    REGS_IP(regs) = sc->eip;
    REGS_CS(regs) = sc->cs;
    REGS_FLAGS(regs) = sc->eflags;
    REGS_USER_SP(regs) = sc->esp;
    REGS_SS(regs) = sc->ss;
    return (int)sc->eax;
}

static void fill_siginfo(struct linux_siginfo *si, int sig)
{
    memset(si, 0, sizeof(*si));
    si->si_signo = sig;
    si->si_errno = 0;
    si->si_code = LINUX_SI_USER;
}

static void fill_ucontext(struct linux_ucontext *uc, registers_t *regs,
                          uint32_t oldmask, task_struct_t *task)
{
    memset(uc, 0, sizeof(*uc));
    uc->uc_sigmask[0] = kernel_mask_to_linux(oldmask);
    fill_altstack(task, &uc->uc_stack, REGS_USER_SP(regs));
    fill_sigcontext(&uc->uc_mcontext, regs, oldmask);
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
        return -EFAULT;
    if (copy_from_user(&frame, (void *)frame_addr, sizeof(frame)) < 0)
        return -EFAULT;

    current->blocked = linux_mask_to_kernel(frame.sc.oldmask) &
                       ~((1u << SIGKILL) | (1u << SIGSTOP));
    return restore_sigcontext(regs, &frame.sc);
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
        return -EFAULT;
    if (copy_from_user(&frame, (void *)frame_addr, sizeof(frame)) < 0)
        return -EFAULT;

    current->blocked = linux_mask_to_kernel(frame.uc.uc_sigmask[0]) &
                       ~((1u << SIGKILL) | (1u << SIGSTOP));
    apply_altstack(current, &frame.uc.uc_stack);
    return restore_sigcontext(regs, &frame.uc.uc_mcontext);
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
    if (prio < -20)
        prio = -20;
    if (prio > 19)
        prio = 19;
    task->priority = prio;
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
void do_signal(registers_t *regs)
{
    task_struct_t *task = current;
    if (!task || task->pid == 0)
        return;
    if (task->pending == 0)
        return;

    for (int sig = 1; sig < NSIG; sig++) {
        uint32_t mask = (1u << sig);
        if (!(task->pending & mask))
            continue;
        if (task->blocked & mask)
            continue;

        /* Consume the signal now. */
        task->pending &= ~mask;

        uint32_t handler = task->sig_handlers[sig];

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
                task->state = TASK_STOPPED;
                task->stop_sig = sig;
                task->stop_reported = 0;
                task->continued = 0;

                /* Wake a parent waiting in waitpid(WUNTRACED). */
                task_struct_t *parent = find_task_by_pid(task->ppid);
                if (parent && parent != task)
                    wake_up(&parent->wait);

                sigsuspend_finish(task);
                schedule();                 /* blocked until SIGCONT */
                continue;                   /* re-scan pending (e.g. SIGKILL) */
            }
            sigsuspend_finish(task);
            continue;                       /* default ignore: SIGCHLD, ... */
        }

        /* Catchable handler. */
        if (task->sig_hflags[sig] & SA_RESETHAND)
            task->sig_handlers[sig] = SIG_DFL;

        uint32_t flags = task->sig_hflags[sig];
        uint32_t old_blocked = task->blocked;
        if (task->sigsuspend_active) {
            old_blocked = task->sigsuspend_saved_mask;
            task->sigsuspend_active = 0;
        }
        uint32_t add = task->sig_hmask[sig];
        if (!(flags & SA_NODEFER))
            add |= mask;

        uint32_t old_esp = REGS_USER_SP(regs);
        uint32_t signal_esp = old_esp;
        uint32_t stack_limit = task->mm.stack_start;
        if ((flags & SA_ONSTACK) && task->altstack_size &&
            !altstack_on(task, old_esp)) {
            signal_esp = task->altstack_sp + task->altstack_size;
            stack_limit = task->altstack_sp;
        }

        uint32_t restorer = task->sig_restorer[sig];
        uint32_t frame_addr, frame_size;
        uint32_t pinfo = 0, puc = 0;

        if (flags & SA_SIGINFO) {
            struct linux_rt_sigframe rf;

            frame_size = sizeof(rf);
            frame_addr = signal_esp - frame_size;
            frame_addr = ((frame_addr + 4) & ~15u) - 4;
            if (frame_addr < stack_limit)
                continue;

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
            fill_siginfo(&rf.info, sig);
            fill_ucontext(&rf.uc, regs, old_blocked, task);
            if (copy_to_user((void *)frame_addr, &rf, sizeof(rf)) < 0)
                continue;

            pinfo = rf.pinfo;
            puc = rf.puc;
            regs->eax = (uint32_t)sig;
            regs->edx = pinfo;
            regs->ecx = puc;
        } else {
            struct linux_sigframe sf;

            frame_size = sizeof(sf);
            frame_addr = signal_esp - frame_size;
            frame_addr = ((frame_addr + 4) & ~15u) - 4;
            if (frame_addr < stack_limit)
                continue;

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
            if (copy_to_user((void *)frame_addr, &sf, sizeof(sf)) < 0)
                continue;

            regs->eax = (uint32_t)sig;
            regs->edx = 0;
            regs->ecx = 0;
        }

        task->blocked |= add;
        REGS_USER_SP(regs) = frame_addr;
        REGS_IP(regs) = handler;
        return;
    }
}


