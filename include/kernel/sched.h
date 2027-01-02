#ifndef SCHED_H
#define SCHED_H

#include <stdint.h>
#include <stdbool.h>
#include "lib/list.h"
#include "kernel/spinlock.h"
#include "kernel/lockdep.h"
#include "fs/fs.h"
#include "kernel/signal.h"
#include "linux/signal.h"
#include "abi.h"

/* Linux i386 gives each thread three GDT TLS slots. */
#define TLS_MAX_ENTRIES 3
typedef struct tls_entry {
    uint32_t base;
    uint32_t limit;
    uint32_t access;
    uint32_t gran;
    bool     valid;
} tls_entry_t;

typedef struct sigqueue_node {
    list_head_t node;
    struct linux_siginfo info;
} sigqueue_node_t;

/* =========================================================================
 * Process States
 * ========================================================================= */

typedef enum {
    TASK_RUNNING = 0,  /* currently executing */
    TASK_READY,        /* runnable, waiting for CPU */
    TASK_BLOCKED,      /* waiting for an event */
    TASK_ZOMBIE,       /* exited, waiting to be reaped */
    TASK_STOPPED,      /* stopped by SIGSTOP/SIGTSTP/etc. (SIGCONT resumes) */
} task_state_t;

/* =========================================================================
 * Wait Queue Head (forward declaration of the waiter type is below)
 * ========================================================================= */

/* A wait queue head – a lock-protected list of wait_queue_t nodes.
 * Defined before task_struct so tasks can embed one.  Waiters are stack
 * nodes only while linked; wake_up() removes and clears them before return. */
typedef struct {
    spinlock_t lock;
    list_head_t task_list;
} wait_queue_head_t;

static inline void waitqueue_head_init(wait_queue_head_t *wq)
{
    spin_lock_init(&wq->lock, "waitqueue", LOCK_CLASS_WAIT);
    INIT_LIST_HEAD(&wq->task_list);
}

#define init_waitqueue_head(wq) waitqueue_head_init(wq)

/* =========================================================================
 * Memory Management Structure (Per-Process)
 * ========================================================================= */

typedef struct mm_struct {
    /* i386 MMU state: page directory + software page-table pointers. */
    mmu_state_t mmu;

    /* Memory regions (legacy, for compatibility) */
    uintptr_t code_start;       /* Code segment start (e.g., 0x08000000) */
    uintptr_t code_end;         /* Code segment end */
    uintptr_t brk_start;        /* Heap start */
    uintptr_t brk_end;          /* Current heap end (for sbrk/brk) */
    uintptr_t stack_start;      /* User stack bottom */
    uintptr_t stack_end;        /* User stack top (e.g., 0xC0000000) */
    
    /* VMA management */
    list_head_t vma_list;      /* List of all VMAs */
    uintptr_t mmap_base;        /* Start of mmap region (0x40000000) */
    uintptr_t mmap_end;         /* End of mmap region (0xBF000000) */
    uint32_t mlock_future;      /* MCL_FUTURE: new mappings are VM_LOCKED */
    uint64_t total_vm;          /* total mapped bytes (RLIMIT_AS accounting) */
    uint64_t locked_vm;         /* bytes charged to RLIMIT_MEMLOCK */
    uint32_t refcount;          /* shared by CLONE_VM threads */
} mm_struct_t;

/* =========================================================================
 * Resource limits (Linux RLIMIT_* numbers, 32-bit)
 * ========================================================================= */

#define RLIMIT_CPU      0
#define RLIMIT_FSIZE    1
#define RLIMIT_DATA     2
#define RLIMIT_STACK    3
#define RLIMIT_CORE     4
#define RLIMIT_RSS      5
#define RLIMIT_NPROC    6
#define RLIMIT_NOFILE   7
#define RLIMIT_SIGPENDING 11
#define RLIMIT_MSGQUEUE 12
#define RLIMIT_NICE 13
#define RLIMIT_RTPRIO 14
#define RLIMIT_RTTIME 15
#define RLIMIT_MEMLOCK  8
#define RLIMIT_AS       9
#define RLIMIT_LOCKS   10
#define RLIM_NLIMITS   16

