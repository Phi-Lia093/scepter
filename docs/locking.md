# Locking and atomic-context rules (SMP/preemption target)

Status: **P2 primitives and first locks plus P3.1 waitqueue/scheduler core
locks are implemented** (see [smp-progress.md](smp-progress.md)); the legacy
IF=0 model and remaining subsystems are converted in P3.2+.  This is the
contract for every lock and critical section.  See
[smp-preempt-audit.md](smp-preempt-audit.md) for the audit and phased rollout.

This file is the contract every new lock and every changed critical section
must satisfy.  If a rule cannot be met, the change needs an explicit exception
review and a note in the owning subsystem's section.

## 1. Vocabulary

* **IRQ context**: running from a hardware interrupt handler, exception/probe
  fixup, NMI or panic path.  Cannot sleep, page-fault, block on I/O, or call
  `schedule()` (except the final panic halt path).
* **Atomic context**: IRQ context, or a region with preemption disabled
  (`preempt_count != 0`, including any spinlock held).  `might_sleep()` must
  warn/BUG in atomic context.
* **Sleepable context**: task context with no spinlock/preempt-disable held;
  may block on a mutex/waitqueue, allocate with reclaim, copy user memory and
  take page faults.
* **Spinlock**: short, non-sleeping mutual exclusion.  Disables preemption;
  `_irqsave` variants disable local interrupts too.  Never held across
  `schedule()`, page faults, `copy_to/from_user`, console output, block/device
  I/O, mutex acquisition or allocation that may reclaim.
* **Mutex**: sleepable owner-tracked lock with a wait queue.  May be held
  across blocking operations, never in IRQ/atomic context.  Owner may be
  preempted; a waiter blocks on the mutex wait queue.
* **Wait queue**: per-object, lock-protected waiter list.  The condition-check
  and waiter registration are atomic with respect to a waker.  Waking does
  not transfer ownership of the waiter's stack: the waiter must remain alive
  until removed, or waiters must be refcounted/heap-allocated.
* **Refcount**: atomic lifetime reference; `refcount_dec_and_test` only;
  never resurrect from zero; lookups that may race with free use
  `refcount_inc_not_zero`/task refs.
* **Per-CPU**: accessed only by its CPU with preemption/IRQ disabled as
  needed, or through a documented handshake/IPI.  Never hold a raw per-CPU
  pointer across sleep/migration.

## 2. Non-negotiable rules

1. A spinlock is never held while sleeping or calling any sleeping API.
   `might_sleep()` catches `preempt_count != 0`/IRQ in debug builds.
2. `spin_lock_irqsave` uses the saved flags for restore; never `sti()` to
   unlock.  Use arch `local_irq_save/restore`; no bare `cli/sti` sequences in
   generic code.
3. `irq_save()` alone is **not** an SMP lock.  Any shared state needs an
   explicit lock; IRQ-shared state uses a spinlock with irqsave.
4. Do not call `schedule()` from a hard IRQ handler.  Mark `need_resched`;
   schedule at IRQ-exit/return-to-user (or explicit safe points) after EOI and
   IRQ bookkeeping.
5. Do not hold a spinlock across a page fault or user copy.  If a copy can
   fault, pin/prepare data under the lock, drop it, then copy; revalidate refs.
6. Never return a raw task/open_file/event/map/mm pointer from a lookup that
   can race with free.  Take a ref (or hold the table lock through use).
7. Remove an object from its lookup table before dropping the last reference.
   Destructors (closing files, freeing pages, releasing VFS objects) run
   outside the table lock.
8. Lock order is global and enforced by lockdep class IDs.  Never acquire a
   lower-numbered (outer) class while holding a higher-numbered (inner) one.
   Allocation/console/log locks are leaves.
9. No allocation with reclaim, filesystem callback, shrinker, printk/console
   or block I/O while holding an allocator/pagecache/block spinlock.  Pin the
   object, record the needed state, release the lock, perform I/O/alloc, then
   reacquire and revalidate.
10. Waiters are not stack nodes woken after return.  Use the waitqueue helper
    protocol (condition lock + `TASK_WAKING` or refcounted waiter) and ensure
    signal/kill wakes the actual wait queue or sets a per-task wake flag.
