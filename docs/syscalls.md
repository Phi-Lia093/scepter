# Scepter syscall reference

This document records the Linux i386-compatible system call ABI exposed by
Scepter. It is derived from `include/kernel/syscall.h` and `kernel/syscall.c`.
The Linux i386 ABI is the only syscall ABI: there is no private Scepter call
range, and the kernel-internal open flags are the Linux `O_*` values directly
(`include/fs/fs.h`), so no flag-translation layer exists.  The former
`kernel/syscall_new.c`, `kernel/linux_abi.c` and their headers were merged
into / removed from `kernel/syscall.c` and `include/fs/fs.h`.

## ABI and dispatch

- Entry is `int 0x80` with the Linux i386 register convention: EAX holds the
  syscall number; EBX, ECX, EDX, ESI, EDI and EBP carry arguments 1 through 6;
  the result returns in EAX. Handlers return 0 or a negative `errno`.
- `arch/ia32/entry/isr.s` builds a `registers_t` frame on the current process's kernel
  stack, calls `syscall_handler(regs, num, arg1..arg6)`, stores the result in
  the saved EAX slot, and runs `do_signal` before returning to user mode.
- Path arguments are copied with user-pointer validation; paths are limited by
  `MAX_PATH_LEN` (256 bytes). Time64 variants exist where listed below.
- Every number defined in `include/kernel/syscall.h` is a Linux i386 syscall
  number.  Non-Linux extensions (`SYS_SWAPON_ALIAS` 452, `SYS_SWAPOFF_ALIAS`
  453, `SYS_KALLSYMS` 454) were removed; `/proc/kallsyms` is the only symbol
  lookup interface.  Unknown numbers are logged as
  `[SYSCALL] Unknown syscall number` and return `-ENOSYS`.
- All defined time64 syscall numbers have effective handlers (including the
  clock/POSIX-timer/timerfd/signal-wait/select/poll/futex/sched_rr set).
- All handlers live in `kernel/syscall.c` (plus the process/signal helpers in
  `kernel/process.c` and `kernel/signal.c`).  Linux i386 `struct` formatting
  (stat64/statx/statfs64) is done by small static helpers in `syscall.c`.
  Old-style path calls (`open`, `stat`, `mkdir`, `unlink`, `rename`, `link`,
  `symlink`, `readlink`, `chmod`, `access`, `mknod`, `chown`, `utimes`, ...)
  delegate to the same `*at` cores that back `openat`/`fstatat64`/`unlinkat`
  and friends; there is no separate `sys_*_kernel` layer.  `kernel/uaccess.c`
  implements user-pointer checks.
- The legacy flat (header-less) executable loader was removed; `execve` only
  accepts ELF32 images (validated by `exec_format_check`).

## Compatibility families and behavior

- **Identity:** only the 32-bit Linux i386 identity calls (`*32`) are provided.
  The legacy 16-bit uid/gid calls were removed. Supplementary groups are
  capped at 16 entries.
- **Process/thread creation:** `fork` produces a COW child process; `vfork`
  shares the parent address space and blocks the parent until the child
  execs or exits (exec detaches a fresh mm). `clone` with
  `CLONE_VM|CLONE_THREAD|CLONE_SIGHAND` creates a true shared-VM thread with a
  per-thread kernel stack, TLS and pending/blocked signal masks; CLONE_SETTLS,
  CLONE_PARENT_SETTID, CLONE_CHILD_SETTID and CLONE_CHILD_CLEARTID are honored
  (the i386 tls argument is a `struct user_desc`). CLONE_VM without
  CLONE_THREAD shares the mm; CLONE_PARENT and CLONE_CLEAR_SIGHAND are honored.
  `fork`/`vfork` children get their own tgid; threads share the leader tgid.
  `exit` ends the calling thread, `exit_group` ends the group; `gettid`
  returns the per-thread tid and `getpid` returns the tgid. `tkill` targets a
  tid and `tgkill` verifies the tgid. CLONE_FILES/CLONE_FS/CLONE_SIGHAND use
  reference-counted shared fd/cwd/sighand objects when set; `clone3`435
  implements set_tid/set_tid_size (root and new PID namespace), CLONE_PIDFD
  with waitid(P_PIDFD), CLONE_INTO_CGROUP, CLONE_PARENT/CLONE_CLEAR_SIGHAND and
  a separate exit_signal; `unshare`310 and `setns`346 are implemented.
  `process_vm_readv`/`process_vm_writev` stream cross-process iovec arrays with
  VMA/COW and permission checks. `wait4`/`waitid` implement WNOHANG, WUNTRACED,
  WCONTINUED, WNOWAIT, P_ALL/P_PID/P_PGID/P_PIDFD and __WALL/__WCLONE filters.
  `#!` scripts (single optional arg, recursion limit 4) and legacy a.out
  OMAGIC/NMAGIC/ZMAGIC/QMAGIC binaries execute alongside ELF32.  UTS, mount,
  IPC, PID, user, cgroup and basic network namespaces exist (see
  [linux-cap.md](linux-cap.md) for remaining isolation gaps); `/proc/self/ns/*`
  and `/proc/<pid>/ns/*` expose namespace handles. `execve` from a multithreaded
  group kills sibling threads.
