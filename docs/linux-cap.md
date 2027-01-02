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
| Process lifecycle and IDs | `fork`2 `vfork`190 `clone`120 `execve`11 `exit`1 `exit_group`252 `waitpid`7 `wait4`114 `getpid`20 `getppid`64 `getpgrp`65 `getpgid`132 `setpgid`57 `getsid`147 `setsid`66 `getuid32`199 `getgid32`200 `geteuid32`201 `getegid32`202 `setreuid32`203 `setregid32`204 `getgroups32`205 `setgroups32`206 `setresuid32`208 `getresuid32`209 `setresgid32`210 `getresgid32`211 `setuid32`213 `setgid32`214 `setfsuid32`215 `setfsgid32`216 `set_tid_address`258 `set_thread_area`243 `get_thread_area`244 `personality`136 `unshare`310 plus legacy uid/gid wrappers | Namespace isolation remains incomplete (see Security row); PID-namespace group/session edge translation is partial. `vfork` shares the parent address space and blocks the parent until exec/exit; `process_vm_readv`/`process_vm_writev` work cross-process with independent-streaming iovec arrays, target VMA/COW handling and ptrace-style permission checks; `wait4`/`waitid` implement WNOHANG/WUNTRACED/WCONTINUED/WNOWAIT, P_ALL/P_PID/P_PGID/P_PIDFD, `__WALL`/`__WCLONE` clone-child filters and custom `exit_signal`; `#!` scripts (single optional arg, recursion limit 4) and legacy i386 a.out (OMAGIC/NMAGIC/ZMAGIC/QMAGIC) execute alongside ELF32. |
| Threads | `clone`120 with CLONE_VM/CLONE_THREAD/CLONE_SIGHAND, CLONE_FILES/CLONE_FS shared refcounted objects, CLONE_SETTLS, parent/child set-tid/clear-tid, CLONE_PARENT/CLONE_CLEAR_SIGHAND; `gettid`224 `tkill`238 `tgkill`270 `rt_tgsigqueueinfo`335; `futex`240/time64 (exact address/bitset WAIT/WAKE, REQUEUE/CMP_REQUEUE, PI LOCK/UNLOCK/TRYLOCK with priority inheritance and handoff, WAIT_REQUEUE_PI/CMP_REQUEUE_PI, WAKE_OP); `futex_waitv`449; `set_tid_address`258; `set_robust_list`311 `get_robust_list`312; `rseq`386; `sched_setaffinity`241 `sched_getaffinity`242 | Affinity remains a single-CPU CPU-0 mask (SMP/NUMA policy intentionally excluded). Futex waiters are matched by exact address/bitset with exact wake/requeue counts, relative/absolute timeouts, 24-byte `futex_waitv` entries returning the woken index, PI priority boosting/handoff/deadlock checks and robust-list OWNER_DIED/PI death handling; rseq maintains CPU ids and aborts to `rseq_cs.abort_ip` on preemption/signals; clone3 implements `set_tid`/`set_tid_size` (root and new PID namespace), `CLONE_PIDFD` + `waitid(P_PIDFD)`, `CLONE_INTO_CGROUP`, CLONE_PARENT/CLEAR_SIGHAND and a separate `exit_signal`. |
| Scheduling / limits / accounting | `nice`34 `getpriority`96 `setpriority`97 `sched_setparam`154 `sched_getparam`155 `sched_getscheduler`157 `sched_yield`158 `sched_get_priority_max`159 `sched_get_priority_min`160 `sched_rr_get_interval`161 `getrlimit`76 `setrlimit`75 `ugetrlimit`191 `getrusage`77 `times`43 `sysinfo`116 `getcpu`318 `sched_setaffinity`241 `sched_getaffinity`242 `ioprio_set`289 `ioprio_get`290 `ulimit`58 | RT scheduling classes SCHED_FIFO/SCHED_RR use priority runqueues, with FIFO non-preemption and RR 100 ms quantum; SCHED_OTHER/BATCH use weighted fair vruntime driven by nice and cgroup `cpu.shares`, while SCHED_IDLE runs only when nothing fair is runnable. `sched_setscheduler`/`sched_setparam` enforce CAP_SYS_NICE, RLIMIT_RTPRIO and SCHED_RESET_ON_FORK; `ioprio_set/get` are validated and honored by the block-layer I/O admission scheduler (RT > BE/NONE > IDLE); `ulimit` implements legacy UL_GETFSIZE/UL_SETFSIZE. Single CPU with no NUMA/SMP or multi-CPU affinity policy. |
| Signals | `kill`37 `tkill`238 `tgkill`270 `rt_sigqueueinfo`178 `rt_tgsigqueueinfo`335 `sigaltstack`186 `sigreturn`119 `rt_sigreturn`173 `rt_sigaction`174 `rt_sigprocmask`175 `rt_sigpending`176 `rt_sigtimedwait`177 `rt_sigsuspend`179 `pause`29 `alarm`27 `setitimer`104 `getitimer`105; old `signal`48 `sigaction`67 `sigprocmask`126 `sigsuspend`72 `sigpending`73 `sgetmask`68 `ssetmask`69; `signalfd`321 `signalfd4`327 | — |
| Time and timers | `time`13 `gettimeofday`78 `settimeofday`79 `clock_gettime`265 `clock_getres`266 `clock_nanosleep`267 `nanosleep`162 `stime`25 `ftime`35 `clock_settime`264 `utime`30 `utimes`271 `futimesat`299 `utimensat`320 `times`43 `alarm`27 `setitimer`104 `getitimer`105; POSIX timers `timer_create`259 `timer_settime`260 `timer_gettime`261 `timer_getoverrun`262 `timer_delete`263; `timerfd_create`322 `timerfd_settime`325 `timerfd_gettime`326 | — |
| Memory | `brk`45 `mmap`90 `mmap2`192 `munmap`91 `mprotect`125 `msync`144 `mremap`163 `mincore`218 `madvise`/`madvise1`219 `remap_file_pages`257 `readahead`225 `mlock`150 `munlock`151 `mlockall`152 `munlockall`153 `fallocate`324 | NUMA/SMP memory policy is intentionally not implemented (single CPU/node; `mbind`274 `get_mempolicy`275 `set_mempolicy`276 `migrate_pages`294 `move_pages`317 are excluded rather than emulated). |
| Files, directories, metadata | `open`5 `openat`295 `creat`8 `close`6 `read`3 `write`4 `pread64`180 `pwrite64`181 `readv`145 `writev`146 `preadv`333 `pwritev`334 `lseek`19 `_llseek`140 `stat64`195 `lstat64`196 `fstat64`197 `fstatat64`300 `statfs64`268 `fstatfs64`269 `truncate`92 `ftruncate`93 `truncate64`193 `ftruncate64`194 `dup`41 `dup2`63 `dup3`330 `fcntl`55 `fcntl64`221 `flock`143 `ioctl`54 `umask`60 `access`33 `faccessat`307 `chmod`15 `fchmod`94 `fchmodat`306 `chown32`212 `lchown32`198 `fchown32`207 `fchownat`298 `mkdir`39 `mkdirat`296 `rmdir`40 `unlink`10 `unlinkat`301 `rename`38 `renameat`302 `link`9 `linkat`303 `symlink`83 `symlinkat`304 `readlink`85 `readlinkat`305 `mknod`14 `mknodat`297 `chdir`12 `fchdir`133 `getcwd`183 `chroot`61 `sync`36 `fsync`118 `fdatasync`148 `mount`21 `umount`22 `umount2`52 `swapon`87 `swapoff`115 `fadvise64`250 `sendfile`187 `getdents64`220 `splice`313 `sync_file_range`314 `remap_file_pages`257 `inotify_init`291 `inotify_add_watch`292 `inotify_rm_watch`293 `inotify_init1`332; xattrs `setxattr`226 `lsetxattr`227 `fsetxattr`228 `getxattr`229 `lgetxattr`230 `fgetxattr`231 `listxattr`232 `llistxattr`233 `flistxattr`234 `removexattr`235 `lremovexattr`236 `fremovexattr`237; old `stat`106 `lstat`107 `fstat`108 `oldstat`18 `oldfstat`28 `oldlstat`84 `statfs`99 `fstatfs`100 `readdir`89 `getdents`141 `_newselect`142 `sendfile64`239 `fadvise64_64`272 | xattrs are an in-memory path-keyed store, not per-inode filesystem metadata; no ACLs, security labels, quota, leases, dnotify, full fcntl commands, file handles or inode-backed xattrs; `splice`/`tee`/`vmsplice` are not true zero-copy and have subset flag/offset semantics; `sync_file_range` ignores its range; `fadvise64*` has no page-cache policy; inotify/fanotify are partial subsets (IN_UNMOUNT, full coalescing and DONT_FOLLOW/EXCL_UNLINK enforcement missing); `quotactl`, `pivot_root`, `lookup_dcookie` are ENOSYS; `name_to_handle_at`/`open_by_handle_at` return EOPNOTSUPP; no openat2/fchmodat2/execveat; renameat2 supports only RENAME_NOREPLACE; mount propagation and recursive bind are missing; `umount2` ignores flags. |
| Networking | `socketcall`102 plus direct ABI extensions; per-network-namespace interfaces, addresses, routes, rules, ARP/NDP, DHCPv4/DHCPv6 and netlink state; `AF_INET` TCP/UDP/raw ICMP/generic raw IPv4; `AF_INET6` TCP/UDP/raw ICMPv6 with NDP, DAD, SLAAC, DHCPv6 IA_NA/IA_PD, forwarding and fragment reassembly; `AF_PACKET` DGRAM/RAW with complete classic-BPF interpreter, fanout, TPACKET_V1/V2/V3 RX/TX rings, auxdata and outgoing tap; `AF_NETLINK` `NETLINK_ROUTE` link/address (primary + secondary)/route (connected/static/default)/rule/neighbor/qdisc/class/filter control, dummy/veth creation and cross-namespace link moves, plus `NETLINK_USERSOCK`/`NETLINK_GENERIC`/uevent pass-through; `AF_UNIX` socketpair, filesystem-inode path sockets with permissions/unlink/rename, abstract names and datagrams; IPv4/IPv6 fragmentation/reassembly and `ip_forward=1` forwarding; TCP OOO/SACK/WS/MSS, millisecond timestamps/PAWS, keepalive, delayed/quick ACK, multi-block SACK recovery, RACK scoreboard, PRR, TLP, ECN, CUBIC/BIC/reno/htcp congestion control and pacing; kernel DHCPv4/DHCPv6 and libc DNS; BusyBox internal TLS HTTPS | BusyBox internal TLS does not validate certificates (intentional). |
| IPC, sync, event notification | `pipe`42 `pipe2`331 `select`82 `poll`168 `poll`168 `futex`240 `ipc`117 `semget`393/`semctl`394/`shmget`395/`shmctl`396/`shmat`397/`shmdt`398/`msgget`399/`msgsnd`400/`msgrcv`401/`msgctl`402, POSIX message queues `mq_open`277 `mq_unlink`278 `mq_timedsend`279 `mq_timedreceive`280 `mq_notify`281 `mq_getsetattr`282, `eventfd`323 `eventfd2`328, `epoll_create`254 `epoll_ctl`255 `epoll_wait`256 `epoll_pwait`319 `epoll_create1`329, `pselect6`308 `ppoll`309, `restart_syscall`0, AIO `io_setup`245 `io_destroy`246 `io_getevents`247 `io_submit`248 `io_cancel`249, `io_uring_setup`425 `io_uring_enter`426 `io_uring_register`427, `memfd_create`356, `add_key`286 `request_key`287 `keyctl`288 | SysV IPC implements SHM_REMAP/SHM_LOCK/SHM_UNLOCK/SHM_EXEC/SHM_HUGETLB flag/DEST/STAT/INFO, FIFO/type/MSG_EXCEPT/MSG_COPY/MSG_NOERROR message queues, semaphore timeout/SEM_UNDO/SEMVMX/GETNCNT/GETZCNT/STAT/INFO and legacy+64-bit stat layouts; SHM_HUGETLB is backed by locked regular pages (no hugepage pool), per-namespace teardown and `/proc/sysvipc` sysctls are absent. POSIX message queues have basic SIGEV_SIGNAL/NONE notifications (plain SIGEV_THREAD is userspace-emulated as on Linux); not every notification edge is covered. AIO uses the 64-byte iocb, per-context event rings, full positional/vectored PREAD/PWRITE/PREADV/PWRITEV/FSYNC/FDSYNC/NOOP, RESFD and deferred owner-context progress (no dedicated kernel worker pool). Keyrings use Linux special IDs, cumulative permissions and `type;uid;gid;perm;desc` DESCRIBE and keyring READ-ID-array semantics; `/sbin/request-key` upcalls, authority and restriction policies are absent. futex supports exact address/bitset queues, PI inheritance, requeue and waitv. epoll auto-removes closed watches (owner task), rejects nested/self targets and uses eventfd sequence tracking for ET; legacy eventfd argument handling and overflow writer wakeups are fixed. `io_uring` implements classic setup/enter/register + SQ/CQ/SQE mmap with NOP/READV/WRITEV/READ/WRITE/FSYNC; SQPOLL/IOPOLL, fixed files/buffers, timeouts, poll/cancel and eventfd registration are unsupported. `memfd_create` + F_DUPFD_CLOEXEC and seals (SEAL/SHRINK/GROW/WRITE/FUTURE_WRITE) are backed by hidden tmpfs files; MFD_HUGETLB is rejected. inotify/fanotify semantics remain partial. |
| Modules, kernel and admin | `init_module`128 `delete_module`129 `reboot`88 `sethostname`74 `setdomainname`121 `uname`122 `sysinfo`116 `capget`184 `capset`185 `syslog`103 `ioperm`101 `iopl`110 `vhangup`111 `idle`112 `sysfs`135 `bdflush`134 `pivot_root`217 `kexec_load`283 `query_module`167 `get_kernel_syms`130 `_sysctl`149 `perf_event_open`336 `bpf`357 `seccomp`354 `getcpu`318; `/proc/sys`, sysfs, debugfs, tracefs and securityfs | VM86/VM86OLD and `modify_ldt` are intentionally unsupported and return `-ENOSYS`; removed/obsolete Linux admin calls (quotactl without quota, create_module, getpmsg/putpmsg, nfsservctl, afs_syscall, vserver, lookup_dcookie, stty/gtty/lock/mpx/uselib/prof/profil/break) return `-ENOSYS`. `/proc/sys` and pseudo-filesystems expose the core sysctl/sysfs/tracing/security surface, not every driver- or per-PID-specific Linux file. |
| Security / namespaces / cgroups | `unshare`310; `sethostname`74 `setdomainname`121 `uname`122 UTS identity; CLONE_NEWNS private fs; namespace proxy IDs for `CLONE_NEWNET`/NEWIPC/NEWPID/NEWUSER/NEWCGROUP | Namespace isolation is not Linux-complete: mount propagation and recursive bind are missing; user-namespace UID/GID mappings are recursively translated with overlap and parent-containment validation and drive file ownership/stat/chown mapping; setns user-namespace capability and ownership edge cases remain partial; PID namespace group/session edge translation and full `/proc/self`/pidfd parity are incomplete; cgroups lack CPU quota/cpuacct, full controller mount/subtree semantics and release_agent/notify execution; memory controller accounts only page-fault charges (COW/fork pages, munmap/exec reclaim and cgroup migration are not fully tracked); freezer only suppresses scheduling and lacks full transition/notification semantics; cpuset supports only CPU-0/node-0 masks with no sched domains; devices enforcement covers devfs open-time r/w only (not mmap/mknod/non-devfs paths); `cpu.shares` drives scheduler weight, while CPU quota/cpuacct remain absent; seccomp strict/stacked-cBPF filters, a built-in capability LSM with securityfs, and BPF maps/eBPF socket programs are implemented; pluggable SELinux/AppArmor/Smack policy modules are absent; clone3 implements set_tid/pidfd/cgroup/exit_signal. |
| Legacy/deprecated ABI | Old `signal`48 `sigaction`67 `sigprocmask`126 `sigsuspend`72 `sigpending`73 `sgetmask`68 `ssetmask`69; legacy uid/gid/chown, old stat/statfs/utsname (`oldstat`18 `oldfstat`28 `oldlstat`84 `stat`106 `lstat`107 `fstat`108 `olduname`109 `oldolduname`59 `statfs`99 `fstatfs`100), `ftime`35, `stime`25, `readdir`89, `getdents`141, `_newselect`142, `mmap`90, `sendfile64`239, `fadvise64_64`272, `ustat`62, `modify_ldt`123, `vhangup`111, `break`17, `stty`31, `gtty`32, `lock`53, `mpx`56, `ulimit`58, `uselib`86, `ioperm`101, `iopl`110, `idle`112, `vm86old`113, `prof`44, `profil`98, `_sysctl`149 | `VM86`/`VM86OLD`/`modify_ldt` intentionally return `-ENOSYS` and are marked unsupported; other obsolete administrator calls follow Linux 2.6.32 behavior (implemented: `sysfs`, `bdflush`, `idle`, `vhangup`, `_sysctl`, `ioperm`/`iopl`; ENOSYS where Linux removed the subsystem: `create_module`, `getpmsg`/`putpmsg`, `nfsservctl`, `afs_syscall`, `vserver`, `quotactl` without quota, `lookup_dcookie`). |

