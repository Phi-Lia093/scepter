# Linux UAPI support on x86

This is an audit of the Linux userspace ABI surface that Scepter exposes on
**x86**.  It is restricted to the 32-bit **i386** ABI; the x86-64 (long mode)
and x32 ABIs are not implemented.  (Scepter boots on x86-64-capable CPUs, but
the kernel itself is a 32-bit kernel and every user process uses the i386
syscall and structure layouts.)

References used for the audit:

- vendored Linux UAPI headers: `third_party/linux-uapi` (Linux 3.2 UAPI from
  Debian 7 wheezy, `linux-libc-dev` 3.2.41-2+deb7u2 i386: `linux/`, `asm/`,
  `asm-generic/`, `mtd/`, `rdma/`, `sound/`, `video/`, `xen/`).  The reference
  syscall table is `asm/unistd_32.h` (345 `__NR_*` names).  The tree was
  switched from Linux 6.6 to the 3.2 baseline for this audit; post-3.2 calls
  that Scepter happens to implement are listed separately in Appendix C.
- Scepter's syscall numbers: `include/kernel/syscall.h`, `kernel/syscall.c`
  and the detailed per-call reference in [syscalls.md](syscalls.md).
- kernel source: `kernel/process.c`, `kernel/signal.c`, `fs/fs.h`,
  `include/linux/*.h`, `include/asm/ldt.h`, device ioctl handlers.

## 1. Syscall coverage in one table

The coverage table below is audited against the Linux 3.2 i386 baseline.
Entries with numbers above 348 (statx, time64 calls, direct socket calls,
close_range, and similar) are post-3.2 extensions shown for orientation and
excluded from the 3.2 counts; Appendix C lists those that Scepter implements.

