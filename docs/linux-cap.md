# Linux UAPI support on x86 — Linux 2.6.32 baseline

This is an audit of the Linux userspace ABI surface that Scepter exposes on
**x86**. It is restricted to the 32-bit **i386** ABI; x86-64 (long mode) and
x32 are not implemented.

The compatibility baseline was lowered from Linux 3.2 to **Linux 2.6.32 i386**
on 2027-01-01.  The vendored headers are now from Debian 6 squeeze
`linux-libc-dev` 2.6.32-48squeeze6 i386 (610 files, SHA-256
`de4840b6b18beedfa997b38640a8c19aa9d320ec037fdb6c338ea43a9b7c5913`), not the
previous Linux 3.2 Debian 7 package.

References:

- UAPI headers: `third_party/linux-uapi` (`linux/`, `asm/`, `asm-generic/`,
  `mtd/`, `rdma/`, `sound/`, `video/`, `xen/`); reference syscall table
  `asm/unistd_32.h`.
- Scepter syscall numbers: `include/kernel/syscall.h`.
- Scepter dispatch and handlers: `kernel/syscall.c` plus the subsystem files
  referenced below and in [syscalls.md](syscalls.md).
- Thread/process state: `kernel/process.c`, `kernel/sched.c`,
  `kernel/signal.c`, `fs/fs.h`.

The numbers in `include/kernel/syscall.h` are append-only.  Numbers newer than
2.6.32 that Scepter already implements stay in the header as extensions; they
are not part of the 2.6.32 baseline count and are listed in Appendix C.

## 1. Syscall coverage in one table

The table covers the **Linux 2.6.32 baseline**.  A number in the Supported
column has a `syscall_handler` case; the right column records known semantic
limits and real compatibility gaps.  All five baseline numbers without a case
are excluded NUMA/SMP calls (Appendix A).