#define RLIM_INFINITY  0xFFFFFFFFU

/* Default limits applied to every task. */
#define RLIM_DEFAULT_STACK   0x00100000U   /* 1 MB user stack    */
#define RLIM_DEFAULT_AS      0x40000000U   /* 1 GB address space */
#define RLIM_DEFAULT_NOFILE  1024
#define RLIM_DEFAULT_NPROC   64

typedef struct uts_namespace {
    uint32_t refcount;
    uint32_t id;
    uint32_t user_ns;          /* owning user namespace */
    char     nodename[65];
    char     domainname[65];
} uts_namespace_t;

typedef struct nsproxy {
    uint32_t refcount;
    uint32_t id;
    uts_namespace_t *uts;
    uint32_t ipc_ns;
    uint32_t mnt_ns;
    uint32_t pid_ns;
    uint32_t net_ns;
    uint32_t user_ns;
    uint32_t cgroup_ns;
} nsproxy_t;

typedef struct sighand_struct {
    uint32_t handlers[NSIG];
    uint64_t hmask[NSIG];
    uint32_t hflags[NSIG];
    uint32_t restorer[NSIG];
    uint32_t refcount;
} sighand_struct_t;

typedef struct fs_struct {
    char        cwd[MAX_PATH_LEN];
    char        root[MAX_PATH_LEN];
    uint32_t    umask;
    uint32_t    refcount;
} fs_struct_t;

typedef struct files_struct {
    list_head_t list;        /* fd_entry_t list (head node) */
    int         next_fd;
    uint32_t    refcount;
} files_struct_t;

/* =========================================================================
 * Task Structure
 * ========================================================================= */

typedef struct sem_undo_entry {
    int used;
    int semid;
    int16_t adj[16];
} sem_undo_entry_t;