| Area | Supported (i386 numbers) | Not supported / partial |
| --- | --- | --- |
| Process lifecycle and IDs | `fork`2, `vfork`190, `clone`120, `clone3`435, `execve`11, `exit`1, `exit_group`252, `getpid`20 (tgid), `getppid`64, `getpgrp`65, `getpgid`132, `setpgid`57, `getsid`147, `setsid`66, `getuid32`199, `getgid32`200, `geteuid32`201, `getegid32`202, `setreuid32`203, `setregid32`204, `getgroups32`205, `setgroups32`206, `setresuid32`208, `getresuid32`209, `setresgid32`210, `getresgid32`211, `setuid32`213, `setgid32`214, `setfsuid32`215, `setfsgid32`216, `set_tid_address`258, `set_thread_area`243, `get_thread_area`244, `personality`136, `waitpid`7, `wait4`114, `unshare`310 | `fork`/`vfork` remain COW-process paths; `clone`/`clone3` create shared-VM threads or COW children. Namespace API exists (UTS identity, private fs for NEWNS, proxy IDs for other CLONE_NEW*), but net/IPC/PID/user/mount/cgroup isolation and `setns`346 are not complete. `execveat`358, `waitid`284, `ptrace`26, `process_vm_readv/writev`347/348, `kcmp`349 and `pidfd_*`424/434/438 are unsupported. Legacy 16-bit uid/gid calls (23,24,46,47,49,50,70,71,80,81,95,138,139,164,165,170,171,178,182) are intentionally absent. |
| Threads | `clone`/`clone3` CLONE_VM/CLONE_THREAD/CLONE_SIGHAND plus CLONE_FILES/CLONE_FS shared objects, CLONE_SETTLS and parent/child set-tid/clear-tid, `gettid`224, `getpid` returns tgid, `tkill`238, `tgkill`270, `rt_tgsigqueueinfo`335, `unshare`310, `exit`1 and `exit_group`252, `futex`240 (WAIT/WAKE/REQUEUE/CMP_REQUEUE/PI/WAKE_OP), `futex_waitv`449, `set_tid_address`258, `set_robust_list`311/`get_robust_list`312 (exit walk), `rseq`386 (registration), `sched_setaffinity`241/`sched_getaffinity`242 | Real shared-VM threads with refcounted mm/files/fs/sighand, per-thread stacks/TLS/signal masks, exec sibling termination, process-wide kill fanout. Remaining limits: PI futexes track owner/TID but do not boost scheduler priority; single-queue requeue may spuriously wake; futex_waitv timeout is basic; rseq writes CPU 0 ids but has no preemption abort/restart; CLONE_NEWNET/IPC/PID/USER/CGROUP are proxy IDs only; single-CPU affinity is a CPU-0 stub. |
| Scheduling / limits / accounting | `nice`34, `getpriority`96, `setpriority`97, `sched_setparam`154, `sched_getparam`155, `sched_getscheduler`157, `sched_yield`158, `sched_get_priority_max`159, `sched_get_priority_min`160, `sched_rr_get_interval`161, `getrlimit`76, `setrlimit`75, `ugetrlimit`191, `prlimit64`340, `getrusage`77, `times`43, `sysinfo`116, `getcpu`318, `sched_setaffinity`241, `sched_getaffinity`242 | `sched_setscheduler`156, `sched_setattr`351, `sched_getattr`352, `sched_rr_get_interval_time64`423, `ioprio_set/get`289/290, `ulimit`58, `acct`51. `getcpu` reports CPU/node 0; single CPU, affinity accepts/writes CPU 0 only, no NUMA policy. |
| Signals | `kill`37, `tkill`238, `tgkill`270, `rt_tgsigqueueinfo`335, `sigaltstack`186, `sigreturn`119, `rt_sigreturn`173, `rt_sigaction`174, `rt_sigprocmask`175, `rt_sigpending`176, `rt_sigtimedwait`177 and 421, `rt_sigsuspend`179, `pause`29, `alarm`27, `setitimer`104, `getitimer`105 | Old `signal`48, `sigaction`67, `sigprocmask`126, `sigsuspend`72, `sigpending`73, `sgetmask`68, `ssetmask`69; `rt_sigqueueinfo`178; `signalfd`321/327. Per-thread pending/blocked masks, `tkill`/`tgkill`, `kill(2)` fanout to every non-zombie thread in the tgid, and `rt_tgsigqueueinfo` (payload accepted but not queued) work. |
| Time and timers | `time`13, `gettimeofday`78, `settimeofday`79, `clock_gettime`265, `clock_getres`266, `clock_nanosleep`267, `clock_gettime64`403, `clock_getres_time64`406, `nanosleep`162, `utime`30, `utimes`271, `futimesat`299, `utimensat`320, `utimensat_time64`412, `times`43, `alarm`27, `setitimer`104, `getitimer`105 | `clock_nanosleep_time64`407 is dispatched only to return `-ENOSYS` (intentional; musl falls back to 267). `stime`25, `ftime`35, `clock_settime`264/404, `adjtimex`124, `clock_adjtime`343/405, POSIX timers `timer_*`259-263, `timerfd_*`322/323/326/325/410/411. Filesystem timestamps are mostly 32-bit except where a time64 call is listed. |
| Memory | `brk`45, `mmap2`192, `munmap`91, `mprotect`125, `mlock`150, `munlock`151, `mlockall`152, `munlockall`153, `membarrier`375 (query only) | Classic `mmap`90, `mremap`163, `msync`144, `mincore`218, `madvise`219, `mlock2`376, `remap_file_pages`257, `readahead`225, `mbind`274/`get_mempolicy`275/`set_mempolicy`276/`migrate_pages`294/`move_pages`317, `userfaultfd`374, `process_madvise`440, `pkey_*`380-382. `mmap2` is the user mapping call; `mlock`/`mlockall` do not carry locks across fork/exec. |
| Files, directories, metadata | `open`5, `openat`295, `creat`8, `close`6, `close_range`436, `read`3, `write`4, `pread64`180, `pwrite64`181, `readv`145, `writev`146, `lseek`19, `_llseek`140, `stat64`195, `lstat64`196, `fstat64`197, `fstatat64`300, `statx`383, `statfs64`268, `fstatfs64`269, `truncate`92, `ftruncate`93, `truncate64`193, `ftruncate64`194, `dup`41, `dup2`63, `dup3`330, `fcntl`55, `fcntl64`221, `flock`143, `ioctl`54, `umask`60, `access`33, `faccessat`307, `chmod`15, `fchmod`94, `fchmodat`306, `chown32`212, `lchown32`198, `fchown32`207, `fchownat`298, `mkdir`39, `mkdirat`296, `rmdir`40, `unlink`10, `unlinkat`301, `rename`38, `renameat`302, `renameat2`353 (flags must be 0), `link`9, `linkat`303, `symlink`83, `symlinkat`304, `readlink`85, `readlinkat`305, `mknod`14, `mknodat`297, `chdir`12, `fchdir`133, `getcwd`183, `chroot`61, `sync`36, `fsync`118, `fdatasync`148, `syncfs`344, `mount`21, `umount`22, `umount2`52 (flags ignored), `swapon`87, `swapoff`115, `fadvise64`250 (no-op success), `sendfile`187, `getdents64`220 | Old `stat`106/`lstat`107/`fstat`108/`oldstat`18/`oldfstat`28/`oldlstat`84, `readdir`89, `getdents`141, `statfs`99/`fstatfs`100, `_newselect`142; `sendfile64`239; `fadvise64_64`272; `fallocate`324; `copy_file_range`377; `splice`313/`tee`315/`vmsplice`316; `preadv`333/`pwritev`334/`preadv2`378/`pwritev2`379; `inotify_*`291/292/293/332; `fanotify_*`338/339; extended attributes 226-237; `quotactl`131; `pivot_root`217; `openat2`437; `fchmodat2`452; `name_to_handle_at`341/`open_by_handle_at`342; `lookup_dcookie`253. `pread64`/`pwrite64` take only a 32-bit file offset. |
| Networking | Linux i386 `socketcall`102, `recvmmsg`337, `sendmmsg`345, `socketpair`360 and direct 359–373 socket calls; `AF_INET` TCP/UDP/raw ICMP/generic raw IPv4; `AF_INET6` TCP/UDP/raw ICMPv6 with Ethernet NDP, SLAAC and DHCPv6; `AF_PACKET` DGRAM/RAW with classic-BPF filter, fanout, RX/TX rings and mmap; `AF_NETLINK/NETLINK_ROUTE` dumps, link/address/default-route setters and neighbor dump; `AF_UNIX` socketpair and named path sockets; IPv4 fragmentation/reassembly, `ip_forward=1` forwarding; TCP OOO reassembly, SACK emission/selective recovery, MSS/window scaling, timestamps/PAWS, keepalive, delayed ACK, RACK timer, CUBIC-style congestion control and pacing; kernel DHCPv4/DHCPv6 and libc DNS; BusyBox internal-TLS HTTPS | Not a complete Linux stack: no IPv6 DAD/forwarding/fragment reassembly/IA_PD, no full RFC 4861/8200 option surface; AF_PACKET rings are TPACKET_V1-only and BPF supports only a classic subset; rtnetlink has primary address/link/default-route setters, no secondary addresses, static non-default routes, policy routing, traffic control or other netlink families; named AF_UNIX has a kernel path registry, no filesystem inode/permissions/abstract names; TCP lacks full RACK scoreboard, PRR/ECN/TLP, full SACK recovery, exact Linux timestamp clock and Linux congestion-control framework; keepalive/delayed-ACK are simplified. BusyBox internal TLS does not validate certificates. |
| IPC, sync, event notification | `pipe`42, `pipe2`331, `select`82, `poll`168, `futex`240 (address-aware WAIT/WAKE, WAIT/WAKE_BITSET, REQUEUE/CMP_REQUEUE, LOCK/UNLOCK/TRYLOCK PI, WAKE_OP, private/realtime flags, relative WAIT timeout), `futex_waitv`449 | PI futexes use owner-TID tracking without priority boosting; requeue retargets waiters on the shared queue and may spuriously wake; futex_waitv timeout is basic. SysV IPC `ipc`117, `semget`393/`semctl`394/`shmget`395/`shmctl`396/`shmat`397/`shmdt`398/`msgget`399/`msgsnd`400/`msgrcv`401/`msgctl`402, `semtimedop_time64`420; POSIX queues 277-282; `eventfd`323/328, `epoll_create`254/`epoll_ctl`255/`epoll_wait`256/`epoll_pwait`319/`epoll_create1`329/`epoll_pwait2`441, `pselect6`308/413, `ppoll`309/414, `restart_syscall`0, `memfd_create`356/447, AIO 245-249/385/416, `io_uring_*`425-427, `signalfd`321/327, `timerfd_*`. |
| Modules, kernel and admin | `init_module`128, `delete_module`129, `reboot`88, `sethostname`74, `setdomainname`121, `uname`122, `sysinfo`116 | `finit_module`350, `syslog`103, `kexec_load`283, `quotactl_fd`443, `perf_event_open`336, `bpf`357, `seccomp`354, `keyctl`286-288, `kcmp`349, `acct`51, `pivot_root`217, `uselib`86, obsolete module calls 127/130/167, `sysfs`135, `_sysctl`149, `nfsservctl`169, `afs_syscall`137, `getpmsg`188/`putpmsg`189, `vserver`273, `idle`112, `break`17, `stty`31, `gtty`32, prof/profil 44/98, lock/mpx/ustat 53/56/62. |
| Security / namespaces / cgroups | `unshare`310, `clone3`435 namespace flags, per-namespace UTS nodename/domainname (`sethostname`74, `setdomainname`121, `uname`122), CLONE_NEWNS private fs_struct | Namespace proxy IDs exist for NEWNET/IPC/PID/USER/CGROUP but there is no full network, IPC, PID translation, user mapping, mount table or cgroup isolation; `setns`346. `seccomp`, `bpf`, Landlock (444-446), `userfaultfd`, `memfd_secret`447, `process_mrelease`448, `cachestat`451; new mount API 428-433, `mount_setattr`442, `open_tree`428/`move_mount`429, cgroup and keyring UAPI. |