Counts against **Linux 2.6.32 i386** (`asm/unistd_32.h`):

- **333 `__NR_*` names** exist in the vendored 2.6.32 syscall table.
- **328 of those names have a dispatch entry in `syscall_handler`**.
  The five missing names are all excluded NUMA/SMP calls: `mbind`274,
  `get_mempolicy`275, `set_mempolicy`276, `migrate_pages`294, `move_pages`317.
  There are **no missing non-SMP 2.6.32 syscall numbers** at the dispatch level.
- Scepter's header also defines **52 post-2.6.32 extension numbers**
  (Appendix C), including `seccomp`354 and `bpf`357; the complete dispatch
  table has **380 entries**.  `vm86`, `vm86old` and `modify_ldt` intentionally
  return `-ENOSYS` and are marked unsupported in `docs/syscalls.md`.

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
  `modify_ldt`123 and `vm86`166/`vm86old`113 are intentionally unsupported:
  they return `-ENOSYS` and are marked unsupported. `arch_prctl`384 is an
  x86-64 extension and is absent.
- **ELF / loader:** ELF32 only (`ET_EXEC`, `ET_DYN` with `PT_INTERP`), dynamic
  interpreter `/lib/ld-musl-i386.so.1`; static/dynamic musl binaries work.
  No ELF64/x86-64, no `execveat`; `#!` scripts (optional argument, recursion depth 4) and legacy i386 a.out OMAGIC/NMAGIC/ZMAGIC/QMAGIC are recognized by the binfmt loader alongside ELF32.
