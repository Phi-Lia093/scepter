/* ============================================================================
 * ptrace(2) - i386 Linux 2.6.32 compatible process tracing
 * ============================================================================ */

#include "kernel/ptrace.h"
#include "kernel/sched.h"
#include "kernel/signal.h"
#include "kernel/process.h"
#include "kernel/syscall.h"
#include "abi.h"
#include "paging.h"
#include "mm/vma.h"
#include "mm/highmem.h"
#include "uaccess.h"
#include "errno.h"
#include "lib/string.h"
#include "lib/printk.h"
#include "arch/ldt.h"
#include "linux/signal.h"

#define PTRACE_TRACEME 0
#define PTRACE_PEEKTEXT 1
#define PTRACE_PEEKDATA 2
#define PTRACE_PEEKUSR 3
#define PTRACE_POKETEXT 4
#define PTRACE_POKEDATA 5
#define PTRACE_POKEUSR 6
#define PTRACE_CONT 7
#define PTRACE_KILL 8
#define PTRACE_SINGLESTEP 9
#define PTRACE_GETREGS 12
#define PTRACE_SETREGS 13
#define PTRACE_GETFPREGS 14
#define PTRACE_SETFPREGS 15
#define PTRACE_ATTACH 16
#define PTRACE_DETACH 17
#define PTRACE_GETFPXREGS 18
#define PTRACE_SETFPXREGS 19
#define PTRACE_OLDSETOPTIONS 21
#define PTRACE_SYSCALL 24
#define PTRACE_SYSEMU 31
#define PTRACE_SYSEMU_SINGLESTEP 32
#define PTRACE_SINGLEBLOCK 33
#define PTRACE_GET_THREAD_AREA 25
#define PTRACE_SET_THREAD_AREA 26
#define PTRACE_SETOPTIONS 0x4200
#define PTRACE_GETEVENTMSG 0x4201
#define PTRACE_GETSIGINFO 0x4202
#define PTRACE_SETSIGINFO 0x4203
#define PTRACE_O_TRACESYSGOOD 0x00000001
#define PTRACE_O_TRACEFORK 0x00000002
#define PTRACE_O_TRACEVFORK 0x00000004
#define PTRACE_O_TRACECLONE 0x00000008
#define PTRACE_O_TRACEEXEC 0x00000010
#define PTRACE_O_TRACEVFORKDONE 0x00000020
#define PTRACE_O_TRACEEXIT 0x00000040
#define PTRACE_EVENT_FORK 1
#define PTRACE_EVENT_VFORK 2
#define PTRACE_EVENT_CLONE 3
#define PTRACE_EVENT_EXEC 4
#define PTRACE_EVENT_VFORK_DONE 5
#define PTRACE_EVENT_EXIT 6

#define PTRACE_STOP_SIGNAL  1
#define PTRACE_STOP_SYSCALL 2
#define PTRACE_STOP_EVENT   3

/* i386 userspace register layout exposed by PTRACE_GETREGS/SETREGS. */
struct ptrace_user_regs {
    uint32_t ebx, ecx, edx, esi, edi, ebp, eax;
    uint32_t xds, xes, xfs, xgs;
    uint32_t orig_eax, eip, xcs, eflags, esp, xss;
};

static int ptrace_may_access(task_struct_t *t)
{
    if (!t || t == current)
        return -EPERM;
    if (t->pid == 0 || t->pid == 1)
        return -EPERM;
    if (t->state == TASK_ZOMBIE)
        return -ESRCH;
    if (task_capable(current, CAP_SYS_PTRACE))
        return 0;
    if (current->euid == t->uid || current->euid == t->euid ||
        current->uid == t->uid)
        return 0;
    return -EPERM;
}

static int ptrace_is_tracer(task_struct_t *t)
{
    if (!t || !t->ptrace_traced || t->ptracer_pid != current->pid)
        return 0;
    return 1;
}

/* ---- Target userspace memory access via physical page mapping ---- */

