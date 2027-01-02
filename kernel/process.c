/* ============================================================================
 * Process Management - exit, fork, exec, wait
 * ============================================================================ */

#include "kernel/process.h"
#include "kernel/posix_timer.h"
#include "kernel/sysvipc.h"
#include "kernel/ptrace.h"
#include "kernel/pidns.h"
#include "kernel/cgroup.h"
#include "kernel/userns.h"
#include "kernel/syscall.h"
#include "kernel/sched.h"
#include "kernel/exec.h"
#include "kernel/tls.h"
#include "kernel/seccomp.h"
#include "kernel/event.h"
#include "kernel/fpu.h"
#include "cpu.h"
#include "gdt.h"
#include "arch/ldt.h"
#include "arch/machine.h"
#include "paging.h"
#include "timer.h"
#include "mm/mm.h"
#include "mm/buddy.h"
#include "mm/slab.h"
#include "mm/vma.h"
#include "fs/fs.h"
#include "lib/printk.h"
#include "errno.h"
#include "lib/string.h"
#include "linux/auxvec.h"
#include "linux/dirent.h"
#include "driver/char/random.h"
#include "driver/char/tty.h"
#include "driver/char/serial.h"

#ifndef CLONE_PIDFD
#define CLONE_PIDFD 0x00001000
#endif
#ifndef CLONE_INTO_CGROUP
#define CLONE_INTO_CGROUP 0x200000000ULL
#endif

/* ============================================================================
 * Process Termination (exit)
 * ============================================================================ */

/**
 * do_exit - Terminate the current process (shared core).
 * @param status Exit status code
 *
 * Never returns. The process transitions to ZOMBIE state and is reaped by
 * its parent via wait().  Called both from the exit() syscall and from the
 * kill-on-fault / default-signal paths.
 */
static task_struct_t *find_subreaper_ancestor(task_struct_t *task);
static void do_exit_common(int status, int group)
{
    task_struct_t *task = current;
    int is_leader = (task->pid == task->tgid);
    if (is_leader && task->pid != 0) sysvipc_sem_exit(task);
    if (is_leader && task->pid != 0) posix_timer_cleanup_tgid(task->tgid);
    if (task->mm && task->mm->refcount == 1) sysvipc_shm_release_task(task);
    
    /* Encode the wait status (POSIX layout):
     *   - normal exit(code)          -> (code & 0xff) << 8
     *   - signal death (128+sig in)  -> sig in the low 7 bits
     * Signal numbers are all < 32, so 128+sig is in [129,159]. */
    if (status >= 128)
        task->exit_code = (status - 128) & 0x7f;
    else
        task->exit_code = (status & 0xff) << 8;

    if (is_leader && task->pid != 0) acct_process_exit(task);
    cgroup_mem_uncharge(task);
    signal_queue_flush(task);

    /* PTRACE_EVENT_EXIT: stop the tracee before it is torn down. */
    if (task->pid != 0)
        ptrace_exit_stop(task, task->exit_code);

    /* When a PID namespace's init (namespace PID 1) exits, the namespace
     * dies and all remaining tasks in it (including descendants) are killed. */
    if (task->pid != 0 && task->pid_ns != pidns_root_id() &&
        task->pid == task->tgid &&
        pidns_tgid_in(task, task->pid_ns) == 1) {
        uint32_t dying_ns = task->pid_ns;
        pidns_mark_dead(dying_ns);
        pidns_kill_all(dying_ns, task);
    }

    /* exit_group (and fatal-signal/exception teardown) terminates every
     * thread in the group.  sys_exit() passes group=0 for thread-only exit. */
    if (group && task->tgid) {
        task_struct_t *group_tasks[256];
        int ngroup = 0;
        unsigned long gl_flags = tasklist_lock_irqsave();
        list_head_t *gp, *gt;
        list_for_each_safe(gp, gt, task_list_head()) {
            task_struct_t *t = list_entry(gp, task_struct_t, task_list);
            if (t == task || t->pid == 0 || t->tgid != task->tgid)
                continue;
            if (ngroup < 256)
                group_tasks[ngroup++] = t;
        }
        tasklist_unlock_irqrestore(gl_flags);
        /* Walk a snapshot: robust-list/user-copy and the state helpers run
         * outside the tasklist lock (the helper takes sched_lock briefly). */
        for (int gi = 0; gi < ngroup; gi++) {
            task_struct_t *t = group_tasks[gi];
            sched_set_exit_code(t, task->exit_code);
            robust_list_walk(t);
            if (t->cleartid) {
                uint32_t z = 0;
                (void)copy_to_user((void *)t->cleartid, &z, sizeof(z));
                t->cleartid = 0;
            }
            sched_mark_zombie(t, 1);
        }
        wake_up(&timer_wq);
    }

    /* A session leader exiting hangs up its controlling terminal and sends
     * SIGHUP plus SIGCONT to the foreground process group. */
    if (task->sid && task->sid == task->pid) {
        tty_hangup_session((int)task->sid);
        serial_tty_hangup_session((int)task->sid);
    }
    
    /* Declare loop variables once for all uses */
    list_head_t *pos, *tmp;

    /* Write back MAP_SHARED file-backed pages while fds are still open. */
    extern void mm_writeback_shared(task_struct_t *task);
    mm_writeback_shared(task);

    /* Clear the thread ID while the address space is still installed.  This
     * is what CLONE_CHILD_CLEARTID and set_tid_address() waiters observe. */
    /* Walk the user robust list while the address space is still installed;
     * the kernel marks owned futexes FUTEX_OWNER_DIED and wakes waiters. */
    robust_list_walk(task);
    if (task->cleartid) {
        uint32_t zero = 0;
        copy_to_user((void *)task->cleartid, &zero, sizeof(zero));
        extern void futex_wake_cleartid(uintptr_t);
        futex_wake_cleartid(task->cleartid);
    }

    /* Drop this thread's fd-table reference; the last CLONE_FILES reference
     * closes every descriptor. */
    files_put_task(task);
    fs_put_task(task);
    sighand_put_task(task);
    
    /* Free user memory when this is the last reference to the address
     * space.  CLONE_VM siblings keep their shared mm alive. */
    arch_load_cr3(kernel_pgdir_phys());
    mm_put_task(task);
    
    /* Reparent children to init (PID 1) or auto-reap them.  Non-leader
     * threads never own a child list entry of their own. */
    if (is_leader) {
        task_struct_t *kids[256];
        int nkids = 0;
        unsigned long cl_flags = spin_lock_irqsave(&task->children_lock);
        list_for_each(pos, &task->children) {
            if (nkids < 256)
                kids[nkids++] = list_entry(pos, task_struct_t, sibling);
        }
        spin_unlock_irqrestore(&task->children_lock, cl_flags);

        for (int ki = 0; ki < nkids; ki++) {
            task_struct_t *child = kids[ki];
            if (child->ptrace_traced && child->ptracer_pid == task->pid)
                ptrace_tracer_exit(task, child);

            if (child->state == TASK_ZOMBIE) {
                /* Auto-reap zombie children */
                task_children_del(task, child);
                remove_task(child);
                free_task(child);
            } else {
                if (child->pdeathsig > 0 && child->pdeathsig < NSIG)
                    send_signal(child->pid, child->pdeathsig);
                /* Reparent to init (PID 1) or subreaper, linking into the
                 * new parent's children list so it can be reaped later. */
                task_struct_t *init_task = find_task_by_pid(1);
                task_struct_t *reaper = find_subreaper_ancestor(task);
                if (!reaper) reaper = init_task;
                task_children_del(task, child);
                if (reaper && reaper != task) {
                    child->ppid = reaper->pid;
                    task_children_add(reaper, child);
                } else {
                    child->ppid = 1;
                }
            }
        }
    }
    
    /* Transition to ZOMBIE state.  Non-leader thread zombies are reaped by
     * the scheduler's thread-zombie sweep; the group leader remains visible
     * to its parent for wait4(). */
    if (task->vfork_parent) {
        task_struct_t *vp = task->vfork_parent;
        task->vfork_parent = NULL;
        vp->vfork_done = 1;
        if (vp->state == TASK_BLOCKED) sched_set_state(vp, TASK_READY);
    }
    sched_mark_zombie(task,
        (task->pid != task->tgid || task->exit_signal == 0) ? 1 : 0);
    if (is_leader && task->exit_signal == 0) {
        task_struct_t *parent = find_task_by_pid(task->ppid);
        if (parent)
            task_children_del(parent, task);
        INIT_LIST_HEAD(&task->sibling);
    }
    
    /* Wake up parent if it's waiting in wait() and notify it (SIGCHLD by
     * default, or the clone exit_signal).  Thread-only exits and
     * exit_signal==0 clones generate no signal. */
    if (is_leader && task->exit_signal != 0) {
        task_struct_t *parent = find_task_by_pid(task->ppid);
        if (parent && parent != task) {
            struct linux_siginfo si;
            memset(&si, 0, sizeof(si));
            int cst = task->exit_code, csig = cst & 0x7f;
            int ccode, cstat;
            if (csig) { cstat = csig; ccode = (cst & 0x80) ? 3 : 2; }
            else { cstat = (cst >> 8) & 0xff; ccode = 1; }
            si.si_signo = (int)task->exit_signal; si.si_errno = 0; si.si_code = ccode;
            uint32_t *fx = (uint32_t *)si._sifields;
            fx[0] = pidns_tgid_in(task, pidns_own_ns(parent)); fx[1] = task->uid; fx[2] = (uint32_t)cstat;
            fx[3] = task->uticks; fx[4] = task->sticks;
            (void)send_signal_info(parent->pid, (int)task->exit_signal, &si);
            wake_up(&parent->wait);
        }
    }
    
    /* Schedule next task (this never returns) */
    schedule();
    
    /* Should never reach here */
    while(1);
}

void do_exit(int status)
{
    do_exit_common(status, 1);
}

void do_thread_exit(int status)
{
    do_exit_common(status, 0);
}

/**
 * sys_exit - exit() syscall entry point.
 */
void sys_exit(int status)
{
    do_thread_exit(status);
}

/* ============================================================================
 * Process Duplication (fork)
 * ============================================================================ */

/**
 * fork_cleanup_failed - Clean up a partially-built fork child on error
 * Unlinks the child from the parent's children list, frees any user pages
 * that were already copied into the child's page tables, then frees the task.
 */
static void fork_cleanup_failed(task_struct_t *child)
{
    if (!child) return;
    
    /* Unlink from parent's children list (if still linked) */
    {
        task_struct_t *p = find_task_by_pid(child->ppid);
        if (p) task_children_del(p, child);
    }
    
    /* free_task frees user pages, page tables, kernel stack + task struct */
    free_task(child);
}