| Area | Supported in the 2.6.32 baseline (i386 numbers) | Still partial / incomplete semantics |
| --- | --- | --- |
| Process lifecycle and IDs | `fork`2 `vfork`190 `clone`120 `execve`11 `exit`1 `exit_group`252 `waitpid`7 `wait4`114 `getpid`20 `getppid`64 `getpgrp`65 `getpgid`132 `setpgid`57 `getsid`147 `setsid`66 `getuid32`199 `getgid32`200 `geteuid32`201 `getegid32`202 `setreuid32`203 `setregid32`204 `getgroups32`205 `setgroups32`206 `setresuid32`208 `getresuid32`209 `setresgid32`210 `getresgid32`211 `setuid32`213 `setgid32`214 `setfsuid32`215 `setfsgid32`216 `set_tid_address`258 `set_thread_area`243 `get_thread_area`244 `personality`136 `unshare`310 plus legacy uid/gid wrappers | `waitid`284 now reports exited/stopped/continued siginfo with WNOHANG/WNOWAIT support; `ptrace`26 implements TRACEME/ATTACH/DETACH/CONT/KILL/SINGLESTEP/SYSCALL, PEEK/POKE text/data/user, GET/SETREGS, GET/SETFPREGS, GET/SETFPXREGS, GET/SET_THREAD_AREA, SETOPTIONS/GETEVENTMSG/GETSIGINFO/SETSIGINFO, TRACEFORK/VFORK/CLONE/EXEC/EXIT events, PTRACE_SYSEMU/PTRACE_SYSEMU_SINGLESTEP, PTRACE_SINGLEBLOCK, and u_debugreg DR0-DR7 hardware breakpoint arming with DR6 reporting; `acct`51 enables process accounting and writes a Linux v2 record on process exit (root-only, existing file required); `vfork`/`fork` use COW copy rather than literal vfork; namespace isolation is partial (see Security row); `wait4` now fills rusage, matches negative-pid process groups and accounts reaped child CPU time for getrusage(RUSAGE_CHILDREN); getrusage now maps RUSAGE_SELF=0, RUSAGE_CHILDREN=-1 and RUSAGE_THREAD=1 correctly; `prctl` adds PR_SET/GET_PDEATHSIG (delivered on parent exit) and PR_SET/GET_CHILD_SUBREAPER with ancestor reparenting; post-baseline process_vm_readv/process_vm_writev work for the caller's own process; other wait4 options are basic; scripts and old a.out are not executable. |
| Threads | `clone`120 with CLONE_VM/CLONE_THREAD/CLONE_SIGHAND, CLONE_FILES/CLONE_FS shared refcounted objects, CLONE_SETTLS, parent/child set-tid/clear-tid; `gettid`224 `tkill`238 `tgkill`270 `rt_tgsigqueueinfo`335; `futex`240 (WAIT/WAKE, REQUEUE/CMP_REQUEUE, PI lock/unlock/trylock, WAKE_OP); `set_tid_address`258; `set_robust_list`311 `get_robust_list`312; `sched_setaffinity`241 `sched_getaffinity`242 | Real shared-VM threads and pthread create/join/mutex/signals work. PI futexes track owner/TID without priority inheritance; single-queue requeue may spuriously wake; robust-list walk handles exit entries but not every kernel corner; affinity is a single-CPU CPU-0 stub. `rseq`386, `futex_waitv`449 and `clone3`435 are post-baseline extensions. |
| Scheduling / limits / accounting | `nice`34 `getpriority`96 `setpriority`97 `sched_setparam`154 `sched_getparam`155 `sched_getscheduler`157 `sched_yield`158 `sched_get_priority_max`159 `sched_get_priority_min`160 `sched_rr_get_interval`161 `getrlimit`76 `setrlimit`75 `ugetrlimit`191 `getrusage`77 `times`43 `sysinfo`116 `getcpu`318 `sched_setaffinity`241 `sched_getaffinity`242 | `getpriority`96 now uses the Linux 20-nice return encoding and aggregates PRIO_PROCESS/PGRP/USER most-favorable priority; `setpriority` allows non-root nice-lowering; `sched_setscheduler`156 stores SCHED_OTHER/FIFO/RR/BATCH/IDLE policy and validates RT priority 1..99 (scheduler queues still use the nice/priority model rather than true RT runqueues); `sched_getparam`/`setparam` and priority min/max now follow policy; `ioprio_set/get`289/290 validate class/level, store per-task I/O priority, support self/process-group/UID targets and return the stored value; `ulimit`58 is `-ENOSYS`; `sched_setattr`/`sched_getattr` are post-baseline names not defined by this header. Single CPU: no NUMA/SMP policy (excluded calls in Appendix A). |
| Signals | `kill`37 `tkill`238 `tgkill`270 `rt_sigqueueinfo`178 `rt_tgsigqueueinfo`335 `sigaltstack`186 `sigreturn`119 `rt_sigreturn`173 `rt_sigaction`174 `rt_sigprocmask`175 `rt_sigpending`176 `rt_sigtimedwait`177 `rt_sigsuspend`179 `pause`29 `alarm`27 `setitimer`104 `getitimer`105; old `signal`48 `sigaction`67 `sigprocmask`126 `sigsuspend`72 `sigpending`73 `sgetmask`68 `ssetmask`69; `signalfd`321 `signalfd4`327 | Per-thread pending/blocked masks, `tkill`/`tgkill`, group-wide `kill` fanout, old signal wrappers and basic signalfd reads work; child exits queue SI_CHLD siginfo (code, child PID/UID, status, child CPU ticks) to the parent; stop/continue events also send CLD_STOPPED/CLD_CONTINUED SI_CHLD notifications honoring SA_NOCLDSTOP. `rt_sigqueueinfo`/`rt_tgsigqueueinfo` queue a siginfo payload for a pending signal and it reaches SA_SIGINFO handlers. NSIG is now 65 (signals 1..64) with 64-bit pending/blocked masks; multiple queued real-time signal instances are supported (bounded 64-entry per-task queue); RLIMIT_SIGPENDING queue accounting is enforced across all tasks of the real UID (RLIM_NLIMITS expanded to 16 baseline resources); rt_sigqueueinfo/rt_tgsigqueueinfo validate ownership and reject positive si_code; kill/tkill/tgkill deliver SI_USER/SI_TKILL sender PID/UID siginfo. Exact SIGQUEUE_MAX details and some signalfd siginfo/filter edge details remain incomplete; signalfd_siginfo now maps signo/errno/code, pid/uid, RT sigval, SI_TIMER tid/overrun and SI_CHLD status/utime/stime; signals whose default action is ignore are queued while blocked (so signalfd/sigtimedwait see them) and discarded when unblocked. |
| Time and timers | `time`13 `gettimeofday`78 `settimeofday`79 `clock_gettime`265 `clock_getres`266 `clock_nanosleep`267 `nanosleep`162 `stime`25 `ftime`35 `clock_settime`264 `utime`30 `utimes`271 `futimesat`299 `utimensat`320 `times`43 `alarm`27 `setitimer`104 `getitimer`105; POSIX timers `timer_create`259 `timer_settime`260 `timer_gettime`261 `timer_getoverrun`262 `timer_delete`263; `timerfd_create`322 `timerfd_settime`325 `timerfd_gettime`326 | Interval timers (`setitimer`/`getitimer`) now correctly convert microsecond fields to ticks and validate usec ranges; POSIX timers and timerfd support one-shot/interval and TIMER_ABSTIME/TFD_TIMER_ABSTIME scheduling; clock_gettime/getres support CLOCK_PROCESS_CPUTIME_ID (thread-group sum), CLOCK_THREAD_CPUTIME_ID and coarse/boottime aliases; POSIX timers also support CLOCK_PROCESS_CPUTIME_ID and CLOCK_THREAD_CPUTIME_ID CPU-time clocks, and deliver SI_TIMER siginfo (timer id, overrun, sigev_value), but lack full `SIGEV_THREAD` semantics; `adjtimex`124 supports timex query and basic ADJ_OFFSET stepping; frequency/PLL/status and full NTP discipline semantics are incomplete. Filesystem timestamp fields are mostly 32-bit. Post-baseline time64 extensions are listed separately. |
| Memory | `brk`45 `mmap`90 `mmap2`192 `munmap`91 `mprotect`125 `msync`144 `mremap`163 `mincore`218 `madvise`/`madvise1`219 `remap_file_pages`257 `readahead`225 `mlock`150 `munlock`151 `mlockall`152 `munlockall`153 `fallocate`324 | `mmap2` is the real mapping call; `mremap` supports shrink, in-place tail growth when adjacent space is free, MAYMOVE growth and MREMAP_FIXED moves by copy for simple private mappings; `madvise` supports MADV_DONTFORK/DOFORK (VMA excluded/restored on fork), accepts hugepage hints and rejects MADV_REMOVE; `madvise(MADV_DONTNEED)` zero-discards present private anonymous pages and reloads present file-backed pages from the backing file; MAP_SHARED pages (anonymous including lazy pages, and already-faulted file-backed pages) are shared across fork with page refs; file-backed shared pages (including not-yet-faulted pages) are populated on fork from the backing file and shared; broader page-cache/writeback semantics remain simplified; `mprotect` validates prot bits and `msync` validates MS_ASYNC/MS_SYNC/MS_INVALIDATE flag combinations; `mlock*` does not carry locks across fork/exec; no full file-backed shared mapping semantics. NUMA calls are excluded. |
| Files, directories, metadata | `open`5 `openat`295 `creat`8 `close`6 `read`3 `write`4 `pread64`180 `pwrite64`181 `readv`145 `writev`146 `preadv`333 `pwritev`334 `lseek`19 `_llseek`140 `stat64`195 `lstat64`196 `fstat64`197 `fstatat64`300 `statfs64`268 `fstatfs64`269 `truncate`92 `ftruncate`93 `truncate64`193 `ftruncate64`194 `dup`41 `dup2`63 `dup3`330 `fcntl`55 `fcntl64`221 `flock`143 `ioctl`54 `umask`60 `access`33 `faccessat`307 `chmod`15 `fchmod`94 `fchmodat`306 `chown32`212 `lchown32`198 `fchown32`207 `fchownat`298 `mkdir`39 `mkdirat`296 `rmdir`40 `unlink`10 `unlinkat`301 `rename`38 `renameat`302 `link`9 `linkat`303 `symlink`83 `symlinkat`304 `readlink`85 `readlinkat`305 `mknod`14 `mknodat`297 `chdir`12 `fchdir`133 `getcwd`183 `chroot`61 `sync`36 `fsync`118 `fdatasync`148 `mount`21 `umount`22 `umount2`52 `swapon`87 `swapoff`115 `fadvise64`250 `sendfile`187 `getdents64`220 `splice`313 `sync_file_range`314 `remap_file_pages`257 `inotify_init`291 `inotify_add_watch`292 `inotify_rm_watch`293 `inotify_init1`332; xattrs `setxattr`226 `lsetxattr`227 `fsetxattr`228 `getxattr`229 `lgetxattr`230 `fgetxattr`231 `listxattr`232 `llistxattr`233 `flistxattr`234 `removexattr`235 `lremovexattr`236 `fremovexattr`237; old `stat`106 `lstat`107 `fstat`108 `oldstat`18 `oldfstat`28 `oldlstat`84 `statfs`99 `fstatfs`100 `readdir`89 `getdents`141 `_newselect`142 `sendfile64`239 `fadvise64_64`272 | Xattrs use an in-memory path-keyed store with rename/unlink lifecycle hooks and working getxattr copy/ERANGE/listxattr ERANGE, but are not per-inode filesystem metadata; no ACL/security labels/quota; `tee`315 duplicates pipe-buffer data non-destructively and `vmsplice`316 copies user iovecs into a pipe (basic implementation, SPLICE_F_GIFT not zero-copy); `splice` accepts SPLICE_F_MOVE/NONBLOCK/MORE/GIFT, rejects offset pointers for pipes, and honors NONBLOCK for pipe reads/writes (EAGAIN when empty/full); true zero-copy is not implemented; `sync_file_range` validates fd/flags and flushes the whole file via fsync semantics (range ignored); `fadvise64`/`fadvise64_64` validate fd/advice but otherwise have no page-cache policy; `fsync`/`fdatasync` correctness depends on the filesystem driver; inotify emits a subset of events (directory child watches now match and populate event names; rename pairs share a move cookie; queue drops oldest and emits coalesced IN_Q_OVERFLOW); IN_IGNORED is emitted on inotify_rm_watch; IN_UNMOUNT and full event coalescing remain incomplete; IN_MASK_ADD is supported, watch paths must exist (ENOENT), IN_ONLYDIR is enforced (ENOTDIR), IN_ONESHOT auto-removes the watch after its first event, and watch-add flag bits are stripped from event masks (DONT_FOLLOW/EXCL_UNLINK are accepted but not enforced); `quotactl`131, `pivot_root`217 and `lookup_dcookie`253 are `-ENOSYS`; `name_to_handle_at`/`open_by_handle_at`341/342 are post-baseline extensions returning `EOPNOTSUPP`; `statx`383 and newer VFS calls are extensions. |
| Networking | `socketcall`102 plus direct ABI extensions; `AF_INET` TCP/UDP/raw ICMP/generic raw IPv4; `AF_INET6` TCP/UDP/raw ICMPv6 with Ethernet NDP, SLAAC, DHCPv6; `AF_PACKET` DGRAM/RAW with classic BPF filter, fanout, RX/TX TPACKET_V1 rings and mmap; `AF_NETLINK/NETLINK_ROUTE` dumps, link/address/default-route setters and neighbor dump; `AF_UNIX` socketpair and named path sockets; IPv4 fragmentation/reassembly and `ip_forward=1` forwarding; TCP OOO/SACK/MSS/window-scaling/timestamps/keepalive/delayed-ACK/RACK/CUBIC-style congestion control and pacing; kernel DHCPv4/DHCPv6 and libc DNS; BusyBox internal TLS HTTPS | Not a complete Linux stack: no IPv6 DAD/forwarding/fragment reassembly/IA_PD or full RFC 4861/8200 option surface; AF_PACKET TPACKET_V1 only and a classic BPF subset; rtnetlink has only primary address/link/default-route setters, no secondary addresses, static non-default routes, policy routing, traffic control or other netlink families; named AF_UNIX has a kernel path registry without filesystem inode/permission/abstract-name semantics; TCP lacks full RACK scoreboard, PRR/ECN/TLP, full SACK recovery, Linux timestamp clock and congestion-control framework; keepalive/delayed ACK simplified; BusyBox TLS does not validate certificates. `recvmmsg`337, `sendmmsg`345, direct socket syscalls 359–373 and `socketpair`360 are post-2.6.32 extensions (already implemented). |
| IPC, sync, event notification | `pipe`42 `pipe2`331 `select`82 `poll`168 `poll`168 `futex`240 `ipc`117 `semget`393/`semctl`394/`shmget`395/`shmctl`396/`shmat`397/`shmdt`398/`msgget`399/`msgsnd`400/`msgrcv`401/`msgctl`402, POSIX message queues `mq_open`277 `mq_unlink`278 `mq_timedsend`279 `mq_timedreceive`280 `mq_notify`281 `mq_getsetattr`282, `eventfd`323 `eventfd2`328, `epoll_create`254 `epoll_ctl`255 `epoll_wait`256 `epoll_pwait`319 `epoll_create1`329, `pselect6`308 `ppoll`309, `restart_syscall`0, AIO `io_setup`245 `io_destroy`246 `io_getevents`247 `io_submit`248 `io_cancel`249, `add_key`286 `request_key`287 `keyctl`288 | SysV shared memory (`shmget`/`shmat`/`shmdt`/`shmctl` through `ipc`) now has a basic segment backend with shared physical pages across `fork`, bounded to 16 segments/256 KiB each; SHM ownership/mode permissions, TIME0 atime/dtime/ctime/lpid, IPC_64/IPC_STAT and IPC_SET are implemented, SHM_LOCK/UNLOCK accepted as no-ops; SHM_REMAP and full page-locking/huge-page semantics remain incomplete; SysV semaphores now support atomic blocking semop, owner/mode permission checks, metadata fields, IPC_64 semctl command normalization, GETALL/SETALL/GETPID and corrected semctl argument mapping (SEM_UNDO adjustments are recorded/applied on process exit and cleared on SETVAL/SETALL/IPC_RMID; some edge semantics remain); SysV message queues enforce a 16 KiB queue byte limit with blocking send and IPC_NOWAIT/EAGAIN and maintain queued byte counts, and support owner/mode/timestamps/PID/IPC_64 IPC_STAT and IPC_SET qbytes/mode/ownership (send/receive enforce queue mode bits and IPC_RMID is owner/root-only; some legacy stat details remain minimal); POSIX message queues support one-shot SIGEV_SIGNAL notification on empty-to-nonempty transitions mq_getsetattr flags/maxmsg/msgsize reporting with O_NONBLOCK updates, and owner/mode-based open/unlink permission checks (SIGEV_SIGNAL delivers SI_MESGQ siginfo with sender PID/UID and sigev_value; SIGEV_THREAD remains unsupported); AIO submissions are queued asynchronously and drained/cancelled at io_getevents/io_cancel time (no independent worker loop; io_getevents honors timeout/EINTR; only PREAD/PWRITE/FSYNC/FDSYNC/NOOP are handled); `keyctl` supports the user-key payload lifecycle, expiry (`SET_TIMEOUT`/EKEYEXPIRED), revoke, negate, chown/setperm metadata, update/instantiate/read/describe and search; keyring linking and full permission enforcement remain minimal; futex PI lacks priority inheritance, requeue is single-queue-based and may spuriously wake; `inotify`/`fanotify` notification semantics are partial; `eventfd`/epoll/timerfd/signalfd have working baseline backends; epoll supports EPOLLONESHOT disable/rearm and EPOLLET edge-transition delivery; not every Linux edge case is covered. Direct 393–402 / time64 extensions are outside the 2.6.32 baseline. |
| Modules, kernel and admin | `init_module`128 `delete_module`129 `reboot`88 `sethostname`74 `setdomainname`121 `uname`122 `sysinfo`116 `capget`184 `capset`185 | `syslog`103 now reads/clears the kmsg ring and reports buffer/unread sizes (console-level actions are no-ops); `kexec_load`283, `quotactl`131, `pivot_root`217, `sysfs`135, obsolete module calls 127/130/167, `nfsservctl`169, `afs_syscall`137, `getpmsg`188/`putpmsg`189, `vserver`273, `idle`112, `break`17, `stty`31, `gtty`32, `prof`44, `profil`98, `_sysctl`149 return placeholders; `ioperm`101/`iopl`110 and `vhangup`111 are privileged no-op stubs; `getcpu`318 is CPU/node 0; `perf_event_open`336 now creates a basic software-event fd for PERF_TYPE_SOFTWARE clock configs, backed by task CPU ticks (no sampling/hardware events/grouping or full read_format); `bpf`, `seccomp`, keyring extras and other newer admin calls are post-baseline or absent. `capget`/`capset` track effective/permitted/inheritable capability sets with v3/v1 layouts, root-default capabilities, header version negotiation and eff-subset-of-permitted validation; capability checks are not yet enforced by privileged syscall paths. |
| Security / namespaces / cgroups | `unshare`310; `sethostname`74 `setdomainname`121 `uname`122 UTS identity; CLONE_NEWNS private fs; namespace proxy IDs for `CLONE_NEWNET`/NEWIPC/NEWPID/NEWUSER/NEWCGROUP | Namespace isolation is not Linux-complete: UTS namespaces now use refcounted `uts_namespace` objects (unshare/clone NEWUTS isolate hostname/domainname while unrelated unshares keep the UTS object shared), and each namespace type has its own ID; mount namespaces now provide per-namespace mount visibility, child shadowing of ancestor mounts and namespace-local unmount hiding (with shared root mount namespace), plus MS_BIND directory bind mounts with per-task path translation, source-tree writes and namespace-local unmount; IPC namespaces isolate SysV message queues, semaphores, shared memory and POSIX message queues by per-namespace IDs; PID namespaces provide per-namespace PID/TID/TGID mappings with getpid/gettid/getppid, fork/clone translated return values, namespace-aware wait, kill/tkill/tgkill lookup, PID-namespace chains for nested namespaces, PID-namespace init signal-handler restrictions and init-exit namespace teardown (all remaining namespace tasks killed, dead namespace refuses new forks); a basic cgroup hierarchy/filesystem is present (cgroup mounts, mkdir/rmdir, tasks/cgroup.procs membership, notify_on_release, clone_children, release_agent, cpu.shares and memory.limit_in_bytes attributes, cgroup namespace view roots); the memory controller enforces memory.limit_in_bytes on page-fault allocation (failing faults terminate the task; memory.usage_in_bytes reports charged pages and exit cleanup uncharges); the freezer controller provides freezer.state FROZEN/THAWED and prevents frozen-cgroup tasks from being scheduled (frozen tasks are excluded from wait-aging and both scheduler selection paths); cpuset controller provides cpuset.cpus/mems/effective_cpus/effective_mems with CPU-0/memory-node-0 masks, inheritance into new cgroups and scheduler skip when cpuset.cpus is empty (mems mask gates page-fault charges); devices controller provides devices.allow/devices.deny/devices.list with c/b/a major:minor [rwm] rules, inheritance into child cgroups and devfs open-time enforcement against the caller cgroup; CPU-share scheduling weight and full mount propagation/bind mounts, network, user mapping are still pending; `setns`346 is a post-baseline `-ENOSYS` extension; `clone3`435 is an extension; no seccomp/LSM/cgroup filesystem; `capget`/`capset` maintain eff/prm/inh state; legacy `euid==0` privileged checks now use capability-aware `task_priv()`/`task_capable()` (root default full, explicit capset may drop CAP_SYS_ADMIN, user-namespace creators receive full capabilities) so effective capability dropping and user-namespace root privilege work for administrative syscalls; per-capability gating now distinguishes CAP_SYS_ADMIN, CAP_SYS_TIME, CAP_SYS_NICE, CAP_KILL, CAP_SETUID/GID, CAP_SYS_RESOURCE, CAP_SYS_MODULE, CAP_SYS_PACCT, CAP_SYS_CHROOT, CAP_IPC_OWNER, CAP_SETPCAP and CAP_SYS_PTRACE on their respective syscalls; no complete `/proc/self` or pidfd support; ptrace-based debugging works via the Process row API. |
| Legacy/deprecated ABI | Old `signal`48 `sigaction`67 `sigprocmask`126 `sigsuspend`72 `sigpending`73 `sgetmask`68 `ssetmask`69; legacy uid/gid/chown, old stat/statfs/utsname (`oldstat`18 `oldfstat`28 `oldlstat`84 `stat`106 `lstat`107 `fstat`108 `olduname`109 `oldolduname`59 `statfs`99 `fstatfs`100), `ftime`35, `stime`25, `readdir`89, `getdents`141, `_newselect`142, `mmap`90, `sendfile64`239, `fadvise64_64`272, `ustat`62, `modify_ldt`123, `vhangup`111, `break`17, `stty`31, `gtty`32, `lock`53, `mpx`56, `ulimit`58, `uselib`86, `ioperm`101, `iopl`110, `idle`112, `vm86old`113, `prof`44, `profil`98, `_sysctl`149 | Legacy wrappers are implemented for compatibility, but many old administrative calls intentionally return `-ENOSYS` or a privileged no-op because modern Linux has no useful implementation without hardware/legacy state. `modify_ldt` only supports a zeroed read path; VM86 is not usable (ptrace is implemented in the Process row). These calls should not be treated as full modern Linux support. |