static int ptrace_mem_read(task_struct_t *t, uint32_t addr, void *out, size_t len)
{
    if (!t || !t->mm) return -EIO;
    if ((uint64_t)addr + len > (uint64_t)USER_STACK_TOP) return -EIO;
    while (len) {
        uint32_t page = addr & ~0xFFFu;
        uint32_t off = addr - page;
        size_t n = PAGE_SIZE - off;
        if (n > len) n = len;
        uint64_t phys; uint32_t flags;
        if (mmu_user_lookup(t, page, &phys, &flags) != 1) return -EIO;
        void *map = kmap_page(phys);
        if (!map) return -EIO;
        memcpy(out, (char *)map + off, n);
        kunmap_page(map);
        addr += (uint32_t)n; out = (char *)out + n; len -= n;
    }
    return 0;
}

static int ptrace_mem_write(task_struct_t *t, uint32_t addr, const void *in, size_t len)
{
    if (!t || !t->mm) return -EIO;
    if ((uint64_t)addr + len > (uint64_t)USER_STACK_TOP) return -EIO;
    while (len) {
        uint32_t page = addr & ~0xFFFu;
        uint32_t off = addr - page;
        size_t n = PAGE_SIZE - off;
        if (n > len) n = len;
        uint64_t phys; uint32_t flags;
        if (mmu_user_lookup(t, page, &phys, &flags) != 1) return -EIO;
        void *map = kmap_page(phys);
        if (!map) return -EIO;
        memcpy((char *)map + off, in, n);
        kunmap_page(map);
        addr += (uint32_t)n; in = (const char *)in + n; len -= n;
    }
    return 0;
}

/* ---- Register/user-area helpers ---- */

static void regs_to_user(task_struct_t *t, const registers_t *r,
                         struct ptrace_user_regs *u)
{
    u->ebx = r->ebx; u->ecx = r->ecx; u->edx = r->edx;
    u->esi = r->esi; u->edi = r->edi; u->ebp = r->ebp; u->eax = r->eax;
    u->xds = r->ds; u->xes = r->es; u->xfs = r->fs; u->xgs = r->gs;
    u->orig_eax = t->ptrace_orig_eax;
    u->eip = r->eip; u->xcs = r->cs; u->eflags = r->eflags;
    u->esp = r->user_esp; u->xss = r->ss;
}

static void user_to_regs(const struct ptrace_user_regs *u, registers_t *r)
{
    r->ebx = u->ebx; r->ecx = u->ecx; r->edx = u->edx;
    r->esi = u->esi; r->edi = u->edi; r->ebp = u->ebp; r->eax = u->eax;
    r->ds = u->xds; r->es = u->xes; r->fs = u->xfs; r->gs = u->xgs;
    r->eip = u->eip; r->cs = u->xcs; r->eflags = u->eflags;
    r->user_esp = u->esp; r->ss = u->xss;
}

static uint32_t *user_area_word(task_struct_t *t, uint32_t off, int *err)
{
    registers_t *r = t->ptrace_regs;
    *err = 0;
    if (!r || (off & 3) || off > 16 * 4) { *err = -EIO; return NULL; }
    switch (off / 4) {
    case 0: return &r->ebx;
    case 1: return &r->ecx;
    case 2: return &r->edx;
    case 3: return &r->esi;
    case 4: return &r->edi;
    case 5: return &r->ebp;
    case 6: return &r->eax;
    case 7: return &r->ds;
    case 8: return &r->es;
    case 9: return &r->fs;
    case 10: return &r->gs;
    case 11: return &t->ptrace_orig_eax;
    case 12: return &r->eip;
    case 13: return &r->cs;
    case 14: return &r->eflags;
    case 15: return &r->user_esp;
    case 16: return &r->ss;
    default: *err = -EIO; return NULL;
    }
}

/* ---- Stop / resume core ---- */