/**
 * sys_fork - Create a copy of the current process
 * @param regs CPU register state from syscall entry
 * @return Child PID to parent, 0 to child, -1 on error
 */
/* Shared fork path.  child_stack != 0 selects the i386 clone(2) return stack
 * used by musl posix_spawn; memory is still copied (M1 has no shared VM). */
static int fork_common(registers_t *regs, uint32_t child_stack, uint32_t flags,
                       const uint32_t *tids, int ntids, int exit_sig,
                       uint32_t ptid, uint32_t ctid)
{
    task_struct_t *parent = current;
    if (parent->ns && pidns_is_dead(parent->ns->pid_ns))
        return -EINVAL;
    if (exit_sig < 0 || exit_sig >= NSIG) return -EINVAL;

    /* RLIMIT_NPROC: cap the number of processes for this real UID. */
    if (parent->rlimit_cur[RLIMIT_NPROC] != RLIM_INFINITY) {
        unsigned long n = 0;
        unsigned long tl_flags = tasklist_lock_irqsave();
        list_head_t *pos, *tl = task_list_head();
        list_for_each(pos, tl) {
            task_struct_t *t = list_entry(pos, task_struct_t, task_list);
            if (t->pid != 0 && t->uid == parent->uid)
                n++;
        }
        tasklist_unlock_irqrestore(tl_flags);
        if (n >= parent->rlimit_cur[RLIMIT_NPROC])
            return -EAGAIN;
    }
    
    /* Allocate new task structure */
    task_struct_t *child = alloc_task();
    if (!child) {
        return -ENOMEM;
    }
    
    /* CLONE_PARENT places the child in the grandparent's child list and
     * inherits the group leader's exit_signal. */
    task_struct_t *list_parent = parent;
    if (flags & CLONE_PARENT) {
        task_struct_t *gp = find_task_by_pid(parent->ppid);
        if (gp) list_parent = gp;
        task_struct_t *leader = find_task_by_pid(parent->tgid);
        exit_sig = (leader && leader->exit_signal) ?
                   (int)leader->exit_signal : SIGCHLD;
    }
    child->exit_signal = (uint32_t)exit_sig;
    /* Copy basic fields */
    child->ppid = list_parent->pid;
    strncpy(child->name, parent->name, sizeof(child->name));
    if ((flags & CLONE_FS) && !(flags & CLONE_NEWNS)) {
        kfree(child->fs);
        child->fs = parent->fs;
        child->fs->refcount++;
    } else {
        memcpy(child->fs, parent->fs, sizeof(fs_struct_t));
        child->fs->refcount = 1;
    }
    child->files->next_fd = parent->files->next_fd;
    ns_put_task(child);
    child->ns = parent->ns;
    child->ns->refcount++;
    if (flags & (CLONE_NEWNS | CLONE_NEWUTS | CLONE_NEWIPC |
                 CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET |
                 CLONE_NEWCGROUP))
        ns_unshare_task(child, flags);
    
    /* Process identity: children inherit the parent's process group,
     * session, and credentials (POSIX fork semantics). */
    child->pgid = parent->pgid;
    child->sid  = parent->sid;
    child->cgroup_id = parent->cgroup_id ? parent->cgroup_id : cgroup_root_id();
    child->uid  = parent->uid;
    child->euid = parent->euid;
    child->suid = parent->suid;
    child->gid  = parent->gid;
    child->egid = parent->egid;
    child->sgid = parent->sgid;
    child->fsuid = parent->fsuid;
    child->fsgid = parent->fsgid;
    child->ngroups = parent->ngroups;
    memcpy(child->groups, parent->groups, sizeof(child->groups));
    child->personality = parent->personality;
    child->no_new_privs = parent->no_new_privs;
    child->dumpable = parent->dumpable;
    child->caps_set = parent->caps_set;
    child->cap_eff[0] = parent->cap_eff[0]; child->cap_eff[1] = parent->cap_eff[1];
    child->cap_prm[0] = parent->cap_prm[0]; child->cap_prm[1] = parent->cap_prm[1];
    child->cap_inh[0] = parent->cap_inh[0]; child->cap_inh[1] = parent->cap_inh[1];
    if (flags & CLONE_NEWUSER)
        userns_grant_new_ns_caps(child);
    memcpy(child->rlimit_cur, parent->rlimit_cur, sizeof(child->rlimit_cur));
    memcpy(child->rlimit_max, parent->rlimit_max, sizeof(child->rlimit_max));
    child->cleartid = (flags & CLONE_CHILD_CLEARTID) ? ctid : 0;
    memcpy(child->tls, parent->tls, sizeof(child->tls));
    child->iopl_level = parent->iopl_level;
    if (parent->io_bitmap) {
        child->io_bitmap = (uint8_t *)kalloc(8193);
        if (child->io_bitmap) memcpy(child->io_bitmap, parent->io_bitmap, 8193);
    }
    seccomp_fork(child, parent);

    /* A child inherits the parent's live x87/FXSR state.  FNSAVE resets the
     * hardware state, so snapshot the parent, copy it, and restore it. */
    fpu_save_task(parent);
    memcpy(child->fpu_state, parent->fpu_state, sizeof(child->fpu_state));
    fpu_restore_task(parent);

    child->itimer_remaining = 0;
    child->itimer_interval  = 0;
    child->vtimer_remaining = 0;
    child->vtimer_interval  = 0;
    child->ptimer_remaining = 0;
    child->ptimer_interval  = 0;
    child->uticks = 0;
    child->sticks = 0;
    
    /* Signal state: handlers are inherited, but the child starts with no
     * pending/blocked signals, no handler in flight, and is not stopped. */
    memcpy(child->sighand->handlers, parent->sighand->handlers, sizeof(child->sighand->handlers));
    memcpy(child->sighand->hmask,    parent->sighand->hmask,    sizeof(child->sighand->hmask));
    memcpy(child->sighand->hflags,   parent->sighand->hflags,   sizeof(child->sighand->hflags));
    memcpy(child->sighand->restorer, parent->sighand->restorer, sizeof(child->sighand->restorer));
    child->altstack_sp = parent->altstack_sp;
    child->altstack_size = parent->altstack_size;
    child->pending    = 0;
    child->blocked    = 0;
    child->sigsuspend_active = 0;
    child->sigsuspend_saved_mask = 0;
    child->stop_sig   = 0;
    child->stop_reported = 0;
    child->continued  = 0;
    if (flags & CLONE_SIGHAND) {
        kfree(child->sighand);
        child->sighand = parent->sighand;
        child->sighand->refcount++;
    }

    /* Inherit scheduling priority */
    child->priority = parent->priority;
    child->policy = parent->policy;
    child->rt_priority = parent->rt_priority;
    child->ioprio = parent->ioprio;
    
    /* Add child to its parent's (or CLONE_PARENT grandparent's) child list. */
    task_children_add(list_parent, child);
    
    /* Duplicate file descriptors, unless CLONE_FILES shares the table. */
    list_head_t *pos;
    if (flags & CLONE_FILES) {
        kfree(child->files);
        child->files = parent->files;
        child->files->refcount++;
    } else {
    list_for_each(pos, &parent->files->list) {
        fd_entry_t *pfd = list_entry(pos, fd_entry_t, node);
        
        /* Allocate new fd_entry for child */
        fd_entry_t *cfd = (fd_entry_t *)kalloc(sizeof(fd_entry_t));
        if (!cfd) {
            printk("[PROCESS] Fork failed: could not duplicate fd_entry\n");
            fork_cleanup_failed(child);
            return -1;
        }
        
        /* Point to the SAME open_file (shared!) */
        cfd->fd = pfd->fd;           /* Same fd number */
        cfd->file = pfd->file;       /* Shared open_file pointer */
        cfd->cloexec = pfd->cloexec; /* FD_CLOEXEC flag is per-fd */
        INIT_LIST_HEAD(&cfd->node);
        
        /* Increment refcount on shared open_file */
        if (cfd->file) {
            cfd->file->refcount++;
        }
        
        /* Add to child's file list */
        list_add_tail(&cfd->node, &child->files->list);
    }
    }
    
    int share_vm = (flags & CLONE_VM) != 0;
    if (share_vm) {
        /* CLONE_VM without CLONE_THREAD (vfork/posix_spawn): share the
         * parent's address space; pages/VMAs are NOT copied. */
        mm_put_task(child);
        child->mm = parent->mm;
        child->mm->refcount++;
    } else {
    /* Duplicate memory: VMAs (metadata) */
    list_for_each(pos, &parent->mm->vma_list) {
        vma_t *pvma = list_entry(pos, vma_t, list);
        
        /* MADV_DONTFORK mappings are not inherited. */
        if (pvma->vm_flags & VM_DONTCOPY) continue;
        /* Create matching VMA in child */
        vma_t *cvma = vma_create(pvma->vm_start, pvma->vm_end,
                                 pvma->vm_flags & ~VM_LOCKED, pvma->vm_type);
        if (!cvma) {
            printk("[PROCESS] Fork failed: could not create child VMA\n");
            fork_cleanup_failed(child);
            return -1;
        }
        cvma->vm_fd       = pvma->vm_fd;
        cvma->vm_file     = fs_file_get(pvma->vm_file);
        cvma->vm_file_off = pvma->vm_file_off;
        cvma->vm_shared   = pvma->vm_shared;
        cvma->vm_shm_id   = pvma->vm_shm_id;
        if (pvma->vm_shm_id) sysvipc_shm_fork(pvma->vm_shm_id);
        
        vma_insert(child, cvma);
    }
    
    /* Duplicate page tables + pages (eager copy, i386 layout). */
    if (mmu_copy_user(parent, child) < 0) {
        printk("[PROCESS] Fork failed: out of memory copying pages\n");
        fork_cleanup_failed(child);
        return -1;
    }
    
    /* Copy memory region info and address-space accounting.  Locks are not
     * inherited by fork (VM_LOCKED was cleared above and locked_vm is 0). */
    child->mm->total_vm = 0;
    {
        list_head_t *mp;
        list_for_each(mp, &child->mm->vma_list) {
            vma_t *v = list_entry(mp, vma_t, list);
            child->mm->total_vm += v->vm_end - v->vm_start;
        }
    }
    child->mm->locked_vm = 0;
    child->mm->code_start = parent->mm->code_start;
    child->mm->code_end = parent->mm->code_end;
    child->mm->brk_start = parent->mm->brk_start;
    child->mm->brk_end = parent->mm->brk_end;
    child->mm->stack_start = parent->mm->stack_start;
    child->mm->stack_end = parent->mm->stack_end;
    child->mm->mmap_base = parent->mm->mmap_base;
    child->mm->mmap_end = parent->mm->mmap_end;
    child->mm->mlock_future = 0;
    }
    
    /* Set up child's kernel stack for first execution.
     * When fork returns, the child should get EAX=0 (return value for
     * child) and resume at the same user point as the parent.
     * The i386 code builds the switch_to() popa/popfl frame + a ring-3 IRET
     * frame cloned from the parent's trap frame (see kernel/context.c),
     * so the child iret's back to user mode at the instruction after
     * the syscall. */
    if (child_stack) {
        registers_t cregs = *regs;
        cregs.user_esp = child_stack;
        setup_first_stack(child, 0, 0, &cregs);
    } else {
        setup_first_stack(child, 0, 0, regs);
    }
    
    /* Add child to scheduler */
    child->state = TASK_READY;
    pidns_init_child_tids(child, parent, flags, tids, ntids);
    add_task(child);
    if ((flags & CLONE_PARENT_SETTID) && ptid && !(flags & CLONE_PIDFD)) {
        uint32_t tid = pidns_nr_in(child, pidns_own_ns(parent));
        (void)copy_to_user((void *)ptid, &tid, sizeof(tid));
    }
    if ((flags & CLONE_CHILD_SETTID) && ctid) {
        uint32_t tid = pidns_nr_in(child, child->pid_ns);
        (void)copy_to_user((void *)ctid, &tid, sizeof(tid));
    }
    if ((flags & CLONE_PIDFD) && ptid) {
        int pfd = pidfd_create_for(child, 1);
        if (pfd >= 0) {
            if (copy_to_user((void *)ptid, &pfd, sizeof(pfd)) < 0) {
                fs_close(pfd);
            }
        }
    }
    ptrace_fork_event(parent, child, flags, regs);
    if (flags & CLONE_VFORK) {
        child->vfork_parent = parent;
        parent->vfork_done = 0;
        while (!parent->vfork_done) {
            parent->state = TASK_BLOCKED;
            schedule();
        }
        parent->state = TASK_RUNNING;
        parent->vfork_done = 0;
    }
    
    /* Return child PID as visible in the parent's PID namespace. */
    return (int)pidns_tgid_in(child, pidns_own_ns(parent));
}

