# Procfs UAPI plan

**Status:** planning document (2027-01-02).  Companion to
[driver-plan.md](driver-plan.md) and [sysfs-plan.md](sysfs-plan.md).  This
document is an audit of the current `fs/procfs.c` plus the concrete plan for
making `/proc` usable by Linux userspace for process inspection, sysctl,
driver/bus introspection and namespace views.  It does not claim the planned
entries exist.

**Implementation note:** `/proc/sys` (core kernel/vm/fs/net sysctls and
`_sysctl(2)`) has since been implemented with permission checks; the remaining
per-PID and driver introspection entries are still targets of this plan.

## 1. Scope and UAPI target

The target is Linux 2.6.32 i386 procfs UAPI (with common later additions
called out where 2.6.32-era tools already rely on them): Linux file and
directory names under `/proc`, Linux field names/order/units, writable
`/proc/sys` entries and their permission/error rules, Linux symlink and magic
link behavior, PID-namespace visibility and per-namespace views
(`/proc/<pid>/net`, `/proc/<pid>/ns`, `/proc/sysvipc`).  Exact textual
formatting matters because `ps`, `top`, `free`, `mount`, `ipcs`, `ifconfig`,
`route`, `netstat`, `lspci`, `lsusb`, `sysctl`, `udev`/`mdev` and shell
utilities parse it.

Non-goals: `/proc/kcore`, `/proc/vmcore`, `/proc/config.gz` (not present),
full `procfs` support for subsystems Scepter does not implement (NUMA, huge
TLB, scheduler debug, cgroups deep introspection beyond mounted filesystems,
network families not implemented), and binary procfs ABI stability beyond the
Linux formats.  `/proc/sys` entries for non-existent subsystems are not
fabricated; absent features return `ENOENT`/`ENODEV` like Linux.

## 2. Current implementation audit

Current implementation: `fs/procfs.c` (≈900 lines), a read-only generated
filesystem mounted at `/proc`, with a small hard-coded special-case dispatcher.
Existing global files (fixed table `PROC_NFILES=12`):

| Entry | Current content / behavior | Gap against Linux UAPI |
| --- | --- | --- |
| `version` | custom "Scepter version ..." string | not Linux `#1 ...`-style format; no gcc/build/version fields expected by readers |
| `uptime` | `<seconds> 0`, integer seconds only | Linux has two fractional seconds fields and idle time; no real idle accounting |
| `meminfo` | MemTotal/MemFree/MemAvailable/Buffers/Cached/SwapTotal/SwapFree only | missing Active/Inactive, Dirty/Writeback, Shmem, Slab, PageTables, Vmalloc, HugePages, etc.; MemAvailable/Buffers/Cached are zeros/approximations |
| `cpuinfo` | one synthetic i386 block, fixed vendor "GenuineIntel", flags `fpu tsc` | not actual vendor/model/features/MHz/bugs/cache data |
| `loadavg` | always `0.00 0.00 0.00 1/1 0` | no load tracking, running/total counts, last pid |
| `stat` | only `processes` and `procs_running` | no `cpu` lines, `intr`, `ctxt`, `btime`, `procs_blocked`, `softirq` |
| `tasks` | custom `pid ppid STATE name prio uticks sticks` | Linux has no `/proc/tasks`; should not be public UAPI |
| `mounts` | only 3 columns (`dev path fstype`) | Linux has 6+ columns with escaped spaces, mount options, `0 0`; needs mount IDs and options |
| `kallsyms` | all symbols as `T`, 32-bit address only | no symbol types, module symbols, sorted/relative behavior; root-only semantics not modelled |
| `modules` | `name size` only | Linux module fields (size, refcount, deps, state, address) and no module core parity |
| `acpi` | Scepter-specific `acpi_proc_summary()` text | not Linux `/proc/acpi` directory layout |
| `acpi_sleep` | custom writable `s1|s3|s4|s5` file | Linux has no such top-level file; use `/sys/power/state` (see sysfs plan) and `/proc/acpi` compatibility entries |

Existing dynamic entries:

- `/proc/self` and `/proc/thread-self` are synthetic directory entries
  (`special=1`), not Linux magic symlinks (`self -> <pid>`, `thread-self ->
  <pid>/task/<tid>`).