- **Thread synchronization:** `futex` (and `futex_time64`) implements exact
  address/bitset WAIT/WAKE, relative WAIT and absolute WAIT_BITSET timeouts,
  exact REQUEUE/CMP_REQUEUE movement without spurious wakes, PI LOCK/UNLOCK/
  TRYLOCK with priority inheritance/handoff/deadlock checks,
  WAIT_REQUEUE_PI/CMP_REQUEUE_PI, WAKE_OP and `futex_waitv`449 with the
  24-byte waiter ABI, index return and 64-bit absolute timeout. `set_tid_address`
  records a clear-tid pointer and wakes only that address; `set_robust_list`
  (len 12)/`get_robust_list` walk robust lists on thread exit, setting
  FUTEX_OWNER_DIED/waking waiters and handling PI/death and group-exit cleanup.
  `rseq`386 registers a 32-byte-aligned area, maintains CPU ids and aborts
  `rseq_cs` critical sections to `abort_ip` on preemption/signal delivery.
  Single-CPU `sched_setaffinity`/`sched_getaffinity` accept/write CPU 0;
  RT/FIFO/RR and weighted-fair scheduling (nice + cgroup cpu.shares) are
  implemented, and ioprio is honored by the block admission scheduler.
- **IPC, events and AIO:** SysV IPC supports the Linux legacy `ipc` multiplexor
  (versioned message receive, union semun semctl, shmat return/output ABI,
  semtimedop) and direct 393–402 calls: FIFO/type/MSG_EXCEPT/MSG_COPY messages,
  semaphore blocking/timeout/SEM_UNDO/GETNCNT/GETZCNT and SHM_REMAP/SHM_LOCK/
  SHM_EXEC/STAT/INFO (SHM_HUGETLB uses locked normal pages). AIO validates the
  64-byte iocb, supports PREAD/PWRITE/PREADV/PWRITEV/FSYNC/FDSYNC/NOOP, per-
  context event rings, IOCB_FLAG_RESFD and deferred progress on the owner's
  syscall entries; `io_uring_setup`/`enter`/`register` expose classic SQ/CQ/SQE
  rings (NOP/READV/WRITEV/READ/WRITE/FSYNC). `memfd_create` supports seals and
  `F_DUPFD_CLOEXEC`; epoll auto-removes closed watches and eventfd overflow
  writers are woken by reads. Keyrings implement Linux special IDs, cumulative
  permissions, Linux DESCRIBE and keyring READ array semantics.
- **Signals:** Linux real-time signal ABI handlers, masks, alternate stacks,
  `rt_sigreturn`/`sigreturn`, `pause`, `alarm` and interval timers work.
  Per-thread pending masks, `tkill`/`tgkill`, process-wide `kill(2)` fanout,
  `rt_sigqueueinfo`178 and `rt_tgsigqueueinfo`335 (queued siginfo payloads)
  are supported; thread signal frames are placed on their mmap stacks.
- **File I/O:** open/read/write paths use Linux flag conversion. `pread` and
  `pwrite` take 32-bit offsets; `llseek` returns a 64-bit result;
  `truncate64`/`ftruncate64` reject a nonzero high word with `-EFBIG`.
  `fcntl` supports `F_DUPFD`, `F_GETFD`/`F_SETFD`, `F_GETFL`/`F_SETFL`,
  `F_GETOWN`/`F_SETOWN` and advisory locks (`F_GETLK`/`F_SETLK`/`F_SETLKW`);
  other commands return `-EINVAL`. `fcntl64` uses the same handler. `pipe2`
  supports `O_CLOEXEC`/`O_NONBLOCK`; `close_range` ignores its flags.
- **`*at` calls:** directory-fd relative names are converted to an absolute
  path using the saved path of the directory fd; `AT_FDCWD` and absolute paths
  pass through. `statx` handles `AT_EMPTY_PATH` by stating the fd. Several
  wrappers ignore optional flags (`faccessat`, `fchmodat`, `linkat`, and
  others); `renameat2` accepts only `flags == 0`.
- **Stats:** `stat64`, `fstat64`, `fstatat64`, `statfs64` and `fstatfs64` are
  available.  `lstat64` and `fstatat64` with `AT_SYMLINK_NOFOLLOW` use the
  non-following `fs_lstat` lookup; the other variants follow symlinks.
  `statx` fills the basic fields and ignores `mask`.
- **Links/symlinks:** `link`/`linkat`, `symlink`/`symlinkat` and
  `readlink`/`readlinkat` dispatch to the mounted filesystem. Only filesystems
  that implement those operations (ext2, minix3) succeed; FAT, ISO9660,
  bootvol and the pseudo filesystems do not implement links/symlinks.
  `readlink` copies at most 256 bytes.
- **Mounts:** `mount` validates the target, resolves `/dev/...`, accepts an
  empty type or `auto` to probe the volume and supports `MS_BIND` directory
  bind mounts. `umount2` maps to `umount` and ignores its flags; mount
  propagation and recursive bind remain incomplete.