Counts against **Linux 2.6.32 i386** (`asm/unistd_32.h`):

- **333 `__NR_*` names** exist in the vendored 2.6.32 syscall table.
- **328 of those names have a dispatch entry in `syscall_handler`**.
  The five missing names are all excluded NUMA/SMP calls: `mbind`274,
  `get_mempolicy`275, `set_mempolicy`276, `migrate_pages`294, `move_pages`317.
  There are **no missing non-SMP 2.6.32 syscall numbers** at the dispatch level.
- Scepter's header also defines **40 post-2.6.32 extension numbers**
  (Appendix C); 39 have effective handlers and `clock_nanosleep_time64`407 is
  an intentional `-ENOSYS` fallback.  The complete dispatch table therefore
  has **368 entries: 367 effective handlers plus one ENOSYS stub**.

**Important distinction:** “all non-SMP 2.6.32 numbers have a handler” is not
the same as Linux-complete semantics.  The right-hand column above is the
real compatibility status; many newer 3.2+ facilities are present only as
in-memory or simplified backends, and several baseline families remain
partial.

## 2. i386 architecture specifics

- **Syscall entry:** `int $0x80` only; Linux i386 registers EAX = number,
  EBX/ECX/EDX/ESI/EDI/EBP = args 1..6, result in EAX with negative errno.
  No sysenter/syscall MSR path, no x86-64 or x32 ABI.