- `/proc/self/ns/<type>` and `/proc/thread-self/ns/<type>` expose UTS, IPC,
  mount, PID, net, user and cgroup namespace fd snapshots; `/proc/<pid>/ns/`
  and `/proc/<pid>/ns/<type>` exist for tasks visible in the caller PID
  namespace.  This is the one area already aligned in shape; it still lacks
  `nsfs` inode/`stat` details and permission checks.
- `/proc/self/{uid_map,gid_map,setgroups}` are read/write; `uid_map`/`gid_map`
  are generated as whole buffers, `setgroups` dynamic.  `/proc/thread-self`
  variants are accepted.  Per-PID `uid_map`/`gid_map`/`setgroups` for
  other tasks are not exposed.
- `/proc/<pid>` is a synthetic directory (`special=7`) listing only `ns` and
  `comm`; `/proc/<pid>/comm` is read-only generated content; `/proc/self`
  listing is `ns`, `uid_map`, `gid_map`, `setgroups`.  No `status`, `stat`,
  `statm`, `cmdline`, `environ`, `maps`, `mounts`, `mountinfo`, `fd`, `fdinfo`,
  `task`, `limits`, `cgroup`, `io`, `sched`, `wchan`, etc.
- Readdir builds the PID list by walking all tasks and translating IDs with
  `pidns_nr_in`; `self`/`thread-self` are listed as directories rather than
  symlinks.  There is no `task/` hierarchy and no TID-per-thread directory.

Cross-cutting limitations of the current implementation:

- Every normal file is generated into a `procbuf_t` at `open()` and copied
  linearly from that snapshot; no `seq_file`-like iterator, no live multi-page
  streams, no `poll`, no mmap, no `SEEK_END`; `stat` sizes are the generated
  snapshot lengths.  Linux procfs files are generally `seq_file` with dynamic
  contents and `st_size=0` (except a few).
- `procfs_write` only handles uid/gid maps, setgroups and `acpi_sleep`; all
  other entries are read-only.  There is no `/proc/sys` write path.
- No procfs symlink or magic-link support; no symlink targets (`fd/N`, `cwd`,
  `root`, `exe`, `self`, `mounts`); no `d_type` symlinks.
- No top-level structure beyond the 12 files, synthetic `self`/PIDs and
  `ns`/`comm`: missing `/proc/sys`, `/proc/net`, `/proc/sysvipc`, `/proc/bus`,
  `/proc/driver`, `/proc/fs`, `/proc/irq`, `/proc/tty`, `/proc/acpi` as a
  directory, `/proc/scsi`, `/proc/ide`, `/proc/sys/fs`, etc.
- Inode numbers are mostly constants/synthetic, modes are fixed by `stat`
  (0444 for normal files, 0644 for map files, 0555 for dirs), and ownership
  is not Linux-like (e.g. `/proc/kallsyms` is not root-only, `/proc/tasks` is
  world-readable).  Permissions for per-PID sensitive files do not follow
  Linux ptrace/dumpable rules.
- `stat` metadata (`st_mode`, `st_nlink`, `st_uid`, `st_gid`, `st_size`,
  `st_blocks`, times) is incomplete for procfs; VFS lacks symlink creation.
- No working `/proc/sys` sysctl registration, no per-netns or per-IPC-ns
  backing, no write permission/capability checks.
- `/proc/mounts` does not escape spaces/tabs/newlines in paths; no mount IDs,
  parent IDs, root paths or superblock options (needed by `mount`, `findmnt`,
  `umount`, mount namespaces and `mountinfo` consumers).
- No `/proc/<pid>/task/<tid>`; no `/proc/<pid>/fd` and `fdinfo`; no
  `/proc/<pid>/maps`/`smaps`; no `cmdline`/`environ`/`auxv`; no `status`
  (capabilities, Vm*, signal masks, threads, cpus_allowed).

## 3. Target procfs semantics and architecture

### 3.1 Procfs core (P0)

Replace the single generated-buffer model with a small Linux-style procfs
core:

- `proc_dir_entry` tree: name, parent, mode, uid, gid, `proc_ops`/`file_ops`
  (open/read/write/llseek/poll/mmap/release), procfs private data, inode
  number, dynamic children.  Top-level and per-PID directory entries are
  registered statically or synthesized during lookup/list.
- Dynamic inode/dentry lookup supporting:
  - static directories/files,
  - per-PID directories (`<pid>`, `task/<tid>`) looked up in the caller's
    PID namespace, with `pidns_find_tgid`/`pidns_find_tid`-equivalent
    existence checks,
  - per-net/ipc namespace directory content selection at open time,
  - symlinks (relative/absolute magic links) resolved by VFS `follow_link`,
  - stable inode numbers and `d_type`.
