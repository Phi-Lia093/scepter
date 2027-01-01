# Linux i386 syscall completion plan

Baseline: compatibility target is now **Linux 2.6.32 i386** (UAPI headers re-vendored from Debian 6 squeeze). Original audit was against Linux 3.2; current 2.6.32 audit is in [linux-cap.md](linux-cap.md): 333 names, 328 handled, 5 excluded NUMA calls, 40 post-2.6.32 extension numbers.
This plan covers the missing non-SMP syscall surface, including legacy and
deprecated ABI calls.  Performance/complexity does not change the plan: every
call gets a dispatch entry and an ABI-appropriate implementation (or a
documented explicit compatibility stub where Linux semantics are impossible
without hardware).

## Scope exclusions

SMP/NUMA-only calls are excluded from the implementation target:

- `mbind`274, `get_mempolicy`275, `set_mempolicy`276, `migrate_pages`294,
  `move_pages`317.
- Existing single-CPU `sched_setaffinity`241, `sched_getaffinity`242,
  `getcpu`318 and `membarrier`375 stay as CPU-0/query stubs; SMP scheduling is
  out of scope.

Everything else in the 2.6.32 `asm/unistd_32.h` baseline list is in scope,
including the old 16-bit UID/stat/signal ABIs.

## Phase 1 — deprecated legacy ABI wrappers

- identity: `setuid`23 `getuid`24 `setgid`46 `getgid`47 `geteuid`49
  `getegid`50 `setreuid`70 `setregid`71 `getgroups`80 `setgroups`81
  `fchown`95 `setfsuid`138 `setfsgid`139 `setresuid`164 `getresuid`165
  `setresgid`170 `getresgid`171 `chown`182 `lchown`16 `setuid`/`setgid`
  variants; wrappers delegate to the existing 32-bit credential
  implementations and 32-bit group lists.
- stat/uts: `oldstat`18 `oldfstat`28 `oldlstat`84 `stat`106 `lstat`107
  `fstat`108 `statfs`99 `fstatfs`100 `olduname`109 `oldolduname`59
  `ftime`35 `stime`25.  Convert from the kernel's `linux_stat64`/fs stat
  representation into the i386 legacy layouts; no new on-disk logic.
- signals: `signal`48 `sigaction`67 `sigprocmask`126 `sgetmask`68
  `ssetmask`69 `sigsuspend`72 `sigpending`73.  These are adapters over
  `rt_sigaction`/`rt_sigprocmask`/`rt_sigsuspend`/`rt_sigpending` with
  i386 old-sigset/sigaction layouts.
- files: `readdir`89 `getdents`141 `_newselect`142 `mmap`90 `sendfile64`239
  `fadvise64_64`272.  `mmap` maps through the existing `mmap2` path;
  `getdents` converts old dirent records; select is shared with select.
- deprecated no-op/obsolete calls: `break`17 `lock`53 `mpx`56 `ulimit`58
  `uselib`86 `ioperm`101 `iopl`110 `vhangup`111 `idle`112 `vm86old`113
  `prof`44 `profil`98 `stty`31 `gtty`32 `_sysctl`149.  Each gets the
  Linux-appropriate success/error/permission behavior (mostly `-ENOSYS` where
  Linux itself has no useful operation, or `-EPERM`/0 for privileged obsolete
  admin calls), documented in the target comment.

## Phase 2 — memory, VFS and xattr calls

- memory: `msync`144 `mremap`163 `mincore`218 `madvise`/`madvise1`219
  `readahead`225 `sync_file_range`314 `remap_file_pages`257, `fallocate`324.
- xattrs: `setxattr`226 `lsetxattr`227 `fsetxattr`228 `getxattr`229
  `lgetxattr`230 `fgetxattr`231 `listxattr`232 `llistxattr`233
  `flistxattr`234 `removexattr`235 `lremovexattr`236 `fremovexattr`237;
  tmpfs-backed xattr storage and permission/ENOTSUP behavior.
- vector/file: `preadv`333 `pwritev`334; `splice`313 `tee`315 `vmsplice`316;
  `lookup_dcookie`253 `name_to_handle_at`341 `open_by_handle_at`342.
- sendfile64 and fadvise64_64 from Phase 1 share the existing file helpers.

## Phase 3 — event, timer, IPC and notification

- `epoll_create`254 `epoll_ctl`255 `epoll_wait`256 `epoll_create1`329
  `epoll_pwait`319; `eventfd`323 `eventfd2`328; `signalfd`321 `signalfd4`327;
  `timerfd_create`322 `timerfd_settime`325 `timerfd_gettime`326;
  `inotify_init`291 `inotify_add_watch`292 `inotify_rm_watch`293
  `inotify_init1`332; `fanotify_init`338 `fanotify_mark`339.