- **vsyscall / vDSO:** none. No `AT_SYSINFO`/`AT_SYSINFO_EHDR`; musl uses its
  i386 `int $0x80` stub stored in the TLS block. Auxv provides `AT_PHDR`,
  `AT_PHENT`, `AT_PHNUM`, `AT_PAGESZ`=4096, `AT_BASE`, `AT_FLAGS`, `AT_ENTRY`,
  `AT_UID`, `AT_EUID`, `AT_GID`, `AT_EGID`, `AT_HWCAP`=0, `AT_CLKTCK`=100,
  `AT_SECURE`, `AT_RANDOM`, `AT_EXECFN`, `AT_NULL`; no `AT_PLATFORM` or
  `AT_HWCAP2`.
- **TLS / LDT:** `set_thread_area`243/`get_thread_area`244 use the i386
  `user_desc` and three per-task GDT TLS slots (selectors 0x33/0x3b/0x43).
  `modify_ldt`123 provides a zeroed read path for unused descriptors; writes
  return `-ENOSYS`. `arch_prctl`384 is an x86-64 extension and is absent.
- **ELF / loader:** ELF32 only (`ET_EXEC`, `ET_DYN` with `PT_INTERP`), dynamic
  interpreter `/lib/ld-musl-i386.so.1`; static/dynamic musl binaries work.
  No ELF64/x86-64, no scripts, no a.out/binfmt handlers, no `execveat`.