11. Interrupts must be initialized before any interrupt-shared lock/state is
    used; per-CPU interrupts are set up before APs run user code.
12. Every lock has a name, a lock class, a short comment describing what it
    protects, its context requirements and a note on sleepability.

## 3. Canonical lock order (initial, outer → inner)

This is the starter hierarchy from the audit (§6.8).  Add new locks to the
bottom of the relevant stage, update this table and assign a class ID before
use.  `→` means "may be taken while holding".

| Class | Lock | Protects | Context | Sleep? |
| --- | --- | --- | --- | --- |
| 10 | `files_lock` (per `files_struct`) | fd table list/entries, next_fd, unshare/copy | task; short | no |
| 20 | `open_file->lock` (per file) | offset, flags, record-lock list, private state | task; short | no (I/O outside) |
| 30 | `vfs_mount_lock` | mount table, namespace/hide tables, fs_drivers | task read/write | mutex/rwsem |
| 40 | `inode/FS lock` (per inode/superblock) | inode metadata, directory entries, bitmaps | task; may sleep | mutex |
| 50 | `mm->mmap_lock` (per mm) | VMA topology, brk, mmap/munmap/mprotect, exec/exit pages; readers may fault | task | mutex/rwsem |
| 60 | `mm->ptlock` (per page table) | PTE install/clear/COW, TLB generation | task/IRQ? task only | no (spin, irqsave if needed) |
| 70 | `pagecache_lock` (bucket/LRU) | pc_hash, LRU, entry pins/dirty counters | task; short | no |
| 80 | `buddy_lock` / slab cache lock | allocator free lists/metadata/refcounts | any incl. IRQ | no (irqsave) |
| 90 | `block_cache_lock` | block LRU/cache entries | task; short | no |
| 100 | `device/request lock` (AHCI port, IDE channel, floppy, NIC ring) | device registers/rings/DMA state | IRQ + task; short | no (irqsave if IRQ) |
| 110 | per-object event/IPC/net/socket/futex/key/namespace locks | queues, lists, state, timer fields | task/IRQ as specified per lock | mostly spin; queues may use sleepable mutex when blocking |
| 120 | `printk_lock`/kmsg lock/console lock | log ring, serial/VGA output | any incl. IRQ | no; leaf, bounded |

Additional ordering rules:

* `files_lock → open_file->lock`; final `open_file_put()`/close/destructors run
  after releasing `files_lock`.
* `tasklist_lock/pid_lock → task state/rq lock`; task lookup returns a pinned
  reference.  `rq_lock` is a leaf for wakeup/priority paths; do not take PI or
  signal locks while holding an rq lock unless documented.
* `siglock/condition lock → waitqueue lock → rq lock` for wakeups.
* `mmap_lock → ptlock → pagecache → buddy` for fault/alloc paths; blocking
  I/O/reclaim is done after dropping ptlock/pagecache spinlock (pin first).
* `inode/FS lock → pagecache`: pagecache must not call back into the FS while
  holding its spinlock; pin entries, drop lock, call FS, reacquire/revalidate.
* `block_cache_lock` is not held across writeback/eviction `bwrite()`; pin
  victim, unlock, write, relock; never recursively reacquire the same class
  without a documented recursive/irqsave variant.
* `printk` from error paths: log lock is a leaf; never busy-wait for console
  under another lock; panic/NMI uses a raw/trylock path that cannot spin on a
  lock held by a stopped CPU.
* `PI/futex lock → task pi_lock → rq_lock`; scheduler never takes PI locks
  while holding an rq lock (fix order if a path needs both).
* `pagecache/unknown` cyclic paths are a design smell: restructure to
  pin/drop/revalidate rather than adding lock nesting.

IRQ-safety column: a lock taken in a path that can be interrupted by a handler
using the same lock must use `_irqsave` (or be explicitly irq-disabled).
Document for each lock whether its users are task-only, IRQ-only, or both.

## 4. Required primitives (implemented in P2 where marked)