typedef struct task_struct {
    /* ---- Process Identity ---- */
    uint32_t      pid;           /* Linux TID (per-thread)          */
    uint32_t      tgid;          /* thread-group ID (process PID)   */
    uint32_t      ppid;
    uint32_t      cgroup_id;     /* cgroup node membership                */
    uint32_t      cg_mem_pages;  /* pages charged to cgroup memory limit  */
    char          path_scratch[8][256]; /* bind-mount resolved relative paths */
    uint8_t       path_scratch_slot;
    uint32_t      pid_ns;        /* own PID namespace id                  */
    uint8_t       pid_ns_depth;
    uint32_t      pid_ns_ids[8]; /* own .. root PID namespace ids          */
    uint32_t      pid_nrs[8];    /* tid in each namespace                 */
    uint32_t      tgid_nrs[8];   /* tgid in each namespace                */
    uint32_t      pgid;          /* process group id (0 = none yet)  */
    uint32_t      sid;           /* session id (0 = none yet)        */
    uint32_t      uid;           /* real user id                     */
    uint32_t      euid;          /* effective user id                */
    uint32_t      suid;          /* saved user id                    */
    uint32_t      gid;           /* real group id                    */
    uint32_t      egid;          /* effective group id               */
    uint32_t      sgid;          /* saved group id                   */
    uint32_t      fsuid;         /* filesystem user id               */
    uint32_t      fsgid;         /* filesystem group id              */
    uint32_t      ngroups;       /* number of supplementary groups   */
    uint32_t      groups[16];    /* supplementary group list         */
    uint32_t      personality;   /* execution domain (PER_LINUX=0)   */
    uint8_t       no_new_privs;  /* PR_SET_NO_NEW_PRIVS: no setuid on exec */
    uint8_t       dumpable;      /* PR_SET_DUMPABLE (informational)  */
    uint8_t       child_subreaper; /* PR_SET_CHILD_SUBREAPER          */
    uint8_t       caps_set;        /* capset has explicitly set caps  */
    uint32_t      cap_eff[2];      /* effective capability set         */
    uint32_t      cap_prm[2];      /* permitted capability set         */
    uint32_t      cap_inh[2];      /* inheritable capability set       */
    int           pdeathsig;     /* PR_SET_PDEATHSIG signal number   */
    uint8_t       iopl_level;    /* I/O privilege level 0..3         */
    uint8_t      *io_bitmap;     /* 8193-byte ioperm bitmap (0=allow) */
    void         *seccomp_filters; /* stacked seccomp cBPF filters    */
    uint8_t       seccomp_mode;    /* 0 off, 1 strict, 2 filter       */
    uint8_t       seccomp_filter_count;
    uint32_t      rlimit_cur[RLIM_NLIMITS];   /* soft limits         */
    uint32_t      rlimit_max[RLIM_NLIMITS];   /* hard limits         */
    uintptr_t cleartid;      /* set_tid_address pointer (0=none) */
    tls_entry_t   tls[TLS_MAX_ENTRIES]; /* i386 GDT TLS slots 6-8 */
    char          name[32];
    int           priority;        /* nice value; lower = higher priority */
    int           policy;          /* SCHED_* policy */
    int           rt_priority;     /* real-time priority 1..99 */
    int           ioprio;          /* I/O priority class/level */
    uint64_t      sched_vruntime;  /* CFS-style weighted virtual runtime */
    uint32_t      sched_slice_left;/* remaining ticks in current timeslice */
    uint8_t       sched_yield;     /* caller explicitly yielded */
    int           pi_policy;       /* PI-boosted effective policy (-1 = none) */
    int           pi_rtprio;       /* PI-boosted RT priority */
    int           pi_nice;         /* PI-boosted nice value */
    uint32_t      wait_ticks;      /* ticks spent READY but not running */
    uint64_t      child_uticks;    /* reaped children user CPU ticks */
    uint64_t      child_sticks;    /* reaped children system CPU ticks */
    uint64_t      perf_pf_minor;   /* soft page faults for perf SW events */
    uint64_t      perf_pf_major;
    uint64_t      perf_ctx_switches;
    task_state_t  state;
    
    /* ---- Scheduler Links ---- */
    list_head_t   task_list;     /* Node in global task list */
    list_head_t   children;      /* Head of children list */
    spinlock_t    children_lock; /* Protects children/sibling links */
    list_head_t   sibling;       /* Node in parent's children list */
    wait_queue_head_t wait;      /* Wait queue (for wait()/blocking) */
    void         *wait_node;     /* stack wait_queue_t while blocked */
    
    /* ---- CPU Context (saved on context switch) ---- */
    uintptr_t kernel_esp;    /* Kernel stack pointer */
    uintptr_t esp;           /* User stack pointer */
    uintptr_t eip;           /* Instruction pointer */
    uintptr_t eflags;        /* Flags register */
    uintptr_t eax, ebx, ecx, edx;
    uintptr_t esi, edi, ebp;

    /* x87/FXSR state.  512 bytes is the FXSAVE area; the older FNSAVE area
     * uses the first 108 bytes.  FXSAVE/FXRSTOR require 16-byte alignment. */
    uint8_t fpu_state[512] __attribute__((aligned(16)));
    
    /* ---- Memory Management (EMBEDDED!) ---- */
    mm_struct_t  *mm;            /* Shared page tables + regions (CLONE_VM) */
    uintptr_t kernel_stack;  /* Kernel stack base (direct-mapped) */
    uintptr_t kernel_stack_guard; /* Unmapped page just below kernel_stack */
    
    /* ---- File System ---- */
    files_struct_t *files;      /* shared by CLONE_FILES threads */
    fs_struct_t    *fs;         /* cwd/root/umask shared by CLONE_FS */
    
    /* ---- Exit Status ---- */
    int           exit_code;
    uint32_t      exit_signal;      /* signal sent to parent on leader exit; 0=auto-reap */
    int           thread_reap;      /* zombie ready for scheduler cleanup */
    struct task_struct *vfork_parent; /* for CLONE_VFORK child */
    uint8_t       vfork_done;       /* parent wait flag for CLONE_VFORK */
    uint64_t      rseq_abort_ip;    /* deferred rseq abort IP */
    uint8_t       rseq_preempted;   /* task was preempted while registered */
    uintptr_t     robust_list;      /* set_robust_list() head */
    size_t        robust_len;
    uintptr_t     rseq_ptr;         /* registered rseq area (0 = none) */
    uint32_t      rseq_len;
    uint32_t      rseq_sig;
    uintptr_t     futex_wait_addr;  /* current futex address while blocked */
    uintptr_t     pi_wait_addr;     /* PI futex lock currently blocked on */

    /* ---- Signals ---- */
    uint64_t      pending;            /* pending signal mask (bit i = signal i) */
    uint64_t      blocked;            /* blocked signal mask                    */
    list_head_t   sigqueue;           /* queued siginfo for pending signals      */
    sem_undo_entry_t sem_undo[8];     /* SysV SEM_UNDO adjustments                */
    int           sem_wait_id;        /* set while blocked in semop()             */
    int           sem_wait_num;
    uint8_t       sem_wait_zero;      /* waiting for semval == 0 (GETZCNT)        */
    sighand_struct_t *sighand;   /* shared signal dispositions (CLONE_SIGHAND) */
    nsproxy_t      *ns;         /* UTS/IPC/net/pid namespace identity */
    uint32_t      altstack_sp;        /* sigaltstack base (0 = disabled)        */
    uint32_t      altstack_size;      /* sigaltstack size                       */
    uint64_t      sigsuspend_saved_mask; /* mask to restore after sigsuspend    */
    int           sigsuspend_active;  /* a sigsuspend is waiting for delivery   */

    /* Last syscall, for SA_RESTART.  syscall_eip is the return address after
     * the 2-byte int 0x80 instruction. */
    uint32_t      syscall_nr;
    uint32_t      syscall_eip;
    int           syscall_active;

    /* ---- Stop / Continue (job control) ---- */
    uint32_t      stop_sig;        /* signal that stopped us (0 = running)    */
    int           stop_reported;   /* wait4(WUNTRACED) already reported stop  */
    int           continued;       /* SIGCONT delivered while stopped         */

    /* ---- ptrace state ---- */
    uint32_t      ptracer_pid;         /* tracer task PID                       */
    uint32_t      ptrace_orig_eax;     /* orig_eax reported to tracer          */
    uint32_t      ptrace_options;      /* PTRACE_O_* options                    */
    uint32_t      ptrace_eventmsg;     /* PTRACE_GETEVENTMSG value              */
    uint32_t      ptrace_stop_sig;     /* signal/event status of current stop   */
    uint32_t      ptrace_resume_sig;   /* signal supplied by tracer on resume   */
    uint32_t      ptrace_stop_kind;    /* PTRACE_STOP_* kind                    */
    uint32_t      ptrace_saved_ppid;   /* original parent restored on detach    */
    uint8_t       ptrace_traced;       /* is being traced                       */
    uint8_t       ptrace_stopped;      /* currently in a ptrace stop            */
    uint8_t       ptrace_syscall_trace;/* PTRACE_SYSCALL mode active            */
    uint8_t       ptrace_syscall_phase;/* 0 entry, 1 exit                       */
    registers_t  *ptrace_regs;         /* stopped task's user register frame    */
    uint8_t       ptrace_siginfo[128]; /* last stop siginfo for GETSIGINFO      */
    uint8_t       ptrace_sysemu;       /* PTRACE_SYSEMU skip-syscall mode       */
    uint8_t       ptrace_singleblock;  /* PTRACE_SINGLEBLOCK stepping state     */
    uint32_t      ptrace_prev_eip;     /* previous user EIP for branch detect    */
    uint32_t      debugreg[8];         /* i386 DR0-DR7 (u_debugreg area)        */

    /* ---- Interval timers ---- */
    /* ITIMER_REAL    -> SIGALRM   (real elapsed time, all ticks)      */
    uint32_t      itimer_remaining; /* ticks until SIGALRM (0 = off)    */
    uint32_t      itimer_interval;  /* reload value in ticks (0 = oneshot) */
    /* ITIMER_VIRTUAL -> SIGVTALRM (CPU time in user mode)             */
    uint32_t      vtimer_remaining;
    uint32_t      vtimer_interval;
    /* ITIMER_PROF    -> SIGPROF   (CPU time, user + system)           */
    uint32_t      ptimer_remaining;
    uint32_t      ptimer_interval;

    /* ---- CPU time accounting (times()/clock_gettime) ---- */
    uint32_t      uticks;          /* ticks in user mode                     */
    uint32_t      sticks;          /* ticks in kernel mode                   */
} task_struct_t;