- **Signal frame:** i386 `sigcontext`/`ucontext`/rt sigframe layout;
  `rt_sigreturn` validates and restores user data selectors including TLS GS.
- **Architecture calls:** `ioperm`101/`iopl`110 are root-only no-op stubs;
  `vm86`166 and `vm86old`113 are placeholders; `ptrace`26 provides
  i386 process tracing (see the Process row), including hardware
  debug-register breakpoints. `getcpu`318 reports CPU/node 0;
  affinity is a CPU-0 stub. `reboot`/ACPI power-off uses normal `reboot(2)`
  i386 magic numbers.
- **Structures:** Linux i386 layouts for `stat64`/`statx`/`statfs64`,
  `termios` (60-byte i386 layout with `c_line` and 32 `c_cc`),
  `sigaction`/`siginfo`, `timespec`/`timeval`, `mmap2`, `fcntl`, `open`.
  `mmap2` offset is in 4096-byte units. `time_t` is time64 only for the
  `*_time64` extensions; most metadata timestamps are 32-bit.

## 3. ioctl and device UAPI

`ioctl(2)` is implemented per device; the numbers are not a general Linux
compatibility layer.

- **TTY/serial:** `TCGETS`, `TCSETS`, `TCSETSW`, `TCSETSF` (legacy
  `TCSETA/TCSETAW/TCSETAF` on VTs), `TIOCGWINSZ`, `TIOCSWINSZ`, `TIOCSCTTY`,
  `TIOCSPGRP`, `TIOCGPGRP`, `TCFLSH`, `TIOCINQ`/`FIONREAD`. The VTs add
  Scepter-private `VT_GETACTIVE`/`VT_SETACTIVE`/`VT_GETCOUNT` and
  `TTY_IOCTL_*`; standard Linux `VT_*`/`KD*` console ioctls are absent.