static void ptrace_stop_common(task_struct_t *t, int sig, int kind,
                               uint32_t eventmsg, struct task_struct *tracer,
                               const struct linux_siginfo *info, registers_t *regs)
{
    t->ptrace_stopped = 1;
    t->ptrace_singleblock = 0;
    t->ptrace_stop_kind = kind;
    t->ptrace_stop_sig = sig;
    t->ptrace_eventmsg = eventmsg;
    t->ptrace_regs = regs;
    t->ptrace_resume_sig = sig;
    if (info)
        memcpy(t->ptrace_siginfo, info, sizeof(t->ptrace_siginfo));
    else
        memset(t->ptrace_siginfo, 0, sizeof(t->ptrace_siginfo));

    t->state = TASK_STOPPED;
    t->stop_sig = (uint32_t)sig;
    t->stop_reported = 0;
    t->continued = 0;

    if (!tracer)
        tracer = find_task_by_pid(t->ptracer_pid);
    if (tracer)
        wake_up(&tracer->wait);

    schedule();

    /* Resumed here by PTRACE_CONT/SYSCALL/SINGLESTEP/DETACH/KILL. */
    int res = t->ptrace_resume_sig;
    t->ptrace_stopped = 0;
    t->ptrace_regs = NULL;
    t->stop_reported = 0;

    if (kind != PTRACE_STOP_SIGNAL && res > 0 && res < NSIG) {
        if (res == SIGKILL)
            do_exit(128 + SIGKILL);
        (void)send_signal_info(t->pid, res, NULL);
    }
}

int ptrace_signal_stop(task_struct_t *task, int sig,
                       const struct linux_siginfo *info, registers_t *regs)
{
    if (!task->ptrace_traced || sig == SIGKILL)
        return sig;
    ptrace_stop_common(task, sig, PTRACE_STOP_SIGNAL, 0, NULL, info, regs);
    int rs = (int)task->ptrace_resume_sig;
    if (rs < 0 || rs >= NSIG)
        rs = 0;
    return rs;
}

static int ptrace_is_branch(const uint8_t *b, int n)
{
    if (n < 1) return 0;
    uint8_t op = b[0];
    if ((op >= 0x70 && op <= 0x7F) || op == 0xE8 || op == 0xE9 ||
        op == 0xEB || op == 0xEA || op == 0x9A || op == 0xC3 ||
        op == 0xC2 || op == 0xCB || op == 0xCA || op == 0xCF ||
        (op >= 0xE0 && op <= 0xE3) || op == 0xCC || op == 0xCD ||
        op == 0xCE || op == 0xFF)
        return 1;
    if (op == 0x0F && n >= 2) {
        uint8_t op2 = b[1];
        if (op2 >= 0x80 && op2 <= 0x8F) return 1;
        if (op2 == 0x34 || op2 == 0x05 || op2 == 0x0B) return 1;
    }
    return 0;
}

int ptrace_singleblock_step(task_struct_t *task, registers_t *regs)
{
    if (!task->ptrace_singleblock)
        return 0;
    uint8_t b[8];
    int n = -1;
    for (int len = 6; len >= 1; len--) {
        if (ptrace_mem_read(task, task->ptrace_prev_eip, b, (size_t)len) == 0) {
            n = len;
            break;
        }
    }
    if (n > 0 && !ptrace_is_branch(b, n)) {
        task->ptrace_prev_eip = regs->eip;
        regs->eflags |= 0x100u;
        return 1;
    }
    task->ptrace_singleblock = 0;
    return 0;
}

void ptrace_trap_stop(task_struct_t *task, registers_t *regs)
{
    if (!task->ptrace_traced)
        return;
    task->ptrace_orig_eax = 0xffffffffu;
    ptrace_stop_common(task, SIGTRAP, PTRACE_STOP_EVENT, 0, NULL, NULL, regs);
}

void ptrace_syscall_entry(task_struct_t *task, registers_t *regs)
{
    if (!task->ptrace_traced || !task->ptrace_syscall_trace)
        return;
    task->ptrace_orig_eax = regs->eax;
    int sig = (task->ptrace_options & PTRACE_O_TRACESYSGOOD) ? (SIGTRAP | 0x80) : SIGTRAP;
    ptrace_stop_common(task, sig, PTRACE_STOP_SYSCALL, 0, NULL, NULL, regs);
}

void ptrace_syscall_exit(task_struct_t *task, registers_t *regs)
{
    if (!task->ptrace_traced || !task->ptrace_syscall_trace)
        return;
    int sig = (task->ptrace_options & PTRACE_O_TRACESYSGOOD) ? (SIGTRAP | 0x80) : SIGTRAP;
    ptrace_stop_common(task, sig, PTRACE_STOP_SYSCALL, 0, NULL, NULL, regs);
}