Counts against the Linux 3.2 i386 UAPI (`asm/unistd_32.h`):

- **345 `__NR_*` names** exist in the vendored 3.2 syscall table.
- **340 of those names have a dispatch entry in `syscall_handler`**, all
  non-SMP calls.  The five missing names are the excluded NUMA calls:
  `mbind`274, `get_mempolicy`275, `set_mempolicy`276, `migrate_pages`294,
  `move_pages`317.
- Scepter's kernel header also defines **28 post-3.2 numbers** (Appendix C):
  27 effective handlers and `clock_nanosleep_time64` as an intentional
  `-ENOSYS` fallback.  The total dispatch table is therefore **368 entries:
  367 effective handlers plus one ENOSYS stub**.
- **Backend status:** the ABI surface is complete, including deprecated calls,
  but several complex subsystems are explicit `-ENOSYS` ABI placeholders
  pending full backends: fanotify event delivery, SysV shared memory, perf_event_open and ptrace.  eventfd/eventfd2,
  epoll_create/ctl/wait/pwait/create1, timerfd_create/settime/gettime and
  signalfd/signalfd4 are implemented with event-object VFS hooks; POSIX timers
  have a tick-driven signal backend; POSIX message queues have an in-memory
  message/priority backend; SysV message queues and semaphores have basic
  in-memory backends (shmget remains ENOSYS); Linux AIO read/write/fsync/noop
  submissions complete synchronously through io_submit/io_getevents; add_key/
  request_key/keyctl have a minimal in-memory user-key backend; inotify fd/watch queues deliver IN_MODIFY/IN_OPEN/IN_CREATE/IN_DELETE/IN_MOVED_FROM/TO/IN_ATTRIB/IN_CLOSE events for VFS operations; fanotify
  fd/mark management exists without filesystem event delivery.
  Xattr/file-handle calls return `EOPNOTSUPP` because the VFS has no inode
  xattr store.  See [syscall-plan.md](syscall-plan.md) and
  [syscalls.md](syscalls.md) for the per-phase status.