- **Framebuffer:** `FBIOGET_VSCREENINFO`, `FBIOPUT_VSCREENINFO`,
  `FBIOGET_FSCREENINFO`, `FBIOGETCMAP`, `FBIOPUTCMAP`, `FBIOPAN_DISPLAY`,
  `FBIOBLANK`, `FBIOGET_VBLANK`, `FBIO_WAITFORVSYNC`.
- **Block:** Scepter-private `BLOCK_IOCTL_MEDIA_UPDATE`, `_GET_SECTORS`,
  `_GET_MEDIA`; standard Linux `BLK*`/`HDIO_*`/`CDROM*` are absent.
- **Other devices:** only a few private RTC, speaker, mouse, random and kmsg
  ioctls exist. Linux `RTC_RD_TIME`/`RTC_SET_TIME`, evdev `EVIOC*`, input,
  watchdog, joystick, sound/ALSA, DRM and VFIO are absent.
- Unknown numbers return `-ENOTTY` or the driver's error.

## 4. Other UAPI and feature gaps

- **/proc and pseudo-filesystems:** `/proc` provides a small subset
  (`version`, `uptime`, `meminfo`, `cpuinfo`, `loadavg`, `stat`, `tasks`,
  `mounts`, `kallsyms`, `modules`, `acpi`, `acpi_sleep`, plus the internal
  `sys` mount). There is no `/proc/self`, `/proc/<pid>`, `/proc/sys`, `/sys`,
  cgroupfs, debugfs or tracefs.
- **Filesystems:** ext2, minix3, FAT12/16/32, ISO9660, bootfs, devfs, procfs
  and tmpfs exist. No ext3/ext4, exFAT, NTFS, F2FS, Btrfs, XFS, NFS, CIFS,
  FUSE, overlayfs or quota support. VFS path semantics are partial:
  `AT_FDCWD`/`AT_SYMLINK_NOFOLLOW`/`AT_EMPTY_PATH` for statx; no
  openat2/fchmodat2/execveat; the post-baseline renameat2 extension supports
  RENAME_NOREPLACE (EXCHANGE/WHITEOUT unsupported); no leases, dnotify, full fcntl command set, ACLs, security labels,
  quota, file handles, or inode-backed xattrs. Inotify/fanotify event support
  is a partial subset.
- **Networking:** IPv4/IPv6 TCP/UDP/raw, ICMP/ICMPv6, ARP/NDP/SLAAC/DHCPv4/
  DHCPv6, Ethernet forwarding, loopback/RTL8139, AF_PACKET classic BPF/fanout/
  TPACKET_V1, AF_NETLINK route dumps/basic setters and AF_UNIX sockets are
  present. Gaps: no IPv6 DAD/forwarding/fragment reassembly/IA_PD; incomplete
  RFC 4861/8200; TPACKET_V1 only; no secondary addresses/static non-default
  routes/policy routing/tc; named AF_UNIX lacks inode/permission/abstract-name
  semantics; TCP lacks full RACK, PRR/ECN/TLP, SACK scoreboard, Linux timestamp
  clock and congestion-control framework; no other network families
  (XFRM, packet DIAG, netfilter, etc.). BusyBox TLS does not validate certs.
