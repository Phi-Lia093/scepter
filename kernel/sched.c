/* ============================================================================
 * Process Scheduler with Embedded Memory Management
 * ============================================================================ */

#include "kernel/sched.h"
#include "kernel/spinlock.h"
#include "kernel/lockdep.h"
#include "kernel/process.h"
#include "kernel/pidns.h"
#include "kernel/rseq.h"
#include "arch/machine.h"
#include "kernel/cgroup.h"
#include "kernel/userns.h"
#include "kernel/netns.h"
#include "kernel/tls.h"
#include "kernel/fpu.h"
#include "cpu.h"
#include "paging.h"
#include "mm/vma.h"
#include "lib/string.h"
#include "lib/printk.h"
#include "mm/slab.h"
#include "mm/buddy.h"
#include "mm/mm.h"
#include "driver/char/serial.h"

/* ============================================================================
 * Global Variables
 * ============================================================================ */

/* Static kernel task (PID 0) - no user memory management needed */
static task_struct_t kernel_task;

/* Global task list */
static LIST_HEAD(task_list);
static uint64_t sched_min_vruntime;
static int sched_is_rt(task_struct_t *t);

/* Current running task */
task_struct_t *current = &kernel_task;

/* Next PID to assign */
static uint32_t next_pid = 1;

/* P3.1: protects task_list, next_pid, current/state transitions and the
 * scheduler-class/accounting fields.  Task lookup/insert/remove take it with
 * irqsave; schedule() drops it before switch_to and before freeing zombies.
 * P5 splits tasklist/pid/rq lock domains with per-CPU runqueues. */
static spinlock_t sched_lock = SPINLOCK_INITIALIZER("sched", LOCK_CLASS_SCHED);

/* ============================================================================
 * Memory Management Initialization
 * ============================================================================ */

static uint32_t next_ns_id = 1;

static uint32_t root_ipc_ns, root_mnt_ns, root_pid_ns, root_net_ns;
static uint32_t root_user_ns, root_cgroup_ns;
static uts_namespace_t *root_uts;
static int root_ns_ready;

static void ensure_root_namespaces(void)
{
    if (root_ns_ready)
        return;
    root_mnt_ns = fs_mntns_create(0);
    root_ipc_ns = next_ns_id++;
    root_pid_ns = pidns_root_id();
    root_net_ns = net_ns_root_id();
    root_user_ns = userns_root_id();
    root_cgroup_ns = cgroup_ns_root_id();
    root_uts = (uts_namespace_t *)kalloc(sizeof(uts_namespace_t));
    if (root_uts) {
        memset(root_uts, 0, sizeof(*root_uts));
        root_uts->refcount = 1;
        root_uts->id = next_ns_id++;
        root_uts->user_ns = root_user_ns;
        strncpy(root_uts->nodename, "scepter", sizeof(root_uts->nodename) - 1);
        strncpy(root_uts->domainname, "(none)", sizeof(root_uts->domainname) - 1);
    }
    root_ns_ready = 1;
}

nsproxy_t *nsproxy_alloc(void)
{
    ensure_root_namespaces();
    nsproxy_t *ns = (nsproxy_t *)kalloc(sizeof(nsproxy_t));
    if (!ns)
        return NULL;
    memset(ns, 0, sizeof(nsproxy_t));
    ns->refcount = 1;
    ns->id = next_ns_id++;
    ns->uts = root_uts;
    if (ns->uts) ns->uts->refcount++;
    ns->ipc_ns = root_ipc_ns;
    ns->mnt_ns = root_mnt_ns;
    ns->pid_ns = root_pid_ns;
    ns->net_ns = root_net_ns;
    ns->user_ns = root_user_ns;
    ns->cgroup_ns = root_cgroup_ns;
    return ns;
}

void nsproxy_get(nsproxy_t *ns)
{
    if (ns)
        ns->refcount++;
}

static void uts_put(uts_namespace_t *u)
{
    if (!u) return;
    if (u->refcount > 1) u->refcount--;
    else kfree(u);
}

static void nsproxy_free(nsproxy_t *ns)
{
    if (!ns) return;
    uts_put(ns->uts);
    kfree(ns);
}

void ns_put_task(task_struct_t *task)
{
    if (!task || !task->ns)
        return;
    nsproxy_t *ns = task->ns;
    task->ns = NULL;
    if (ns->refcount > 1)
        ns->refcount--;
    else
        nsproxy_free(ns);
}

void ns_unshare_task(task_struct_t *task, uint32_t flags)
{
    uint32_t mask = flags & (CLONE_NEWNS | CLONE_NEWUTS | CLONE_NEWIPC |
                             CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET |
                             CLONE_NEWCGROUP);
    if (!task || !task->ns || !mask)
        return;
    nsproxy_t *old = task->ns;
    nsproxy_t *ns = (nsproxy_t *)kalloc(sizeof(nsproxy_t));
    if (!ns)
        return;
    memcpy(ns, old, sizeof(nsproxy_t));
    ns->refcount = 1;
    ns->id = next_ns_id++;
    if (ns->uts) ns->uts->refcount++;
    if (mask & CLONE_NEWUTS) {
        uts_namespace_t *u = (uts_namespace_t *)kalloc(sizeof(uts_namespace_t));
        if (u) {
            memset(u, 0, sizeof(*u));
            u->refcount = 1;
            u->id = next_ns_id++;
            if (old->uts) {
                strncpy(u->nodename, old->uts->nodename, sizeof(u->nodename) - 1);
                strncpy(u->domainname, old->uts->domainname, sizeof(u->domainname) - 1);
            }
            if (ns->uts) ns->uts->refcount--;
            ns->uts = u;
        }
    }
    if (mask & CLONE_NEWIPC) ns->ipc_ns = next_ns_id++;
    if (mask & CLONE_NEWNS) ns->mnt_ns = fs_mntns_create(old->mnt_ns);
    if (mask & CLONE_NEWPID) ns->pid_ns = pidns_create(old->pid_ns);
    if (mask & CLONE_NEWNET) ns->net_ns = net_ns_create(old->net_ns);
    if (mask & CLONE_NEWUSER) ns->user_ns = userns_create(old->user_ns, current ? current->uid : 0, current ? current->gid : 0);
    if ((mask & CLONE_NEWUTS) && ns->uts) ns->uts->user_ns = ns->user_ns;
    if (mask & CLONE_NEWCGROUP) ns->cgroup_ns = cgroup_ns_create(old->cgroup_ns, current ? current->cgroup_id : cgroup_root_id());
    old->refcount--;
    if (old->refcount == 0)
        nsproxy_free(old);
    task->ns = ns;
}