- A `seq_file`-style iterator API: `start/next/stop/show` over task lists,
  VMA lists, mounts, sockets, IRQ tables etc., plus a `single_open` helper for
  small generated files.  Buffer growth, overflow, lseek and partial reads
  must behave like Linux (`seq_lseek` semantics).
- Fixed-format helpers (`proc_dostring`, `proc_dointvec`, `proc_dointvec_minmax`,
  `proc_doulongvec_minmax`) and a sysctl table (section 3.4).
- Write semantics: copy into a bounded kernel buffer, trim one trailing
  newline, validate, apply atomically, return the original user count; return
  `-EINVAL/-ERANGE/-EFAULT/-EPERM` exactly as Linux; allow partial writes only
  where Linux does; `O_TRUNC`/`O_APPEND` behavior; reject writes to read-only
  files with `-EACCES`/`-EIO`/`-EPERM` as Linux (normally `-EACCES` from mode
  check; read-only open rejects `O_WRONLY` with `-EACCES`).
- `readdir` includes `.`/`..`? VFS may handle; entries have correct d_type
  (`DT_DIR`, `DT_REG`, `DT_LNK`); static order need not be lexical, but
  `/proc` itself should list dynamic directories and existing files.
- Namespace awareness: `self`/`thread-self` are symlinks to caller's
  numeric `pid`/`task/<tid>` in the caller PID namespace; PID listings use
  translated IDs; `/proc/<pid>/net/*` is a view of the target's net namespace
  (normally `/proc/self/net` is a symlink to `<pid>/net`); `/proc/net` is a
  symlink to `self/net`; `/proc/sysvipc` uses caller IPC namespace.
- Mount options and behavior: register filesystem names `proc`/`procfs`;
  parse mount data (`hidepid=` optional post-2.6.32, `gid=`);
  `subset=pid` optional later; mount flags `nosuid/nodev/noexec` handled by
  VFS.  Procfs must remain read-only at the VFS level for creation/deletion.
- Permission and ptrace-access model: first phase uses Linux modes from the
  entry table (`0444`/`0644`/`0400`/`0200` etc), root ownership, plus
  `CAP_SYS_ADMIN`/`CAP_SYS_PTRACE`/owner checks for sensitive files.  Second
  phase adds `dumpable`, `PR_SET_DUMPABLE`, `ptrace_may_access` style checks
  for `/proc/<pid>/{mem,maps,environ,fd,...}`, `/proc/<pid>/stat` visibility,
  and optional `hidepid` behavior.  Do not retain the current world-readable
  `/proc/tasks`.

### 3.2 Symlinks and magic links

Procfs needs real symlinks; the VFS already resolves links in other
filesystems, so add procfs symlink inodes with a target resolver:

- `/proc/self -> <current translated pid>`
- `/proc/thread-self -> <pid>/task/<tid>`
- `/proc/mounts -> self/mounts`
- `/proc/<pid>/cwd`, `/root`, `/exe -> <path>` (magic links; `readlink`
  returns the path; opening follows to the inode if it still exists)
- `/proc/<pid>/fd/<n> -> <path>` (for pipes/sockets Linux uses
  `pipe:[id]`/`socket:[id]`; otherwise the original path)
- `/proc/<pid>/fdinfo/<n>` regular file
- `/proc/<pid>/task/<tid>/...` same link rules
- `/proc/net -> self/net`
- `/proc/<pid>/net -> <pid>/net` view directory
- `/proc/self/ns/*` and `/proc/<pid>/ns/*` already act as nsfs magic links;
  preserve `stat`/inode semantics and `setns` behavior.

Magic-link lookup must not leak references; `readlink` of a vanished process
returns `-ENOENT`; opening `/proc/self/fd/N` duplicates the underlying file
description (not just a path reopen) exactly as Linux.

### 3.3 Target global entries

Implement in this priority order; formatting is part of the contract.

**Core/P1**

- `version`: Linux format strings including release/version/build info.
- `uptime`: `<up seconds>.<centiseconds> <idle seconds>.<centiseconds>`,
  driven by monotonic tick/idle counters.
- `loadavg`: real 1/5/15-minute load (Linux fixed-point export), running/total
  counts, last allocated PID.