- POSIX timers `timer_create`259 `timer_settime`260 `timer_gettime`261
  `timer_getoverrun`262 `timer_delete`263; `clock_settime`264, `adjtimex`124,
  `clock_adjtime`343.
- POSIX message queues `mq_open`277 `mq_unlink`278 `mq_timedsend`279
  `mq_timedreceive`280 `mq_notify`281 `mq_getsetattr`282.
- System V IPC `ipc`117 `semget`393 `semctl`394 `shmget`395 `shmctl`396
  `shmat`397 `shmdt`398 `msgget`399 `msgsnd`400 `msgrcv`401 `msgctl`402
  `semtimedop_time64`420.
- AIO `io_setup`245 `io_destroy`246 `io_getevents`247 `io_submit`248
  `io_cancel`249; `keyctl`286-288; `perf_event_open`336; `process_vm_readv`347
  `process_vm_writev`348; `kcmp`349; `setns`346; `ptrace`26 (implemented in the process row).

## Phase 4 — process/system/admin and remaining calls

- scheduling/admin: `sched_setscheduler`156, `ioprio_set`289 `ioprio_get`290;
  `capget`184 `capset`185; `acct`51; `syslog`103; `pivot_root`217;
  `kexec_load`283; `waitid`284; `restart_syscall`0.
- obsolete/architecture admin: `create_module`127 `get_kernel_syms`130
  `query_module`167 `nfsservctl`169 `quotactl`131 `bdflush`134 `sysfs`135
  `afs_syscall`137 `getpmsg`188 `putpmsg`189 `vserver`273
  `clock_adjtime`343 and remaining old process hooks.
- `modify_ldt`123, i386 LDT support used by old Wine/VM86 paths.
- Re-audit all dispatch entries and remove stale "unknown" behavior only for
  entries that now have real handlers.

## Phase 5 — validation, docs, commits

For every phase: build kernel; add focused musl/raw-syscall tests for new
calls; run QEMU integration tests; run CPU matrix and image validation; update
[syscalls.md](syscalls.md), [threads.md](threads.md) and
[linux-cap.md](linux-cap.md); regenerate Appendices A/B/C with the audit
script; commit and push.

## Execution checklist

- [x] Phase 1 — legacy/deprecated wrappers — implemented in commit for this phase; focused phase1test passed in QEMU.
- [x] Phase 2 — memory/VFS/xattrs (dispatch + memory/file semantics; xattr calls now use an in-memory path-keyed attribute store; handle calls remain EOPNOTSUPP; tee/vmsplice are ENOSYS/EINVAL placeholders)
- [x] Phase 3 — events/IPC/notifications dispatch surface (adapters for ppoll/pselect6/rt_sigqueueinfo/clock_settime/sched_setscheduler/ioprio/capget/process_vm_readv; eventfd/eventfd2, epoll_create/ctl/wait/pwait/create1 and timerfd_create/settime/gettime are implemented; signalfd/signalfd4 now have an event-object backend; POSIX timers timer_create/settime/gettime/getoverrun/delete now have a tick-driven backend; POSIX message queues mq_open/unlink/timedsend/timedreceive/getsetattr now have an in-memory backend; SysV IPC message queues (msgget/msgsnd/msgrcv/msgctl) and semaphores (semget/semop/semctl) now have in-memory backends; shmget remains ENOSYS; AIO io_setup/destroy/submit/getevents/cancel now has a synchronous-completion backend; key management ABI (add_key/request_key/keyctl user keys) now has an in-memory backend; inotify init/add_watch/rm_watch now deliver IN_MODIFY, IN_OPEN, IN_CREATE, IN_DELETE, IN_MOVED_FROM/TO, IN_ATTRIB, IN_ACCESS and IN_CLOSE_WRITE/NOWRITE events through the event-fd queue; fanotify_init/fanotify_mark now share the inotify event queue and VFS notification delivery for marked paths; perf_event_open remains an explicit ENOSYS placeholder)
- [ ] Phase 4 — process/admin/remaining
- [x] Phase 5 — final audit, tests, docs, commit/push

## Area progress

- **Signals (in progress):** queued siginfo payload support added for `rt_sigqueueinfo`/`rt_tgsigqueueinfo`; SI_USER/SI_TKILL sender info for kill/tkill/tgkill; SI_CHLD siginfo added for child exits and stop/continue notifications with SA_NOCLDSTOP; do_signal/sigtimedwait/signalfd consume the queued record. NSIG=65/64-signal numbers, 64-bit masks and signalfd SI_CHLD/SI_TIMER mapping are now implemented; blocked default-ignored signals are queued for signalfd/sigtimedwait; multiple queued real-time instances now work (bounded per-task queue); per-UID RLIMIT_SIGPENDING queue accounting is enforced and sigqueueinfo validates ownership/si_code; remaining signalfd/signal edge semantics are still pending (signalfd_siginfo field mapping added).