- **IPC/events:** in-memory POSIX message queues, SysV message queues and basic
  semaphores, eventfd/epoll/timerfd/signalfd, POSIX timers, synchronous AIO,
  minimal keyctl and in-memory xattr/inotify/fanotify subsets are present, but
  SysV shared memory, full SIGEV notification, asynchronous AIO completion,
  full keyring/LSM/cgroups/seccomp/BPF/perf_event_open/setns,
  io_uring and memfd are absent. `eventfd`, epoll, timerfd, signalfd, POSIX
  mq and AIO all carry only the semantics described in section 1.
- **Architecture/SMP:** Linux 2.6.32 SMP existed in upstream, but Scepter is
  single-CPU only; all actual SMP/NUMA policy calls are excluded from this
  audit (Appendix A). There is no x86-64/x32, no HPET per-CPU or multi-CPU
  scheduling, no tickless/NO_HZ, no suspend/resume, no KVM/Xen/Guest.
- **Drivers/devices:** only the in-tree VGA/VT/keyboard/serial/RTC/PIT/HPET/
  APIC/ACPI/IDE/AHCI/floppy/network/PCI subset in `docs/drivers.md` is
  supported. USB, sound, DRM/KMS beyond basic framebuffer, evdev, touchpad,
  watchdog, Bluetooth, wireless, VFIO and most Linux ioctl surfaces are absent.
- **Header availability does not imply support:** the vendored 610 headers
  include APIs whose devices/subsystems are absent.  Scepter mirrors only the
  subset it needs in `include/linux/*.h`, `include/asm/ldt.h` and driver
  headers.

## 5. Practical compatibility notes

- Musl 1.2.6 (i386) and BusyBox 1.36.1 run on this subset. Programs using
  newer Linux facilities must handle `-ENOSYS`/`-EOPNOTSUPP` and use legacy
  fallbacks where musl provides them. Unknown numbers log once as
  `[SYSCALL] Unknown syscall number: N` and return `-ENOSYS`.
- Raising compatibility level from 2.6.32 does not require changing old
  numbers: newer calls are additive extensions in `include/kernel/syscall.h`.
  Appendix C lists the current 3.2/4.x/5.x-level extensions already present.
- Core current-userland paths (threads via clone/futex, epoll/eventfd/
  timerfd/signalfd, POSIX timers/message queues, AIO and keyctl basics) now
  work, but exact Linux production parity is still limited by the subsystem
  gaps in section 1/section 4.
- For detailed flag support and per-call notes see [syscalls.md](syscalls.md);
  for the phased implementation record see [syscall-plan.md](syscall-plan.md).

## Appendix A — Linux 2.6.32 i386 syscall numbers without a handler (5)

These are the excluded NUMA/SMP calls and have no `syscall_handler` case:

```text
274 mbind, 275 get_mempolicy, 276 set_mempolicy, 294 migrate_pages, 317 move_pages
```

## Appendix B — implemented Linux 2.6.32 i386 syscall numbers (328)

Generated by intersecting `include/kernel/syscall.h` with the Linux 2.6.32
`asm/unistd_32.h` names.  Aliases use the Linux spelling (`140 _llseek`).