- **Time:** `time`, `gettimeofday`, `settimeofday` (root-only),
  `clock_gettime`/`clock_getres`/`clock_settime`, `clock_nanosleep`
  (REALTIME/MONOTONIC; `TIMER_ABSTIME` is handled), `nanosleep`,
  `utime`/`utimes`/`utimensat`, `adjtimex`/`clock_adjtime`, POSIX timers
  (`timer_create`/`settime`/`gettime`/`getoverrun`/`delete`) and
  `timerfd_create`/`settime`/`gettime` exist.  Their time64 variants
  (`clock_gettime64`, `clock_settime64`, `clock_adjtime64`,
  `clock_getres_time64`, `clock_nanosleep_time64`, `timer_gettime64`,
  `timer_settime64`, `timerfd_gettime64`, `timerfd_settime64`,
  `utimensat_time64`, `rt_sigtimedwait_time64`, `pselect6_time64`,
  `ppoll_time64`, `futex_time64`, `sched_rr_get_interval_time64`) use the
  Linux i386 time64 layouts.  `adjtimex`/`clock_adjtime`/`clock_adjtime64` provide status, frequency,
  maxerror/esterror, time constant, TAI and tick fields plus offset stepping
  and frequency slewing; POSIX timers implement SIGEV_NONE/SIGEV_SIGNAL/
  SIGEV_THREAD_ID (plain SIGEV_THREAD is userspace-emulated; kernel EINVAL as
  Linux). `setitimer`/`getitimer` support `ITIMER_REAL`, `ITIMER_VIRTUAL` and
  `ITIMER_PROF`.
- **Memory:** `brk`, `mmap2` (page-granular offset), `munmap`, `mremap` and
  `mprotect` operate on the VMA layer.  File-backed mappings use the unified
  `mm/pagecache.c` page cache: `MAP_SHARED` pages are coherent with
  `read`/`pread`/`write`/`pwrite` and other mappings, while `MAP_PRIVATE`
  faults copy into anonymous COW pages.  `msync`/`fsync`/`fdatasync`/`sync`
  write back dirty cache pages, `MADV_DONTNEED` zaps PTEs without discarding
  cached file data, and `MADV_REMOVE` plus `FALLOC_FL_PUNCH_HOLE` zero/punch
  tmpfs ranges.  `readahead` and `MADV_WILLNEED` populate the cache and
  `mincore` reports mapped/cached pages.  `MADV_HUGEPAGE`/`MADV_NOHUGEPAGE`
  set hugepage VMA policy; eligible private anonymous faults allocate
  physically contiguous 2 MiB/4 MiB blocks tracked by `mm/hugepage.c` (also
  shown as `AnonHugePages` in `/proc/meminfo`).  `mlock`/`munlock`/
  `mlockall`/`MAP_LOCKED` enforce `RLIMIT_MEMLOCK`; as on Linux, locks are
  not inherited by fork and are cleared by exec.  `membarrier` supports only
  the query command; `getcpu` reports CPU/node zero; NUMA/SMP memory policy
  calls are intentionally excluded (single CPU/node).
- **No-op/compatibility calls:** `fadvise64`/`fadvise64_64` accept their
  arguments without policy hints; `syncfs` calls `sync`; `sync_file_range`
  flushes the file (ignores its range); `fsync`/`fdatasync` flush dirty
  page-cache pages; `personality`
  stores and returns the previous value; `prctl` covers only the subset
  documented in [linux-cap.md](linux-cap.md) and [security.md](security.md),
  not the full option set. `sethostname`/`setdomainname` require CAP_SYS_ADMIN
  and copy at most 64 characters.
- **Sysinfo/rlimits:** `sysinfo` reports uptime, real-buddy total/free RAM
  (DMA + lowmem + highmem), process count and zero load/swap; its 32-bit
  `totalram`/`freeram` ABI fields clamp rather than wrap above 4 GiB (the
  `/proc/meminfo` view reports the full usable total in kB). `getrusage`
  reports self times and reaped-child accounting;
  `getrlimit`/`setrlimit`/`prlimit64` operate on per-task limits.
  `reboot` requires CAP_SYS_ADMIN, validates Linux reboot magic values, powers off via
  the QEMU ACPI port or resets through the keyboard controller; other commands
  fall through to a halt loop.
- **File offset and time width:** the legacy user ABI is 32-bit; `llseek`
  and the time64 variants provide 64-bit values. `statx` and tmpfs carry
  64-bit seconds and nanosecond timestamps; on-disk ext2/minix/FAT timestamp
  fields retain the Linux 2.6.32 formats. Filesystem support determines
  whether a given metadata call succeeds.

## Unsupported interfaces

See [linux-cap.md](linux-cap.md) for the x86 UAPI support audit (what the
vendored Linux headers promise versus what this kernel implements).