void ptrace_exec_stop(task_struct_t *task, uint32_t *entry, uint32_t *esp)
{
    if (!task->ptrace_traced)
        return;
    registers_t r;
    memset(&r, 0, sizeof(r));
    r.eip = *entry;
    r.user_esp = *esp;
    r.cs = 0x1b; r.ss = 0x23;
    r.ds = r.es = r.fs = 0x23; r.gs = 0x33;
    r.eflags = 0x202;
    task->ptrace_orig_eax = 0xffffffffu;
    uint32_t msg = (task->ptrace_options & PTRACE_O_TRACEEXEC) ? task->pid : 0;
    ptrace_stop_common(task, SIGTRAP, PTRACE_STOP_EVENT, msg, NULL, NULL, &r);
    *entry = r.eip;
    *esp = r.user_esp;
}

void ptrace_exit_stop(task_struct_t *task, int exit_code)
{
    if (!task->ptrace_traced)
        return;
    if (!(task->ptrace_options & PTRACE_O_TRACEEXIT))
        return;
    task->ptrace_orig_eax = 0xffffffffu;
    ptrace_stop_common(task, SIGTRAP, PTRACE_STOP_EVENT,
                       (uint32_t)exit_code, NULL, NULL, NULL);
}

void ptrace_fork_event(task_struct_t *parent, task_struct_t *child,
                       uint32_t clone_flags, registers_t *regs)
{
    if (!parent->ptrace_traced)
        return;
    uint32_t opt, ev;
    if (clone_flags & 0x00004000u) {          /* CLONE_VFORK */
        opt = PTRACE_O_TRACEVFORK; ev = PTRACE_EVENT_VFORK;
    } else if (clone_flags & 0x00010000u) {   /* CLONE_THREAD */
        opt = PTRACE_O_TRACECLONE; ev = PTRACE_EVENT_CLONE;
    } else {
        opt = PTRACE_O_TRACEFORK; ev = PTRACE_EVENT_FORK;
    }
    if (!(parent->ptrace_options & opt))
        return;

    task_struct_t *tracer = find_task_by_pid(parent->ptracer_pid);
    child->ptrace_traced = 1;
    child->ptracer_pid = parent->ptracer_pid;
    child->ptrace_options = 0;
    child->ptrace_syscall_trace = 0;
    signal_raise_pending(child, SIGSTOP);
    if (tracer && tracer != child && tracer != parent) {
        task_children_del(parent, child);
        child->ppid = tracer->pid;
        task_children_add(tracer, child);
    }
    parent->ptrace_orig_eax = parent->syscall_active ? parent->syscall_nr : 0xffffffffu;
    ptrace_stop_common(parent, SIGTRAP, PTRACE_STOP_EVENT, child->pid,
                       tracer, NULL, regs);
}

void ptrace_tracer_exit(task_struct_t *tracer, task_struct_t *tracee)
{
    (void)tracer;
    if (!tracee->ptrace_traced)
        return;
    tracee->ptrace_traced = 0;
    tracee->ptracer_pid = 0;
    tracee->ptrace_options = 0;
    tracee->ptrace_syscall_trace = 0;
    tracee->ptrace_syscall_phase = 0;
    tracee->ptrace_saved_ppid = 0;
    memset(tracee->debugreg, 0, sizeof(tracee->debugreg));
    if (tracee->state == TASK_STOPPED && tracee->ptrace_stopped) {
        tracee->ptrace_stopped = 0;
        tracee->ptrace_regs = NULL;
        tracee->stop_sig = 0;
        tracee->stop_reported = 0;
        sched_set_state(tracee, TASK_READY);
    }
}

/* ---- Resume helpers ---- */