/* Create a real CLONE_VM|CLONE_SIGHAND|CLONE_THREAD task.  The new task
 * shares the parent's mm_struct (and therefore page tables, VMAs and brk/mmap
 * state) while keeping its own kernel stack, TLS, pending signals and tid. */
static int thread_clone_common(registers_t *regs, uint32_t flags,
                               uint32_t child_stack, uint32_t ptid,
                               uint32_t tls_arg, uint32_t ctid,
                               const uint32_t *tids, int ntids)
{
    task_struct_t *parent = current;
    if (parent->ns && pidns_is_dead(parent->ns->pid_ns))
        return -EINVAL;
    if (!(flags & CLONE_VM) || !(flags & CLONE_THREAD) ||
        !(flags & CLONE_SIGHAND))
        return -EINVAL;
    if (parent->rlimit_cur[RLIMIT_NPROC] != RLIM_INFINITY) {
        unsigned long n = 0;
        unsigned long tl_flags = tasklist_lock_irqsave();
        list_head_t *tl = task_list_head(), *lp;
        list_for_each(lp, tl) {
            task_struct_t *t = list_entry(lp, task_struct_t, task_list);
            if (t->pid != 0 && t->uid == parent->uid)
                n++;
        }
        tasklist_unlock_irqrestore(tl_flags);
        if (n >= parent->rlimit_cur[RLIMIT_NPROC])
            return -EAGAIN;
    }

    task_struct_t *child = alloc_task();
    if (!child)
        return -ENOMEM;
    child->exit_signal = 0;

    /* Drop the fresh empty address space created by alloc_task and attach to
     * the parent's shared mm. */
    mm_put_task(child);
    child->mm = parent->mm;
    child->mm->refcount++;

    child->tgid = parent->tgid ? parent->tgid : parent->pid;
    child->ppid = parent->ppid;
    strncpy(child->name, parent->name, sizeof(child->name));
    if ((flags & CLONE_FS) && !(flags & CLONE_NEWNS)) {
        kfree(child->fs);
        child->fs = parent->fs;
        child->fs->refcount++;
    } else {
        memcpy(child->fs, parent->fs, sizeof(fs_struct_t));
        child->fs->refcount = 1;
    }
    child->ns = parent->ns;
    child->ns->refcount++;
    if (flags & (CLONE_NEWNS | CLONE_NEWUTS | CLONE_NEWIPC |
                 CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET |
                 CLONE_NEWCGROUP))
        ns_unshare_task(child, flags);
    child->files->next_fd = parent->files->next_fd;
    child->pgid = parent->pgid;
    child->sid  = parent->sid;
    child->cgroup_id = parent->cgroup_id ? parent->cgroup_id : cgroup_root_id();
    child->uid  = parent->uid;
    child->euid = parent->euid;
    child->suid = parent->suid;
    child->gid  = parent->gid;
    child->egid = parent->egid;
    child->sgid = parent->sgid;
    child->fsuid = parent->fsuid;
    child->fsgid = parent->fsgid;
    child->ngroups = parent->ngroups;
    memcpy(child->groups, parent->groups, sizeof(child->groups));
    child->personality = parent->personality;
    child->no_new_privs = parent->no_new_privs;
    child->dumpable = parent->dumpable;
    child->caps_set = parent->caps_set;
    child->cap_eff[0] = parent->cap_eff[0]; child->cap_eff[1] = parent->cap_eff[1];
    child->cap_prm[0] = parent->cap_prm[0]; child->cap_prm[1] = parent->cap_prm[1];
    child->cap_inh[0] = parent->cap_inh[0]; child->cap_inh[1] = parent->cap_inh[1];
    if (flags & CLONE_NEWUSER)
        userns_grant_new_ns_caps(child);
    memcpy(child->rlimit_cur, parent->rlimit_cur, sizeof(child->rlimit_cur));
    memcpy(child->rlimit_max, parent->rlimit_max, sizeof(child->rlimit_max));
    memcpy(child->tls, parent->tls, sizeof(child->tls));
    child->iopl_level = parent->iopl_level;
    if (parent->io_bitmap) {
        child->io_bitmap = (uint8_t *)kalloc(8193);
        if (child->io_bitmap) memcpy(child->io_bitmap, parent->io_bitmap, 8193);
    }
    seccomp_fork(child, parent);
    child->cleartid = (flags & CLONE_CHILD_CLEARTID) ? ctid : 0;

    /* CLONE_SETTLS on i386 supplies a user_desc, not a raw base. */
    if ((flags & CLONE_SETTLS) && tls_arg) {
        struct user_desc ud;
        if (copy_from_user(&ud, (void *)tls_arg, sizeof(ud)) == 0 &&
            ud.entry_number >= GDT_TLS_FIRST_INDEX &&
            ud.entry_number < GDT_TLS_FIRST_INDEX + GDT_TLS_SLOTS &&
            ud.limit <= 0xFFFFFu) {
            int slot = (int)ud.entry_number - GDT_TLS_FIRST_INDEX;
            uint32_t limit = ud.limit;
            child->tls[slot].base = ud.base_addr;
            child->tls[slot].limit = limit;
            child->tls[slot].access = 0xF2u;
            child->tls[slot].gran = (uint8_t)((ud.limit_in_pages ? 0x80u : 0u) |
                                               (ud.seg_32bit ? 0x40u : 0u) |
                                               ((limit >> 16) & 0x0Fu));
            child->tls[slot].valid = true;
        }
    }

    fpu_save_task(parent);
    memcpy(child->fpu_state, parent->fpu_state, sizeof(child->fpu_state));
    fpu_restore_task(parent);
    child->priority = parent->priority;
    child->policy = parent->policy;
    child->rt_priority = parent->rt_priority;
    child->ioprio = parent->ioprio;
    child->itimer_remaining = child->itimer_interval = 0;
    child->vtimer_remaining = child->vtimer_interval = 0;
    child->ptimer_remaining = child->ptimer_interval = 0;
    child->uticks = child->sticks = 0;

    if ((flags & CLONE_SIGHAND) && !(flags & CLONE_CLEAR_SIGHAND)) {
        kfree(child->sighand);
        child->sighand = parent->sighand;
        child->sighand->refcount++;
    } else {
        memcpy(child->sighand->handlers, parent->sighand->handlers, sizeof(child->sighand->handlers));
        memcpy(child->sighand->hmask,    parent->sighand->hmask,    sizeof(child->sighand->hmask));
        memcpy(child->sighand->hflags,   parent->sighand->hflags,   sizeof(child->sighand->hflags));
        memcpy(child->sighand->restorer, parent->sighand->restorer, sizeof(child->sighand->restorer));
        if (flags & CLONE_CLEAR_SIGHAND) {
            memset(child->sighand->handlers, 0, sizeof(child->sighand->handlers));
            memset(child->sighand->hmask, 0, sizeof(child->sighand->hmask));
            memset(child->sighand->hflags, 0, sizeof(child->sighand->hflags));
            memset(child->sighand->restorer, 0, sizeof(child->sighand->restorer));
        }
    }
    child->altstack_sp = parent->altstack_sp;
    child->altstack_size = parent->altstack_size;
    child->pending = 0;
    child->blocked = parent->blocked;
    child->sigsuspend_active = 0;
    child->stop_sig = 0;
    child->stop_reported = 0;
    child->continued = 0;

    /* CLONE_FILES threads share one fd table; otherwise copy the fd entries
     * (and share open-file descriptions, as fork does). */
    if (flags & CLONE_FILES) {
        kfree(child->files);
        child->files = parent->files;
        child->files->refcount++;
        list_head_t *pos = NULL;
        (void)pos;
    } else {
    list_head_t *pos;
    list_for_each(pos, &parent->files->list) {
        fd_entry_t *pfd = list_entry(pos, fd_entry_t, node);
        fd_entry_t *cfd = (fd_entry_t *)kalloc(sizeof(fd_entry_t));
        if (!cfd) {
            free_task(child);
            return -ENOMEM;
        }
        cfd->fd = pfd->fd;
        cfd->file = pfd->file;
        cfd->cloexec = pfd->cloexec;
        INIT_LIST_HEAD(&cfd->node);
        if (cfd->file)
            cfd->file->refcount++;
        list_add_tail(&cfd->node, &child->files->list);
    }
    }

    if (child_stack) {
        registers_t cregs = *regs;
        cregs.user_esp = child_stack;
        setup_first_stack(child, 0, 0, &cregs);
    } else {
        setup_first_stack(child, 0, 0, regs);
    }

    if ((flags & CLONE_PARENT_SETTID) && ptid) {
        uint32_t tid = pidns_nr_in(child, pidns_own_ns(parent));
        copy_to_user((void *)ptid, &tid, sizeof(tid));
    }
    if ((flags & CLONE_CHILD_SETTID) && ctid) {
        uint32_t tid = pidns_nr_in(child, child->pid_ns);
        copy_to_user((void *)ctid, &tid, sizeof(tid));
    }

    child->state = TASK_READY;
    pidns_init_child_tids(child, parent, flags, tids, ntids);
    add_task(child);
    if ((flags & CLONE_PIDFD) && ptid) {
        int pfd = pidfd_create_for(child, 1);
        if (pfd >= 0) {
            if (copy_to_user((void *)ptid, &pfd, sizeof(pfd)) < 0)
                fs_close(pfd);
        }
    }
    ptrace_fork_event(parent, child, flags, regs);
    return (int)pidns_tgid_in(child, pidns_own_ns(parent));
}