/* Capability numbers and coarse capability check.  A task with no explicit
 * capset has the traditional root capability set when euid==0. */
#define CAP_CHOWN 0
#define CAP_DAC_OVERRIDE 1
#define CAP_DAC_READ_SEARCH 2
#define CAP_FOWNER 3
#define CAP_FSETID 4
#define CAP_KILL 5
#define CAP_SETGID 6
#define CAP_SETUID 7
#define CAP_SETPCAP 8
#define CAP_NET_BIND_SERVICE 10
#define CAP_NET_ADMIN 12
#define CAP_NET_RAW 13
#define CAP_IPC_LOCK 14
#define CAP_IPC_OWNER 15
#define CAP_SYS_MODULE 16
#define CAP_SYS_RAWIO 17
#define CAP_SYS_CHROOT 18
#define CAP_SYS_PTRACE 19
#define CAP_SYS_PACCT 20
#define CAP_SYS_ADMIN 21
#define CAP_SYS_BOOT 22
#define CAP_SYS_NICE 23
#define CAP_SYS_RESOURCE 24
#define CAP_SYS_TIME 25
#define CAP_SYS_TTY_CONFIG 26
#define CAP_SYSLOG 34
#define CAP_MKNOD 27

static inline int task_capable(task_struct_t *t, int cap)
{
    if (!t) return 0;
    if (!t->caps_set) return t->euid == 0;
    if (cap < 0 || cap > 63) return 0;
    return (int)((t->cap_eff[cap / 32] >> (cap % 32)) & 1u);
}