static int ptrace_resume(task_struct_t *t, int request, uint32_t data)
{
    if (!ptrace_is_tracer(t))
        return -ESRCH;
    if (!t->ptrace_stopped)
        return -ESRCH;
    if (data >= NSIG)
        return -EINVAL;

    t->ptrace_resume_sig = data;
    if (request == PTRACE_SYSCALL || request == PTRACE_SYSEMU ||
        request == PTRACE_SYSEMU_SINGLESTEP) {
        t->ptrace_syscall_trace = 1;
        t->ptrace_syscall_phase = 0;
        t->ptrace_sysemu = (request != PTRACE_SYSCALL);
    } else {
        t->ptrace_syscall_trace = 0;
        t->ptrace_syscall_phase = 0;
        t->ptrace_sysemu = 0;
    }
    if (t->ptrace_regs) {
        if (request == PTRACE_SINGLESTEP || request == PTRACE_SYSEMU_SINGLESTEP)
            t->ptrace_regs->eflags |= 0x100u;
        else
            t->ptrace_regs->eflags &= ~0x100u;
        if (request == PTRACE_SINGLEBLOCK) {
            t->ptrace_singleblock = 1;
            t->ptrace_prev_eip = t->ptrace_regs->eip;
            t->ptrace_regs->eflags |= 0x100u;
        } else {
            t->ptrace_singleblock = 0;
        }
    } else {
        t->ptrace_singleblock = 0;
    }
    t->ptrace_stopped = 0;
    t->stop_reported = 0;
    sched_set_state(t, TASK_READY);
    wake_up(&t->wait);
    return 0;
}

static void ptrace_restore_parent(task_struct_t *t)
{
    if (!t->ptrace_saved_ppid)
        return;
    task_struct_t *oldp = find_task_by_pid(t->ptrace_saved_ppid);
    if (oldp && oldp != current) {
        task_children_del(current, t);
        task_children_add(oldp, t);
        t->ppid = oldp->pid;
    }
    t->ptrace_saved_ppid = 0;
}

/* ---- syscall entry point ---- */