int sys_fork(registers_t *regs)
{
    return fork_common(regs, 0, 0, NULL, 0, SIGCHLD, 0, 0);
}

/* i386 clone ABI: flags, child_stack, parent_tidptr, user_desc *tls,
 * child_tidptr.  CLONE_THREAD creates a true shared-VM task; CLONE_VM without
 * CLONE_THREAD (vfork/posix_spawn) keeps the safer COW fallback. */
int sys_clone(registers_t *regs, uint32_t flags, uint32_t child_stack,
              uint32_t ptid, uint32_t tls_arg, uint32_t ctid)
{
    int es = (int)(flags & 0xffu);
    if (es >= NSIG) return -EINVAL;
    if ((flags & CLONE_PIDFD) && (flags & CLONE_PARENT_SETTID))
        return -EINVAL;
    if (flags & CLONE_THREAD) {
        if ((flags & (CLONE_VM | CLONE_SIGHAND)) !=
            (CLONE_VM | CLONE_SIGHAND))
            return -EINVAL;
        if (es != 0) return -EINVAL;
        return thread_clone_common(regs, flags, child_stack, ptid,
                                   tls_arg, ctid, NULL, 0);
    }
    return fork_common(regs, child_stack, flags, NULL, 0, es, ptid, ctid);
}

struct clone3_args_user {
    uint64_t flags;
    uint64_t pidfd;
    uint64_t child_tid;
    uint64_t parent_tid;
    uint64_t exit_signal;
    uint64_t stack;
    uint64_t stack_size;
    uint64_t tls;
    uint64_t set_tid;
    uint64_t set_tid_size;
    uint64_t cgroup;
};

/* clone3(2): the modern extensible clone ABI.  The supported flags are the
 * same as sys_clone; set_tid/pidfd/cgroup extensions are rejected rather than
 * silently ignored, while namespace flags are handled like legacy clone. */
int sys_clone3(registers_t *regs, void *uargs, uint32_t size)
{
    struct clone3_args_user a;
    if (!uargs) return -EFAULT;
    if (size < 64) return -EINVAL;
    if (size > sizeof(a)) return -E2BIG;
    memset(&a, 0, sizeof(a));
    if (copy_from_user(&a, uargs, size) < 0)
        return -EFAULT;
    uint64_t f64 = a.flags;
    uint64_t allowed = 0xffffff00ULL | (1ULL << 32) | (1ULL << 33);
    if (f64 & ~allowed) return -EINVAL;
    if (f64 & 0x00400000ULL) return -EINVAL;   /* CLONE_DETACHED */
    if ((f64 & (1ULL << 32)) && (f64 & CLONE_SIGHAND)) return -EINVAL;
    if (f64 & CLONE_THREAD) {
        if ((f64 & (CLONE_VM | CLONE_SIGHAND)) !=
            (CLONE_VM | CLONE_SIGHAND))
            return -EINVAL;
        if (a.exit_signal != 0) return -EINVAL;
    }
    if (a.exit_signal >= NSIG || (a.exit_signal & ~0xffULL)) return -EINVAL;
    if ((f64 & CLONE_PIDFD) && (f64 & CLONE_PARENT_SETTID))
        return -EINVAL;
    if (a.pidfd && !(f64 & CLONE_PIDFD)) return -EINVAL;
    if ((f64 & CLONE_PIDFD) && !a.pidfd) return -EFAULT;
    uint32_t cgid = 0;
    int want_cgroup = 0;
    if (f64 & (1ULL << 33)) {             /* CLONE_INTO_CGROUP */
        if (!a.cgroup || a.cgroup > 0x7fffffffULL) return -EINVAL;
        int cr = cgroup_fd_to_id((int)a.cgroup, &cgid);
        if (cr < 0) return cr;
        want_cgroup = 1;
    } else if (a.cgroup) {
        return -EINVAL;
    }
    uint32_t flags = (uint32_t)f64;
    uint32_t tids[8];
    int ntids = 0;
    if (a.set_tid_size) {
        if (!a.set_tid) return -EFAULT;
        if (a.set_tid_size > 8) return -EINVAL;
        if (copy_from_user(tids, (void *)(uintptr_t)a.set_tid,
                           (size_t)a.set_tid_size * sizeof(uint32_t)) < 0)
            return -EFAULT;
        ntids = (int)a.set_tid_size;
        if (!task_capable(current, CAP_SYS_ADMIN)) return -EPERM;
        int depth = (int)current->pid_ns_depth + ((flags & CLONE_NEWPID) ? 1 : 0);
        if (ntids > depth) return -EINVAL;
        for (int i = 0; i < ntids; i++) {
            if (!tids[i] || tids[i] > 0x7fffffffU) return -EINVAL;
        }
        if (flags & CLONE_NEWPID) {
            if (tids[0] != 1) return -EINVAL;
        }
        if (ntids == depth) {
            uint32_t rootreq = tids[depth - 1];
            if (rootreq == 1 || find_task_by_pid(rootreq)) return -EEXIST;
        }
    } else if (a.set_tid) {
        return -EINVAL;
    }
    uint32_t stack = 0;
    if (a.stack && a.stack_size) {
        if (a.stack >= 0x80000000ULL || a.stack + a.stack_size > 0xC0000000ULL)
            return -EINVAL;
        stack = (uint32_t)(a.stack + a.stack_size);
    } else if (a.stack || a.stack_size) {
        return -EINVAL;
    }
    uint32_t ptid = (f64 & CLONE_PIDFD) ? (uint32_t)a.pidfd :
                                          (uint32_t)a.parent_tid;
    uint32_t ctid = (uint32_t)a.child_tid;
    uint32_t tls = (uint32_t)a.tls;
    int r;
    if (flags & CLONE_THREAD) {
        if (!stack) return -EINVAL;
        r = thread_clone_common(regs, flags, stack, ptid, tls, ctid,
                                ntids ? tids : NULL, ntids);
    } else {
        r = fork_common(regs, stack, flags, ntids ? tids : NULL, ntids,
                        (int)a.exit_signal, ptid, ctid);
    }
    if (r > 0) {
        task_struct_t *c = pidns_find_tid(current->pid_ns, r);
        if (c) {
            if (want_cgroup) c->cgroup_id = cgid;
            if (f64 & (1ULL << 32)) {
                if (c->sighand) {
                    memset(c->sighand->handlers, 0, sizeof(c->sighand->handlers));
                    memset(c->sighand->hmask, 0, sizeof(c->sighand->hmask));
                    memset(c->sighand->hflags, 0, sizeof(c->sighand->hflags));
                    memset(c->sighand->restorer, 0, sizeof(c->sighand->restorer));
                }
            }
        }
    }
    return r;
}

int sys_vfork(registers_t *regs)
{
    return fork_common(regs, 0, CLONE_VM | CLONE_VFORK | SIGCHLD,
                       NULL, 0, SIGCHLD, 0, 0);
}

/* ============================================================================
 * Wait for Child (wait)
 * ============================================================================ */

struct wait_rusage_x {
    int32_t utime_s, utime_us, stime_s, stime_us;
    uint32_t fields[14];
};
static void wait_fill_rusage(task_struct_t *child, struct wait_rusage_x *ru)
{
    memset(ru, 0, sizeof(*ru));
    uint64_t ut = (uint64_t)child->uticks + child->child_uticks;
    uint64_t st = (uint64_t)child->sticks + child->child_sticks;
    ru->utime_s = (int32_t)(ut / 100);
    ru->utime_us = (int32_t)((ut % 100) * 10000);
    ru->stime_s = (int32_t)(st / 100);
    ru->stime_us = (int32_t)((st % 100) * 10000);
}
static void wait_account_child(task_struct_t *parent, task_struct_t *child)
{
    parent->child_uticks += (uint64_t)child->uticks + child->child_uticks;
    parent->child_sticks += (uint64_t)child->sticks + child->child_sticks;
}

static task_struct_t *find_subreaper_ancestor(task_struct_t *task)
{
    task_struct_t *cur = task;
    for (int depth = 0; depth < 32 && cur; depth++) {
        if (cur->ppid == 0 || cur->ppid == cur->pid) break;
        task_struct_t *p = find_task_by_pid(cur->ppid);
        if (!p) break;
        if (p->child_subreaper) return p;
        cur = p;
    }
    return NULL;
}

#ifndef __WNOTHREAD
#define __WNOTHREAD 0x20000000
#endif
#ifndef __WALL
#define __WALL      0x40000000
#endif
#ifndef __WCLONE
#define __WCLONE    0x80000000
#endif
#ifndef P_PIDFD
#define P_PIDFD 3
#endif

#define WAIT_OPT_MASK (WNOHANG | WUNTRACED | WCONTINUED | __WNOTHREAD | \
                       __WALL | __WCLONE)

static int wait_clone_match(task_struct_t *child, int options)
{
    int is_clone = (child->exit_signal != 0 &&
                    child->exit_signal != (uint32_t)SIGCHLD);
    if (options & __WALL) return 1;
    if (options & __WCLONE) return is_clone;
    return !is_clone;
}

/**
 * sys_wait4 - Wait for a child process to exit
 */