void nsproxy_unshare_current(void)
{
    if (!current || !current->ns)
        return;
    nsproxy_t *old = current->ns;
    nsproxy_t *ns = (nsproxy_t *)kalloc(sizeof(nsproxy_t));
    if (!ns) return;
    memcpy(ns, old, sizeof(nsproxy_t));
    ns->refcount = 1;
    ns->id = next_ns_id++;
    if (ns->uts) ns->uts->refcount++;
    old->refcount--;
    if (old->refcount == 0) nsproxy_free(old);
    current->ns = ns;
}

void nsproxy_set_uts(task_struct_t *task, uts_namespace_t *u)
{
    if (!task || !task->ns || !u) return;
    if (task->ns->uts) uts_put(task->ns->uts);
    task->ns->uts = u;
    u->refcount++;
}

sighand_struct_t *sighand_alloc(void)
{
    sighand_struct_t *sh = (sighand_struct_t *)kalloc(sizeof(sighand_struct_t));
    if (sh) {
        memset(sh, 0, sizeof(sighand_struct_t));
        sh->refcount = 1;
    }
    return sh;
}

void sighand_put_task(task_struct_t *task)
{
    if (!task || !task->sighand)
        return;
    sighand_struct_t *sh = task->sighand;
    task->sighand = NULL;
    if (sh->refcount > 1)
        sh->refcount--;
    else
        kfree(sh);
}

void sighand_unshare_task(task_struct_t *task)
{
    if (!task || !task->sighand || task->sighand->refcount <= 1)
        return;
    sighand_struct_t *old = task->sighand;
    sighand_struct_t *sh = (sighand_struct_t *)kalloc(sizeof(sighand_struct_t));
    if (!sh)
        return;
    memcpy(sh, old, sizeof(sighand_struct_t));
    sh->refcount = 1;
    old->refcount--;
    task->sighand = sh;
}

fs_struct_t *fs_struct_alloc(void)
{
    fs_struct_t *fs = (fs_struct_t *)kalloc(sizeof(fs_struct_t));
    if (!fs)
        return NULL;
    memset(fs, 0, sizeof(fs_struct_t));
    fs->cwd[0] = '/';
    fs->root[0] = '/';
    fs->refcount = 1;
    return fs;
}

void fs_struct_get(fs_struct_t *fs)
{
    if (fs)
        fs->refcount++;
}

void fs_put_task(task_struct_t *task)
{
    if (!task || !task->fs)
        return;
    fs_struct_t *fs = task->fs;
    task->fs = NULL;
    if (fs->refcount > 1)
        fs->refcount--;
    else
        kfree(fs);
}

void fs_unshare_task(task_struct_t *task)
{
    if (!task || !task->fs || task->fs->refcount <= 1)
        return;
    fs_struct_t *old = task->fs;
    fs_struct_t *fs = (fs_struct_t *)kalloc(sizeof(fs_struct_t));
    if (!fs)
        return;
    memcpy(fs, old, sizeof(fs_struct_t));
    fs->refcount = 1;
    old->refcount--;
    task->fs = fs;
}

files_struct_t *files_struct_alloc(void)
{
    files_struct_t *fs = (files_struct_t *)kalloc(sizeof(files_struct_t));
    if (!fs)
        return NULL;
    INIT_LIST_HEAD(&fs->list);
    fs->next_fd = 0;
    fs->refcount = 1;
    return fs;
}

void files_struct_get(files_struct_t *fs)
{
    if (fs)
        fs->refcount++;
}

/* Drop a task's reference to its fd table.  The last reference closes every
 * fd; this can run from another task (scheduler zombie reaping) by temporarily
 * switching current->files while fs_close() walks the list. */
void files_unshare_task(task_struct_t *task)
{
    if (!task || !task->files || task->files->refcount <= 1)
        return;
    files_struct_t *old = task->files;
    files_struct_t *fs = files_struct_alloc();
    if (!fs)
        return;
    fs->next_fd = old->next_fd;
    list_head_t *pos;
    list_for_each(pos, &old->list) {
        fd_entry_t *pfd = list_entry(pos, fd_entry_t, node);
        fd_entry_t *cfd = (fd_entry_t *)kalloc(sizeof(fd_entry_t));
        if (!cfd)
            break;
        cfd->fd = pfd->fd;
        cfd->file = pfd->file;
        cfd->cloexec = pfd->cloexec;
        INIT_LIST_HEAD(&cfd->node);
        if (cfd->file)
            cfd->file->refcount++;
        list_add_tail(&cfd->node, &fs->list);
    }
    old->refcount--;
    task->files = fs;
}

void files_put_task(task_struct_t *task)
{
    if (!task || !task->files)
        return;
    files_struct_t *fs = task->files;
    task->files = NULL;
    if (fs->refcount > 1) {
        fs->refcount--;
        return;
    }
    files_struct_t *saved = current->files;
    current->files = fs;
    list_head_t *pos, *tmp;
    list_for_each_safe(pos, tmp, &fs->list) {
        fd_entry_t *fde = list_entry(pos, fd_entry_t, node);
        fs_close(fde->fd);
    }
    current->files = (saved == fs) ? NULL : saved;
    kfree(fs);
}

