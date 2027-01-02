# Linux i386 syscall completion plan — remaining work

This file lists only outstanding semantic gaps for the Linux 2.6.32 i386
baseline and the post-baseline extensions already exposed by the kernel.
Completed work is intentionally omitted.

## Process, threads and scheduling

- `vfork` uses COW copy instead of literal vfork semantics.
- `process_vm_readv`/`process_vm_writev` only support the caller's own process.
- Some `wait4`/`waitid` option and edge-case semantics remain basic.
- Scripts and old a.out binaries are not executable.
- PI futexes lack priority inheritance; requeue uses a single queue and may
  spuriously wake; `futex_waitv` timeout semantics are partial.
- Robust-list exit handling does not cover every kernel corner.
- `rseq` lacks preemption/abort handling and `rseq_cs` critical-section restart.
- `clone3` rejects `set_tid`, `set_tid_size`, `pidfd` and `cgroup`; separate
  `exit_signal` semantics are incomplete.
- Affinity is a single-CPU CPU-0 mask; no NUMA/SMP policy.
- `cpu.shares` scheduling weight is not enforced (the attribute is stored).
- `sched_setscheduler` policy/priority state is stored, but scheduling still
  uses the nice/priority model rather than true RT/FIFO/RR runqueues.
- `ioprio_set`/`ioprio_get` values are stored but not acted on by an I/O
  scheduler; `ulimit` returns `-ENOSYS`.
- Pending signals are only delivered on syscall/trap return, not from pure
  user-mode loops.

## Signals, timers and time

- Exact `SIGQUEUE_MAX` and some signalfd siginfo/filter edge semantics remain
  incomplete.
- POSIX timers and message queues lack full `SIGEV_THREAD` semantics.
- `adjtimex` lacks frequency/PLL/status and full NTP discipline semantics.
- Most filesystem timestamps remain 32-bit; time64 extension coverage is
  incomplete (`clock_nanosleep_time64` is an `-ENOSYS` fallback).

## Memory

- Page-cache/writeback semantics remain simplified; file-backed shared
  mappings are not fully Linux-compatible.
- `mlock*` locks do not carry across fork/exec.
- `madvise(MADV_REMOVE)` is rejected; hugepage hints are accepted without
  hugepage support.
- NUMA/SMP memory policy is absent.

## Filesystems and namespaces

- xattrs are an in-memory path-keyed store, not per-inode filesystem metadata;
  no ACLs, security labels, quota, leases, dnotify or inode-backed xattrs.
- `openat2`, `fchmodat2` and `execveat` are absent; `renameat2` supports only
  `RENAME_NOREPLACE`; `quotactl`, `pivot_root` and `lookup_dcookie` are
  `-ENOSYS`; `name_to_handle_at`/`open_by_handle_at` return `-EOPNOTSUPP`.
- `splice`/`tee`/`vmsplice` are not true zero-copy and cover only a subset of
  flag/offset semantics; `sync_file_range` ignores its range; `fadvise64*`
  has no page-cache policy.
- Inotify/fanotify are partial subsets: `IN_UNMOUNT`, full coalescing and
  `DONT_FOLLOW`/`EXCL_UNLINK` enforcement are incomplete.
- Mount propagation and recursive bind are missing; `umount2` ignores flags.
- User-namespace UID/GID maps lack parent-map containment/overlap validation,
  multi-level nested translation, file ownership/stat mapping and full
  `setns`/capability scoping.
- PID namespace group/session edge translation remains incomplete; full
  `/proc/self` and pidfd parity are absent.
- Cgroups: `cpu.shares` scheduler weighting, CPU quota/cpuacct, full
  controller mount/subtree semantics and `release_agent`/`notify_on_release`
  execution remain incomplete.
- Cgroup memory accounting charges only page-fault allocations; COW/fork
  pages, munmap/exec reclaim and cgroup migration are not fully tracked.
- The freezer controller only suppresses scheduling; full transition and
  notification semantics are incomplete.
- Cpuset supports only CPU-0/node-0 masks and no sched domains; devices
  enforcement covers only devfs open-time read/write access (not mmap, mknod
  or non-devfs device paths).

## Networking

- Network namespaces isolate only per-namespace loopback/interfaces, sockets
  and ports; per-namespace external interfaces, routes, DHCP, ARP/NDP and
  netlink state are absent.
- No IPv6 DAD, forwarding, fragment reassembly, IA_PD or full RFC 4861/8200
  option surface.
- AF_PACKET is TPACKET_V1 only with a classic BPF subset.
- rtnetlink has only primary address/link/default-route setters: no secondary
  addresses, static non-default routes, policy routing, traffic control or
  other netlink families.
- Named AF_UNIX lacks filesystem inode/permission/abstract-name semantics.
- TCP lacks a full RACK scoreboard, PRR/ECN/TLP, full SACK recovery, Linux
  timestamp clock and a congestion-control framework; keepalive/delayed ACK
  are simplified.
- BusyBox TLS does not validate certificates.

## IPC, events and AIO

- SysV shared memory lacks `SHM_REMAP` and full page-locking/huge-page
  semantics; some semaphore/message edge semantics and legacy stat details
  are minimal.
- AIO has no independent worker loop and handles only PREAD/PWRITE/FSYNC/
  FDSYNC/NOOP.
- Keyring linking and full permission enforcement are minimal.
- `io_uring` and `memfd` are absent; not every epoll/eventfd/timerfd/signalfd
  edge case is covered.

## Admin, security and miscellaneous

- `syslog` console-level actions are no-ops; `ioperm`/`iopl` and `vhangup`
  are privileged no-op stubs; many obsolete admin calls are placeholders.
- `perf_event_open` supports only basic software clock events: no sampling,
  hardware events, grouping or full read_format.
- `bpf`, `seccomp`, keyring extensions and other newer admin calls are absent.
- Capability enforcement remains incomplete: file DAC/ownership checks still
  use fsuid/root, and user-namespace capabilities are not fully scoped to
  namespace ownership.
- `modify_ldt` supports only a zeroed read path; VM86 is unusable.
- `getcpu` reports CPU/node 0; no full procfs/sysfs/debugfs/tracefs.
- Seccomp/LSM are absent.