`AF_INET`/`AF_INET6` TCP, UDP and raw sockets, `AF_PACKET` with a complete
classic-BPF interpreter, fanout, auxdata and TPACKET_V1/V2/V3 RX/TX rings,
`AF_NETLINK` (`NETLINK_ROUTE` plus usersock/generic/uevent pass-through), and
`AF_UNIX` socketpair, filesystem/abstract names and datagrams are implemented
through both `socketcall` and direct syscalls; `sendmmsg`/`recvmmsg` work for
`mmsghdr` arrays. Networking state (interfaces, primary/secondary addresses,
routes, policy rules, ARP/NDP, DHCPv4/DHCPv6 and netlink) is per network
namespace; IPv6 adds DAD, forwarding, fragment reassembly and IA_PD (see
[net.md](net.md)). Admin/security coverage includes `syslog` console levels,
real per-task `ioperm`/`iopl`, `vhangup`, `pivot_root`, `kexec_load`,
`sysfs`/`bdflush`/`idle`/`query_module`, `/proc/sys` and `_sysctl`,
`perf_event_open` software/hardware/group/sampling/read_format events, `bpf`
maps and eBPF socket programs, stacked cBPF `seccomp` filters, keyring graph
and permission operations, UID/GID userns mapping, capability-based VFS DAC
and `CAP_*` enforcement, and sysfs/debugfs/tracefs/securityfs pseudo
filesystems. BusyBox internal TLS intentionally does not validate
certificates. Shared-VM threads,
shared CLONE_FILES/CLONE_FS/CLONE_SIGHAND objects, `gettid`, `tkill`/`tgkill`,
`kill` fanout, `rt_sigqueueinfo`/`rt_tgsigqueueinfo`, `exit_group`, futex
WAIT/WAKE/REQUEUE/PI/WAKE_OP and `futex_waitv`, robust-list exit walking, rseq
abort/restart, clone3 set_tid/pidfd/cgroup/exit_signal, vfork/process_vm,
scripts/a.out exec, namespaces with `/proc/<pid>/ns` handles and `setns`,
exec sibling termination and single-CPU affinity stubs are implemented.
System V IPC, POSIX message queues, AIO, `epoll`/`eventfd`/`timerfd`/
`signalfd`, `inotify`/`fanotify`, keyctl and cgroupfs are implemented as
documented in [linux-cap.md](linux-cap.md). Not implemented: `openat2`,
`arch_prctl`, io_uring, memfd and other post-baseline interfaces; `vm86`,
`vm86old` and `modify_ldt` intentionally return `-ENOSYS` and are marked
unsupported in the table below; full namespace isolation, mount propagation
and cgroup controller semantics remain partial. Unknown syscall numbers return
`-ENOSYS`.
`clone` without CLONE_THREAD remains a COW process. The classic `mmap` syscall
(90) and `mmap2` (192) are both defined. There is no legacy 16-bit uid/gid
ABI.

## Syscall table