/**
 * Initialize memory management for a task
 * Sets up page directory with kernel space copied from kernel_page_table
 */
void init_task_mm(task_struct_t *task)
{
    if (!task)
        return;
    if (!task->mm) {
        task->mm = (mm_struct_t *)kalloc(sizeof(mm_struct_t));
        if (!task->mm) {
            printk("[MM] Failed to allocate mm_struct\n");
            return;
        }
    }
    memset(task->mm, 0, sizeof(mm_struct_t));
    task->mm->refcount = 1;
    
    /* Set up i386 MMU state (zero user half, map kernel
     * half of the page directory). */
    mmu_init(task);
    
    /* Set up memory region defaults */
    task->mm->code_start = USER_TEXT_START;
    task->mm->code_end = USER_TEXT_START;
    task->mm->brk_start = USER_HEAP_START;
    task->mm->brk_end = USER_HEAP_START;
    task->mm->stack_start = USER_STACK_TOP - USER_STACK_SIZE;
    task->mm->stack_end = USER_STACK_TOP;
    
    /* Initialize VMA list */
    INIT_LIST_HEAD(&task->mm->vma_list);
    task->mm->mmap_base = 0x40000000U;  /* 1GB */
    task->mm->mmap_end = 0xBF000000U;   /* 3GB - 16MB */
}

/* ============================================================================
 * Task Allocation
 * ============================================================================ */

/**
 * Allocate a new task structure (from direct-mapped region)
 */
task_struct_t *alloc_task(void)
{
    /* Allocate from direct-mapped kernel region */
    task_struct_t *task = (task_struct_t *)kalloc(sizeof(task_struct_t));
    if (!task) {
        printk("[SCHED] Failed to allocate task_struct\n");
        return NULL;
    }
    
    /* Zero the entire structure */
    memset(task, 0, sizeof(task_struct_t));
    fpu_init_task(task);

    /* Default resource limits for every task (including PID 0, which runs
     * kernel-internal fs_open during spawn). */
    for (int i = 0; i < RLIM_NLIMITS; i++) {
        task->rlimit_cur[i] = RLIM_INFINITY;
        task->rlimit_max[i] = RLIM_INFINITY;
    }
    task->rlimit_cur[RLIMIT_STACK]  = RLIM_DEFAULT_STACK;
    task->rlimit_max[RLIMIT_STACK]  = RLIM_DEFAULT_STACK;
    task->rlimit_cur[RLIMIT_AS]     = RLIM_DEFAULT_AS;
    task->rlimit_max[RLIMIT_AS]     = RLIM_DEFAULT_AS;
    task->rlimit_cur[RLIMIT_NOFILE] = RLIM_DEFAULT_NOFILE;
    task->rlimit_max[RLIMIT_NOFILE] = RLIM_DEFAULT_NOFILE;
    task->rlimit_cur[RLIMIT_NPROC]  = RLIM_DEFAULT_NPROC;
    task->rlimit_max[RLIMIT_NPROC]  = RLIM_DEFAULT_NPROC;
    task->rlimit_cur[RLIMIT_MEMLOCK] = 0;
    task->rlimit_max[RLIMIT_MEMLOCK] = 0;
    task->rlimit_cur[RLIMIT_SIGPENDING] = SIGQUEUE_MAX;
    task->rlimit_max[RLIMIT_SIGPENDING] = SIGQUEUE_MAX;
    task->rlimit_cur[RLIMIT_NICE] = 0;
    task->rlimit_max[RLIMIT_NICE] = 0;
    task->rlimit_cur[RLIMIT_RTPRIO] = 0;
    task->rlimit_max[RLIMIT_RTPRIO] = 0;
    
    /* Initialize lists and the private fd table. */
    INIT_LIST_HEAD(&task->task_list);
    INIT_LIST_HEAD(&task->children);
    spin_lock_init(&task->children_lock, "children", LOCK_CLASS_CHILDREN);
    INIT_LIST_HEAD(&task->sibling);
    INIT_LIST_HEAD(&task->sigqueue);
    task->files = files_struct_alloc();
    if (!task->files) {
        kfree(task);
        return NULL;
    }
    task->fs = fs_struct_alloc();
    if (!task->fs) {
        kfree(task->files);
        kfree(task);
        return NULL;
    }
    task->sighand = sighand_alloc();
    if (!task->sighand) {
        kfree(task->fs);
        kfree(task->files);
        kfree(task);
        return NULL;
    }
    task->ns = nsproxy_alloc();
    if (!task->ns) {
        kfree(task->sighand);
        kfree(task->fs);
        kfree(task->files);
        kfree(task);
        return NULL;
    }
    init_waitqueue_head(&task->wait);
    
    /* Assign a per-thread tid and a process/task-group id. */
    {
        unsigned long pid_flags = spin_lock_irqsave(&sched_lock);
        task->pid = next_pid++;
        task->tgid = task->pid;
        spin_unlock_irqrestore(&sched_lock, pid_flags);
    }
    task->pi_policy = -1;
    task->sched_vruntime = 0;
    pidns_init_task(task);
    task->cgroup_id = cgroup_root_id();
    task->state = TASK_READY;
    
    /* Allocate a 32KB kernel stack plus one guard page directly below it.
     * The guard page stays reserved in the buddy metadata but its direct-map
     * PTE is cleared, so a stack overflow hits an unmapped page instead of
     * silently corrupting the next allocation. */
    {
        uintptr_t stack_block = (uintptr_t)page_alloc(KERNEL_STACK_SIZE + PAGE_SIZE);
        if (!stack_block) {
            printk("[SCHED] Failed to allocate kernel stack\n");
            kfree(task);
            return NULL;
        }
        task->kernel_stack_guard = stack_block;
        task->kernel_stack = stack_block + PAGE_SIZE;
        unmap_page(stack_block);
    }
    if (!task->kernel_stack) {
        printk("[SCHED] Failed to allocate kernel stack\n");
        kfree(task);
        return NULL;
    }
    
    /* Initialize kernel_esp to top of stack */
    task->kernel_esp = task->kernel_stack + KERNEL_STACK_SIZE;
    
    /* Initialize memory management */
    init_task_mm(task);
    
    return task;
}