`docs/syscalls.md` lists the dispatch table with targets and behavioural
notes.  Appendix A lists the missing 3.2 names, Appendix B the implemented 3.2
names, and Appendix C the post-3.2 implemented extensions.

## 2. x86 (i386) architecture specifics

- **Syscall entry:** `int $0x80` only, with the Linux i386 register convention
  (EAX = number, EBX/ECX/EDX/ESI/EDI/EBP = args 1..6, result in EAX, negative
  errno).  There is no `sysenter`/`syscall` MSR path and no 64-bit (`syscall`)
  ABI.  There is no x32 ABI.
- **vsyscall / vDSO:** none.  The kernel maps no vDSO/vsyscall page and the
  auxv has no `AT_SYSINFO`/`AT_SYSINFO_EHDR`; musl's i386 fallback
  (`int $0x80; ret` stub stored in the TLS block at GS:16) is what is used.
  Auxv pairs provided: `AT_PHDR`, `AT_PHENT`, `AT_PHNUM`, `AT_PAGESZ`=4096,
  `AT_BASE`, `AT_FLAGS`, `AT_ENTRY`, `AT_UID`, `AT_EUID`, `AT_GID`, `AT_EGID`,
  `AT_HWCAP`=0, `AT_CLKTCK`=100, `AT_SECURE`, `AT_RANDOM`, `AT_EXECFN`,
  `AT_NULL`.  (`AT_SYSINFO`/`AT_SYSINFO_EHDR`/`AT_PLATFORM`/`AT_HWCAP2` are
  not emitted.)