- **Signal frame:** i386 `sigcontext`/`ucontext`/rt sigframe layout;
  `rt_sigreturn` validates and restores user data selectors including TLS GS.
- **Architecture calls:** `ioperm`101/`iopl`110 maintain a real per-task
  I/O permission bitmap in the TSS (CAP_SYS_RAWIO); `vhangup`111 hangs up the
  caller's session tty (CAP_SYS_TTY_CONFIG); `vm86`166 and `vm86old`113
  intentionally return `-ENOSYS`.  `ptrace`26 provides i386 process tracing,
  including hardware debug-register breakpoints. `getcpu`318 reports the
  current (single) CPU and node 0; affinity is a CPU-0 stub. `reboot`/ACPI
  power-off uses normal `reboot(2)` i386 magic numbers.
- **Structures:** Linux i386 layouts for `stat64`/`statx`/`statfs64`,
  `termios` (60-byte i386 layout with `c_line` and 32 `c_cc`),
  `sigaction`/`siginfo`, `timespec`/`timeval`, `mmap2`, `fcntl`, `open`.
  `mmap2` offset is in 4096-byte units. `time_t` is time64 for the
  `*_time64` extensions; `statx` and tmpfs carry 64-bit seconds and
  nanosecond timestamps, while on-disk ext2/minix/FAT metadata follows the
  Linux 2.6.32 formats (32-bit timestamp fields).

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

