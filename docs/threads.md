# Threads and thread UAPI

Scepter now has real shared-address-space threads for the i386 Linux ABI.
This chapter documents the implemented model, the syscall surface, and the
remaining compatibility gaps.  The primary implementation files are
[kernel/sched.h](../include/kernel/sched.h),
[kernel/process.c](../kernel/process.c),
[kernel/sched.c](../kernel/sched.c),
[kernel/futex.c](../kernel/futex.c), and
[kernel/signal.c](../kernel/signal.c).

## 1. Task, thread group and address space

Every runnable entity is still a `task_struct_t`, but it now has:

- `pid` — per-thread Linux TID;
- `tgid` — thread-group ID (the process PID); `getpid(2)` returns `tgid`,
  while `gettid(2)` returns `pid`;
- `mm` — a pointer to a reference-counted `mm_struct_t`.  Normal processes own
  one `mm`; CLONE_VM threads all point at the group leader's `mm`.  The last
  reference frees VMAs, user pages, page tables and the `mm_struct`;
- per-thread kernel stack, TLS descriptors, FPU state, pending and blocked
  signal masks, interval timers and scheduler state.

`fork()`/`vfork()` still create COW child processes with their own `mm` and a
new `tgid`.  `clone()` with `CLONE_VM|CLONE_THREAD|CLONE_SIGHAND` creates a
shared-VM thread.  The i386 clone argument order is honored:
`flags`, `child_stack`, `parent_tidptr`, `struct user_desc *tls`,
`child_tidptr`.  `CLONE_SETTLS` installs the supplied GDT TLS descriptor in
the child; `CLONE_PARENT_SETTID` and `CLONE_CHILD_SETTID` write the child tid
to user memory; `CLONE_CHILD_CLEARTID` records the pointer that is zeroed and
futex-woken when the thread exits.

The i386 `push` sequence used by musl's `__clone` builds a `struct user_desc`
on the parent's stack and passes its address as the fourth clone argument;
the kernel copies it and creates the child TLS slot exactly as
`set_thread_area()` would.

## 2. Exit and join model

- `exit(2)` terminates only the calling thread.  Non-leader thread zombies are
  removed by the scheduler's thread-zombie sweep, which drops their `mm`
  reference and frees their task/kernel stack.  The group leader remains a
  zombie for its parent's `wait4()`.
- `exit_group(2)` and fatal-signal/exception teardown mark all threads in the
  `tgid` as zombies; the calling thread performs the normal resource teardown.
- Thread exit clears `cleartid` while the shared address space is still
  installed and wakes futex waiters.  This is what makes musl `pthread_join`
  return.
- A thread is not linked into its parent's `children` list.  Only the process
  leader is visible to `wait`/`wait4`.

## 3. Futex, robust lists and affinity

`futex(2)` implements:

- `FUTEX_WAIT` and `FUTEX_WAIT_BITSET` with the private/realtime flag bits;
- `FUTEX_WAKE` and `FUTEX_WAKE_BITSET`;
- relative `FUTEX_WAIT` timeouts (converted to kernel ticks), `-EAGAIN` on
  value mismatch, `-EINTR` on a pending signal and `-ETIMEDOUT` expiry.

Waiters sleep on a single kernel futex wait queue and recheck the user word
after every wake.  This covers musl pthread mutexes, condition variables and
join/wake operations, but is not Linux's per-address hash-bucket design.
PI futexes, `FUTEX_REQUEUE`, `FUTEX_WAKE_OP`, `FUTEX_WAITV` and robust-list
kernel walking are not implemented.

`set_tid_address` stores the clear-tid pointer.  `set_robust_list` and
`get_robust_list` store and return a per-thread head/length (no kernel list
walk).  `sched_setaffinity` accepts a nonzero mask and `sched_getaffinity`
reports CPU 0; the scheduler is single-CPU and does not use the mask.

## 4. Signals and thread groups

Each thread has its own `pending` and `blocked` masks; handlers, flags and
restorer are copied from the parent at clone.  `tkill(tid, sig)` targets the
exact tid and `tgkill(tgid, tid, sig)` additionally validates the group ID.
A delivered signal uses the thread's mmap stack as its signal frame; the old
main-stack lower-bound check is relaxed for `pid != tgid` because musl thread
stacks live in the mmap region rather than just below `USER_STACK_TOP`.

`kill(2)` still targets the group leader for a positive PID rather than
choosing an arbitrary unblocked thread; full process-wide signal fanout,
`rt_sigqueueinfo`/`rt_tgsigqueueinfo` and signalfd remain unimplemented.
`sigaction` handler changes are per-thread copied state (CLONE_SIGHAND does
not broadcast changes to sibling threads), and CLONE_FILES/CLONE_FS are
accepted but currently copy fd/cwd tables.  These are the main compatibility
limits outside basic pthread create/join/mutex/signal use.

## 5. Syscall summary

Newly/effectively supported thread-related i386 calls:

| Nr | Call | Notes |
| --- | --- | --- |
| 1 / 252 | `exit` / `exit_group` | thread-only / group exit |
| 120 | `clone` | shared-VM CLONE_THREAD path, TLS, tid pointers |
| 224 | `gettid` | returns per-thread `pid` |
| 20 / 64 | `getpid` / `getppid` | `getpid` returns `tgid` |
| 238 / 270 | `tkill` / `tgkill` | per-thread signal delivery |
| 240 | `futex` | WAIT/WAKE and bitset forms, timeout on WAIT |
| 241 / 242 | `sched_setaffinity` / `sched_getaffinity` | single-CPU mask 0/1 |
| 258 | `set_tid_address` | exit clear-tid + futex wake |
| 311 / 312 | `set_robust_list` / `get_robust_list` | registration only |

Other Linux thread UAPI (`clone3`, `rseq`, `futex_waitv`, PI futexes,
`rt_tgsigqueueinfo`, `gettid`-adjacent `/proc` task files, namespaces and
exec-kills-siblings semantics) is not implemented; see
[linux-cap.md](linux-cap.md) and [syscalls.md](syscalls.md) for the full audit
against the vendored Linux 3.2 baseline.

## 6. Validation

A temporary dynamically linked musl program (`threadtest`, not shipped in the
final image) ran in QEMU with the normal userland and reported
`THREAD RESULT OK` after:

- two `pthread_create` workers with distinct `gettid()` values (4, 5 vs main
  tgid 3), each taking a mutex and incrementing a shared counter 200 times;
- a futex wait in worker 0 and `FUTEX_WAKE` from the main thread;
- `pthread_join` returning the worker return values and `counter=400`;
- a third thread waiting for `pthread_kill(SIGUSR1)`, with the handler
  delivered on its mmap stack and `sig_seen=1`;
- `pthread_join` returning the signal thread's result.

The existing networking/QEMU tests and the CPU model matrix are run before
commit; the temporary test binary and temporary initramfs inclusion are
removed before the final image is rebuilt.