The table is sorted by Linux i386 syscall number. `Dispatch target` is the C
handler called from `syscall_handler`; aliases share the same target. Names are
shown without the `SYS_` prefix.
| Nr | Syscall | Dispatch target |
|---:|---|---|
| 1 | `EXIT` | `sys_exit` |
| 2 | `FORK` | `sys_fork` |
| 3 | `READ` | `sys_read` |
| 4 | `WRITE` | `sys_write` |
| 5 | `OPEN` | `sys_open` |
| 6 | `CLOSE` | `sys_close` |
| 7 | `WAITPID` | `sys_wait4` |
| 8 | `CREAT` | `sys_open` |
| 9 | `LINK` | `sys_link` |
| 10 | `UNLINK` | `sys_unlink` |
| 11 | `EXECVE` | `sys_execve` |
| 12 | `CHDIR` | `sys_chdir` |
| 13 | `TIME` | `sys_time` |
| 14 | `MKNOD` | `sys_mknod` |
| 15 | `CHMOD` | `sys_chmod` |
| 19 | `LSEEK` | `sys_lseek` |
| 20 | `GETPID` | `sys_getpid` |
| 21 | `MOUNT` | `sys_mount` |
| 22 | `UMOUNT` | `sys_umount` |
| 27 | `ALARM` | `sys_alarm` |
| 29 | `PAUSE` | `sys_pause` |
| 30 | `UTIME` | `sys_utime` |
| 33 | `ACCESS` | `sys_access` |
| 34 | `NICE` | `sys_nice` |
| 36 | `SYNC` | `sys_sync` |
| 37 | `KILL` | `sys_kill` |
| 38 | `RENAME` | `sys_rename` |
| 39 | `MKDIR` | `sys_mkdir` |
| 40 | `RMDIR` | `sys_rmdir` |
| 41 | `DUP` | `sys_dup` |
| 42 | `PIPE` | `sys_pipe` |
| 43 | `TIMES` | `sys_times` |
| 45 | `BRK` | `sys_brk` |
| 52 | `UMOUNT2` | `sys_umount2` |
| 54 | `IOCTL` | `sys_ioctl` |
| 55 | `FCNTL` | `sys_fcntl` |
| 57 | `SETPGID` | `sys_setpgid` |
| 60 | `UMASK` | `sys_umask` |
| 61 | `CHROOT` | `sys_chroot` |
| 63 | `DUP2` | `sys_dup2` |
| 64 | `GETPPID` | `sys_getppid` |
| 65 | `GETPGRP` | `sys_getpgrp` |
| 66 | `SETSID` | `sys_setsid` |
| 74 | `SETHOSTNAME` | `sys_sethostname` |
| 75 | `SETRLIMIT` | `sys_setrlimit` |
| 76 | `GETRLIMIT` | `sys_getrlimit` |
| 77 | `GETRUSAGE` | `sys_getrusage` |
| 78 | `GETTIMEOFDAY` | `sys_gettimeofday` |
| 79 | `SETTIMEOFDAY` | `sys_settimeofday` |
| 82 | `SELECT` | `sys_select` |
| 83 | `SYMLINK` | `sys_symlink` |
| 85 | `READLINK` | `sys_readlink` |
| 88 | `REBOOT` | `sys_reboot` |
| 91 | `MUNMAP` | `sys_munmap` |
| 92 | `TRUNCATE` | `sys_truncate` |
| 93 | `FTRUNCATE` | `sys_ftruncate` |
| 94 | `FCHMOD` | `sys_fchmod` |
| 96 | `GETPRIORITY` | `sys_getpriority` |
| 97 | `SETPRIORITY` | `sys_setpriority` |
| 102 | `SOCKETCALL` | `sock_sys_socketcall` |
| 104 | `SETITIMER` | `sys_setitimer` |
| 105 | `GETITIMER` | `sys_getitimer` |
| 114 | `WAIT4` | `sys_wait4` |
| 116 | `SYSINFO` | `sys_sysinfo` |
| 118 | `FSYNC` | `sys_fsync` |
| 119 | `SIGRETURN` | `sys_sigreturn` |
| 120 | `CLONE` | `sys_clone` |
| 121 | `SETDOMAINNAME` | `sys_setdomainname` |
| 122 | `UNAME` | `sys_uname` |
| 125 | `MPROTECT` | `sys_mprotect` |
| 132 | `GETPGID` | `sys_getpgid` |
| 133 | `FCHDIR` | `sys_fchdir` |
| 136 | `PERSONALITY` | `sys_personality` |
| 140 | `LLSEEK` | `sys_llseek` |
| 143 | `FLOCK` | `sys_flock` |
| 145 | `READV` | `sys_readv` |
| 146 | `WRITEV` | `sys_writev` |
| 147 | `GETSID` | `sys_getsid` |
| 148 | `FDATASYNC` | `sys_fdatasync` |
| 150 | `MLOCK` | `sys_mlock` |
| 151 | `MUNLOCK` | `sys_munlock` |
| 152 | `MLOCKALL` | `sys_mlockall` |
| 153 | `MUNLOCKALL` | `sys_munlockall` |
| 154 | `SCHED_SETPARAM` | `sys_sched_setparam` |
| 155 | `SCHED_GETPARAM` | `sys_sched_getparam` |
| 157 | `SCHED_GETSCHEDULER` | `sys_sched_getscheduler` |
| 158 | `SCHED_YIELD` | `sys_sched_yield` |
| 159 | `SCHED_GET_PRIORITY_MAX` | `sys_sched_get_priority_max` |
| 160 | `SCHED_GET_PRIORITY_MIN` | `sys_sched_get_priority_min` |
| 161 | `SCHED_RR_GET_INTERVAL` | `sys_sched_rr_get_interval` |
| 162 | `NANOSLEEP_LINUX` | `sys_nanosleep` |
| 168 | `POLL` | `sys_poll` |
| 172 | `PRCTL` | `sys_prctl` |
| 173 | `RT_SIGRETURN` | `sys_rt_sigreturn` |
| 174 | `RT_SIGACTION` | `sys_rt_sigaction` |
| 175 | `RT_SIGPROCMASK` | `sys_rt_sigprocmask` |
| 176 | `RT_SIGPENDING` | `sys_rt_sigpending` |
| 177 | `RT_SIGTIMEDWAIT` | `sys_rt_sigtimedwait` |
| 179 | `RT_SIGSUSPEND` | `sys_rt_sigsuspend` |
| 180 | `PREAD` | `sys_pread` |
| 181 | `PWRITE` | `sys_pwrite` |
| 183 | `GETCWD` | `sys_getcwd` |
| 186 | `SIGALTSTACK` | `sys_sigaltstack` |
| 187 | `SENDFILE` | `sys_sendfile` |
| 190 | `VFORK` | `sys_vfork` |
| 191 | `UGETRLIMIT` | `sys_getrlimit` |
| 192 | `MMAP2` | `sys_mmap` |
| 193 | `TRUNCATE64` | `sys_truncate64` |
| 194 | `FTRUNCATE64` | `sys_ftruncate64` |
| 195 | `STAT64` | `sys_stat64` |
| 196 | `LSTAT64` | `sys_stat64` |
| 197 | `FSTAT64` | `sys_fstat64` |
| 198 | `LCHOWN32` | `sys_lchown` |
| 199 | `GETUID32` | `sys_getuid` |
| 200 | `GETGID32` | `sys_getgid` |
| 201 | `GETEUID32` | `sys_geteuid` |
| 202 | `GETEGID32` | `sys_getegid` |
| 203 | `SETREUID32` | `sys_setreuid` |
| 204 | `SETREGID32` | `sys_setregid` |
| 205 | `GETGROUPS32` | `sys_getgroups` |
| 206 | `SETGROUPS32` | `sys_setgroups` |
| 207 | `FCHOWN32` | `sys_fchown` |
| 208 | `SETRESUID32` | `sys_setresuid` |
| 209 | `GETRESUID32` | `sys_getresuid` |
| 210 | `SETRESGID32` | `sys_setresgid` |
| 211 | `GETRESGID32` | `sys_getresgid` |
| 212 | `CHOWN32` | `sys_chown` |
| 213 | `SETUID32` | `sys_setuid` |
| 214 | `SETGID32` | `sys_setgid` |
| 215 | `SETFSUID32` | `sys_setfsuid` |
| 216 | `SETFSGID32` | `sys_setfsgid` |
| 220 | `GETDENTS64` | `sys_getdents64` |
| 224 | `GETTID` | `syscall_handler` inline |
| 240 | `FUTEX` | `sys_futex` |
| 241 | `SCHED_SETAFFINITY` | `sys_sched_setaffinity` |
| 242 | `SCHED_GETAFFINITY` | `sys_sched_getaffinity` |
| 243 | `SET_THREAD_AREA` | `sys_set_thread_area` |
| 244 | `GET_THREAD_AREA` | `sys_get_thread_area` |
| 250 | `FADVISE64` | `sys_fadvise64` |
| 252 | `EXIT_GROUP` | `sys_exit_group` |
| 258 | `SET_TID_ADDRESS` | `sys_set_tid_address` |
| 265 | `CLOCK_GETTIME` | `sys_clock_gettime` |
| 266 | `CLOCK_GETRES` | `sys_clock_getres` |
| 267 | `CLOCK_NANOSLEEP` | `sys_clock_nanosleep` |
| 268 | `STATFS64` | `sys_statfs64` |
| 269 | `FSTATFS64` | `sys_fstatfs64` |
| 270 | `TGKILL` | `sys_tgkill` |
| 271 | `UTIMES` | `sys_utimes` |
| 295 | `OPENAT` | `sys_openat` |
| 296 | `MKDIRAT` | `sys_mkdirat` |
| 297 | `MKNODAT` | `sys_mknodat` |
| 298 | `FCHOWNAT` | `sys_fchownat` |
| 299 | `FUTIMESAT` | `sys_futimesat` |
| 300 | `FSTATAT64` | `sys_fstatat64` |
| 301 | `UNLINKAT` | `sys_unlinkat` |
| 302 | `RENAMEAT` | `sys_renameat` |
| 303 | `LINKAT` | `sys_linkat` |
| 304 | `SYMLINKAT` | `sys_symlinkat` |
| 305 | `READLINKAT` | `sys_readlinkat` |
| 306 | `FCHMODAT` | `sys_fchmodat` |
| 307 | `FACCESSAT` | `sys_faccessat` |
| 311 | `SET_ROBUST_LIST` | `sys_set_robust_list` |
| 312 | `GET_ROBUST_LIST` | `sys_get_robust_list` |
| 318 | `GETCPU` | `sys_getcpu` |
| 320 | `UTIMENSAT` | `sys_utimensat` |
| 330 | `DUP3` | `sys_dup3` |
| 331 | `PIPE2` | `sys_pipe2` |
| 337 | `RECVMMSG` | `sock_sys_recvmmsg` |
| 345 | `SENDMMSG` | `sock_sys_sendmmsg` |
| 340 | `PRLIMIT64` | `sys_prlimit64` |
| 344 | `SYNCFS` | `sys_syncfs` |
| 353 | `RENAMEAT2` | `sys_renameat2` |
| 354 | `SECCOMP` | `sys_seccomp` |
| 357 | `BPF` | `sys_bpf` |
| 355 | `GETRANDOM` | `sys_getrandom` |
| 359 | `SOCKET` | `sock_sys_socket` |
| 360 | `SOCKETPAIR` | `sock_sys_socketpair` |
| 361 | `BIND` | `sock_sys_bind` |
| 362 | `CONNECT` | `sock_sys_connect` |
| 363 | `LISTEN` | `sock_sys_listen` |
| 364 | `ACCEPT4` | `sock_sys_accept4` |
| 365 | `GETSOCKOPT` | `sock_sys_getsockopt` |
| 366 | `SETSOCKOPT` | `sock_sys_setsockopt` |
| 367 | `GETSOCKNAME` | `sock_sys_getsockname` |
| 368 | `GETPEERNAME` | `sock_sys_getpeername` |
| 369 | `SENDTO` | `sock_sys_sendto` |
| 370 | `SENDMSG` | `sock_sys_sendmsg` |
| 371 | `RECVFROM` | `sock_sys_recvfrom` |
| 372 | `RECVMSG` | `sock_sys_recvmsg` |
| 373 | `SHUTDOWN` | `sock_sys_shutdown` |
| 375 | `MEMBARRIER` | `sys_membarrier` |
| 383 | `STATX` | `sys_statx` |
| 403 | `CLOCK_GETTIME64` | `sys_clock_gettime64` |
| 404 | `CLOCK_SETTIME64` | `sys_clock_settime64` |
| 405 | `CLOCK_ADJTIME64` | `sys_clock_adjtime64` |
| 406 | `CLOCK_GETRES_TIME64` | `sys_clock_getres_time64` |
| 407 | `CLOCK_NANOSLEEP_TIME64` | `sys_clock_nanosleep_time64` |
| 408 | `TIMER_GETTIME64` | `sys_timer_gettime64` |
| 409 | `TIMER_SETTIME64` | `sys_timer_settime64` |
| 410 | `TIMERFD_GETTIME64` | `sys_timerfd_gettime64` |
| 411 | `TIMERFD_SETTIME64` | `sys_timerfd_settime64` |
| 412 | `UTIMENSAT_TIME64` | `sys_utimensat_time64` |
| 413 | `PSELECT6_TIME64` | `sys_pselect6_time64` |
| 414 | `PPOLL_TIME64` | `sys_ppoll_time64` |
| 421 | `RT_SIGTIMEDWAIT_TIME64` | `sys_rt_sigtimedwait_time64` |
| 422 | `FUTEX_TIME64` | `sys_futex_time64` |
| 423 | `SCHED_RR_GET_INTERVAL_TIME64` | `sys_sched_rr_get_interval_time64` |
| 436 | `CLOSE_RANGE` | `sys_close_range` |