/* Reference-count helpers for shared CLONE_VM address spaces.  The last
 * reference frees all VMAs, user pages, page tables and the mm_struct. */
void mm_get_task(task_struct_t *task)
{
    if (task && task->mm)
        task->mm->refcount++;
}

void mm_put_task(task_struct_t *task)
{
    if (!task || !task->mm)
        return;
    mm_struct_t *mm = task->mm;
    if (mm->refcount > 1) {
        mm->refcount--;
        task->mm = NULL;
        return;
    }
    if (task->pid != 0) {
        list_head_t *pos, *tmp;
        list_for_each_safe(pos, tmp, &mm->vma_list) {
            vma_t *vma = list_entry(pos, vma_t, list);
            mmu_free_user_pages(task, vma->vm_start, vma->vm_end);
            vma_destroy(vma);
        }
        mmu_free_user_tables(task);
        mmu_free_pgd(task);
    }
    task->mm = NULL;
    kfree(mm);
}

/**
 * Free a task structure
 */
void free_task(task_struct_t *task)
{
    if (!task || task == &kernel_task) {
        return;
    }
    
    /* Free the kernel stack + guard allocation as one buddy block.  The
     * guard's direct-map PTE must be restored before the frame goes back to
     * the page allocator. */
    if (task->kernel_stack_guard) {
        map_page(NULL, task->kernel_stack_guard,
                 VIRT_TO_PHYS(task->kernel_stack_guard), 0x3);
        page_free((void *)task->kernel_stack_guard);
        task->kernel_stack_guard = 0;
    }

    /* Free user data pages mapped in the task's page tables, then free the
     * user page tables themselves.  (sys_exec keeps the mmu_state state in
     * sync with the active CR3, so this walks the process's real, current
     * mappings.) */
    files_put_task(task);
    fs_put_task(task);
    sighand_put_task(task);
    ns_put_task(task);
    if (task->mm)
        mm_put_task(task);

    /* task_struct is a large kalloc allocation backed by one buddy block;
     * kfree() releases the whole block in the new allocator. */
    kfree(task);
}

/* ============================================================================
 * Task List Management
 * ============================================================================ */

void add_task(task_struct_t *task)
{
    if (!task) return;
    unsigned long flags = spin_lock_irqsave(&sched_lock);
    list_add_tail(&task->task_list, &task_list);
    spin_unlock_irqrestore(&sched_lock, flags);
}

void sched_reserve_pid(uint32_t pid)
{
    unsigned long flags = spin_lock_irqsave(&sched_lock);
    if (pid >= next_pid) next_pid = pid + 1;
    spin_unlock_irqrestore(&sched_lock, flags);
}

/* Accessor so other kernel subsystems (e.g. signal.c) can iterate the
 * global task list without reaching into this file's static state. */
list_head_t *task_list_head(void)
{
    return &task_list;
}

/* P3.2: raw task-list readers take this around their walk.  It is the same
 * lock as sched_lock for now (class 118); callers must not call
 * find_task_by_pid()/sched helpers while holding it.  P5 splits tasklist/pid
 * from per-CPU rq locks. */
unsigned long tasklist_lock_irqsave(void)
{
    return spin_lock_irqsave(&sched_lock);
}

void tasklist_unlock_irqrestore(unsigned long flags)
{
    spin_unlock_irqrestore(&sched_lock, flags);
}

void task_children_add(task_struct_t *parent, task_struct_t *child)
{
    if (!parent || !child) return;
    unsigned long flags = spin_lock_irqsave(&parent->children_lock);
    INIT_LIST_HEAD(&child->sibling);
    list_add_tail(&child->sibling, &parent->children);
    spin_unlock_irqrestore(&parent->children_lock, flags);
}

void task_children_del(task_struct_t *parent, task_struct_t *child)
{
    if (!parent || !child) return;
    unsigned long flags = spin_lock_irqsave(&parent->children_lock);
    if (child->sibling.next && child->sibling.prev &&
        child->sibling.next != &child->sibling)
        list_del(&child->sibling);
    spin_unlock_irqrestore(&parent->children_lock, flags);
}

/* ============================================================================
 * timer_tick - Per-tick housekeeping, called from the PIT interrupt.
 *
 *   - decrements ITIMER_REAL counters (all tasks), firing SIGALRM on expiry
 *   - decrements the current task's ITIMER_VIRTUAL (only when the tick hit
 *     user mode) and ITIMER_PROF (any CPU tick), firing SIGVTALRM/SIGPROF
 *
 * Safe from interrupt context: single-CPU, interrupts disabled while the
 * task list is walked (schedule() also runs inside the timer ISR).
 * ============================================================================ */
#define TIMER_SIG_MAX 32