/* Broad administrative privilege used by legacy euid==0 checks. */
static inline int task_priv(task_struct_t *t)
{
    if (!t) return 0;
    if (!t->caps_set) return t->euid == 0;
    return task_capable(t, CAP_SYS_ADMIN);
}

/* =========================================================================
 * Current Task
 * ========================================================================= */

extern task_struct_t *current;

/* =========================================================================
 * Scheduler Functions
 * ========================================================================= */

/**
 * Initialize the scheduler subsystem
 * Creates the kernel task (PID 0) and sets current to point at it
 */
void sched_init(void);

/**
 * Pick next task to run (round-robin)
 */
task_struct_t *pick_next_task(void);

/**
 * Perform context switch
 */
void schedule(void);

/**
 * Add task to scheduler
 */
void add_task(task_struct_t *task);

/**
 * Remove task from scheduler
 */
void remove_task(task_struct_t *task);

/**
 * Accessor for the global task list head (used by signal.c to iterate).
 */
list_head_t *task_list_head(void);
void timer_tick(int in_user);

/* Effective scheduling attributes (PI boosts overlay the base policy). */
int sched_effective_policy(task_struct_t *t);
int sched_effective_rtprio(task_struct_t *t);
int sched_effective_nice(task_struct_t *t);
void sched_pi_set_boost(task_struct_t *t, int policy, int rtprio, int nice);
void sched_pi_clear_boost(task_struct_t *t);
void sched_tick(void);
void sched_reserve_pid(uint32_t pid);

/**
 * Allocate a new task structure
 */
task_struct_t *alloc_task(void);

/**
 * Free a task structure
 */