- `meminfo`: full Linux field set backed by buddy/VM counters; only real
  fields, zeros where genuinely untracked but named as Linux expects.
- `cpuinfo`: one block per CPU (single CPU), actual vendor/model family,
  stepping, MHz, flags (from CPUID), cache size; no fabricated GenuineIntel
  when the CPU is not Intel.
- `stat`: `cpu` line with user/nice/system/idle/iowait/irq/softirq/steal/guest
  (single CPU aggregate + per-cpu), `intr` counts, `ctxt`, `btime`,
  `processes`, `procs_running`, `procs_blocked`, `softirq` lines.
- `cmdline` (kernel command line), `filesystems` (`nodev` flags for pseudo
  filesystems and registered disk FS names), `devices` (char/block major
  lists), `misc` (misc devices), `partitions`, `diskstats`, `swaps`.
- `interrupts`, `softirqs`, `ioports`, `iomem`, `timer_list`, `locks`,
  `keys`, `key-users`, `crypto`, `execdomains`, `sysvipc/{msg,sem,shm}`,
  `modules`, `kallsyms`, `vmstat`, `buddyinfo`, `zoneinfo`, `pagetypeinfo`,
  `slabinfo`.
- Remove `/proc/tasks` from the public surface (Linux has no such file);
  keep nothing private in `/proc` unless clearly namespaced and documented.
- `/proc/sys`, `/proc/net`, `/proc/bus`, `/proc/driver`, `/proc/fs`,
  `/proc/irq`, `/proc/tty`, `/proc/acpi`, `/proc/ide`, `/proc/scsi` and other
  directories with the entries listed in 3.4-3.6.

**Driver/bus entries (P4; owned jointly with driver-plan)**

`/proc/devices` (char/block major names), `/proc/misc` (misc minor names),
`/proc/ioports`, `/proc/iomem` (resource tree with owner names),
`/proc/interrupts` (per-IRQ counters + names + CPU0), `/proc/softirqs`,
`/proc/timer_list` (clocksource/clockevent/timers; Linux text shape),
`/proc/partitions`, `/proc/diskstats`, `/proc/swaps`, `/proc/fb`,
`/proc/tty/drivers`, `/proc/tty/driver/serial`, `/proc/consoles`,
`/proc/bus/pci/devices`, `/proc/bus/input/devices`, `/proc/bus/usb/devices`
(compatibility; sysfs is primary), `/proc/acpi/{info,wakeup,battery,...,
ac_adapter,...}` Linux layout, `/proc/apm`, `/proc/driver/rtc`,
`/proc/scsi/scsi` and `/proc/scsi/sg/*`, `/proc/ide/*` legacy only for IDE
UAPI tools, `/proc/floppy` only if Linux has it (it does not; omit).
These are read-only unless Linux makes them writable (e.g. `/proc/acpi/wakeup`
for wakeup enable bits).

### 3.4 `/proc/sys` (sysctl) plan

Add a registration table with name, data pointer or handler, mode, capability
and optional per-namespace context:

- `kernel/`: `hostname`, `domainname`, `osrelease`, `ostype`, `version`,
  `pid_max`, `threads-max`, `printk`, `printk_ratelimit`,
  `printk_ratelimit_burst`, `panic`, `panic_on_oops`, `sysrq`,
  `core_pattern`, `core_pipe_limit`, `core_uses_pid`, `suid_dumpable`,
  `ns_last_pid` (if PID allocator supports it), `random/{boot_id,uuid,
  entropy_avail,poolsize,write_wakeup_threshold}`, `keys/*` if key quota,
  `shmmax`, `shmmni`, `shmall`, `msgmax`, `msgmnb`, `msgmni`, `sem`,
  `hotplug` (uevent helper path), `offsets`/`firmware_config` only if real.
- `vm/`: `overcommit_memory`, `overcommit_ratio`, `overcommit_kbytes`,
  `dirty_ratio`, `dirty_background_ratio`, `dirty_writeback_centisecs`,
  `dirty_expire_centisecs`, `vfs_cache_pressure`, `min_free_kbytes`,
  `max_map_count`, `swappiness`, `drop_caches`, `mmap_min_addr`,
  `panic_on_oom`, `nr_hugepages` only if hugepages are supported (otherwise
  omit).