*Implemented:* `arch/ia32/include/arch/atomic.h`, `include/kernel/spinlock.h`,
`include/kernel/mutex.h`, `include/kernel/wait.h`, `include/kernel/refcount.h`,
`include/kernel/preempt.h`, `include/kernel/percpu.h`, and
`kernel/lockdep.c` (lockdep-lite; `CONFIG_DEBUG_LOCKS=1`).

P3.1 adds: lock-safe legacy wait queues (`wait_queue_head_t.lock`,
`sleep_on`/`wake_up` under `LOCK_CLASS_WAIT=115`), and a single
tasklist/scheduler lock (`sched_lock`, `LOCK_CLASS_SCHED=118`) covering
`task_list`/`next_pid`/`current`/state/pick/reap collection, dropped before
`switch_to()` and before freeing reaped tasks.  `LOCK_CLASS_MUTEX=116` is the
mutex internal wait lock.  Implemented class IDs currently are:
SIGNAL=112, WAIT=115, MUTEX=116, SCHED=118, PRINTK=119, KMSG=120, SLAB=75,
DMA=76, BUDDY=80, HIGHMEM=90, RESOURCE=100.  P3.3 adds a global signal-state
lock (`signal_lock_irqsave`, class 112) for send/pending/sigqueue/signal
syscalls; P3.4 extends it to do_signal pending consumption/action snapshots and
external pending consumers via `signal_take_*`/`signal_raise_pending()`;
RT siginfo allocation/free, user copies, do_exit and schedule happen outside
it.  P3.8 adds a pidns table lock (class 113), publishing root under lock and
protecting create/parent/alloc/dead state, plus ptrace state transitions via
`sched_set_state()`.  P3.7 adds a per-parent children lock (class 6) for `children`/`sibling` list
operations: exit reparent/auto-reap, fork add, ptrace moves, and wait4/waitid
children snapshots (reaping through helpers; destructors outside lock).
P3.6 adds scheduler task-state helpers (`sched_set_state`/`sched_mark_zombie`/
`sched_set_exit_code`), exit-group/exec task-list snapshots with destructors
outside the lock, and resource (100)/DMA (76) irqsave spinlocks.  P3.5
converts the remaining read-mostly task-list walks (cgroup, posix
timers, SysV IPC, futex PI, priority/ioprio/sysinfo/process group, fork
RLIMIT counts, pidns kill-all snapshot) under the tasklist lock; exit/reap
walks and children lists remain for P3.6.  P3.2 uses
`tasklist_lock_irqsave()` /
`tasklist_unlock_irqrestore()` (the same lock as `sched_lock` for now) for raw
task-list readers; timer-tick signal delivery and `sys_kill`/group sends
snapshot target pids under that lock and send signals only after dropping it.
P3.3+ fills the remaining canonical classes and updates this table.

* `arch/ia32/include/arch/atomic.h`: `atomic_t`, `atomic64_t` only when
  needed, `arch_atomic_*`, `cmpxchg`, `xchg`, `fetch_add/sub`,
  `atomic_dec_and_test`, `arch_smp_mb/rmb/wmb`, `barrier()`.  486-safe
  (`xchg`, `lock add`, `lock cmpxchg`); do not use `cmpxchg8b`/SSE without an
  explicit 586/feature guard.
* `spinlock_t` (ticket lock: `next`, `owner`; debug magic/owner CPU/irq
  state), `spin_lock/unlock`, `spin_lock_irqsave/unlock_irqrestore`,
  `spin_trylock`; lockdep class id; `spin_lock_nested` for documented
  same-class nesting.
* `mutex_t` (owner + waitqueue + spinlock), `mutex_init/lock/trylock/unlock`;
  owner handoff; debug owner/recursion.
* `wait_queue_head_t` with embedded spinlock; `wait_queue_entry_t`;
  `wait_event`/`wait_event_interruptible` style helpers (condition under same
  lock); selective wake/wake-one; signal wake integrated with task.
* `refcount_t`: `refcount_set/inc/dec/dec_and_test/inc_not_zero`, saturation
  warning; use for task, mm, files, fs, sighand, nsproxy, open_file, pages,
  pagecache entries, event objects.