int sys_wait4(int pid, int *status_ptr, int options, void *rusage)
{
    task_struct_t *parent = current;
    if (options & ~WAIT_OPT_MASK)
        return -EINVAL;
    if (pid == (int)0x80000000u) return -ESRCH;
    if (rusage && !valid_user_pointer(rusage, sizeof(struct wait_rusage_x)))
        return -EFAULT;

    for (;;) {
        int found_child = 0;
        int found_live = 0;
        task_struct_t *kids[512];
        int nkids = 0;
        unsigned long cl_flags = spin_lock_irqsave(&parent->children_lock);
        list_head_t *pos;
        list_for_each(pos, &parent->children) {
            if (nkids < 512)
                kids[nkids++] = list_entry(pos, task_struct_t, sibling);
        }
        spin_unlock_irqrestore(&parent->children_lock, cl_flags);
        for (int ki = 0; ki < nkids; ki++) {
            task_struct_t *child = kids[ki];
            int child_pid_ns = (int)pidns_tgid_in(child, pidns_own_ns(parent));
            if (pid > 0 && child_pid_ns != pid) continue;
            if (pid == 0 && child->pgid != parent->pgid) continue;
            if (pid < -1 && child->pgid != (uint32_t)(-pid)) continue;
            if (!wait_clone_match(child, options)) continue;
            found_child = 1;

            if (child->state == TASK_ZOMBIE) {
                int cpid = child_pid_ns;
                int status = child->exit_code;
                if (status_ptr &&
                    copy_to_user(status_ptr, &status, sizeof(status)) < 0)
                    return -EFAULT;
                if (rusage) {
                    struct wait_rusage_x wru;
                    wait_fill_rusage(child, &wru);
                    if (copy_to_user(rusage, &wru, sizeof(wru)) < 0)
                        return -EFAULT;
                }
                wait_account_child(parent, child);
                task_children_del(parent, child);
                remove_task(child);
                free_task(child);
                return cpid;
            }
            if (child->state == TASK_STOPPED && !child->stop_reported) {
                if ((options & WUNTRACED) || child->ptrace_stopped) {
                    int status = ((int)child->stop_sig << 8) | 0x7f;
                    if (status_ptr &&
                        copy_to_user(status_ptr, &status, sizeof(status)) < 0)
                        return -EFAULT;
                    child->stop_reported = 1;
                    return child_pid_ns;
                }
                found_live = 1;
                continue;
            }
            if (child->continued && (options & WCONTINUED)) {
                int status = 0xffff;
                if (status_ptr &&
                    copy_to_user(status_ptr, &status, sizeof(status)) < 0)
                    return -EFAULT;
                child->continued = 0;
                return child_pid_ns;
            }
            found_live = 1;
        }
        if (!found_child) return -ECHILD;
        if (options & WNOHANG) return 0;
        if (!found_live) return -ECHILD;
        if (signal_pending_deliverable(parent)) return -EINTR;
        sleep_on(&parent->wait);
    }
}

#ifndef WEXITED
#define WEXITED 4
#endif
#ifndef WNOWAIT
#define WNOWAIT 0x01000000
#endif

static void wait_fill_siginfo(unsigned char info[128], int signo, int cpid,
                              uint32_t cuid, int code, int status,
                              task_struct_t *child)
{
    memset(info, 0, 128);
    memcpy(info, &signo, 4);
    int err = 0;
    memcpy(info + 4, &err, 4);
    memcpy(info + 8, &code, 4);
    memcpy(info + 12, &cpid, 4);
    memcpy(info + 16, &cuid, 4);
    memcpy(info + 20, &status, 4);
    if (child) {
        uint32_t ut = (uint32_t)(child->uticks + child->child_uticks);
        uint32_t st = (uint32_t)(child->sticks + child->child_sticks);
        memcpy(info + 24, &ut, 4);
        memcpy(info + 28, &st, 4);
    }
}

/* Linux waitid(2): fill siginfo_t with child status and optionally reap. */
int sys_waitid(int which, int pid, void *uinfo, int options, void *rusage)
{
    if (which < 0 || which > P_PIDFD) return -EINVAL;
    if (options & ~(WAIT_OPT_MASK | WEXITED | WNOWAIT)) return -EINVAL;
    if (!(options & (WUNTRACED | WEXITED | WCONTINUED))) return -EINVAL;
    if (which == 1 && pid <= 0) return -EINVAL;
    if (which == 2 && pid < 0) return -EINVAL;
    if (which == P_PIDFD && pid < 0) return -EINVAL;
    if (uinfo && !valid_user_pointer(uinfo, 128)) return -EFAULT;

    uint32_t pidfd_tgid = 0;
    if (which == P_PIDFD) {
        int pr = pidfd_get_tgid(pid, &pidfd_tgid);
        if (pr < 0) return pr;
    }

    task_struct_t *parent = current;
    for (;;) {
        int found_live = 0;
        int any = 0;
        task_struct_t *kids[512];
        int nkids = 0;
        unsigned long cl_flags = spin_lock_irqsave(&parent->children_lock);
        list_head_t *pos;
        list_for_each(pos, &parent->children) {
            if (nkids < 512)
                kids[nkids++] = list_entry(pos, task_struct_t, sibling);
        }
        spin_unlock_irqrestore(&parent->children_lock, cl_flags);
        for (int ki = 0; ki < nkids; ki++) {
            task_struct_t *child = kids[ki];
            int child_pid_ns = (int)pidns_tgid_in(child, pidns_own_ns(parent));
            if (which == 1 && child_pid_ns != pid) continue;
            if (which == 2 && child->pgid !=
                (uint32_t)(pid ? pid : (int)parent->pgid)) continue;
            if (which == P_PIDFD && child->tgid != pidfd_tgid) continue;
            if (!wait_clone_match(child, options)) continue;
            any = 1;

            unsigned char info[128];
            int signo = SIGCHLD;
            int cpid = child_pid_ns;
            uint32_t cuid = child->uid;

            if (child->state == TASK_ZOMBIE) {
                if (!(options & WEXITED)) continue;
                int st = child->exit_code;
                int sig = st & 0x7f, status, code;
                if (sig) { status = sig; code = (st & 0x80) ? 3 : 2; }
                else { status = (st >> 8) & 0xff; code = 1; }
                wait_fill_siginfo(info, signo, cpid, cuid, code, status, child);
                if (uinfo && copy_to_user(uinfo, info, sizeof(info)) < 0)
                    return -EFAULT;
                if (options & WNOWAIT) return 0;
                if (rusage) {
                    struct wait_rusage_x wru;
                    wait_fill_rusage(child, &wru);
                    if (!valid_user_pointer(rusage, sizeof(wru)) ||
                        copy_to_user(rusage, &wru, sizeof(wru)) < 0) {
                        task_children_del(parent, child); remove_task(child); free_task(child);
                        return -EFAULT;
                    }
                }
                wait_account_child(parent, child);
                task_children_del(parent, child);
                remove_task(child);
                free_task(child);
                return 0;
            }
            if (child->state == TASK_STOPPED && !child->stop_reported &&
                ((options & WUNTRACED) || child->ptrace_stopped)) {
                int status = (int)child->stop_sig;
                wait_fill_siginfo(info, signo, cpid, cuid, 5, status, child);
                if (uinfo && copy_to_user(uinfo, info, sizeof(info)) < 0)
                    return -EFAULT;
                if (!(options & WNOWAIT)) child->stop_reported = 1;
                return 0;
            }
            if (child->continued && (options & WCONTINUED)) {
                wait_fill_siginfo(info, signo, cpid, cuid, 6, SIGCONT, child);
                if (uinfo && copy_to_user(uinfo, info, sizeof(info)) < 0)
                    return -EFAULT;
                if (!(options & WNOWAIT)) child->continued = 0;
                return 0;
            }
            if (child->state == TASK_STOPPED) {
                if (options & (WEXITED | WCONTINUED)) found_live = 1;
            } else {
                found_live = 1;
            }
        }
        if (!any) return -ECHILD;
        if (options & WNOHANG) {
            if (uinfo) {
                unsigned char zero[128];
                memset(zero, 0, sizeof(zero));
                if (copy_to_user(uinfo, zero, sizeof(zero)) < 0)
                    return -EFAULT;
            }
            return 0;
        }
        if (!found_live) return -ECHILD;
        if (signal_pending_deliverable(parent)) return -EINTR;
        sleep_on(&parent->wait);
    }
}

/* Backwards-compatible wait(): wait for any child. */
int sys_wait(int *status_ptr)
{
    return sys_wait4(-1, status_ptr, 0, NULL);
}

/* ============================================================================
 * Sleep (nanosleep)
 * ============================================================================ */

/**
 * sys_nanosleep - Sleep for a specified duration
 * @param user_req User pointer to timespec (seconds + nanoseconds)
 * @param user_rem User pointer to store remaining time (may be NULL)
 * @return 0 on success, -1 on error
 *
 * The PIT runs at 100 Hz, so each tick is 10 ms. Nanoseconds are rounded
 * UP to whole ticks; a zero duration returns immediately.
 */
int sys_nanosleep(timespec_t *user_req, timespec_t *user_rem)
{
    timespec_t req;
    
    /* Validate and copy the request from userspace */
    if (!user_req || !valid_user_pointer(user_req, sizeof(timespec_t))) {
        printk("[TIME] nanosleep: bad req pointer 0x%08x\n", (uint32_t)user_req);
        return -EFAULT;
    }
    if (copy_from_user(&req, user_req, sizeof(req)) < 0) {
        return -EFAULT;
    }
    if (req.tv_sec < 0 || req.tv_nsec < 0 || req.tv_nsec >= 1000000000L) {
        printk("[TIME] nanosleep: invalid time (%d, %d)\n", req.tv_sec, req.tv_nsec);
        return -EINVAL;
    }
    
    /* Absolute monotonic deadline: sleep in ticks, but measure remaining
     * time against the clocksource so the result is not tied to the PIT
     * tick phase or to 32-bit tick wrap. */
    uint64_t req_ns = (uint64_t)req.tv_sec * 1000000000ULL +
                      (uint64_t)req.tv_nsec;
    uint64_t deadline = clock_monotonic_ns() + req_ns;

    for (;;) {
        if (clock_monotonic_ns() >= deadline)
            break;
        sleep_on(&timer_wq);
        if (signal_pending_deliverable(current)) {
            uint64_t now = clock_monotonic_ns();
            uint64_t left = deadline > now ? deadline - now : 0;
            if (user_rem && valid_user_pointer(user_rem, sizeof(timespec_t))) {
                timespec_t rem = {
                    (int32_t)(left / 1000000000ULL),
                    (int32_t)(left % 1000000000ULL)
                };
                copy_to_user(user_rem, &rem, sizeof(rem));
            }
            return -EINTR;
        }
    }

    if (user_rem && valid_user_pointer(user_rem, sizeof(timespec_t))) {
        timespec_t rem = { 0, 0 };
        copy_to_user(user_rem, &rem, sizeof(rem));
    }

    return 0;
}

/* ============================================================================
 * Executable argument / environment string handling
 * ============================================================================ */