- **/proc and pseudo-filesystems:** procfs exports `/proc/sys` (kernel,
  vm, fs and net sysctls with permission checks and `_sysctl`), and sysfs,
  debugfs, tracefs and securityfs provide core CPU/class/network/tracing and
  security trees; many per-PID files (status/stat/fd maps etc.) and deep
  driver trees remain absent.  clone3 `CLONE_PIDFD` and `waitid(P_PIDFD)` are
  supported, while `pidfd_open`/`pidfd_send_signal` are absent.  cgroupfs
  exists with partial controllers and subtree semantics.
- **Filesystems:** no ext3/ext4, exFAT, NTFS, F2FS, Btrfs, XFS, NFS, CIFS,
  FUSE, overlayfs or quota support. VFS path semantics are partial:
  `AT_FDCWD`/`AT_SYMLINK_NOFOLLOW`/`AT_EMPTY_PATH` for statx; no
  openat2/fchmodat2/execveat; renameat2 supports only RENAME_NOREPLACE;
  no leases, dnotify, full fcntl command set, ACLs, security labels, quota,
  file handles or inode-backed xattrs. Inotify/fanotify event support is a
  partial subset. Mount propagation and recursive bind are missing.
- **Networking:** per-network-namespace interfaces (loopback, RTL8139,
  dummy and veth), primary/secondary addresses, routes, policy rules,
  ARP/NDP, DHCPv4/DHCPv6 and rtnetlink state are isolated and follow
  interfaces moved between namespaces. IPv6 implements DAD with conflict
  detection, forwarding, fragment reassembly, SLAAC/RA option processing and
  DHCPv6 IA_PD. `AF_PACKET` supports TPACKET_V1/V2/V3 rings, auxdata, an
  outgoing-frame tap and a complete classic BPF interpreter (up to 4096
  instructions). rtnetlink supports static/default routes, policy rules,
  neighbor add/delete, qdisc/class/filter objects, dummy/veth creation and
  cross-namespace link moves; `NETLINK_USERSOCK`, `NETLINK_GENERIC` and
  `NETLINK_KOBJECT_UEVENT` pass through as datagram families. Named AF_UNIX
  sockets are backed by real filesystem socket inodes with permission checks,
  unlink/rename and abstract names. TCP has multi-block SACK recovery, a RACK
  scoreboard, PRR, TLP, ECN negotiation/response, millisecond timestamps and a
  cubic/bic/reno/newreno/htcp congestion-control framework. BusyBox TLS does
  not validate certificates (intentional).