* `preempt_count` (per CPU) with `preempt_disable()/enable()`, `in_atomic()`,
  `in_interrupt()`, `might_sleep()`, `cond_resched()`; spin_lock increments;
  IRQ entry increments hardirq; BUG on underflow/might_sleep in atomic.
* Lockdep-lite: per-CPU held-lock stack (class IDs + irq state), check
  order/irq mismatch, optional `CONFIG_DEBUG_LOCKS`, panic_on_warn test mode;
  a boot self-test for atomics/ticket lock.

## 5. Initial lock coverage checklist (owner map)

Use this as the P3 work breakdown; tick a subsystem only when every mutable
entry is covered and a test exists.  The audit's S-IDs are the starting bug
list.

- [ ] Scheduler/task: `task_list`, `next_pid`, `current` transition, rq,
  state/priority/affinity, timers, exit/reap handshake (`on_cpu`, task refs),
  `find_task_by_pid`.
- [ ] Wait queues and signal wake: every `sleep_on`/`wake_up` caller; per-task
  signal pending/blocked; `sighand`; signal queues; `wait4/waitid`;
  `pause/sigsuspend`; ptrace stops; vfork parent.
- [ ] MM: `mm_struct` refs, `mmap_lock`, ptlock, VMA list, page tables, COW,
  fork/exec/exit, hugepage, swap PTEs/bitmap, `mm_task_user_page`, stack
  guard, page-refs, TLB generation/shootdown.
- [ ] Allocators: buddy free lists/meta/refcounts, slab caches, kmap slots,
  DMA bounce, vmalloc; shrinker callbacks outside locks; highmem zero/GFP.
- [ ] Files/VFS: `files_struct` tables, close/dup2/unshare/exec, `open_file`
  refs/offset/locks, file locks, mount table/namespaces, path lookups,
  inode caches/tmpfs/ext2/minix3/FAT/iso9660, pagecache pins/writeback.
- [ ] Block/devices: block admission gate, block LRU/cache, IDE/AHCI/floppy,
  IRQ completion/request ownership, network RX/TX/pools/timers, keyboard/
  mouse/tty/serial/VGA, RTC/CMOS, PCI, ACPI PM/AML/EC (BSP-owned initially).
- [ ] IPC/events: SysV msg/sem/shm + IDs, POSIX MQ, futex wait/PI/robust,
  epoll/eventfd/timerfd/signalfd/perf, inotify/fanotify, AIO, io_uring,
  rseq, memfd, keyrings, BPF/seccomp, namespaces/cgroups.
- [ ] Logging/console: kmsg ring, printk line serialisation, serial/VGA
  output, panic/NMI stop.

## 6. Code-review checklist (every patch touching shared state)

- [ ] What object is shared, which lock protects it, and where is the lock
  taken/released?  Add it to the coverage table.
- [ ] Can this path block (sleep, allocate with reclaim, fault, I/O, console)?
  If yes, no spinlock/preempt-disable/IRQ held.
- [ ] Can this path run in IRQ/NMI/panic?  If yes, no sleep/mutex and lock is
  IRQ-safe or owns the device.
- [ ] Could a waker on another CPU run between condition check and sleep?
  Condition lock and waitqueue registration under same lock; recheck loop.
- [ ] Can an object be freed concurrently after lookup?  Pin/ref it; remove
  from table before last put; free outside lock.
- [ ] Can a remote CPU hold a stale TLB entry after this PTE/VMA change?
  Shootdown/generation path; no free before ack.
- [ ] Is a stack wait node linked anywhere when this function returns?  No:
  remove/ack under waitqueue lock or use heap/ref waiter.
- [ ] Are all per-CPU accesses preempt/IRQ safe; no raw per-CPU pointer across
  a sleep/migration?
- [ ] Are lock order, class and IRQ state consistent with §3; lockdep clean?
- [ ] Is a regression/stress test added (single-CPU preempt first, then SMP)?

Exceptions must be recorded here with the subsystem, reason, and an expiring
plan.  There are currently **no lock exceptions** in this document; adding
locks is P2/P3 work, not a licence to leave new ones out.
