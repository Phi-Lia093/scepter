# Threads and thread UAPI

Scepter has shared-address-space threads for the i386 Linux ABI.  This
chapter documents the ownership model, the implemented syscall surface and the
remaining compatibility limits.  Primary implementation files are
[sched.h](../include/kernel/sched.h), [process.c](../kernel/process.c),
[sched.c](../kernel/sched.c), [futex.c](../kernel/futex.c), and
[signal.c](../kernel/signal.c).

## 1. Task, thread group and shared ownership

Every runnable entity is a `task_struct_t` with:

- `pid` — per-thread Linux TID, and `tgid` — thread-group ID;
- a per-thread kernel stack, TLS descriptors, FPU state, pending/blocked signal
  masks, interval timers, robust-list head, rseq registration and scheduler
  state;
- reference-counted shared objects:
  - `mm_struct_t *mm` — page tables, VMAs, brk/mmap state (CLONE_VM);
  - `files_struct_t *files` — fd-entry list and `next_fd` (CLONE_FILES);
  - `fs_struct_t *fs` — cwd/root/umask (CLONE_FS);
  - `sighand_struct_t *sighand` — signal handlers, masks, flags and restorers
    (CLONE_SIGHAND);
  - `nsproxy_t *ns` — namespace proxy identity (UTS nodename/domainname and
    namespace IDs; see section 5).

`fork()` creates a COW child process with a new `tgid` and copied
files/fs/sighand/mm. `vfork()` shares the parent's mm, blocks the parent until
the child execs or exits, and `do_exec` detaches a fresh mm for the child on
exec so the parent image is preserved. `clone()` with
`CLONE_VM|CLONE_THREAD|CLONE_SIGHAND` creates a shared-VM thread; the i386
argument order is honored (`flags`, `child_stack`, `parent_tidptr`,
`struct user_desc *tls`, `child_tidptr`).  `CLONE_SETTLS`,
`CLONE_PARENT_SETTID`, `CLONE_CHILD_SETTID` and `CLONE_CHILD_CLEARTID` are
implemented.  `CLONE_FILES`, `CLONE_FS`, `CLONE_SIGHAND` choose true sharing;
without those flags the child gets copied state.  `CLONE_NEWNS` forces a
private `fs_struct` for the new task.

The refcount helpers are `files_put_task`, `fs_put_task`,
`sighand_put_task`, `ns_put_task` and `mm_put_task`; the final reference frees
the object.  The scheduler's thread-zombie sweep frees non-leader thread
objects after their kernel stack is no longer in use.

## 2. Exit, join and exec

- `exit(2)` ends only the calling thread.  A non-leader thread zombie is freed
  by the scheduler sweep; the group leader stays visible to its parent's
  `wait4()`.
- `exit_group(2)` and fatal-signal teardown mark every thread in the group as
  zombie; the caller performs resource teardown.
- Thread exit clears `cleartid` while the shared mm is installed, wakes futex
  waiters, and walks the thread's robust list first (section 4).
- Threads are not linked into the parent's `children` list; only the leader is
  visible to `wait`/`wait4`.
- `execve(2)` from a multithreaded process marks every sibling in the `tgid`
  as a zombie and drops its `mm` reference before replacing the old image.  The
  caller becomes/remains leader and the zombie sweep releases sibling tasks.
  `fs` and `sighand` are unshared for the new image; rseq/robust registrations
  and old TLS descriptors are reset.

## 3. Shared files, filesystem state and signal dispositions

- `CLONE_FILES` threads share `files_struct_t`: closing, `dup2`, `fcntl` and
  descriptor flags made in one thread are immediately visible to the others;
  open-file descriptions and offsets remain shared as usual.
- `CLONE_FS` threads share `fs_struct_t`: `chdir`, `chroot`, `fchdir` and
  `umask` from one thread affect every thread sharing the object.
- `CLONE_SIGHAND` threads share `sighand_struct_t`: a later `rt_sigaction`
  changes the handler/flags/restorer seen by all siblings.  Each thread still
  has its own pending/blocked masks and alternate stack.

Thread signal frames are placed on the thread's mmap stack; the main-stack
lower-bound check used by single-threaded signals is relaxed for `pid !=
tgid`.

## 4. Robust lists, futexes and rseq