- `fs/`: `file-max`, `nr_open`, `overflowuid`, `overflowgid`, `pipe-max-size`,
  `pipe-user-pages-soft`, `pipe-user-pages-hard`, `protected_hardlinks`,
  `protected_symlinks`, `suid_dumpable`, `leases-enable`, `lease-break-time`,
  `inotify/max_user_watches`, `inotify/max_queued_events`,
  `epoll/max_user_watches`, `quota/*` (only with quota support).
- `net/`: per-net-namespace table, implemented knobs only:
  `ipv4/ip_forward`, `ipv4/ip_default_ttl`, `ipv4/ip_local_port_range`
  (write two ints), `ipv4/ip_local_reserved_ports`, `ipv4/icmp_echo_ignore_all`,
  `ipv4/icmp_echo_ignore_broadcasts`, `ipv4/tcp_*` knobs that the TCP stack
  actually honors, `ipv4/conf/{all,default,<iface>}/{forwarding,rp_filter,
  accept_redirects,...}` where supported; `ipv6/conf/*` equivalent; `core/
  {somaxconn,netdev_max_backlog,rmem_max,wmem_max,optmem_max,netdev_budget,
  message_burst,message_cost}`; `unix/max_dgram_qlen` and `netlink/*` only if
  implemented.  Unsupported knobs must not appear; a write to an existing
  knob must have real effect and correct ranges.
- `dev/cdrom/info` (drive name/feature/`CDROM_*` capabilities as Linux),
  `abi/` only for implemented interfaces.
- `net` tables are selected by the current net namespace; sysctl reads and
  writes must reflect per-ns state and fire netlink/notification where Linux
  does (notifications may be deferred).

`/proc/sys` writes require entry mode/ownership plus `CAP_SYS_ADMIN` for
global admin knobs; net knobs require `CAP_NET_ADMIN` in the owning user
namespace.  Return `-ENOENT` for missing path components, `-EACCES` for mode
denial, `-EINVAL`/`-ERANGE` for bad values, and accept Linux whitespace
rules.

### 3.5 Per-process `/proc/<pid>` and `/proc/<pid>/task/<tid>` (P2/P5)

Linux-standard files and required fields:

| File | Required implementation |
| --- | --- |
| `comm` | task name, newline; writable by owner (truncate to TASK_COMM_LEN-1, strip newline); inherited on fork/clone; exec sets from basename |
| `cmdline` | original `argv` NUL-separated, trailing NUL; empty for kernel threads/zombies as Linux |
| `environ` | original `envp` NUL-separated; permission owner/root (ptrace read) |
| `stat` | exact Linux `/proc/[pid]/stat` field order for the selected baseline (2.6.32: 44 fields, ending with `delayacct_blkio_ticks`, `guest_time`, `cguest_time`; post-2.6.32 fields such as `start_data`..`exit_env`/`exit_code` only if explicitly adopted): pid, comm in parentheses, state, ppid, pgrp, session, tty_nr, tpgid, flags, minflt, cminflt, majflt, cmajflt, utime, stime, cutime, cstime, priority, nice, num_threads, itrealvalue, starttime, vsize, rss, rsslim, startcode, endcode, startstack, kstkesp, kstkeip, signal, blocked, sigignore, sigcatch, wchan, nswap, cnswap, exit_signal, processor, rt_priority, policy, delayacct_blkio_ticks, guest_time, cguest_time |
| `statm` | size resident shared text lib data dirty pages (in pages, Linux order) |
| `status` | Name, Umask (if tracked), State, Tgid, Ngid (0/none), Pid, PPid, TracerPid, Uid/Gid 4 values each, FDSize, Groups, NStgid/NSpgid/NSsid (with pid ns), VmPeak/VmSize/VmLck/VmPin/VmHWM/VmRSS/VmData/VmStk/VmExe/VmLib/VmPTE/VmSwap, RssAnon/RssFile/RssShmem, Threads, SigQ, SigPnd/ShdPnd, SigBlk/SigIgn/SigCgt, CapInh/CapPrm/CapEff/CapBnd/CapAmb, NoNewPrivs, Seccomp (0), Cpus_allowed/Cpus_allowed_list, Mems_allowed/Mems_allowed_list, voluntary_ctxt_switches, nonvoluntary_ctxt_switches; align names/order to Linux |
| `statm`/`maps`/`smaps`/`smaps_rollup` | VMA list with address-perms-offset-dev-inode-pathname; smaps per-VMA Size/KernelPageSize/MMUPageSize/Rss/Pss/Shared_Clean/Shared_Dirty/Private_Clean/Private_Dirty/Referenced/Anonymous/Swap; rollup totals |
| `mounts`, `mountinfo`, `mountstats` | `mounts` six columns with escaping; `mountinfo` IDs/parent/major:minor/root/mountpoint/options/optional/fstype/source/super-options; per namespace; procfs mount IDs |
| `fd/`, `fdinfo/` | directory of numeric symlinks with `O_CLOEXEC` handled; `fdinfo/N` pos, flags, mnt_id, ino; socket/pipe descriptions as Linux (`socket:[inode]`, `pipe:[inode]`, anon_inode) |
| `cwd`, `root`, `exe` | magic symlinks; target path from `fs`/file getpath; `[deleted]` suffix where Linux adds it; permission checks |
| `ns/` | existing seven namespace files; add per-PID `uid_map`/`gid_map`/`setgroups`; symlink/magic-link stat behavior |
| `task/` | directory of TID entries, each with per-thread files (`stat`, `status`, `comm`, `syscall`, `stack`, `wchan`, `sched`, `children` where per-thread); `/proc/<pid>/task/<tid>` symlinks for thread-group relations; tasks visible only via PID namespace translation |
| `limits` | RLIMIT_* current/soft/hard and units, exact Linux order/names (including new limits like RTTIME only if present in struct) |
| `io` | rchar, wchar, syscr, syscw, read_bytes, write_bytes, cancelled_write_bytes from per-task accounting |
| `cgroup` | cgroup path(s) relative to cgroup namespace root; `0::` legacy? Linux 2.6.32 hierarchy lines `<hierarchy>:<controllers>:<path>` — use mounted hierarchy, controllers and namespace root |
| `mountinfo`/`ns`/`cgroup` namespace interactions | reflect target's namespaces/view, not caller's where Linux does |
| `oom_score_adj`/`oom_adj` | range -1000..1000 and -17..15 legacy mapping, inherited and writable per rules |
| `sched`, `schedstat`, `syscall`, `wchan`, `stack` | Linux names/format from scheduler state; `[kernel stack]` only if safe; single CPU fields |
| `personality`, `loginuid`, `timers`, `timer_list`, `timex`, `autogroup`, `coredump_filter`, `clear_refs`, `pagemap`, `numa_maps`, `cpuset`, `cpus_allowed`, `cpus_allowed_list`, `timerslack_ns`, `reclaim`, `attr/` | implement where the underlying kernel facility exists (e.g. cpuset masks, cpus_allowed), otherwise return `ENOENT`/`EINVAL` like Linux rather than fabricated success; writable knobs with correct validation |
| `children`, `task/<tid>/children` | optional Linux procfs successors; implement if tools need them, same `pid ...` format |
| `auxv`, `syscall`, `syscall` | aux vector from exec data; syscall nr/args/stack/sp/pc when stopped/blocked as Linux; if unavailable return `-EIO`/`-ENOSYS` exactly |
| `mem` | `/proc/<pid>/mem` read/write via `process_vm`/VMA permissions if adopted; otherwise omit or implement with ptrace checks; do not expose half-working write |
| `uid_map`/`gid_map`/`setgroups` | also available for other tasks in visible user namespaces with permission checks; current self behavior preserved |