- **Admin/security:** `syslog` console on/off/level and read/clear/size
  actions; per-task `ioperm`/`iopl` with TSS I/O bitmap; `vhangup`;
  `pivot_root`; `kexec_load` validation; `sysfs`/`bdflush`/`idle`/
  `query_module`; `/proc/sys` and `_sysctl`; `perf_event_open` with
  software/hardware events, sampling, groups, read_formats and mmap rings;
  BPF map/program syscalls and eBPF socket-filter programs; seccomp strict and
  stacked cBPF filters (with `prctl` integration); keyring graph, permissions,
  timeouts and revocation; capability-aware VFS DAC/ownership checks and
  recursive user-namespace UID/GID mapping plus UTS capability scoping; a
  built-in capability LSM exposed through securityfs; and core sysfs, debugfs,
  tracefs and securityfs trees. `VM86`, `VM86OLD` and `modify_ldt`
  intentionally return `-ENOSYS` and are marked unsupported.
- **IPC/events:** SysV shared memory lacks SHM_REMAP and full page-locking/
  huge-page semantics; POSIX timers use Linux's SIGEV_NONE/SIGEV_SIGNAL/
  SIGEV_THREAD_ID notifications (plain SIGEV_THREAD is userspace-emulated and
  rejected by the kernel as on Linux); mq_notify supports SIGEV_SIGNAL/NONE;
  AIO is synchronous (no independent worker loop) and limited to
  PREAD/PWRITE/FSYNC/FDSYNC/NOOP; keyring graph, permission, timeout and
  revocation operations are implemented; futex PI, rseq and the scheduler/process
  completion are documented above; inotify/
  fanotify and some epoll/eventfd edge cases are partial. io_uring and memfd
  are absent.