void timer_tick(int in_user)
{
    list_head_t *pos;
    struct timer_sig {
        uint32_t pid;
        int signum;
    } tsig[TIMER_SIG_MAX];
    int ntsig = 0;

    /* Poll COM1 for /dev/ttyS0 input and wake serial-console readers. */
    serial_tty_tick();
    extern void acpi_tick(void);
    acpi_tick();
    {
        extern void gfxcon_cursor_tick(void);
        gfxcon_cursor_tick();
    }

    /* Futex waiters sleep on their own queue; wake them each tick so
     * timed waits can observe expiry and signals promptly. */
    { extern void futex_timeout_tick(void); futex_timeout_tick(); }

    /* Sample the task list, accounting fields and timer counters under the
     * tasklist/scheduler lock.  Signal delivery is deferred until the lock is
     * dropped: send_signal() looks up the task (takes sched_lock) and wakes
     * wait queues (WAIT -> SCHED), which must never nest inside this walk. */
    unsigned long flags = spin_lock_irqsave(&sched_lock);
    list_for_each(pos, &task_list) {
        task_struct_t *t = list_entry(pos, task_struct_t, task_list);

        /* Aging: a READY task that is not running accumulates wait time. */
        if (t != current && t->state == TASK_READY && t->wait_ticks < 100000u &&
            !cgroup_task_frozen(t) && cgroup_task_cpus_allowed(t))
            t->wait_ticks++;

        if (t->itimer_remaining > 0) {
            t->itimer_remaining--;
            if (t->itimer_remaining == 0) {
                if (ntsig < TIMER_SIG_MAX) {
                    tsig[ntsig].pid = t->pid;
                    tsig[ntsig].signum = SIGALRM;
                    ntsig++;
                }
                if (t->itimer_interval > 0)
                    t->itimer_remaining = t->itimer_interval;
            }
        }
    }

    /* ITIMER_VIRTUAL / ITIMER_PROF: only the running task accumulates. */
    task_struct_t *cur = current;
    if (cur && cur->pid != 0) {
        if (in_user) {
            if (cur->vtimer_remaining > 0) {
                cur->vtimer_remaining--;
                if (cur->vtimer_remaining == 0) {
                    if (ntsig < TIMER_SIG_MAX) {
                        tsig[ntsig].pid = cur->pid;
                        tsig[ntsig].signum = SIGVTALRM;
                        ntsig++;
                    }
                    if (cur->vtimer_interval > 0)
                        cur->vtimer_remaining = cur->vtimer_interval;
                }
            }
        }
        if (cur->ptimer_remaining > 0) {
            cur->ptimer_remaining--;
            if (cur->ptimer_remaining == 0) {
                if (ntsig < TIMER_SIG_MAX) {
                    tsig[ntsig].pid = cur->pid;
                    tsig[ntsig].signum = SIGPROF;
                    ntsig++;
                }
                if (cur->ptimer_interval > 0)
                    cur->ptimer_remaining = cur->ptimer_interval;
            }
        }
    }
    spin_unlock_irqrestore(&sched_lock, flags);

    for (int i = 0; i < ntsig; i++) {
        extern int send_signal(uint32_t pid, int signum);
        send_signal(tsig[i].pid, tsig[i].signum);
    }
}

task_struct_t *find_task_by_pid(uint32_t pid)
{
    list_head_t *pos;
    task_struct_t *found = NULL;
    unsigned long flags = spin_lock_irqsave(&sched_lock);
    list_for_each(pos, &task_list) {
        task_struct_t *task = list_entry(pos, task_struct_t, task_list);
        if (task->pid == pid) { found = task; break; }
    }
    spin_unlock_irqrestore(&sched_lock, flags);
    return found;
}

/* ============================================================================
 * Wait Queues
 * ============================================================================ */

/**
 * sleep_on - Block the current task on a wait queue.
 *
 * The caller is resumed by wake_up() and MUST re-check its condition after
 * returning (wake-ups are level-triggered: every waiter on the queue wakes).
 *
 * Must be called with interrupts disabled: all blocking syscalls run inside
 * the int 0x80 handler with IF=0, which makes the add → block → schedule
 * sequence atomic w.r.t. IRQ-driven wakeups (no missed wakeup race).
 */
void sleep_on(wait_queue_head_t *wq)
{
    wait_queue_t wait;
    unsigned long flags;

    wait.task = current;
    wait.active = 1;
    INIT_LIST_HEAD(&wait.node);

    flags = spin_lock_irqsave(&wq->lock);
    current->wait_node = &wait;
    list_add_tail(&wait.node, &wq->task_list);
    sched_block_current();          /* WAIT -> SCHED lock order */
    spin_unlock_irqrestore(&wq->lock, flags);

    schedule();

    /* Woken up: wake_up() normally removed our node already; clean up on
     * any other return path while holding the queue lock. */
    flags = spin_lock_irqsave(&wq->lock);
    if (wait.active) {
        wait.active = 0;
        list_del(&wait.node);
    }
    current->wait_node = NULL;
    spin_unlock_irqrestore(&wq->lock, flags);
}

void sched_wake_task(task_struct_t *task)
{
    if (!task)
        return;
    unsigned long flags = spin_lock_irqsave(&sched_lock);
    if (task->state == TASK_BLOCKED) {
        task->state = TASK_READY;
        if (!sched_is_rt(task) && task->sched_vruntime < sched_min_vruntime)
            task->sched_vruntime = sched_min_vruntime;
        task->sched_slice_left = 0;
    }
    spin_unlock_irqrestore(&sched_lock, flags);
}

void sched_block_current(void)
{
    unsigned long flags = spin_lock_irqsave(&sched_lock);
    current->state = TASK_BLOCKED;
    spin_unlock_irqrestore(&sched_lock, flags);
}

void sched_set_state(task_struct_t *task, task_state_t state)
{
    if (!task) return;
    unsigned long flags = spin_lock_irqsave(&sched_lock);
    task->state = state;
    spin_unlock_irqrestore(&sched_lock, flags);
}

void sched_mark_zombie(task_struct_t *task, int thread_reap)
{
    if (!task) return;
    unsigned long flags = spin_lock_irqsave(&sched_lock);
    task->state = TASK_ZOMBIE;
    task->thread_reap = thread_reap;
    spin_unlock_irqrestore(&sched_lock, flags);
}

void sched_set_exit_code(task_struct_t *task, int exit_code)
{
    if (!task) return;
    unsigned long flags = spin_lock_irqsave(&sched_lock);
    task->exit_code = exit_code;
    spin_unlock_irqrestore(&sched_lock, flags);
}