/**
 * copy_exec_strings - Copy a NULL-terminated user string array into kernel
 * scratch (an exec_strings_t).
 *
 * The caller's argv/envp live in the OLD process image, which exec frees.
 * So they are copied into fixed kernel scratch BEFORE the old image is
 * torn down; setup_initial_stack() packs them into the NEW image's stack.
 */
int copy_exec_strings(char **user_ptrs, exec_strings_t *out)
{
    if (!out) return -1;
    out->count = 0;
    out->data_len = 0;

    if (!user_ptrs)
        return 0;   /* empty array */

    /* Leave room for the terminating NULL in ptrs[] */
    for (uint32_t i = 0; i < EXEC_MAX_ARGS - 1; i++) {
        char *uptr;
        if (copy_from_user(&uptr, &user_ptrs[i], sizeof(uptr)) < 0)
            return -1;
        if (!uptr)
            break;   /* NULL terminator */

        /* Copy the string byte-by-byte (bounded) */
        char tmp[EXEC_MAX_STR];
        uint32_t n = 0;
        while (n < sizeof(tmp) - 1) {
            char c;
            if (copy_from_user(&c, &uptr[n], 1) < 0)
                return -1;
            tmp[n] = c;
            if (c == '\0')
                break;
            n++;
        }
        if (n >= sizeof(tmp) - 1)
            tmp[sizeof(tmp) - 1] = '\0';   /* truncate over-long strings */

        uint32_t len = strlen(tmp) + 1;
        if (out->data_len + len > EXEC_MAX_DATA) {
            printk("[EXEC] arg/env table overflow\n");
            return -1;
        }
        strcpy(&out->data[out->data_len], tmp);
        out->ptrs[out->count] = &out->data[out->data_len];
        out->data_len += len;
        out->count++;
    }
    out->ptrs[out->count] = NULL;
    return 0;
}

/**
 * setup_initial_stack - Build the Linux-style initial process stack:
 * argc, argv[], envp[], auxv[], strings and AT_RANDOM bytes.
 *
 * Layout (low -> high addresses):
 *   [esp]        argc
 *   [esp+4]      argv[0..argc-1]
 *   ...          NULL
 *   ...          envp[0..envc-1]
 *   ...          NULL
 *   ...          auxv type/value pairs, terminated by AT_NULL
 *   [top-16]     16 random bytes (AT_RANDOM)
 *   [top-str]    argv strings + envp strings
 *
 * @param stack_pages Direct-mapped base of the stack allocation
 * @param stack_vaddr User virtual address of stack_pages
 * @param argv        Kernel argv table (count >= 1)
 * @param envp        Kernel envp table (may be empty)
 * @param task        Task whose credentials go into auxv
 * @param img         Loaded image metadata for AT_PHDR/PHNUM/ENTRY
 * @param esp         Out: initial user ESP pointing at argc
 * @return 0 on success, -1 if the block does not fit
 */
int setup_initial_stack(void *stack_pages, uintptr_t stack_vaddr,
                        exec_strings_t *argv, exec_strings_t *envp,
                        struct task_struct *task, const exec_image_t *img,
                        uintptr_t *esp)
{
    uint32_t argc = argv ? argv->count : 0;
    uint32_t envc = envp ? envp->count : 0;
    uint32_t argv_len = argv ? argv->data_len : 0;
    uint32_t envp_len = envp ? envp->data_len : 0;

    /* 16 concrete auxv pairs plus the terminating AT_NULL pair. */
    enum { AUX_PAIRS = 16 };
    uint32_t aux_slots = (AUX_PAIRS + 1) * 2;
    uint32_t rand_bytes = 16;
    uint32_t str_bytes = argv_len + envp_len;
    uint32_t ptr_bytes = (uint32_t)sizeof(uintptr_t) *
                         (argc + envc + 3 + aux_slots);

    /* Must fit inside the 8KB (2-page) stack mapping */
    if (str_bytes + rand_bytes + ptr_bytes + 16 > 8192)
        return -1;

    uintptr_t top = USER_STACK_TOP;            /* user stack top, exclusive */
    uintptr_t rand_va = top - rand_bytes;      /* 16 bytes for AT_RANDOM     */
    uintptr_t str_va = rand_va - str_bytes;    /* packed strings             */
    uintptr_t esp0  = (str_va - ptr_bytes) & ~(uintptr_t)15U;
    uintptr_t argv0_va = 0;
    uint8_t random_bytes[16];

    if (argc && argv && argv->ptrs[0])
        argv0_va = str_va + (uintptr_t)(argv->ptrs[0] - argv->data);

    random_get_bytes(random_bytes, sizeof(random_bytes));

    char *direct = (char *)stack_pages;

    /* Pack the strings and random bytes (via the direct map). */
    if (argv_len)
        memcpy(direct + (str_va - stack_vaddr), argv->data, argv_len);
    if (envp_len)
        memcpy(direct + (str_va - stack_vaddr) + argv_len,
               envp->data, envp_len);
    memcpy(direct + (rand_va - stack_vaddr), random_bytes, rand_bytes);

    /* Build the pointer block (32-bit slots). */
    uintptr_t *q = (uintptr_t *)(direct + (esp0 - stack_vaddr));
    uint32_t idx = 0;
    q[idx++] = (uintptr_t)argc;
    for (uint32_t i = 0; i < argc; i++)
        q[idx++] = str_va + (uintptr_t)(argv->ptrs[i] - argv->data);
    q[idx++] = 0;                    /* argv NULL terminator */
    for (uint32_t i = 0; i < envc; i++)
        q[idx++] = str_va + argv_len +
                   (uintptr_t)(envp->ptrs[i] - envp->data);
    q[idx++] = 0;                    /* envp NULL terminator */

#define AUX_PUT(type, value) do { q[idx++] = (uintptr_t)(type); \
                                  q[idx++] = (uintptr_t)(value); } while (0)

    AUX_PUT(AT_PHDR,   img ? img->phdr : 0);
    AUX_PUT(AT_PHENT,  img ? img->phent : 0);
    AUX_PUT(AT_PHNUM,  img ? img->phnum : 0);
    AUX_PUT(AT_PAGESZ, 4096);
    AUX_PUT(AT_BASE,   img ? img->interp_base : 0);
    AUX_PUT(AT_FLAGS,  0);
    AUX_PUT(AT_ENTRY,  img ? img->main_entry : 0);
    AUX_PUT(AT_UID,    task ? task->uid : 0);
    AUX_PUT(AT_EUID,   task ? task->euid : 0);
    AUX_PUT(AT_GID,    task ? task->gid : 0);
    AUX_PUT(AT_EGID,   task ? task->egid : 0);
    AUX_PUT(AT_HWCAP,  0);
    AUX_PUT(AT_CLKTCK, 100);
    AUX_PUT(AT_SECURE, (task->uid != task->euid || task->gid != task->egid) ? 1 : 0);
    AUX_PUT(AT_RANDOM, rand_va);
    AUX_PUT(AT_EXECFN, argv0_va);
    AUX_PUT(AT_NULL,   0);

#undef AUX_PUT

    if (esp)
        *esp = esp0;
    return 0;
}

/* ============================================================================
 * Process Replacement (exec)
 * ============================================================================ */

/**
 * do_exec - Replace current process with new program (common core)
 * @param user_path User pointer to executable path
 * @param user_argv User pointer to NULL-terminated argv array (may be NULL)
 * @param user_envp User pointer to NULL-terminated envp array (may be NULL)
 * @return -1 on error (does not return on success)
 * 
 * This syscall replaces the current process's memory image with a new executable.
 * It preserves the PID, open file descriptors, and parent relationship.
 * On success, execution continues at the entry point of the new program with
 * argc/argv/envp delivered on the user stack (parsed by the C runtime).
 */
static int exec_add_str(exec_strings_t *out, const char *str)
{
    if (!out || !str) return -1;
    if (out->count >= EXEC_MAX_ARGS - 1) return -1;
    size_t l = strlen(str) + 1;
    if (l > EXEC_MAX_STR || out->data_len + l > EXEC_MAX_DATA) return -1;
    memcpy(out->data + out->data_len, str, l);
    out->ptrs[out->count++] = out->data + out->data_len;
    out->data_len += (uint32_t)l;
    return 0;
}