Also required: `/proc/<pid>/net` view directory (symlink to per-netns proc net
tree for target's net namespace), `/proc/<pid>/ns/` (already), `/proc/<pid>/
mountinfo`, `/proc/self` and `/proc/thread-self` symlinks, `/proc/<pid>/task/
<tid>`; top-level `/proc/<pid>` permissions and `hidepid` optional; PID
namespace translation for every numeric ID in these files and in `stat`
(4th/5th `NStgid/NSpgid/NSsid` fields are translated, raw IDs in `pid/tgid`
fields).

Implementation order for per-PID:

1. Core identity/lifecycle: `stat`, `statm`, `status`, `cmdline`, `comm`
   (writable), `cwd`/`root`/`exe` links, `fd/` + `fdinfo/`, `limits`,
   `cgroup`, `oom_*`, `environ`, `auxv`, `personality`.
2. Memory: `maps`, `smaps`, `smaps_rollup`, `pagemap`/`numa_maps` limited to
   supported single-node state, `clear_refs` write semantics.
3. Scheduling/signals/accounting: `sched`, `schedstat`, `syscall`, `wchan`,
   `stack`, `io`, `timers`, `timer_list`, `timex`, `schedstat`, signal masks
   in `status`, cpus_allowed/cpuset.
4. `task/` hierarchy, per-thread files and symlinks, `children`.
5. `mounts`/`mountinfo`/`mountstats` and per-PID `net` view.
6. Permission/ptrace/dumpable rules and namespace edge cases.

### 3.6 `/proc/net` and network namespace views (P4, with driver-plan P6)

Implement `/proc/net` as a symlink to `self/net` and a per-netns directory
containing Linux 2.6.32 files: `dev` (interface table, Linux columns),
`arp`, `route`, `ipv6_route`, `if_inet6`, `tcp`, `udp`, `raw`, `unix`, `netlink`,
`packet`, `protocols`, `stat`, `softnet_stat`, `snmp`, `snmp6`, `dev_mcast`,
`rt_acct`, `psched`, `wireless` (empty if no wireless), `netlink` and
`fib_trie`/`fib_triestat` optional.  Each is read against the calling
net namespace; `/proc/<pid>/net` against the target's net namespace.
`/proc/net/dev` must feed BusyBox `ifconfig`/`netstat` and `ip` expects the
sysfs/netlink path.

### 3.7 `/proc/sysvipc` and `/proc/bus`/driver hierarchy

- `/proc/sysvipc/{msg,sem,shm}` Linux header/column format from the IPC
  namespace tables (already namespaced); `id`, `key`, permissions, uid/gid,
  cbytes/qnum etc.
- `/proc/bus/pci/devices` Linux text columns (bus/slot/func/vendor/device/irq/
  BARs/size) and `/proc/bus/pci/BB/DD.F` optional binary config view; backed
  by PCI core.
- `/proc/bus/input/devices` Linux blocks (I: Bus/Vendor/Product/Version, N:
  Name, P: Phys, S: Sysfs, U: Uniq, H: Handlers, B: PROP/EV/KEY/REL/ABS/...)
  from input core.
- `/proc/bus/usb/devices` legacy text + optional `/proc/bus/usb/BBB/DDD`
  nodes; sysfs is primary once USB lands.
- `/proc/tty/drivers` columns (driver name, major, minor range, type, name),
  `/proc/tty/driver/serial` per-UART counters/line, `/proc/consoles`
  (device, flags, major:minor, name), `/proc/fb` (`0 fb0`), `/proc/apm`,
  `/proc/driver/rtc`, `/proc/acpi` Linux paths.

## 4. Implementation phases and exit criteria

| Phase | Deliverable | Depends | Exit criteria |
| --- | --- | --- | --- |
| R0 | Procfs core rewrite: directory tree, inode/symlink/magic-link, seq iterator, write/seek/error semantics, mount options, namespace-aware lookup | driver-plan P0/P1 (VFS symlink/stat fields) | existing proc tests still pass; `/proc/self` is symlink; per-PID/task enumeration; seq read/lseek works |
| R1 | Global system files (3.3 core) real formats; remove `/proc/tasks`; `/proc/sys` framework | R0 | `uptime`, `free`, `ps`, `top`, `mount`, `df`, `ifconfig` parse without errors; custom field checks |
| R2 | Per-PID identity/lifecycle files + links + `fd`/`fdinfo` + `limits`/`cgroup` | R0, VFS proc hooks | `ps`, `top`, `ls -l /proc/$$/fd`, `cat /proc/self/status`, `limits`, `cwd`/`exe` links match Linux shape |
| R3 | `/proc/sys` tables (kernel/vm/fs/net/dev/abi) with per-ns backing | R0, driver/network knobs | `sysctl -a` parses; write/read round trips; permission/range errors match |
| R4 | Memory/scheduling files (`maps`, `smaps`, `io`, `sched`, `syscall`, `stack`, `task/`, `mountinfo`) | R2 | `lsof`/`pmap`-style parsers work; `mountinfo` parses with `findmnt`-style test |
| R5 | Driver/bus/net proc views (`/proc/net/*`, `/proc/devices`, `/proc/misc`, `/proc/interrupts`, `/proc/partitions`, `/proc/diskstats`, `/proc/tty/*`, `/proc/fb`, `/proc/acpi`, `/proc/bus/*`) | R0, driver-plan P1-P8 | `lspci`, `lsusb`, `ifconfig`, `route`, `netstat`, `ipcs`, `dmesg`/`hwclock`-style readers work; per-netns views isolated |
| R6 | Permissions/ptrace/hidepid, namespace edge cases, stress/fuzz | R1-R5 | no PID/namespace leaks; invalid pointers/lengths return Linux errno; procfs memory/reference safety under fork/exit/nsexit race stress |

Procfs must not be a dumping ground of Scepter-private text.  Any compatibility
diagnostic from the old `/proc/acpi` or `/proc/acpi_sleep` layout must move to
a clearly non-UAPI name or be removed after Linux `/sys` paths are in place.

## 5. Testing plan

Use the serial QEMU harness and compare against a Linux reference where
possible:

- **Format goldens**: field-count/order tests for `/proc/stat` (52 fields for
  `<pid>/stat`), `status`, `meminfo` required names, `mountinfo` 10+ fields,
  `/proc/devices`, `/proc/misc`, `/proc/partitions`, `diskstats`,
  `/proc/interrupts`, `/proc/net/dev`.  Store expected key sets in test code,
  not brittle whitespace-only comparisons.
- **BusyBox/coreutils**: `ps`, `top`, `free`, `uptime`, `mount`, `df`, `ls`,
  `cat`, `dmesg`, `ip`, `ifconfig`, `route`, `netstat`, `ipcs`, `sysctl`,
  `hwclock`, `lspci`, `lsusb`, `mdev`; all must run against `/proc` without
  `[SYSCALL] Unknown`/`not found` errors.
- **Per-PID checks**: fork child with known cmdline/env/maps/fds/signals;
  parent inspects `/proc/<pid>/*`; compare values; `readlink` on cwd/root/exe/fd;
  verify `/proc/self`/`thread-self` link targets; thread groups and
  `task/<tid>`.
- **Permissions**: non-root reads of `kallsyms`/`mem`/`environ`/`fd`; ptrace
  attach/detach and dumpable transitions; PID/IPC/net/user namespace views;
  hidepid optional.
- **Write tests**: `/proc/sys` round trips and invalid ranges, `/proc/<pid>/comm`,
  `oom_score_adj`, `clear_refs`, `uid_map`/`gid_map`/`setgroups` unchanged,
  `/proc/acpi/wakeup`; ensure read-only entries reject writes with the Linux
  error and no side effects.
- **Lifetime/race**: fork/exec/exit threads while reading `task`, `fd`, `maps`,
  `stat`; kill/namespace teardown; mount/unmount procfs; no panics or stale
  data after PID reuse.
- **Negative/format fuzz**: truncated/oversized reads, lseek beyond EOF,
  directories opened/seeks, symlink loops (self/mounts), malformed mount
  spaces/newlines, deep task paths.
- **Build regression**: image validation, existing serial shell and procns /
  namespace / ptrace / cgroup tests remain green.

## 6. Dependencies and non-goals

- Requires VFS support for symlinks in procfs, 64-bit `stat` fields, file
  `ioctl` on proc entries where Linux has them, and mount-info metadata in
  mount table (IDs, parent IDs, root, options).
- Requires device model/sysfs for many driver entries; the synthetic procfs
  views may be implemented before sysfs as long as they use the same driver
  state and ownership.
- `/proc/kcore`, full `/proc/fs/nfsd`, `/proc/sys/sunrpc`, `/proc/acpi` legacy
  battery tree beyond Linux 2.6.32 compatibility, and `/proc` entries for
  unimplemented subsystems remain out of scope.  When a Linux file is absent,
  absent means `ENOENT`; it must not return fabricated success.

## 7. Immediate next steps

1. Implement R0 core (directory/inode model, symlinks, seq iterator, dynamic
   PID/task lookup, permission table) behind the existing `procfs` mount.
2. Replace the 12 placeholder generators with R1 real fields; add `/proc/sys`
   registration and `/proc/devices`/`/proc/misc` as soon as drivers expose
   major/minor tables.
3. Add R2 per-PID files (`status`, `stat`, `statm`, `cmdline`, `fd/`,
   `fdinfo/`, `limits`, `cwd`/`exe`/`root`) and `task/`.
4. Add `/proc/net` and driver/bus views in step with driver-plan P2-P8.
5. Re-run the full test matrix and update `linux-cap.md`, `drivers.md` and
   `syscall-plan.md`; remove any remaining non-Linux procfs placeholders.