int sys_ptrace(int request, int pid, void *addr, void *data)
{
    task_struct_t *t = NULL;

    switch (request) {
    case PTRACE_TRACEME:
        if (current->ptrace_traced)
            return -EPERM;
        if (current->pid == 0 || current->pid == 1)
            return -EPERM;
        current->ptrace_traced = 1;
        current->ptracer_pid = current->ppid;
        current->ptrace_options = 0;
        current->ptrace_syscall_trace = 0;
        current->ptrace_syscall_phase = 0;
        return 0;

    case PTRACE_ATTACH: {
        if (pid <= 0)
            return -ESRCH;
        t = find_task_by_pid((uint32_t)pid);
        int r = ptrace_may_access(t);
        if (r < 0) return r;
        if (t->ptrace_traced)
            return -EPERM;
        task_struct_t *oldp = find_task_by_pid(t->ppid);
        if (oldp) {
            task_children_del(oldp, t);
            task_children_add(current, t);
        }
        t->ptrace_saved_ppid = t->ppid;
        t->ppid = current->pid;
        t->ptrace_traced = 1;
        t->ptracer_pid = current->pid;
        t->ptrace_options = 0;
        t->ptrace_syscall_trace = 0;
        t->ptrace_syscall_phase = 0;
        t->ptrace_stopped = 0;
        if (t->state == TASK_STOPPED) {
            sched_set_state(t, TASK_READY);
            t->stop_sig = 0;
            t->stop_reported = 0;
            t->continued = 0;
        }
        (void)send_signal_info(t->pid, SIGSTOP, NULL);
        return 0;
    }

    case PTRACE_PEEKTEXT:
    case PTRACE_PEEKDATA: {
        if (pid <= 0) return -ESRCH;
        t = find_task_by_pid((uint32_t)pid);
        if (!ptrace_is_tracer(t)) {
            int r = ptrace_may_access(t);
            if (r < 0) return r;
            return -ESRCH;
        }
        uint32_t val = 0;
        if (ptrace_mem_read(t, (uint32_t)(uintptr_t)addr, &val, 4) < 0)
            return -EIO;
        return (int)val;
    }

    case PTRACE_POKETEXT:
    case PTRACE_POKEDATA: {
        if (pid <= 0) return -ESRCH;
        t = find_task_by_pid((uint32_t)pid);
        if (!ptrace_is_tracer(t)) {
            int r = ptrace_may_access(t);
            if (r < 0) return r;
            return -ESRCH;
        }
        uint32_t val = (uint32_t)(uintptr_t)data;
        if (ptrace_mem_write(t, (uint32_t)(uintptr_t)addr, &val, 4) < 0)
            return -EIO;
        return 0;
    }

    case PTRACE_PEEKUSR: {
        if (pid <= 0) return -ESRCH;
        t = find_task_by_pid((uint32_t)pid);
        if (!ptrace_is_tracer(t)) {
            int r = ptrace_may_access(t);
            if (r < 0) return r;
            return -ESRCH;
        }
        uint32_t off = (uint32_t)(uintptr_t)addr;
        if (off >= 252 && off < 284 && ((off - 252) & 3) == 0)
            return (int)t->debugreg[(off - 252) / 4];
        int e; uint32_t *w = user_area_word(t, off, &e);
        if (!w) return e;
        return (int)*w;
    }

    case PTRACE_POKEUSR: {
        if (pid <= 0) return -ESRCH;
        t = find_task_by_pid((uint32_t)pid);
        if (!ptrace_is_tracer(t)) {
            int r = ptrace_may_access(t);
            if (r < 0) return r;
            return -ESRCH;
        }
        uint32_t off = (uint32_t)(uintptr_t)addr;
        uint32_t val = (uint32_t)(uintptr_t)data;
        if (off >= 252 && off < 284 && ((off - 252) & 3) == 0) {
            int di = (int)((off - 252) / 4);
            if (di < 4 && val >= USER_STACK_TOP) return -EIO;
            t->debugreg[di] = val;
            return 0;
        }
        int e; uint32_t *w = user_area_word(t, off, &e);
        if (!w) return e;
        *w = val;
        if (off == 11 * 4 || (off == 6 * 4 && t->ptrace_stop_kind == PTRACE_STOP_SYSCALL &&
                              t->ptrace_syscall_phase == 0))
            t->ptrace_orig_eax = val;
        return 0;
    }

    case PTRACE_GETREGS: {
        if (pid <= 0) return -ESRCH;
        t = find_task_by_pid((uint32_t)pid);
        if (!ptrace_is_tracer(t)) {
            int r = ptrace_may_access(t);
            if (r < 0) return r;
            return -ESRCH;
        }
        if (!t->ptrace_regs) return -EIO;
        if (!valid_user_pointer(addr, sizeof(struct ptrace_user_regs))) return -EFAULT;
        struct ptrace_user_regs u;
        regs_to_user(t, t->ptrace_regs, &u);
        return copy_to_user(addr, &u, sizeof(u)) < 0 ? -EFAULT : 0;
    }

    case PTRACE_SETREGS: {
        if (pid <= 0) return -ESRCH;
        t = find_task_by_pid((uint32_t)pid);
        if (!ptrace_is_tracer(t)) {
            int r = ptrace_may_access(t);
            if (r < 0) return r;
            return -ESRCH;
        }
        if (!t->ptrace_regs) return -EIO;
        if (!valid_user_pointer(addr, sizeof(struct ptrace_user_regs))) return -EFAULT;
        struct ptrace_user_regs u;
        if (copy_from_user(&u, addr, sizeof(u)) < 0) return -EFAULT;
        user_to_regs(&u, t->ptrace_regs);
        t->ptrace_orig_eax = u.orig_eax;
        return 0;
    }

    case PTRACE_GETFPREGS: {
        if (pid <= 0) return -ESRCH;
        t = find_task_by_pid((uint32_t)pid);
        if (!ptrace_is_tracer(t)) {
            int r = ptrace_may_access(t);
            if (r < 0) return r;
            return -ESRCH;
        }
        if (!valid_user_pointer(addr, 108)) return -EFAULT;
        return copy_to_user(addr, t->fpu_state, 108) < 0 ? -EFAULT : 0;
    }

    case PTRACE_SETFPREGS: {
        if (pid <= 0) return -ESRCH;
        t = find_task_by_pid((uint32_t)pid);
        if (!ptrace_is_tracer(t)) {
            int r = ptrace_may_access(t);
            if (r < 0) return r;
            return -ESRCH;
        }
        if (!valid_user_pointer(addr, 108)) return -EFAULT;
        return copy_from_user(t->fpu_state, addr, 108) < 0 ? -EFAULT : 0;
    }

    case PTRACE_GETFPXREGS: {
        if (pid <= 0) return -ESRCH;
        t = find_task_by_pid((uint32_t)pid);
        if (!ptrace_is_tracer(t)) {
            int r = ptrace_may_access(t);
            if (r < 0) return r;
            return -ESRCH;
        }
        if (!valid_user_pointer(addr, 512)) return -EFAULT;
        return copy_to_user(addr, t->fpu_state, 512) < 0 ? -EFAULT : 0;
    }

    case PTRACE_SETFPXREGS: {
        if (pid <= 0) return -ESRCH;
        t = find_task_by_pid((uint32_t)pid);
        if (!ptrace_is_tracer(t)) {
            int r = ptrace_may_access(t);
            if (r < 0) return r;
            return -ESRCH;
        }
        if (!valid_user_pointer(addr, 512)) return -EFAULT;
        return copy_from_user(t->fpu_state, addr, 512) < 0 ? -EFAULT : 0;
    }

    case PTRACE_GETSIGINFO: {
        if (pid <= 0) return -ESRCH;
        t = find_task_by_pid((uint32_t)pid);
        if (!ptrace_is_tracer(t)) {
            int r = ptrace_may_access(t);
            if (r < 0) return r;
            return -ESRCH;
        }
        if (!t->ptrace_stopped || !valid_user_pointer(addr, 128)) return -EINVAL;
        return copy_to_user(addr, t->ptrace_siginfo, 128) < 0 ? -EFAULT : 0;
    }

    case PTRACE_SETSIGINFO: {
        if (pid <= 0) return -ESRCH;
        t = find_task_by_pid((uint32_t)pid);
        if (!ptrace_is_tracer(t)) {
            int r = ptrace_may_access(t);
            if (r < 0) return r;
            return -ESRCH;
        }
        if (!t->ptrace_stopped || !valid_user_pointer(data, 128)) return -EINVAL;
        struct linux_siginfo si;
        if (copy_from_user(&si, data, 128) < 0) return -EFAULT;
        if (si.si_signo != t->ptrace_stop_sig && t->ptrace_stop_kind == PTRACE_STOP_SIGNAL)
            return -EINVAL;
        memcpy(t->ptrace_siginfo, &si, 128);
        return 0;
    }

    case PTRACE_GET_THREAD_AREA: {
        if (pid <= 0) return -ESRCH;
        t = find_task_by_pid((uint32_t)pid);
        if (!ptrace_is_tracer(t)) return -ESRCH;
        if (!valid_user_pointer(data, sizeof(struct user_desc))) return -EFAULT;
        uint32_t idx = (uint32_t)(uintptr_t)addr;
        int slot = -1;
        if (idx >= 6 && idx < 9) slot = (int)idx - 6;
        else if (idx < 3) slot = (int)idx;
        if (slot < 0 || !t->tls[slot].valid) return -EINVAL;
        struct user_desc ud;
        memset(&ud, 0, sizeof(ud));
        ud.entry_number = (unsigned int)(6 + slot);
        ud.base_addr = t->tls[slot].base;
        ud.limit = t->tls[slot].limit;
        ud.seg_32bit = (t->tls[slot].gran >> 6) & 1;
        ud.limit_in_pages = (t->tls[slot].gran >> 7) & 1;
        ud.useable = 1;
        return copy_to_user(data, &ud, sizeof(ud)) < 0 ? -EFAULT : 0;
    }

    case PTRACE_SET_THREAD_AREA: {
        if (pid <= 0) return -ESRCH;
        t = find_task_by_pid((uint32_t)pid);
        if (!ptrace_is_tracer(t)) return -ESRCH;
        if (!valid_user_pointer(data, sizeof(struct user_desc))) return -EFAULT;
        struct user_desc ud;
        if (copy_from_user(&ud, data, sizeof(ud)) < 0) return -EFAULT;
        int slot = -1;
        if (ud.entry_number >= 6 && ud.entry_number < 9)
            slot = (int)ud.entry_number - 6;
        else if (ud.entry_number < 3)
            slot = (int)ud.entry_number;
        if (slot < 0 || ud.limit > 0xFFFFFu) return -EINVAL;
        t->tls[slot].base = ud.base_addr;
        t->tls[slot].limit = ud.limit;
        t->tls[slot].access = 0xF2u;
        t->tls[slot].gran = (uint32_t)(((ud.limit_in_pages ? 0x80u : 0u) |
                                        (ud.seg_32bit ? 0x40u : 0u) |
                                        ((ud.limit >> 16) & 0x0Fu)));
        t->tls[slot].valid = true;
        return 0;
    }

    case PTRACE_GETEVENTMSG: {
        if (pid <= 0) return -ESRCH;
        t = find_task_by_pid((uint32_t)pid);
        if (!ptrace_is_tracer(t))
            return -ESRCH;
        if (!valid_user_pointer(addr, 4)) return -EFAULT;
        uint32_t m = t->ptrace_eventmsg;
        return copy_to_user(addr, &m, 4) < 0 ? -EFAULT : 0;
    }

    case PTRACE_SETOPTIONS:
    case PTRACE_OLDSETOPTIONS: {
        if (pid <= 0) return -ESRCH;
        t = find_task_by_pid((uint32_t)pid);
        if (!ptrace_is_tracer(t))
            return -ESRCH;
        uint32_t opts = (uint32_t)(uintptr_t)data;
        if (opts & ~0x7fu)
            return -EINVAL;
        t->ptrace_options = opts;
        return 0;
    }

    case PTRACE_CONT:
    case PTRACE_SYSCALL:
    case PTRACE_SINGLESTEP:
    case PTRACE_SYSEMU:
    case PTRACE_SYSEMU_SINGLESTEP:
    case PTRACE_SINGLEBLOCK:
        if (pid <= 0) return -ESRCH;
        t = find_task_by_pid((uint32_t)pid);
        return ptrace_resume(t, request, (uint32_t)(uintptr_t)data);

    case PTRACE_KILL: {
        if (pid <= 0) return -ESRCH;
        t = find_task_by_pid((uint32_t)pid);
        if (!ptrace_is_tracer(t))
            return -ESRCH;
        if (t->ptrace_stopped) {
            t->ptrace_resume_sig = SIGKILL;
            memset(t->debugreg, 0, sizeof(t->debugreg));
            t->ptrace_syscall_trace = 0;
            t->ptrace_syscall_phase = 0;
            t->ptrace_traced = 0;
            t->ptrace_stopped = 0;
            t->ptrace_regs = NULL;
            t->stop_reported = 0;
            sched_set_state(t, TASK_READY);
        } else {
            t->ptrace_traced = 0;
            (void)send_signal_info(t->pid, SIGKILL, NULL);
        }
        return 0;
    }

    case PTRACE_DETACH: {
        if (pid <= 0) return -ESRCH;
        t = find_task_by_pid((uint32_t)pid);
        if (!ptrace_is_tracer(t))
            return -ESRCH;
        if ((uint32_t)(uintptr_t)data >= NSIG)
            return -EINVAL;
        if (!t->ptrace_stopped)
            return -ESRCH;
        int kind = t->ptrace_stop_kind;
        t->ptrace_resume_sig = (uint32_t)(uintptr_t)data;
        t->ptrace_syscall_trace = 0;
        t->ptrace_syscall_phase = 0;
        t->ptrace_traced = 0;
        t->ptracer_pid = 0;
        t->ptrace_options = 0;
        memset(t->debugreg, 0, sizeof(t->debugreg));
        t->ptrace_stopped = 0;
        t->ptrace_regs = NULL;
        t->stop_reported = 0;
        sched_set_state(t, TASK_READY);
        ptrace_restore_parent(t);
        if (kind != PTRACE_STOP_SIGNAL && (uint32_t)(uintptr_t)data > 0)
            (void)send_signal_info(t->pid, (int)(uintptr_t)data, NULL);
        return 0;
    }

    default:
        return -EIO;
    }
}