`set_robust_list(task, head, len)` stores the user list head and
`get_robust_list` returns it.  On thread exit `robust_list_walk` reads
`struct robust_list_head` (`list`, `futex_offset`, `list_op_pending`), walks
the chain until the head address, adds `FUTEX_OWNER_DIED` to each owned futex
word at `entry + futex_offset`, handles `list_op_pending`, and wakes waiters.
The list walk is bounded by a large guard against cyclic user input.

`futex(2)` implements:

- address-aware `FUTEX_WAIT`/`FUTEX_WAIT_BITSET` and
  `FUTEX_WAKE`/`FUTEX_WAKE_BITSET`;
- private/realtime flag bits and relative WAIT timeout;
- `FUTEX_REQUEUE`, `FUTEX_CMP_REQUEUE` and `FUTEX_CMP_REQUEUE_PI` by retargeting
  matching waiter task address records from `uaddr` to `uaddr2` and then
  waking the shared queue (waiters recheck the new word with their original
  expected value);
- `FUTEX_LOCK_PI`, `FUTEX_TRYLOCK_PI`, `FUTEX_UNLOCK_PI` and
  `FUTEX_WAIT_REQUEUE_PI` with owner-TID tracking, `FUTEX_WAITERS`/
  `FUTEX_OWNER_DIED` bits and EDEADLK handling;
- `FUTEX_WAKE_OP` comparison and arithmetic/bit operation on `uaddr2`;
- `futex_waitv(2)` over a 32-bit-layout waiter array with a shared wait queue;
- `FUTEX_OWNER_DIED` marking in the robust walk.

Futex waiters are matched by exact user address and bitset; WAKE/REQUEUE
wake/requeue exact counts and never wake unrelated addresses. Relative WAIT
and absolute WAIT_BITSET/WAIT_REQUEUE_PI timeouts are honored. PI locks maintain
per-address PI state, transfer ownership on unlock, reject self-deadlock
cycles (EDEADLK), boost the owner's effective scheduling priority from its
highest-priority waiter (transitively) and hand the lock to the top waiter.
WAIT_REQUEUE_PI/CMP_REQUEUE_PI provide proxy acquisition of the target PI
mutex. `futex_waitv` uses the 24-byte i386 waiter array and 64-bit absolute
timeout, returns the woken index and EAGAIN on initial value mismatch.
`set_robust_list` requires length 12; exit walks the masked list (limit 2048),
marks owner-died futexes, wakes waiters, handles pending entries and PI death,
and is also run for every sibling during group exit/exec teardown.

`rseq(2)` (386) validates a 32-byte-aligned area, maintains
`cpu_id_start = cpu_id = 0` (single CPU), stores the signature and supports
canonical RSEQ_FLAG_UNREGISTER (as well as the legacy NULL unregister). On
preemption or signal delivery the kernel reads `rseq_cs`, validates it, clears
the user field and redirects EIP to `abort_ip` when the saved IP is inside the
`[start_ip, start_ip + post_commit_offset)` critical section; signal delivery
saves the abort IP so the abort handler runs after the signal handler returns.

## 5. Namespaces and clone3

`nsproxy_t` is a reference-counted per-task namespace proxy holding UTS,
mount, IPC, PID, network, user and cgroup namespace state.  `unshare`/`clone`
flags for all seven namespace types create or join the corresponding
namespace objects: UTS hostname, mount visibility/bind mounts, IPC objects,
PID translation, basic network loopback/socket isolation, user UID/GID maps and
cgroup views are implemented.  `/proc/self/ns/*` and `/proc/<pid>/ns/*`
handles are available, and `setns` joins all namespace types.  Remaining
isolation gaps (mount propagation, per-netns external networking, full user
map/capability scoping, cgroup controllers) are listed in
[linux-cap.md](linux-cap.md) and [syscall-plan.md](syscall-plan.md).

`clone3(2)` (435) accepts the 11-u64 `struct clone_args` layout (sizes above
88 return E2BIG), validates unknown flags and rejects CSIGNAL bits in flags,
supports `stack`/`stack_size`, TLS, parent/child tid, CLONE_PARENT,
CLONE_CLEAR_SIGHAND and the namespace flags. `set_tid`/`set_tid_size` select
TIDs innermost→outermost (root namespace and a new PID namespace with
requested PID 1 are supported; collisions return EEXIST, unprivileged use
EPERM). `CLONE_PIDFD` installs an O_CLOEXEC pidfd reported to userspace and
usable with `waitid(P_PIDFD)`; `CLONE_INTO_CGROUP` joins the cgroup directory
fd passed in `cgroup`; `exit_signal` is stored separately (0 = no signal and
auto-reaped; custom signals are delivered and clone children are waited with
`__WALL`/`__WCLONE`). Without CLONE_THREAD clone3 uses the shared/COW fork
path as selected by CLONE_VM/CLONE_VFORK.