static int do_exec(const char *user_path, char **user_argv, char **user_envp)
{
    task_struct_t *task = current;
    char kernel_path[256];
    exec_strings_t argv = { 0 };
    exec_strings_t envp = { 0 };
    stat_t exec_st;
    memset(&exec_st, 0, sizeof(exec_st));
    
    /* Validate and copy path from userspace */
    if (!valid_user_pointer(user_path, 1)) {
        printk("[EXEC] Invalid path pointer\n");
        return -EFAULT;
    }
    
    size_t len = 0;
    while (len < sizeof(kernel_path) - 1) {
        if (copy_from_user(&kernel_path[len], &user_path[len], 1) < 0) {
            return -EFAULT;
        }
        if (kernel_path[len] == '\0') {
            break;
        }
        len++;
    }
    kernel_path[sizeof(kernel_path) - 1] = '\0';
    
    /* Update the process name to the executable's basename */
    {
        const char *base = kernel_path;
        const char *p = kernel_path;
        while (*p) {
            if (*p == '/')
                base = p + 1;
            p++;
        }
        strncpy(task->name, base, sizeof(task->name) - 1);
        task->name[sizeof(task->name) - 1] = '\0';
    }
    
    /* Copy argv/envp into kernel scratch BEFORE the old image is freed
     * (the caller's argv/envp arrays live in that old image). */
    if (copy_exec_strings(user_argv, &argv) < 0) {
        printk("[EXEC] Bad argv pointer\n");
        return -EFAULT;
    }
    if (copy_exec_strings(user_envp, &envp) < 0) {
        printk("[EXEC] Bad envp pointer\n");
        return -EFAULT;
    }
    
    /* Default argv: {path} when none was supplied */
    if (argv.count == 0) {
        if (exec_add_str(&argv, kernel_path) < 0)
            return -E2BIG;
    }
    
    int fd = -1;
    uint32_t file_size = 0;
    int script_depth = 0;
    for (;;) {
        fd = fs_open_exec(kernel_path, &exec_st);
        if (fd < 0) {
            printk("[EXEC] Failed to open executable\n");
            return (fd < -1) ? fd : -EACCES;
        }
        int file_size_tmp = fs_seek(fd, 0, SEEK_END);
        if (file_size_tmp <= 0) {
            fs_close(fd);
            return -ENOEXEC;
        }
        fs_seek(fd, 0, SEEK_SET);
        uint32_t fsize = (uint32_t)file_size_tmp;
        unsigned char hdr[256];
        memset(hdr, 0, sizeof(hdr));
        int hn = fs_pread(fd, hdr, sizeof(hdr) - 1, 0);
        if (hn >= 2 && hdr[0] == '#' && hdr[1] == '!') {
            if (++script_depth > 4) { fs_close(fd); return -ELOOP; }
            char script_path[256];
            strncpy(script_path, kernel_path, sizeof(script_path) - 1);
            script_path[sizeof(script_path) - 1] = 0;
            int i = 2;
            while (i < hn && (hdr[i] == ' ' || hdr[i] == '\t')) i++;
            char interp[EXEC_MAX_STR];
            int il = 0;
            while (i < hn && hdr[i] != ' ' && hdr[i] != '\t' &&
                   hdr[i] != '\n' && hdr[i] != '\r') {
                if (il >= (int)sizeof(interp) - 1) { fs_close(fd); return -ENOEXEC; }
                interp[il++] = (char)hdr[i++];
            }
            interp[il] = 0;
            if (!il) { fs_close(fd); return -ENOEXEC; }
            while (i < hn && (hdr[i] == ' ' || hdr[i] == '\t')) i++;
            char arg[EXEC_MAX_STR];
            int al = 0;
            while (i < hn && hdr[i] != '\n' && hdr[i] != '\r') {
                if (al < (int)sizeof(arg) - 1) arg[al++] = (char)hdr[i];
                i++;
            }
            while (al > 0 && (arg[al - 1] == ' ' || arg[al - 1] == '\t'))
                al--;
            arg[al] = 0;

            exec_strings_t tmp;
            memset(&tmp, 0, sizeof(tmp));
            int bad = 0;
            if (exec_add_str(&tmp, interp) < 0) bad = 1;
            if (!bad && al > 0 && exec_add_str(&tmp, arg) < 0) bad = 1;
            if (!bad && exec_add_str(&tmp, script_path) < 0) bad = 1;
            for (uint32_t ai = 1; !bad && ai < argv.count; ai++)
                if (exec_add_str(&tmp, argv.ptrs[ai]) < 0) bad = 1;
            if (bad) { fs_close(fd); return -E2BIG; }
            /* Rebase pointers onto argv's own data buffer. */
            for (uint32_t ai = 0; ai < tmp.count; ai++)
                argv.ptrs[ai] = argv.data + (tmp.ptrs[ai] - tmp.data);
            memcpy(argv.data, tmp.data, tmp.data_len);
            argv.count = tmp.count;
            argv.data_len = tmp.data_len;
            argv.ptrs[argv.count] = NULL;
            strncpy(kernel_path, interp, sizeof(kernel_path) - 1);
            kernel_path[sizeof(kernel_path) - 1] = 0;
            {
                const char *base = kernel_path, *q = kernel_path;
                while (*q) { if (*q == '/') base = q + 1; q++; }
                strncpy(task->name, base, sizeof(task->name) - 1);
                task->name[sizeof(task->name) - 1] = 0;
            }
            fs_close(fd);
            fd = -1;
            continue;
        }
        if (exec_format_check(fd, fsize) < 0) {
            printk("[EXEC] Not a loadable executable: %s\n", kernel_path);
            fs_close(fd);
            return -ENOEXEC;
        }
        file_size = fsize;
        break;
    }

    /* A CLONE_VM child (vfork) must detach from the shared address space
     * before exec tears down the old image; the parent keeps the old mm. */
    int shared_mm_exec = 0;
    if (task->mm && task->mm->refcount > 1) {
        mm_struct_t *oldmm = task->mm;
        mm_struct_t *newmm = (mm_struct_t *)kalloc(sizeof(mm_struct_t));
        if (!newmm) { fs_close(fd); return -ENOMEM; }
        oldmm->refcount--;
        memset(newmm, 0, sizeof(*newmm));
        task->mm = newmm;
        init_task_mm(task);
        shared_mm_exec = 1;
    }

    /* POSIX exec from a multithreaded process terminates every other thread
     * in the group and leaves the caller with a private address space.  Mark
     * siblings dead and drop their mm references before the old image is
     * torn down; the scheduler zombie sweep frees their task/kernel stacks.
     */
    if (task->tgid) {
        task_struct_t *group_tasks[256];
        int ngroup = 0;
        unsigned long gl_flags = tasklist_lock_irqsave();
        list_head_t *ep, *et;
        list_for_each_safe(ep, et, task_list_head()) {
            task_struct_t *t = list_entry(ep, task_struct_t, task_list);
            if (t == task || t->pid == 0 || t->tgid != task->tgid)
                continue;
            if (ngroup < 256)
                group_tasks[ngroup++] = t;
        }
        tasklist_unlock_irqrestore(gl_flags);
        for (int gi = 0; gi < ngroup; gi++) {
            task_struct_t *t = group_tasks[gi];
            sched_mark_zombie(t, 1);
            robust_list_walk(t);
            if (t->cleartid) {
                uint32_t z = 0;
                (void)copy_to_user((void *)t->cleartid, &z, sizeof(z));
                t->cleartid = 0;
            }
            mm_put_task(t);
            wake_up(&t->wait);
        }
        wake_up(&timer_wq);
    }
    if (task->pid != task->tgid)
        task->tgid = task->pid;
    fs_unshare_task(task);

    /* Switch to kernel page tables before freeing user memory */
    arch_load_cr3(kernel_pgdir_phys());
    
    /* Free all existing user memory (VMAs and pages), unless exec detached
     * from a shared vfork mm (the parent still owns the old address space). */
    list_head_t *pos, *tmp;
    if (!shared_mm_exec) {
    list_for_each_safe(pos, tmp, &task->mm->vma_list) {
        vma_t *vma = list_entry(pos, vma_t, list);
        
        /* Free all pages mapped in this VMA (walk the page tables) */
        mmu_free_user_pages(task, vma->vm_start, vma->vm_end);
        
        vma_destroy(vma);
    }
    task->mm->mlock_future = 0;
    task->mm->locked_vm = 0;
    task->mm->total_vm = 0;
    
    /* Free all user page tables (also clears the user half of pgdir) */
    mmu_free_user_tables(task);
    }
    
    /* exec resets signal state (POSIX): handlers back to default, no
     * pending signals, no handler in flight.  Credentials, process group
     * and session are preserved across exec. */
    sighand_unshare_task(task);
    memset(task->sighand->handlers, 0, sizeof(task->sighand->handlers));
    memset(task->sighand->hmask,    0, sizeof(task->sighand->hmask));
    memset(task->sighand->hflags,   0, sizeof(task->sighand->hflags));
    memset(task->sighand->restorer, 0, sizeof(task->sighand->restorer));
    task->altstack_sp = 0;
    task->altstack_size = 0;
    task->robust_list = 0;
    task->robust_len = 0;
    task->rseq_ptr = 0;
    task->rseq_len = 0;
    task->rseq_sig = 0;
    task->rseq_preempted = 0;
    task->rseq_abort_ip = 0;
    signal_queue_flush(task);
    task->pending    = 0;
    task->blocked    = 0;
    task->sigsuspend_active = 0;
    task->sigsuspend_saved_mask = 0;
    task->stop_sig   = 0;
    task->stop_reported = 0;
    task->continued  = 0;

    /* A new image starts without the old program's TLS descriptors.  musl
     * will install its own with set_thread_area during startup. */
    memset(task->tls, 0, sizeof(task->tls));
    tls_switch(task);

    /* A new image starts with the architecturally clean x87/FXSR state. */
    fpu_init_task(task);
    
    /* Load the new ELF image.  The loader maps all
     * pages/segments and creates the code VMAs. */
    exec_image_t img;
    if (load_binary(task, fd, file_size, &img) < 0) {
        printk("[EXEC] Failed to load image: %s\n", kernel_path);
        fs_close(fd);
        return -ENOEXEC;
    }
    fs_close(fd);
    
    /* Update memory regions from the loader result. */
    task->mm->code_start = img.code_start;
    task->mm->code_end   = img.code_end;
    task->mm->brk_start  = img.brk_start;
    task->mm->brk_end    = img.brk_start;
    
    /* Allocate two independent lowmem stack pages (the top page holds the
     * argc/argv/envp block; the lower page gives immediate stack room). */
    uint32_t stack_vaddr = USER_STACK_TOP - 2 * PAGE_SIZE;
    void *stack_lo = page_alloc(PAGE_SIZE);
    void *stack_hi = page_alloc(PAGE_SIZE);
    void *stack_tmp = page_alloc(2 * PAGE_SIZE);
    if (!stack_lo || !stack_hi || !stack_tmp) {
        if (stack_lo) page_free(stack_lo);
        if (stack_hi) page_free(stack_hi);
        if (stack_tmp) page_free(stack_tmp);
        printk("[EXEC] Failed to allocate stack pages\n");
        return -ENOMEM;
    }
    memset(stack_tmp, 0, 2 * PAGE_SIZE);

    /* Apply setuid/setgid exec semantics now that every fallible loader step
     * has succeeded.  Saved IDs are reset to the new effective IDs on every
     * exec (POSIX); a non-setuid exec leaves euid/egid unchanged. */
    int exec_mflags = fs_mount_flags_for(kernel_path);
    if (!task->no_new_privs && !(exec_mflags & 2) && (exec_st.mode & 04000)) {
        task->euid = exec_st.uid;
        task->fsuid = exec_st.uid;
    }
    if (!task->no_new_privs && !(exec_mflags & 2) && (exec_st.mode & 02000)) {
        task->egid = exec_st.gid;
        task->fsgid = exec_st.gid;
    }
    task->suid = task->euid;
    task->sgid = task->egid;
    /* Exec resets the I/O permission bitmap and IOPL; capability sets are
     * recomputed from the new credentials/executable (no file caps here). */
    if (task->io_bitmap) { kfree(task->io_bitmap); task->io_bitmap = NULL; }
    task->iopl_level = 0;
    task->caps_set = 0;

    /* Build the argc/argv/envp block into a temporary contiguous buffer. */
    uintptr_t user_esp;
    if (setup_initial_stack(stack_tmp, stack_vaddr, &argv, &envp,
                            task, &img, &user_esp) < 0) {
        page_free(stack_lo);
        page_free(stack_hi);
        page_free(stack_tmp);
        printk("[EXEC] Initial stack too small for argv/envp\n");
        return -E2BIG;
    }

    uint32_t stack_pte_flags = 0x7;
    if (paging_nx_enabled())
        stack_pte_flags |= PTE_NX_FLAG;
    if (mmu_map_user(task, stack_vaddr, VIRT_TO_PHYS((uintptr_t)stack_lo),
                     stack_pte_flags) < 0) {
        page_free(stack_lo);
        page_free(stack_hi);
        page_free(stack_tmp);
        return -ENOMEM;
    }
    if (mmu_map_user(task, stack_vaddr + PAGE_SIZE,
                     VIRT_TO_PHYS((uintptr_t)stack_hi),
                     stack_pte_flags) < 0) {
        mmu_unmap_user_range(task, stack_vaddr, stack_vaddr + PAGE_SIZE);
        page_free(stack_lo);
        page_free(stack_hi);
        page_free(stack_tmp);
        return -ENOMEM;
    }
    memcpy(stack_lo, stack_tmp, PAGE_SIZE);
    memcpy(stack_hi, (char *)stack_tmp + PAGE_SIZE, PAGE_SIZE);
    page_free(stack_tmp);

    /* Create stack VMA */
    vma_t *stack_vma = vma_create(task->mm->stack_start, task->mm->stack_end,
                                   VM_READ | VM_WRITE | VM_GROWSDOWN, VMA_STACK);
    if (stack_vma) {
        vma_insert(task, stack_vma);
        task->mm->total_vm += stack_vma->vm_end - stack_vma->vm_start;
    }

    /* Close every fd marked FD_CLOEXEC (POSIX exec semantics). */
    fs_close_on_exec();

    /* Traced execs stop with SIGTRAP after a successful image load. */
    ptrace_exec_stop(task, &img.entry, &user_esp);

    /* Switch to the task's page directory */
    uint32_t cr3 = mmu_get_pgd_phys(task);
    printk("[EXEC] pid %d: %s\n", (int)task->pid, task->name);
    
    /* A successful exec releases the parent blocked by vfork(2). */
    if (task->vfork_parent) {
        task_struct_t *vp = task->vfork_parent;
        task->vfork_parent = NULL;
        vp->vfork_done = 1;
        if (vp->state == TASK_BLOCKED) vp->state = TASK_READY;
    }

    /* This will never return - it directly jumps to userspace */
    enter_userspace(cr3, img.entry, user_esp);
    
    /* Should never reach here */
    return -1;
}