void free_task(task_struct_t *task);
void mm_get_task(task_struct_t *task);
files_struct_t *files_struct_alloc(void);
void files_struct_get(files_struct_t *fs);
void files_put_task(task_struct_t *task);
void files_unshare_task(task_struct_t *task);
fs_struct_t *fs_struct_alloc(void);
void fs_struct_get(fs_struct_t *fs);
void fs_put_task(task_struct_t *task);
sighand_struct_t *sighand_alloc(void);
void sighand_put_task(task_struct_t *task);
nsproxy_t *nsproxy_alloc(void);
void nsproxy_get(nsproxy_t *ns);
void ns_put_task(task_struct_t *task);
void ns_unshare_task(task_struct_t *task, uint32_t flags);
void nsproxy_unshare_current(void);
void nsproxy_set_uts(task_struct_t *task, uts_namespace_t *u);
void sighand_unshare_task(task_struct_t *task);
void fs_unshare_task(task_struct_t *task);
void mm_put_task(task_struct_t *task);

/**
 * Initialize memory management for a task
 * Sets up page directory with kernel mappings
 */
void init_task_mm(task_struct_t *task);

/**
 * Find a task in the global task list by PID
 * @param pid PID to search for
 * @return Pointer to task, or NULL if not found
 */
task_struct_t *find_task_by_pid(uint32_t pid);

/* =========================================================================
 * Wait Queues
 *
 * Simple wait-queue used by blocking operations:
 *   - wait() sleeps on the parent's wait queue, woken by sys_exit
 *   - blocking tty reads sleep on the keyboard device's wait queue
 *   - nanosleep() sleeps on the PIT timer wait queue
 *
 * All blocking happens inside the int 0x80 syscall handler which runs with
 * interrupts disabled (IF=0), so the add→block→schedule sequence in
 * sleep_on() is atomic w.r.t. IRQ-driven wakeups (no missed wakeups).
 * ========================================================================= */

/* One waiter. Embedded on the sleeping task's kernel stack, so it stays
 * valid for the whole sleep. */
typedef struct wait_queue {
    task_struct_t *task;   /* sleeping task                        */
    list_head_t    node;   /* list node in wait_queue_head_t       */
    int            active; /* 1 while linked; wake_up() clears it  */
} wait_queue_t;

/**
 * Block the current task on a wait queue until wake_up().
 * After resuming, the caller MUST re-check its condition (wake-ups are
 * level-triggered: every waiter on the queue is woken).
 * Must be called with interrupts disabled (true for all syscall handlers).
 */
void sleep_on(wait_queue_head_t *wq);

/**
 * Wake all tasks sleeping on a wait queue and clear it.
 * Safe to call from interrupt context (IRQ handlers run with IF=0).
 */
void wake_up(wait_queue_head_t *wq);

/* P3.1 scheduler hooks used by the lock-safe waitqueue protocol. */
void sched_wake_task(task_struct_t *task);
void sched_block_current(void);
void sched_set_state(task_struct_t *task, task_state_t state);
void sched_mark_zombie(task_struct_t *task, int thread_reap);
void sched_set_exit_code(task_struct_t *task, int exit_code);

/* P3.7: parent->children list operations (class CHILDREN=6). */
void task_children_add(task_struct_t *parent, task_struct_t *child);
void task_children_del(task_struct_t *parent, task_struct_t *child);

/* P3.2 raw task-list walk helpers (same lock as sched_lock for now; do not
 * call lookup/send/schedule helpers while holding it). */
unsigned long tasklist_lock_irqsave(void);
void tasklist_unlock_irqrestore(unsigned long flags);

/* =========================================================================
 * Context Switching (implemented in context.s)
 * ========================================================================= */

/**
 * Low-level context switch
 * @param old_esp Pointer to save old ESP
 * @param new_esp New ESP to load
 * @param new_cr3 New CR3 (page directory physical address)
 */
void switch_to(uintptr_t *old_esp, uintptr_t new_esp, uintptr_t new_cr3);

#endif /* SCHED_H */