void wake_up(wait_queue_head_t *wq)
{
    list_head_t *pos, *tmp;
    unsigned long flags = spin_lock_irqsave(&wq->lock);
    list_for_each_safe(pos, tmp, &wq->task_list) {
        wait_queue_t *w = list_entry(pos, wait_queue_t, node);
        list_del(&w->node);
        w->active = 0;
        if (w->task) {
            if (w->task->wait_node == w)
                w->task->wait_node = NULL;
            sched_wake_task(w->task);   /* WAIT -> SCHED */
        }
    }
    spin_unlock_irqrestore(&wq->lock, flags);
}

void remove_task(task_struct_t *task)
{
    if (!task || task == &kernel_task) return;
    unsigned long flags = spin_lock_irqsave(&sched_lock);
    list_del(&task->task_list);
    spin_unlock_irqrestore(&sched_lock, flags);
}

/* ============================================================================
 * Scheduler Core
 * ============================================================================ */

/* ============================================================================
 * Scheduling classes and fair-share accounting
 *
 * Single CPU only: RT policies (FIFO/RR) form the upper class; SCHED_OTHER/
 * BATCH use weighted fair vruntime; SCHED_IDLE only runs when nothing else is
 * runnable.  Cgroup cpu.shares and nice both scale the fair-share weight.
 * ============================================================================ */

static const int sched_nice_weight[40] = {
    88761, 71755, 56483, 46273, 36291, 29154, 23254, 18705, 14949, 11916,
    9548,  7620,  6100,  4904,  3906,  3121,  2501,  1991,  1586,  1277,
    1024,  820,   655,   526,   423,   335,   272,   215,   172,   137,
    110,   87,    70,    56,    45,    36,    29,    23,    18,    15
};

int sched_effective_policy(task_struct_t *t)
{
    if (!t) return 0;
    if (t->pi_policy >= 0) return t->pi_policy;
    return t->policy;
}

int sched_effective_rtprio(task_struct_t *t)
{
    if (!t) return 0;
    if (t->pi_policy == 1 || t->pi_policy == 2) return t->pi_rtprio;
    return t->rt_priority;
}

int sched_effective_nice(task_struct_t *t)
{
    if (!t) return 0;
    int n = t->priority;
    if (t->pi_policy == 0 && t->pi_nice < n) n = t->pi_nice;
    if (n < -20) n = -20;
    if (n > 19) n = 19;
    return n;
}

static int sched_is_rt(task_struct_t *t)
{
    int p = sched_effective_policy(t);
    return p == 1 || p == 2;
}

static uint64_t sched_task_weight(task_struct_t *t)
{
    int n = sched_effective_nice(t);
    uint64_t base = (uint64_t)sched_nice_weight[n + 20];
    uint32_t shares = cgroup_task_cpu_shares(t);
    uint64_t w = base * (uint64_t)shares / 1024ULL;
    if (!w) w = 1;
    return w;
}

static int sched_can_run(task_struct_t *t)
{
    if (!t || t->pid == 0) return 0;
    if (t->state != TASK_READY && t != current) return 0;
    if (cgroup_task_frozen(t) || !cgroup_task_cpus_allowed(t)) return 0;
    return 1;
}

static void sched_update_min_vruntime(void)
{
    uint64_t min = UINT64_MAX;
    list_head_t *pos;
    list_for_each(pos, &task_list) {
        task_struct_t *t = list_entry(pos, task_struct_t, task_list);
        if (t->pid == 0 || sched_is_rt(t)) continue;
        if (t->state != TASK_READY && t->state != TASK_RUNNING) continue;
        if (t->sched_vruntime < min) min = t->sched_vruntime;
    }
    if (min != UINT64_MAX) sched_min_vruntime = min;
}

void sched_tick(void)
{
    unsigned long flags = spin_lock_irqsave(&sched_lock);
    task_struct_t *t = current;
    if (!t || t->pid == 0 || t->state != TASK_RUNNING) {
        spin_unlock_irqrestore(&sched_lock, flags);
        return;
    }
    if (sched_is_rt(t)) {
        if (t->sched_slice_left) t->sched_slice_left--;
    } else {
        uint64_t w = sched_task_weight(t);
        t->sched_vruntime += (1024ULL * 1000ULL) / w;
        if (!t->sched_vruntime) t->sched_vruntime = 1;
        if (t->sched_slice_left) t->sched_slice_left--;
    }
    sched_update_min_vruntime();
    spin_unlock_irqrestore(&sched_lock, flags);
}

void sched_pi_set_boost(task_struct_t *t, int policy, int rtprio, int nice)
{
    if (!t) return;
    if (t->pi_policy < 0) {
        t->pi_policy = policy;
        t->pi_rtprio = rtprio;
        t->pi_nice = nice;
        return;
    }
    int cur = t->pi_policy;
    int cur_rt = (cur == 1 || cur == 2);
    int new_rt = (policy == 1 || policy == 2);
    if (new_rt && !cur_rt) {
        t->pi_policy = policy; t->pi_rtprio = rtprio; t->pi_nice = nice;
    } else if (new_rt && cur_rt) {
        if (rtprio > t->pi_rtprio) {
            t->pi_policy = policy; t->pi_rtprio = rtprio; t->pi_nice = nice;
        }
    } else if (!new_rt && !cur_rt) {
        if (nice < t->pi_nice) {
            t->pi_policy = 0; t->pi_rtprio = 0; t->pi_nice = nice;
        }
    }
}

void sched_pi_clear_boost(task_struct_t *t)
{
    if (!t) return;
    t->pi_policy = -1;
    t->pi_rtprio = 0;
    t->pi_nice = 0;
}

/* Pick the highest-priority READY RT task other than current.  Ties are
 * resolved round-robin in task-list order after current. */