- **TLS:** `set_thread_area` (243) / `get_thread_area` (244) with the Linux
  i386 `struct user_desc` (`include/asm/ldt.h`); three GDT TLS slots
  (selectors 0x33/0x3b/0x43), per-task.  `modify_ldt` (123) is not
  implemented.  `arch_prctl` (384) is an x86-64 call and is not implemented.
- **ELF / loader:** ELF32 only (`ET_EXEC`, `ET_DYN` with `PT_INTERP`), dynamic
  interpreter `/lib/ld-musl-i386.so.1`; musl static and dynamic binaries work.
  ELF64 and x86-64 user binaries are not supported.  `execve` does not accept
  scripts or old a.out/binfmt handlers; there is no `execveat`.
- **Signal frame / sigreturn:** i386 `sigcontext`/`ucontext`/rt sigframe layout;
  `rt_sigreturn` restores user data selectors including the TLS selector in
  GS from the saved frame (validated to the user-data/TLS GDT entries).
- **CPU/arch syscalls:** `ioperm` (101), `iopl` (110), `vm86` (166/113),
  `ptrace` (26), `debugreg`-style debugging, `modify_ldt`, `lseek`-style
  `arch_prctl` TLS are absent.  `getcpu` is a stub returning CPU/node 0;
  there is no CPU affinity or `sched_setaffinity`.  `reboot`/ACPI power off
  works via the normal `reboot(2)` syscall (i386 magic numbers).
- **Structures:** Linux i386 layout for `stat64`/`statx`/`statfs64`,
  `termios` (60-byte i386 layout with `c_line` and 32 `c_cc`),
  `sigaction`/`siginfo`, `timespec`/`timeval`, `mmap2`, `fcntl` flags,
  `open` flags (`O_*` values in `include/fs/fs.h` are the Linux i386 values).
  `mmap2` uses 4096-byte units for the offset.  `time_t` is the time64
  variant for the `*_time64` calls listed above; other metadata timestamps
  are mostly 32-bit.

## 3. ioctl and device UAPI (x86)

`ioctl(2)` is implemented per device; numbers are not a general Linux
compatibility layer.  Supported/known groups:

- **TTY/serial:** `TCGETS`, `TCSETS`, `TCSETSW`, `TCSETSF` (legacy
  `TCSETA/TCSETAW/TCSETAF` on VTs), `TIOCGWINSZ`, `TIOCSWINSZ`,
  `TIOCSCTTY`, `TIOCSPGRP`, `TIOCGPGRP`, `TCFLSH`, `TIOCINQ`/`FIONREAD`.
  The VTs add Scepter-private numbers `VT_GETACTIVE`/`VT_SETACTIVE`/
  `VT_GETCOUNT` (0x5601..0x5603) and `TTY_IOCTL_*`; these are **not** Linux
  `VT_*`/`KD*` console ioctls.
- **Framebuffer (`/dev/fb0`):** `FBIOGET_VSCREENINFO`,
  `FBIOPUT_VSCREENINFO`, `FBIOGET_FSCREENINFO`, `FBIOGETCMAP`,
  `FBIOPUTCMAP`, `FBIOPAN_DISPLAY`, `FBIOBLANK`, `FBIOGET_VBLANK`,
  `FBIO_WAITFORVSYNC` (numbers in `include/driver/video/fbdev.h`).
- **Block:** Scepter-private `BLOCK_IOCTL_MEDIA_UPDATE`, `_GET_SECTORS`,
  `_GET_MEDIA`; standard Linux `BLK*`/`HDIO_*`/`CDROM*` ioctls are absent.
- **RTC, input, misc:** a few Scepter-private ioctls (`IOCTL_RTC_GET_TIME`,
  pcspk, mouse, random, kmsg) exist; Linux `RTC_RD_TIME`, evdev
  (`EVIOC*`), input, watchdog, joystick, sound/ALSA, DRM, VFIO, etc. are not
  implemented.