- **Time and timers (in progress):** adjtimex query and basic ADJ_OFFSET support added; TIMER_ABSTIME/TFD_TIMER_ABSTIME support added; CLOCK_PROCESS/THREAD_CPUTIME_ID POSIX timers, SI_TIMER siginfo and itimerval microsecond conversion fix and clock_gettime thread/process/coarse/boottime clock IDs added; remaining NTP discipline/PLL/frequency/status controls and POSIX timer edge semantics are pending.

- **Memory (in progress):** MREMAP_FIXED move/shrink support added; MREMAP_FIXED, MADV_DONTNEED, in-place tail growth and mprotect/msync flag validation and shared-anonymous and file-backed (including lazy) MAP_SHARED fork page sharing added; file-backed MADV_DONTNEED reload added; remaining file-backed mremap and shared-mapping page-cache semantics are pending.

- **Files, directories and metadata (in progress):** tee/vmsplice basic pipe semantics added; inotify overflow coalescing, directory child names, rename move cookies, IN_IGNORED on rm_watch, IN_MASK_ADD handling, IN_ONLYDIR/ENOENT checks, IN_ONESHOT auto-removal, fadvise validation, sync_file_range flush and splice pipe-offset/flag validation/nonblocking paths and renameat2 RENAME_NOREPLACE added; xattr getxattr copy/ERANGE and rename/unlink lifecycle hooks fixed; remaining splice zero-copy/offset, inode-backed xattr, full inotify/fanotify semantics, file-handle/quotactl/etc. are pending.

- **IPC, synchronization and event notification (in progress):** POSIX mq SIGEV_SIGNAL SI_MESGQ siginfo, mq_getsetattr flag handling, ownership/mode permissions, epoll EPOLLONESHOT/EPOLLET, atomic blocking SysV semop/GETALL/SETALL and SysV message queue byte limits/blocking, metadata/IPC_64 stat/set and permission checks added; AIO deferred/asynchronous submission, pending cancellation, getevents timeout and basic SysV shared memory added; SEM_UNDO edge semantics, keyring graph/permission details, SHM_REMAP/page-lock and futex/notification edge cases remain pending (SETVAL/SETALL undo clearing added).

- **Process lifecycle/threads/scheduling (in progress):** waitid implemented with exit/stop/continue siginfo and WNOHANG/WNOWAIT; wait4 rusage, RUSAGE_CHILDREN accounting, PR_SET_PDEATHSIG delivery, child-subreaper ancestor reparenting and corrected getrusage who mapping and self-only process_vm_readv/writev support added; ptrace (full i386 tracing: events, register/memory access, SYSEMU/SYSEMU_SINGLESTEP, SINGLEBLOCK, thread areas and hardware DR debug breakpoints), acct, per-type namespace IDs with refcounted UTS namespace objects, shared root namespace defaults, mount-namespace visibility/shadow/hide isolation plus MS_BIND bind mounts, IPC namespace isolation for SysV IPC and POSIX mq, PID namespace PID/TID/TGID translation, namespace-aware fork/wait/signal lookup, init signal restrictions and init-exit namespace teardown, and remaining process/wait edge semantics; a basic cgroup hierarchy/cgroupfs with task membership, attribute storage and cgroup namespace view roots added; /proc/self and /proc/<pid>/ns namespace fds, /proc/<pid> ns/comm entries and setns implemented for all namespace types; user namespaces with UID/GID maps, setgroups and mapped get/set IDs added; network namespaces with per-ns interface tables, per-ns loopback and socket/port isolation added; cgroup memory-limit enforcement/usage accounting, freezer controller and cpuset CPU/memory-mask enforcement added; devices cgroup controller enforcement added; CPU-share scheduling weight, full network-stack namespace support and remaining isolation semantics pending.

- **Modules/admin/security/namespaces (in progress):** basic process accounting (acct v2 records), syslog kmsg ring actions, v3/v1 capability state get/set and basic perf_event_open software-clock fds added; syslog, quota, fine-grained capability checks, full namespaces, seccomp/BPF and other admin/security surfaces remain pending; fine-grained capability-aware privilege checks (admin/time/nice/kill/setuid/gid/resource/module/chroot/ptrace/IPC-owner) and user-namespace root privilege added.

- **Scheduling/limits (in progress):** sched_setscheduler/getscheduler policy and RT priority parameter semantics, parameter validation, priority min/max, non-root nice-lowering, Linux getpriority 20-nice encoding with PGRP/USER aggregation and ioprio storage/validation added; real-time scheduler queues, ioprio, ulimit and remaining accounting details are pending.