static task_struct_t *sched_pick_rt(task_struct_t *cur, int *bestprio_out)
{
    int bestp = -1;
    task_struct_t *best = NULL;
    int passed_cur = (cur == NULL);
    list_head_t *pos;
    for (int pass = 0; pass < 2; pass++) {
        list_for_each(pos, &task_list) {
            task_struct_t *t = list_entry(pos, task_struct_t, task_list);
            if (t == cur) { passed_cur = 1; if (pass == 0) continue; }
            if (t->pid == 0 || t->state != TASK_READY || t == cur) continue;
            if (!sched_can_run(t) || !sched_is_rt(t)) continue;
            if (pass == 0 && !passed_cur) continue;
            int p = sched_effective_rtprio(t);
            if (p > bestp) { bestp = p; best = t; }
            if (bestp == 99) break;
        }
        if (best) break;
        passed_cur = 1;
    }
    if (bestprio_out) *bestprio_out = bestp;
    return best;
}

static task_struct_t *sched_pick_normal(task_struct_t *cur, int *any_nonidle)
{
    task_struct_t *best = NULL;
    int best_idle = 0;
    uint64_t best_v = UINT64_MAX;
    int have_nonidle = 0;
    list_head_t *pos;
    list_for_each(pos, &task_list) {
        task_struct_t *t = list_entry(pos, task_struct_t, task_list);
        if (t->pid == 0 || t == cur || t->state != TASK_READY) continue;
        if (!sched_can_run(t) || sched_is_rt(t)) continue;
        int pol = sched_effective_policy(t);
        if (pol != 0 && pol != 3 && pol != 5) continue;
        int idle = (pol == 5);
        if (!idle) have_nonidle = 1;
    }
    list_for_each(pos, &task_list) {
        task_struct_t *t = list_entry(pos, task_struct_t, task_list);
        if (t->pid == 0 || t == cur || t->state != TASK_READY) continue;
        if (!sched_can_run(t) || sched_is_rt(t)) continue;
        int pol = sched_effective_policy(t);
        if (pol != 0 && pol != 3 && pol != 5) continue;
        int idle = (pol == 5);
        if (have_nonidle && idle) continue;
        if (t->sched_vruntime < best_v) {
            best_v = t->sched_vruntime; best = t; best_idle = idle;
        }
    }
    if (any_nonidle) *any_nonidle = have_nonidle;
    (void)best_idle;
    return best;
}

static task_struct_t *pick_next_task_locked(void)
{
    /* A frozen or CPU-disallowed current task must yield. */
    if (current && current->pid != 0 &&
        (cgroup_task_frozen(current) || !cgroup_task_cpus_allowed(current)))
        current->state = TASK_READY;

    int cur_rt = (current && current->pid != 0 && current->state == TASK_RUNNING &&
                  sched_is_rt(current));
    int cur_normal = (current && current->pid != 0 &&
                      current->state == TASK_RUNNING && !cur_rt);
    int cur_idle = cur_normal && sched_effective_policy(current) == 5;
    int cur_pol = current ? sched_effective_policy(current) : 0;

    /* ---- RT class ---- */
    if (cur_rt) {
        int bestp = -1;
        task_struct_t *best = sched_pick_rt(current, &bestp);
        int curp = sched_effective_rtprio(current);
        if (best && bestp > curp) return best;
        if (best && bestp == curp) {
            if (cur_pol == 1 && !current->sched_yield) return current;
            if (cur_pol == 2 && current->sched_slice_left > 0 &&
                !current->sched_yield) return current;
            return best;
        }
        return current;
    }
    {
        int bestp = -1;
        task_struct_t *best = sched_pick_rt(NULL, &bestp);
        if (best) return best;
    }

    /* ---- Fair class ---- */
    if (cur_rt) return current;   /* RT current with no competing RT */

    int have_nonidle = 0;
    task_struct_t *best = sched_pick_normal(current, &have_nonidle);
    if (cur_normal) {
        if (!best) return current;
        int best_idle = (sched_effective_policy(best) == 5);
        if (cur_idle && !best_idle) return best;
        if (!cur_idle && best_idle) return current;
        if (current->sched_yield) return best;
        if (best->sched_vruntime < current->sched_vruntime) return best;
        if (current->sched_slice_left == 0 &&
            best->sched_vruntime <= current->sched_vruntime) return best;
        return current;
    }
    if (best) return best;

    /* No runnable user task: kernel idle loop. */
    kernel_task.state = TASK_RUNNING;
    return &kernel_task;
}

task_struct_t *pick_next_task(void)
{
    unsigned long flags = spin_lock_irqsave(&sched_lock);
    task_struct_t *task = pick_next_task_locked();
    spin_unlock_irqrestore(&sched_lock, flags);
    return task;
}

static void reap_thread_zombies_locked(list_head_t *dead)
{
    list_head_t *pos, *tmp;
    list_for_each_safe(pos, tmp, &task_list) {
        task_struct_t *t = list_entry(pos, task_struct_t, task_list);
        if (t == current || t->pid == 0)
            continue;
        if (t->state == TASK_ZOMBIE && t->thread_reap &&
            !t->wait_node) {
            list_del(&t->task_list);
            list_add_tail(&t->task_list, dead);
        }
    }
}

/* Destructors run after sched_lock is dropped: closing files/Wait queues/
 * allocator locks must never nest inside the scheduler lock. */
static void free_reaped_tasks(list_head_t *dead)
{
    list_head_t *pos, *tmp;
    list_for_each_safe(pos, tmp, dead) {
        task_struct_t *t = list_entry(pos, task_struct_t, task_list);
        list_del(&t->task_list);
        free_task(t);
    }
}

static void debugreg_load(task_struct_t *t)
{
    uint32_t dr0 = t ? t->debugreg[0] : 0;
    uint32_t dr1 = t ? t->debugreg[1] : 0;
    uint32_t dr2 = t ? t->debugreg[2] : 0;
    uint32_t dr3 = t ? t->debugreg[3] : 0;
    uint32_t dr6 = t ? t->debugreg[6] : 0;
    uint32_t dr7 = t ? t->debugreg[7] : 0;
    arch_load_debugregs(dr0, dr1, dr2, dr3, dr6, dr7);
}