- Unknown ioctl numbers return `-ENOTTY` (or the driver's error).

## 4. Other Linux UAPI surfaces

- **/proc:** Scepter's procfs is not Linux's full procfs.  It provides
  `version`, `uptime`, `meminfo`, `cpuinfo`, `loadavg`, `stat`, `tasks`,
  `mounts`, `kallsyms`, `modules`, `acpi`, `acpi_sleep` (plus `sys` mounts
  used internally); there is no `/proc/self`, `/proc/<pid>`, `/proc/sys`,
  `/sys`, cgroupfs, debugfs or tracefs.
- **Filesystems:** ext2, minix3, FAT12/16/32, ISO9660, bootfs, devfs, procfs,
  tmpfs exist; the VFS implements Linux `*at` path semantics partially
  (`AT_FDCWD`, `AT_SYMLINK_NOFOLLOW`, `AT_EMPTY_PATH` for statx).  Extended
  attributes, quotas, inotify/fanotify, dnotify, leases (`fcntl` F_SETLEASE),
  `statx` full mask fields and most `fcntl` commands are not implemented.
- **Networking UAPI:** `AF_INET` TCP/UDP/raw sockets, `AF_INET6` TCP/UDP/raw
  ICMPv6 with NDP/SLAAC/DHCPv6 and Ethernet routing, `AF_PACKET` with classic
  BPF/fanout/TPACKET_V1 rings, `AF_NETLINK/NETLINK_ROUTE` dumps and basic
  setters, and `AF_UNIX` socketpair/named stream sockets are present through
  `socketcall` and direct syscalls; `udhcpc`, `ifconfig`, `ip link/addr/route/
  neigh`, `ping6`, HTTP/HTTPS wget all work.  The subsystem remains a
  compatibility subset rather than Linux-complete: see the limitations in the
  table row above and in [net.md](net.md).  BusyBox HTTPS uses internal TLS
  without certificate validation.

- **IPC:** `futex` WAIT/WAKE/REQUEUE/CMP_REQUEUE, PI owner tracking, WAKE_OP,
  futex_waitv and robust-list exit walking exist; SysV IPC, POSIX message
  queues, eventfd, epoll, AIO and io_uring do not.  PI scheduler priority
  boosting and some futex timeout edge semantics are incomplete.
- **Header caveat:** `third_party/linux-uapi` contains 654 headers from the
  Linux 3.2 i386 `linux-libc-dev` package.  Having a header (for example
  `linux/netlink.h`, `linux/inotify.h`, `linux/futex.h`, `linux/keyctl.h`,
  `linux/if_packet.h`, `asm/ptrace.h`) does **not** mean the kernel implements
  the corresponding ABI; only the groups listed above are supported.
  Conversely Scepter mirrors the small subset it needs in `include/linux/*.h`
  and `include/asm/ldt.h`.  Linux 3.2 predates many modern headers and calls;
  those are not part of this baseline.  Scepter's own syscall header still
  carries 25 post-3.2 extension numbers (Appendix C).

## 5. Practical compatibility notes

- Musl 1.2.6 (i386) and the BusyBox 1.36.1 userland run entirely on this
  subset.  Programs that fall back to newer interfaces (e.g. `statx`, `clone3`)
  must handle `-ENOSYS`; many libc calls transparently use the older
  implemented calls.  Syscalls without a handler log once per call:
  `[SYSCALL] Unknown syscall number: N`.
- `openat2`, `faccessat2` (439), `fchmodat2`, `execveat`, `statx` `AT_*`
  extensions beyond the listed ones, `epoll`, full namespace isolation
  (NEWNET/IPC/PID/USER/CGROUP, setns), PI priority boosting and full rseq
  abort/preemption semantics are the most likely blockers for larger Linux
  software.  Thread creation, CLONE_FILES/FS/SIGHAND sharing, futex
  WAIT/WAKE/REQUEUE/PI subsets, clone3, UTS namespaces and pthread join paths
  now work for the current musl userland.
- For a full behavioural description of every implemented call (flag support,
  partial semantics such as PI owner tracking without priority boosting or
  namespace IDs without full isolation, `fadvise64` no-op,
  `faccessat`/`fchmodat` flag handling, statx basic fields, `prctl`
  `PR_SET_NAME` only, etc.) see [syscalls.md](syscalls.md).

## Appendix A — Linux 3.2 i386 syscall numbers without a handler (5)

The five excluded NUMA calls have no `syscall_handler` case.

```text
274 mbind, 275 get_mempolicy, 276 set_mempolicy, 294 migrate_pages, 317 move_pages
```

## Appendix B — implemented Linux 3.2 i386 syscall numbers (340)

Generated by intersecting `include/kernel/syscall.h` with the Linux 3.2
`asm/unistd_32.h` names.  Aliases use the Linux 3.2 spelling (`140 _llseek`).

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
333 preadv, 334 pwritev, 335 rt_tgsigqueueinfo, 336 perf_event_open, 337 recvmmsg, 338 fanotify_init
339 fanotify_mark, 340 prlimit64, 341 name_to_handle_at, 342 open_by_handle_at, 343 clock_adjtime, 344 syncfs
345 sendmmsg, 346 setns, 347 process_vm_readv, 348 process_vm_writev
```

## Appendix C — post-3.2 extensions implemented by Scepter (28)

These numbers do not exist in the Linux 3.2 `asm/unistd_32.h` baseline.  They
are dispatch entries in Scepter's kernel header and are kept for newer
musl/userland compatibility.  `clock_nanosleep_time64`407 is the one
intentional `-ENOSYS` stub; the other 27 numbers have effective handlers.

```text
353 renameat2, 355 getrandom, 359 socket, 360 socketpair, 361 bind, 362 connect
363 listen, 364 accept4, 365 getsockopt, 366 setsockopt, 367 getsockname, 368 getpeername
369 sendto, 370 sendmsg, 371 recvfrom, 372 recvmsg, 373 shutdown, 375 membarrier
383 statx, 386 rseq, 403 clock_gettime64, 406 clock_getres_time64, 407 clock_nanosleep_time64, 412 utimensat_time64
421 rt_sigtimedwait_time64, 435 clone3, 436 close_range, 449 futex_waitv
```