## 6. Signals and thread groups

- `tkill(tid, sig)` targets the exact TID and `tgkill(tgid, tid, sig)` checks
  the group ID.
- `kill(pid, sig)` validates the process ID and fans the signal out to every
  non-zombie thread in the `tgid`.
- `rt_tgsigqueueinfo(tgid, tid, sig, info)` validates the target and
  user-siginfo pointer and queues the signal with its siginfo payload on the
  target thread.
- `getpid()` returns `tgid`; `gettid()` returns `pid`.  `kill(0,...)` and
  process-group kill iterate all tasks as before.
- `rt_sigqueueinfo`178, queued real-time siginfo delivery and signalfd
  siginfo/filter handling (including the Linux signalfd4 argument order) are
  implemented; the per-real-UID SIGQUEUE_MAX/RLIMIT_SIGPENDING limit is
  enforced.  Pending signals are delivered on syscall, exception and IRQ
  return to user mode, including pure user-mode loops.

## 7. Syscall summary

Effective thread-related calls: `exit`1/`exit_group`252, `clone`120,
`clone3`435, `unshare`310, `gettid`224, `getpid`20/`getppid`64, `tkill`238,
`tgkill`270, `rt_tgsigqueueinfo`335, `futex`240 (WAIT/WAKE/REQUEUE/PI/WAKE_OP),
`futex_waitv`449, `sched_setaffinity`241/`sched_getaffinity`242,
`set_tid_address`258, `set_robust_list`311/`get_robust_list`312, `rseq`386.
`set_robust_list` requires length 12; affinity remains a single-CPU CPU-0 mask
(SMP/NUMA intentionally out of scope). SCHED_FIFO/RR priority runqueues and
SCHED_OTHER/BATCH weighted-fair vruntime (nice × cgroup cpu.shares) run on the
single CPU; ioprio is honored by the block-layer admission scheduler.

## 8. Validation

Two temporary dynamically linked musl programs (not shipped in the final
image) were run in QEMU with the normal userland:

- `threadtest` reported `THREAD RESULT OK`: two pthread workers with distinct
  `gettid()` values, shared mutex/counter `counter=400`, futex WAIT/WAKE,
  `pthread_join` return values 42/43, and `pthread_kill(SIGUSR1)` delivered on
  the worker's mmap stack.
- `advtest` reported `ADV RESULT OK` and covered:
  - CLONE_FILES shared close, CLONE_FS shared `chdir`/`umask`, and
    CLONE_SIGHAND handler replacement from another thread;
  - `rt_tgsigqueueinfo` targeting one TID;
  - `kill(getpid(), SIGUSR2)` fanout (`fanout_seen == 2`);
  - robust-list exit walk setting `FUTEX_OWNER_DIED`;
  - `FUTEX_LOCK_PI`/`FUTEX_UNLOCK_PI`, `futex_waitv`, `FUTEX_CMP_REQUEUE`;
  - `rseq(386)` register/unregister;
  - clone3 CLONE_THREAD creation with a prepared return stack;
  - `unshare(CLONE_NEWUTS)` hostname isolation and `CLONE_NEWNET` creation;
  - `execve` from a forked multithreaded child killing its busy sibling and
    executing `/bin/echo` successfully.

The normal regression suite (admin_test, captest, userns_test, permtest,
sigtime_test, ptrace_test, cgroup_test, pidns_test) plus the new `proc_test`
(scheduling/vfork/scripts/a.out/process_vm), `sync_test` (futex/requeue/PI/
waitv/robust/rseq) and `clone_test` (clone3 set_tid/pidfd/cgroup/exit_signal/
wait) programs pass in QEMU. Namespace isolation beyond the implemented
features remains documented in [linux-cap.md](linux-cap.md); affinity stays
CPU-0 because SMP/NUMA is intentionally out of scope.