```text
0 restart_syscall, 1 exit, 2 fork, 3 read, 4 write, 5 open
6 close, 7 waitpid, 8 creat, 9 link, 10 unlink, 11 execve
12 chdir, 13 time, 14 mknod, 15 chmod, 16 lchown, 17 break
18 oldstat, 19 lseek, 20 getpid, 21 mount, 22 umount, 23 setuid
24 getuid, 25 stime, 26 ptrace, 27 alarm, 28 oldfstat, 29 pause
30 utime, 31 stty, 32 gtty, 33 access, 34 nice, 35 ftime
36 sync, 37 kill, 38 rename, 39 mkdir, 40 rmdir, 41 dup
42 pipe, 43 times, 44 prof, 45 brk, 46 setgid, 47 getgid
48 signal, 49 geteuid, 50 getegid, 51 acct, 52 umount2, 53 lock
54 ioctl, 55 fcntl, 56 mpx, 57 setpgid, 58 ulimit, 59 oldolduname
60 umask, 61 chroot, 62 ustat, 63 dup2, 64 getppid, 65 getpgrp
66 setsid, 67 sigaction, 68 sgetmask, 69 ssetmask, 70 setreuid, 71 setregid
72 sigsuspend, 73 sigpending, 74 sethostname, 75 setrlimit, 76 getrlimit, 77 getrusage
78 gettimeofday, 79 settimeofday, 80 getgroups, 81 setgroups, 82 select, 83 symlink
84 oldlstat, 85 readlink, 86 uselib, 87 swapon, 88 reboot, 89 readdir
90 mmap, 91 munmap, 92 truncate, 93 ftruncate, 94 fchmod, 95 fchown
96 getpriority, 97 setpriority, 98 profil, 99 statfs, 100 fstatfs, 101 ioperm
102 socketcall, 103 syslog, 104 setitimer, 105 getitimer, 106 stat, 107 lstat
108 fstat, 109 olduname, 110 iopl, 111 vhangup, 112 idle, 113 vm86old
114 wait4, 115 swapoff, 116 sysinfo, 117 ipc, 118 fsync, 119 sigreturn
120 clone, 121 setdomainname, 122 uname, 123 modify_ldt, 124 adjtimex, 125 mprotect
126 sigprocmask, 127 create_module, 128 init_module, 129 delete_module, 130 get_kernel_syms, 131 quotactl
132 getpgid, 133 fchdir, 134 bdflush, 135 sysfs, 136 personality, 137 afs_syscall
138 setfsuid, 139 setfsgid, 140 _llseek, 141 getdents, 142 _newselect, 143 flock
144 msync, 145 readv, 146 writev, 147 getsid, 148 fdatasync, 149 _sysctl
150 mlock, 151 munlock, 152 mlockall, 153 munlockall, 154 sched_setparam, 155 sched_getparam
156 sched_setscheduler, 157 sched_getscheduler, 158 sched_yield, 159 sched_get_priority_max, 160 sched_get_priority_min, 161 sched_rr_get_interval
162 nanosleep, 163 mremap, 164 setresuid, 165 getresuid, 166 vm86, 167 query_module
168 poll, 169 nfsservctl, 170 setresgid, 171 getresgid, 172 prctl, 173 rt_sigreturn
174 rt_sigaction, 175 rt_sigprocmask, 176 rt_sigpending, 177 rt_sigtimedwait, 178 rt_sigqueueinfo, 179 rt_sigsuspend
180 pread64, 181 pwrite64, 182 chown, 183 getcwd, 184 capget, 185 capset
186 sigaltstack, 187 sendfile, 188 getpmsg, 189 putpmsg, 190 vfork, 191 ugetrlimit
192 mmap2, 193 truncate64, 194 ftruncate64, 195 stat64, 196 lstat64, 197 fstat64
198 lchown32, 199 getuid32, 200 getgid32, 201 geteuid32, 202 getegid32, 203 setreuid32
204 setregid32, 205 getgroups32, 206 setgroups32, 207 fchown32, 208 setresuid32, 209 getresuid32
210 setresgid32, 211 getresgid32, 212 chown32, 213 setuid32, 214 setgid32, 215 setfsuid32
216 setfsgid32, 217 pivot_root, 218 mincore, 219 madvise1, 220 getdents64, 221 fcntl64
224 gettid, 225 readahead, 226 setxattr, 227 lsetxattr, 228 fsetxattr, 229 getxattr
230 lgetxattr, 231 fgetxattr, 232 listxattr, 233 llistxattr, 234 flistxattr, 235 removexattr
236 lremovexattr, 237 fremovexattr, 238 tkill, 239 sendfile64, 240 futex, 241 sched_setaffinity
242 sched_getaffinity, 243 set_thread_area, 244 get_thread_area, 245 io_setup, 246 io_destroy, 247 io_getevents
248 io_submit, 249 io_cancel, 250 fadvise64, 252 exit_group, 253 lookup_dcookie, 254 epoll_create
255 epoll_ctl, 256 epoll_wait, 257 remap_file_pages, 258 set_tid_address, 259 timer_create, 260 timer_settime
261 timer_gettime, 262 timer_getoverrun, 263 timer_delete, 264 clock_settime, 265 clock_gettime, 266 clock_getres
267 clock_nanosleep, 268 statfs64, 269 fstatfs64, 270 tgkill, 271 utimes, 272 fadvise64_64
273 vserver, 277 mq_open, 278 mq_unlink, 279 mq_timedsend, 280 mq_timedreceive, 281 mq_notify
282 mq_getsetattr, 283 kexec_load, 284 waitid, 286 add_key, 287 request_key, 288 keyctl
289 ioprio_set, 290 ioprio_get, 291 inotify_init, 292 inotify_add_watch, 293 inotify_rm_watch, 295 openat
296 mkdirat, 297 mknodat, 298 fchownat, 299 futimesat, 300 fstatat64, 301 unlinkat
302 renameat, 303 linkat, 304 symlinkat, 305 readlinkat, 306 fchmodat, 307 faccessat
308 pselect6, 309 ppoll, 310 unshare, 311 set_robust_list, 312 get_robust_list, 313 splice
314 sync_file_range, 315 tee, 316 vmsplice, 318 getcpu, 319 epoll_pwait, 320 utimensat
321 signalfd, 322 timerfd_create, 323 eventfd, 324 fallocate, 325 timerfd_settime, 326 timerfd_gettime
327 signalfd4, 328 eventfd2, 329 epoll_create1, 330 dup3, 331 pipe2, 332 inotify_init1
333 preadv, 334 pwritev, 335 rt_tgsigqueueinfo, 336 perf_event_open
```

## Appendix C — post-2.6.32 extensions implemented by Scepter (40)

These numbers do not exist in the Linux 2.6.32 `asm/unistd_32.h` baseline:
they are optional newer ABI extensions in Scepter's header.  39 have effective
handlers; `clock_nanosleep_time64`407 is an intentional `-ENOSYS` fallback.
The 40 include both Linux 3.x-era and later calls already implemented.

```text
337 recvmmsg, 338 fanotify_init, 339 fanotify_mark, 340 prlimit64, 341 name_to_handle_at, 342 open_by_handle_at
343 clock_adjtime, 344 syncfs, 345 sendmmsg, 346 setns, 347 process_vm_readv, 348 process_vm_writev
353 renameat2, 355 getrandom, 359 socket, 360 socketpair, 361 bind, 362 connect
363 listen, 364 accept4, 365 getsockopt, 366 setsockopt, 367 getsockname, 368 getpeername
369 sendto, 370 sendmsg, 371 recvfrom, 372 recvmsg, 373 shutdown, 375 membarrier
383 statx, 386 rseq, 403 clock_gettime64, 406 clock_getres_time64, 407 clock_nanosleep_time64, 412 utimensat_time64
421 rt_sigtimedwait_time64, 435 clone3, 436 close_range, 449 futex_waitv
```