- **Namespaces/cgroups:** mount propagation/recursive bind, user-namespace
  map/ownership edge cases beyond recursive range validation, CPU quota/cpuacct
  and full controller/notification semantics are incomplete; `cpu.shares`
  scheduler weighting is enforced. See section 1.
- **Process/threads/scheduling:** literal `vfork` (shared mm, parent blocked
  until exec/exit), cross-process `process_vm_*`, full wait option/filter
  handling, `#!` scripts and a.out, exact futex queues/PI/waitv, robust-list
  exit cleanup, rseq abort/restart, clone3 `set_tid`/pidfd/cgroup/exit_signal,
  RT/FIFO/RR + weighted-fair scheduling, ioprio-aware block admission and
  legacy `ulimit` are implemented. Single-CPU CPU-0 affinity remains (SMP/NUMA
  intentionally excluded).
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
  for remaining work see [syscall-plan.md](syscall-plan.md).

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

## Appendix C — post-2.6.32 extensions implemented by Scepter (52)

These numbers do not exist in the Linux 2.6.32 `asm/unistd_32.h` baseline:
they are optional newer ABI extensions in Scepter's header.  All 52 have
effective handlers.  They include both Linux 3.x-era and later calls already
implemented, including the complete time64 clock/timer/signal set used by
musl.

```text
337 recvmmsg, 338 fanotify_init, 339 fanotify_mark, 340 prlimit64, 341 name_to_handle_at, 342 open_by_handle_at
343 clock_adjtime, 344 syncfs, 345 sendmmsg, 346 setns, 347 process_vm_readv, 348 process_vm_writev
353 renameat2, 354 seccomp, 355 getrandom, 357 bpf, 359 socket, 360 socketpair, 361 bind, 362 connect
363 listen, 364 accept4, 365 getsockopt, 366 setsockopt, 367 getsockname, 368 getpeername
369 sendto, 370 sendmsg, 371 recvfrom, 372 recvmsg, 373 shutdown, 375 membarrier
383 statx, 386 rseq, 403 clock_gettime64, 404 clock_settime64, 405 clock_adjtime64
406 clock_getres_time64, 407 clock_nanosleep_time64, 408 timer_gettime64, 409 timer_settime64
410 timerfd_gettime64, 411 timerfd_settime64, 412 utimensat_time64, 413 pselect6_time64
414 ppoll_time64, 421 rt_sigtimedwait_time64, 422 futex_time64
423 sched_rr_get_interval_time64, 435 clone3, 436 close_range, 449 futex_waitv
```
