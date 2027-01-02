# Linux i386 syscall completion plan — remaining work

This file lists only outstanding semantic gaps for the Linux 2.6.32 i386
baseline and the post-baseline extensions already exposed by the kernel.
Completed work is intentionally omitted.

## Process, threads and scheduling

- Affinity remains a single-CPU CPU-0 mask; multi-CPU affinity and NUMA/SMP
  policy are intentionally out of scope (SMP/NUMA excluded).
## Memory

- NUMA/SMP memory policy is intentionally not implemented (single CPU/node;
  the Linux NUMA/SMP policy calls are excluded rather than emulated).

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

- BusyBox internal TLS does not validate certificates (intentionally left
  unchanged; see [net.md](net.md)).

## IPC, events and AIO

- SysV IPC implements Linux legacy/direct ABI (versioned `ipc` multiplexor and
  393–402), FIFO/type/MSG_EXCEPT/MSG_COPY/MSG_NOERROR message queues, semaphore
  blocking/timeout/SEM_UNDO/SEMVMX/GETNCNT/GETZCNT/STAT/INFO, and shared memory
  SHM_REMAP/SHM_LOCK/SHM_UNLOCK/SHM_EXEC/SHM_HUGETLB-flag/DEST/STAT/INFO.
  `SHM_HUGETLB` is privileged and backed by locked regular pages rather than a
  reserved hugepage pool; per-IPC-namespace teardown and `/proc/sysvipc` sysctls
  remain absent.
- AIO validates the 64-byte iocb, supports PREAD/PWRITE/PREADV/PWRITEV/FSYNC/
  FDSYNC/NOOP, per-context event rings, IOCB_FLAG_RESFD eventfd notification,
  deferred progress in owner syscall contexts, timeout/min_nr and cancel/destroy.
- Keyrings implement Linux special IDs, cumulative permissions, the Linux
  `type;uid;gid;perm;desc` DESCRIBE ABI, keyring READ as linked-ID array, link/
  search/update/revoke/timeout operations. `/sbin/request-key` upcalls,
  request_key authority and restriction policies remain absent.
- `io_uring` implements the classic ring ABI: setup/enter/register, SQ/CQ/SQE
  mmap, NOP/READV/WRITEV/READ/WRITE/FSYNC, CQE delivery and unknown-op EOPNOTSUPP.
  SQPOLL/IOPOLL, fixed files/buffers, timeouts, poll/cancel operations and
  eventfd registration are not implemented.
- `memfd_create`, `F_DUPFD_CLOEXEC`, `F_ADD_SEALS`/`F_GET_SEALS` (SEAL, SHRINK,
  GROW, WRITE, FUTURE_WRITE) are implemented; memfd is backed by anonymous tmpfs
  files and rejects MFD_HUGETLB.
- epoll watches auto-remove on close, reject epoll targets/self-watch, allow
  large maxevents, report EBADF/EINVAL correctly, support ET sequence tracking
  for eventfd, and eventfd reads wake overflow-blocked writers; legacy eventfd
  ignores its unused second argument.
## Admin, security and miscellaneous

- `VM86`, `VM86OLD` and `modify_ldt` are intentionally unsupported: they
  return `-ENOSYS` and are marked unsupported in [syscalls.md](syscalls.md).