void schedule(void)
{
    list_head_t dead;
    INIT_LIST_HEAD(&dead);

    unsigned long flags = spin_lock_irqsave(&sched_lock);
    reap_thread_zombies_locked(&dead);
    task_struct_t *prev = current;
    task_struct_t *next = pick_next_task_locked();
    if (next == prev) {
        spin_unlock_irqrestore(&sched_lock, flags);
        free_reaped_tasks(&dead);
        return;
    }

    if (prev && prev->pid != 0) rseq_on_preempt(prev);

    /* Update states.  The idle (kernel) task yields the CPU permanently
     * once user tasks exist; pick_next_task_locked's fallback still returns
     * it when nothing else is runnable, so the kernel idles in sti;hlt. */
    if (prev->state == TASK_RUNNING) {
        if (prev->pid == 0 && next->pid != 0) {
            prev->state = TASK_BLOCKED;
        } else {
            prev->state = TASK_READY;
        }
    }
    next->state = TASK_RUNNING;
    next->wait_ticks = 0;
    prev->sched_yield = 0;
    if (next->pid != 0) {
        int np = sched_effective_policy(next);
        if (sched_is_rt(next)) {
            next->sched_slice_left = (np == 2) ? 10u : 0u;
        } else {
            next->sched_slice_left = (np == 3) ? 4u : 2u;
        }
        if (next->sched_vruntime < sched_min_vruntime)
            next->sched_vruntime = sched_min_vruntime;
    }
    if (prev && prev->pid != 0) prev->perf_ctx_switches++;

    current = next;

    /* Update the ring-0 stack used for user->kernel transitions. */
    if (next->pid != 0) {
        set_kernel_stack(next->kernel_stack + KERNEL_STACK_SIZE);
    }
    io_bitmap_load(next);

    /* Get CR3 (physical address of page directory) */
    uint32_t new_cr3;
    if (next->pid == 0) {
        new_cr3 = kernel_pgdir_phys();
    } else {
        new_cr3 = mmu_get_pgd_phys(next);
    }

    tls_switch(next);
    fpu_save_task(prev);
    fpu_restore_task(next);
    debugreg_load(next);

    /* Never call switch_to() while holding sched_lock: the next task does
     * not own this lock and would resume without a matching unlock. */
    spin_unlock_irqrestore(&sched_lock, flags);
    free_reaped_tasks(&dead);
    switch_to(&prev->kernel_esp, next->kernel_esp, new_cr3);
}

/* ============================================================================
 * Initialization
 * ============================================================================ */

void sched_init(void)
{
    /* Initialize kernel task */
    memset(&kernel_task, 0, sizeof(task_struct_t));
    fpu_init_task(&kernel_task);
    
    kernel_task.pid = 0;
    kernel_task.tgid = 0;
    kernel_task.pi_policy = -1;
    kernel_task.policy = 0;
    kernel_task.ppid = 0;
    kernel_task.state = TASK_RUNNING;
    strncpy(kernel_task.name, "kernel", sizeof(kernel_task.name) - 1);
    
    /* Initialize lists */
    INIT_LIST_HEAD(&kernel_task.task_list);
    INIT_LIST_HEAD(&kernel_task.children);
    spin_lock_init(&kernel_task.children_lock, "children", LOCK_CLASS_CHILDREN);
    INIT_LIST_HEAD(&kernel_task.sibling);
    INIT_LIST_HEAD(&kernel_task.sigqueue);
    kernel_task.files = files_struct_alloc();
    kernel_task.fs = fs_struct_alloc();
    kernel_task.sighand = sighand_alloc();
    kernel_task.ns = nsproxy_alloc();
    init_task_mm(&kernel_task);
    init_waitqueue_head(&kernel_task.wait);
    
    kernel_task.files->next_fd = 3;
    kernel_task.fs->cwd[0] = '/';
    kernel_task.fs->cwd[1] = '\0';
    
    /* Default resource limits (memset zeroed them; PID 0 runs kernel-internal
     * fs_open during spawn and must not be rejected by RLIMIT_NOFILE). */
    for (int i = 0; i < RLIM_NLIMITS; i++) {
        kernel_task.rlimit_cur[i] = RLIM_INFINITY;
        kernel_task.rlimit_max[i] = RLIM_INFINITY;
    }
    kernel_task.rlimit_cur[RLIMIT_STACK]  = RLIM_DEFAULT_STACK;
    kernel_task.rlimit_max[RLIMIT_STACK]  = RLIM_DEFAULT_STACK;
    kernel_task.rlimit_cur[RLIMIT_AS]     = RLIM_DEFAULT_AS;
    kernel_task.rlimit_max[RLIMIT_AS]     = RLIM_DEFAULT_AS;
    kernel_task.rlimit_cur[RLIMIT_NOFILE] = RLIM_DEFAULT_NOFILE;
    kernel_task.rlimit_max[RLIMIT_NOFILE] = RLIM_DEFAULT_NOFILE;
    kernel_task.rlimit_cur[RLIMIT_NPROC]  = RLIM_DEFAULT_NPROC;
    kernel_task.rlimit_max[RLIMIT_NPROC]  = RLIM_DEFAULT_NPROC;
    kernel_task.rlimit_cur[RLIMIT_MEMLOCK] = 0;
    kernel_task.rlimit_max[RLIMIT_MEMLOCK] = 0;
    kernel_task.rlimit_cur[RLIMIT_NICE] = 0;
    kernel_task.rlimit_max[RLIMIT_NICE] = 0;
    kernel_task.rlimit_cur[RLIMIT_RTPRIO] = 0;
    kernel_task.rlimit_max[RLIMIT_RTPRIO] = 0;
    
    /* Kernel task doesn't need user memory management */
    /* Its CR3 is already kernel_page_table */
    
    /* Add to task list */
    list_add(&kernel_task.task_list, &task_list);
    
    printk("[SCHED] Scheduler initialized (kernel task PID 0)\n");
}