/* ============================================================================
 * Exec family wrappers
 * ============================================================================ */

int sys_exec(const char *user_path)
{
    return do_exec(user_path, NULL, NULL);
}

int sys_execv(const char *user_path, char **user_argv)
{
    return do_exec(user_path, user_argv, NULL);
}

int sys_execve(const char *user_path, char **user_argv, char **user_envp)
{
    return do_exec(user_path, user_argv, user_envp);
}

/* ============================================================================
 * Working directory
 * ============================================================================ */

int sys_chdir(const char *user_path)
{
    char kernel_path[256];
    
    if (!user_path || !valid_user_pointer(user_path, 1)) {
        printk("[CHDIR] Invalid path pointer\n");
        return -1;
    }
    
    size_t len = 0;
    while (len < sizeof(kernel_path) - 1) {
        if (copy_from_user(&kernel_path[len], &user_path[len], 1) < 0)
            return -1;
        if (kernel_path[len] == '\0')
            break;
        len++;
    }
    kernel_path[sizeof(kernel_path) - 1] = '\0';
    
    /* Require search (execute) permission on the directory. */
    int perm = fs_access_perm(kernel_path, 1);   /* X_OK */
    if (perm < 0)
        return perm;
    
    return fs_chdir(kernel_path);
}

/* ============================================================================
 * Directory reading (getdents)
 * ============================================================================ */

/* VFS directory type -> Linux DT_* value for getdents64. */
static uint8_t vfs_dtype_to_linux(uint8_t type)
{
    switch (type) {
    case DT_REG:     return LINUX_DT_REG;
    case DT_DIR:     return LINUX_DT_DIR;
    case DT_CHRDEV:  return LINUX_DT_CHR;
    case DT_BLKDEV:  return LINUX_DT_BLK;
    case DT_SYMLINK: return LINUX_DT_LNK;
    case DT_FIFO:    return LINUX_DT_FIFO;
    default:         return LINUX_DT_UNKNOWN;
    }
}

/* Linux getdents64(2): packed records, byte-counted buffer. */
int sys_getdents64(int fd, void *user_buf, unsigned int count)
{
    if (!user_buf || count == 0)
        return -EINVAL;
    if (!valid_user_pointer(user_buf, count))
        return -EFAULT;

    unsigned int total = 0;

    while (total < count) {
        dirent_t de;
        int r = fs_readdir(fd, &de);
        if (r == 0)
            break;
        if (r < 0)
            return (total > 0) ? (int)total : -EBADF;

        size_t namelen = strlen(de.name);
        if (namelen > 255)
            namelen = 255;

        size_t reclen = sizeof(struct linux_dirent64) + namelen + 1;
        reclen = (reclen + 3) & ~(size_t)3;
        if (reclen > (size_t)(count - total)) {
            if (total == 0)
                return -EINVAL;
            break;
        }

        uint8_t record[sizeof(struct linux_dirent64) + 256 + 4];
        memset(record, 0, sizeof(record));

        struct linux_dirent64 *ld = (struct linux_dirent64 *)record;
        ld->d_ino = de.inode;
        ld->d_off = 0;
        ld->d_reclen = (uint16_t)reclen;
        ld->d_type = vfs_dtype_to_linux(de.type);
        memcpy(ld->d_name, de.name, namelen);
        ld->d_name[namelen] = '\0';

        if (copy_to_user((char *)user_buf + total, record, reclen) < 0)
            return -EFAULT;
        total += (unsigned int)reclen;
    }

    return (int)total;
}

/* ============================================================================
 * Process groups & sessions (POSIX job control foundation)
 * ============================================================================ */

/**
 * sys_setpgid - Set the process group of a process.
 * @param pid  Target PID, or 0 for the calling process
 * @param pgid Desired process group, or 0 to use the target's PID
 * @return 0 on success, -errno on error
 *
 * A process may change its own group or that of an (unexec'd) child.
 */
int sys_setpgid(int pid, int pgid)
{
    if (pgid < 0)
        return -EINVAL;

    task_struct_t *task = current;
    task_struct_t *target = task;

    if (pid != 0 && pid != (int)task->pid) {
        target = find_task_by_pid((uint32_t)pid);
        if (!target)
            return -ESRCH;
        /* Only a parent may set a child's process group (simplified). */
        if (target->ppid != task->pid)
            return -EPERM;
    }

    target->pgid = (pgid == 0) ? target->pid : (uint32_t)pgid;
    return 0;
}

/**
 * sys_getpgid - Get the process group of a process.
 */
int sys_getpgid(int pid)
{
    task_struct_t *task = current;
    if (pid != 0) {
        task = find_task_by_pid((uint32_t)pid);
        if (!task)
            return -ESRCH;
    }
    return (int)task->pgid;
}

/**
 * sys_getpgrp - Get the process group of the calling process.
 */
int sys_getpgrp(void)
{
    return (int)current->pgid;
}

/**
 * sys_setsid - Create a new session.  The caller becomes the session
 * leader and the leader of a new process group (its own PID).
 * @return The new session id, or -errno if already a group leader
 */
int sys_setsid(void)
{
    task_struct_t *task = current;
    if (task->pgid == task->pid)
        return -EPERM;   /* already a process group leader */

    task->sid  = task->pid;
    task->pgid = task->pid;
    return (int)task->sid;
}

/**
 * sys_getsid - Get the session id of a process.
 */
int sys_getsid(int pid)
{
    task_struct_t *task = current;
    if (pid != 0) {
        task = find_task_by_pid((uint32_t)pid);
        if (!task)
            return -ESRCH;
    }
    return (int)task->sid;
}

/*
 * Return 1 if a process group *pgid* exists in session *sid*.  Used by the
 * tty TIOCSPGRP check (Linux: EPERM when the pgrp is not in the caller's
 * session).
 */
int process_group_in_session(int pgid, int sid)
{
    list_head_t *head = task_list_head();
    list_head_t *pos;
    int found = 0;
    if (pgid <= 0)
        return 0;
    unsigned long tl_flags = tasklist_lock_irqsave();
    list_for_each(pos, head) {
        task_struct_t *t = list_entry(pos, task_struct_t, task_list);
        if ((int)t->pgid == pgid && (int)t->sid == sid) { found = 1; break; }
    }
    tasklist_unlock_irqrestore(tl_flags);
    return found;
}

/* ============================================================================
 * User / group ids
 * ============================================================================ */

int sys_getuid(void)  { return (int)userns_uid_out(current->ns->user_ns, current->uid); }
int sys_geteuid(void) { return (int)userns_uid_out(current->ns->user_ns, current->euid); }
int sys_getgid(void)  { return (int)userns_gid_out(current->ns->user_ns, current->gid); }
int sys_getegid(void) { return (int)userns_gid_out(current->ns->user_ns, current->egid); }

/**
 * sys_setuid - POSIX setuid(2).
 * Privileged (euid 0): set real, effective and saved uid, and fsuid.
 * Unprivileged: if uid equals real or saved uid, set euid (and fsuid).
 */
int sys_setuid(uint32_t uid)
{
    task_struct_t *task = current;
    if (uid > 0xFFFFu)
        return -EINVAL;
    uint32_t kuid = userns_uid_in(task->ns->user_ns, uid);
    if (kuid == 65534u && uid != 65534u)
        return -EINVAL;
    uid = kuid;
    if (task_capable(task, CAP_SETUID)) {
        task->uid = task->euid = task->suid = uid;
        task->fsuid = uid;
        return 0;
    }
    if (uid == task->uid || uid == task->suid) {
        task->euid = uid;
        task->fsuid = uid;
        return 0;
    }
    return -EPERM;
}

/**
 * sys_setgid - POSIX setgid(2).
 * Privileged check uses euid (a setuid-root helper has euid 0 but keeps
 * the caller's egid, so gating on egid would break su/sudo). */
int sys_setgid(uint32_t gid)
{
    task_struct_t *task = current;
    if (gid > 0xFFFFu)
        return -EINVAL;
    uint32_t kgid = userns_gid_in(task->ns->user_ns, gid);
    if (kgid == 65534u && gid != 65534u)
        return -EINVAL;
    gid = kgid;
    if (task_capable(task, CAP_SETGID)) {
        task->gid = task->egid = task->sgid = gid;
        task->fsgid = gid;
        return 0;
    }
    if (gid == task->gid || gid == task->sgid) {
        task->egid = gid;
        task->fsgid = gid;
        return 0;
    }
    return -EPERM;
}

/**
 * sys_umask - Set the file creation mask.
 * @param mask New mask (only the permission bits are used)
 * @return The previous mask
 */
int sys_umask(uint32_t mask)
{
    task_struct_t *task = current;
    uint32_t old = task->fs->umask;
    task->fs->umask = mask & 0777;
    return (int)old;
}