## Phase 1–4 dispatch additions

The following numbers were added during the legacy/thread/UAPI completion phases. Remaining gaps for these and baseline calls are tracked in [syscall-plan.md](syscall-plan.md); entry here means the number is recognized by `syscall_handler` rather than reaching the unknown-syscall path.

| Nr | Syscall | Phase-added dispatch |
| --- | --- | --- |
| 0 | `RESTART_SYSCALL` | yes |
| 16 | `LCHOWN` | yes |
| 17 | `BREAK` | yes |
| 18 | `OLDSTAT` | yes |
| 23 | `SETUID` | yes |
| 24 | `GETUID` | yes |
| 25 | `STIME` | yes |
| 26 | `PTRACE` | yes |
| 28 | `OLDFSTAT` | yes |
| 31 | `STTY` | yes |
| 32 | `GTTY` | yes |
| 35 | `FTIME` | yes |
| 44 | `PROF` | yes |
| 46 | `SETGID` | yes |
| 47 | `GETGID` | yes |
| 48 | `SIGNAL` | yes |
| 49 | `GETEUID` | yes |
| 50 | `GETEGID` | yes |
| 51 | `ACCT` | yes |
| 53 | `LOCK` | yes |
| 56 | `MPX` | yes |
| 58 | `ULIMIT` | yes |
| 59 | `OLDOLDUNAME` | yes |
| 62 | `USTAT` | yes |
| 67 | `SIGACTION` | yes |
| 68 | `SGETMASK` | yes |
| 69 | `SSETMASK` | yes |
| 70 | `SETREUID` | yes |
| 71 | `SETREGID` | yes |
| 72 | `SIGSUSPEND` | yes |
| 73 | `SIGPENDING` | yes |
| 80 | `GETGROUPS` | yes |
| 81 | `SETGROUPS` | yes |
| 84 | `OLDLSTAT` | yes |
| 86 | `USELIB` | yes |
| 87 | `SWAPON` | yes |
| 89 | `READDIR` | yes |
| 90 | `MMAP` | yes |
| 95 | `FCHOWN` | yes |
| 98 | `PROFIL` | yes |
| 99 | `STATFS` | yes |
| 100 | `FSTATFS` | yes |
| 101 | `IOPERM` | yes |
| 103 | `SYSLOG` | yes |
| 106 | `STAT` | yes |
| 107 | `LSTAT` | yes |
| 108 | `FSTAT` | yes |
| 109 | `OLDUNAME` | yes |
| 110 | `IOPL` | yes |
| 111 | `VHANGUP` | yes |
| 112 | `IDLE` | yes |
| 113 | `VM86OLD` | no (intentionally -ENOSYS) |
| 115 | `SWAPOFF` | yes |
| 117 | `IPC` | yes |
| 123 | `MODIFY_LDT` | no (intentionally -ENOSYS) |
| 124 | `ADJTIMEX` | yes |
| 126 | `SIGPROCMASK` | yes |
| 127 | `CREATE_MODULE` | yes |
| 128 | `INIT_MODULE` | yes |
| 129 | `DELETE_MODULE` | yes |
| 130 | `GET_KERNEL_SYMS` | yes |
| 131 | `QUOTACTL` | yes |
| 134 | `BDFLUSH` | yes |
| 135 | `SYSFS` | yes |
| 137 | `AFS_SYSCALL` | yes |
| 138 | `SETFSUID` | yes |
| 139 | `SETFSGID` | yes |
| 141 | `GETDENTS` | yes |
| 142 | `_NEWSELECT` | yes |
| 144 | `MSYNC` | yes |
| 149 | `_SYSCTL` | yes |
| 156 | `SCHED_SETSCHEDULER` | yes |
| 163 | `MREMAP` | yes |
| 164 | `SETRESUID` | yes |
| 165 | `GETRESUID` | yes |
| 166 | `VM86` | no (intentionally -ENOSYS) |
| 167 | `QUERY_MODULE` | yes |
| 169 | `NFSSERVCTL` | yes |
| 170 | `SETRESGID` | yes |
| 171 | `GETRESGID` | yes |
| 178 | `RT_SIGQUEUEINFO` | yes |
| 182 | `CHOWN` | yes |
| 184 | `CAPGET` | yes |
| 185 | `CAPSET` | yes |
| 188 | `GETPMSG` | yes |
| 189 | `PUTPMSG` | yes |
| 217 | `PIVOT_ROOT` | yes |
| 218 | `MINCORE` | yes |
| 219 | `MADVISE1` | yes |
| 221 | `FCNTL64` | yes |
| 225 | `READAHEAD` | yes |
| 226 | `SETXATTR` | yes |
| 227 | `LSETXATTR` | yes |
| 228 | `FSETXATTR` | yes |
| 229 | `GETXATTR` | yes |
| 230 | `LGETXATTR` | yes |
| 231 | `FGETXATTR` | yes |
| 232 | `LISTXATTR` | yes |
| 233 | `LLISTXATTR` | yes |
| 234 | `FLISTXATTR` | yes |
| 235 | `REMOVEXATTR` | yes |
| 236 | `LREMOVEXATTR` | yes |
| 237 | `FREMOVEXATTR` | yes |
| 238 | `TKILL` | yes |
| 239 | `SENDFILE64` | yes |
| 245 | `IO_SETUP` | yes |
| 246 | `IO_DESTROY` | yes |
| 247 | `IO_GETEVENTS` | yes |
| 248 | `IO_SUBMIT` | yes |
| 249 | `IO_CANCEL` | yes |
| 253 | `LOOKUP_DCOOKIE` | yes |
| 254 | `EPOLL_CREATE` | yes |
| 255 | `EPOLL_CTL` | yes |
| 256 | `EPOLL_WAIT` | yes |
| 257 | `REMAP_FILE_PAGES` | yes |
| 259 | `TIMER_CREATE` | yes |
| 260 | `TIMER_SETTIME` | yes |
| 261 | `TIMER_GETTIME` | yes |
| 262 | `TIMER_GETOVERRUN` | yes |
| 263 | `TIMER_DELETE` | yes |
| 264 | `CLOCK_SETTIME` | yes |
| 272 | `FADVISE64_64` | yes |
| 273 | `VSERVER` | yes |
| 277 | `MQ_OPEN` | yes |
| 278 | `MQ_UNLINK` | yes |
| 279 | `MQ_TIMEDSEND` | yes |
| 280 | `MQ_TIMEDRECEIVE` | yes |
| 281 | `MQ_NOTIFY` | yes |
| 282 | `MQ_GETSETATTR` | yes |
| 283 | `KEXEC_LOAD` | yes |
| 284 | `WAITID` | yes |
| 286 | `ADD_KEY` | yes |
| 287 | `REQUEST_KEY` | yes |
| 288 | `KEYCTL` | yes |
| 289 | `IOPRIO_SET` | yes |
| 290 | `IOPRIO_GET` | yes |
| 291 | `INOTIFY_INIT` | yes |
| 292 | `INOTIFY_ADD_WATCH` | yes |
| 293 | `INOTIFY_RM_WATCH` | yes |
| 308 | `PSELECT6` | yes |
| 309 | `PPOLL` | yes |
| 310 | `UNSHARE` | yes |
| 313 | `SPLICE` | yes |
| 314 | `SYNC_FILE_RANGE` | yes |
| 315 | `TEE` | yes |
| 316 | `VMSPLICE` | yes |
| 319 | `EPOLL_PWAIT` | yes |
| 321 | `SIGNALFD` | yes |
| 322 | `TIMERFD_CREATE` | yes |
| 323 | `EVENTFD` | yes |
| 324 | `FALLOCATE` | yes |
| 325 | `TIMERFD_SETTIME` | yes |
| 326 | `TIMERFD_GETTIME` | yes |
| 327 | `SIGNALFD4` | yes |
| 328 | `EVENTFD2` | yes |
| 329 | `EPOLL_CREATE1` | yes |
| 332 | `INOTIFY_INIT1` | yes |
| 333 | `PREADV` | yes |
| 334 | `PWRITEV` | yes |
| 335 | `RT_TGSIGQUEUEINFO` | yes |
| 336 | `PERF_EVENT_OPEN` | yes |
| 338 | `FANOTIFY_INIT` | yes |
| 339 | `FANOTIFY_MARK` | yes |
| 341 | `NAME_TO_HANDLE_AT` | yes |
| 342 | `OPEN_BY_HANDLE_AT` | yes |
| 343 | `CLOCK_ADJTIME` | yes |
| 346 | `SETNS` | yes |
| 347 | `PROCESS_VM_READV` | yes |
| 348 | `PROCESS_VM_WRITEV` | yes |
| 354 | `SECCOMP` | yes |
| 357 | `BPF` | yes |
| 386 | `RSEQ` | yes |
| 435 | `CLONE3` | yes |
| 449 | `FUTEX_WAITV` | yes |
