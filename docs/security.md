# Security & permissions

This document describes the discretionary access control (DAC), credential
and authentication model added in the security pass, plus the known gaps.

## Credentials

Each task has `uid/euid/suid`, `gid/egid/sgid`, `fsuid/fsgid`, supplementary
`groups[16]`, and `umask`.

* `setuid`/`setgid`: privileged (euid 0) sets real/effective/saved ID and the
  corresponding fs ID; unprivileged may select real or saved IDs and gets
  euid/fsuid (or egid/fsgid) updated.  Group setters gate on **euid**, so a
  setuid-root helper works even when its egid is the caller's group.
* `setreuid`/`setregid`/`setresuid`/`setresgid`: Linux-style transition rules;
  every success syncs `fsuid = euid` / `fsgid = egid`; `setuid(1000)` drops
  all of `uid/euid/suid/fsuid` so root cannot be regained via saved IDs.
* `setfsuid`/`setfsgid`: return the old fs ID; can only select
  real/effective/saved IDs (or anything as euid 0).  Filesystem checks use
  **fsuid/fsgid**, so `setfsuid` confines file access.
* IDs are validated to `<= 65535` (on-disk ext2/minix IDs are 16-bit).
* `getgroups`/`setgroups` (root) with up to 16 supplementary groups.

## Filesystem DAC

`fs/vfs.c` enforces permissions centrally, using fsuid/fsgid, the supplementary
group list, and owner→group→other selection.  Root bypasses R/W but executing
a regular file still requires at least one execute bit.

* `open`: read requires R; write / `O_TRUNC` requires W; `O_RDWR` requires
  both; directories cannot be opened for writing; existing `O_CREAT|O_EXCL`
  returns EEXIST.  Creating requires W|X on the parent directory and new
  objects are owned by the creating fsuid/fsgid.
* Path traversal: every directory component of a path is checked for search
  (X) permission in open, access, chdir and exec.
* `mkdir`/`mknod`/`symlink`: parent W|X, new owner = fsuid/fsgid.  Device and
  block nodes require root; non-root `mknod` cannot set setuid/setgid.
* `unlink`/`rmdir`: parent W|X; sticky-bit directories (`01000`, e.g. /tmp)
  only allow the directory owner, victim owner, or root to delete.
* `rename`: W|X on both parents plus sticky rules on the source parent.
* `link`: protected hardlinks — only owner or root may link a file they do not
  own; W|X on the destination parent; no directory hardlinks.
* `chmod`/`fchmod`: only the owner or root may change the mode.  Non-root
  owners cannot set setgid unless they belong to the file's group.
* `chown`/`fchown`: root may change any ID; owners may only change the group
  to one they belong to.  Both clear setuid/setgid bits.
* `utime`/`futime`: owner/root or write permission.
* `fs_stat`/`fs_fstat` zero the stat buffer first (no uninitialized timestamp
  leaks); devfs/procfs initialize uid/gid.

### execve and setuid/setgid

`do_exec` opens the image through `fs_open_exec()`, which requires a regular
file and execute permission (not read permission) for the caller.  After all
fallible loader work, and before entering userspace, the kernel applies
`S_ISUID`/`S_ISGID`: euid/fsuid = file uid, egid/fsgid = file gid, and
resets saved IDs (`suid=euid`, `sgid=egid`) on every exec.  `AT_SECURE` is
set when real and effective IDs differ.  `AT_UID/EUID/GID/EGID` come from the
post-transition task credentials.

## Kernel hardening from the syscall audit

* `rt_sigreturn`: user sigcontext can no longer choose CS/SS/EFLAGS; CS=0x1B,
  SS=0x23 and a sanitized EFLAGS (no IOPL/VM/NT/RF) are forced.
* `mmap`/`mprotect`: PROT_READ requires the fd be readable; PROT_WRITE on a
  MAP_SHARED mapping requires the fd be writable (checked in mmap and when
  mprotect adds write).
* `pread`/`pwrite`: use kernel bounce buffers + copy_to/from_user (no raw
  user pointer into filesystem code).
* `kill`: sender must share real or effective UID with the target (or hold CAP_KILL);
  SIGCONT allowed within a session.  `kill(-1)` skips others' processes.
* `/proc/kallsyms` is root-only (0400); there is no separate symbol-lookup syscall.
* `prlimit64` on another process requires matching UID or root.
* Pipe fds (fs_id == -1) are rejected by seek/truncate/readdir/ioctl/mmap/
  fchown/fstatfs/fchdir instead of indexing `fs_drivers[-1]`.
* `close_range` compares unsigned (handles `~0U`), so `close_range(3, ~0U)`
  works.
* `O_NOFOLLOW` is accepted and makes final-component symlink opens fail with
  ELOOP; symlink resolution is described below.
* `access()` uses the real UID/GID; `fs_open` uses fsuid/fsgid.

## Users, login, su, sudo

`tools/mkusers.sh` writes into the userland staging root:

* `/etc/passwd` — `root` (0, gid 0), `user` (1000, gid 1000)
* `/etc/group` — `root:0`, `wheel:10:user`, `user:1000`
* `/etc/shadow` — `$6$` SHA-512 crypt hashes (`root`/`scepter`,
  `user`/`user`); file mode 0600
* `/etc/sudoers` — `root ALL=(ALL) ALL`, `%wheel ALL=(ALL) ALL`
  (mode 0440)

`tools/mk_rootfs.sh` applies `/bin/su` and `/bin/sudo` mode 04755,
`/init`/`/bin/*` 0755, `/etc/shadow` 0600 and `/etc/sudoers` 0440.  The ext2
inodes are created under `fakeroot`, so populated files are root-owned.

* `login` — must run as root.  Prompts for user and password on `/dev/tty`
  (echo off), verifies with `crypt(3)` against `/etc/shadow`, drops groups/
  gid/uid via setgroups32 + setresgid32 + setresuid32, sets HOME/USER/LOGNAME/
  PATH and execs the user's shell.  3 attempts, 1 s delay, locked/empty
  hashes rejected.
* `su` — setuid root.  `su [user] [-c cmd] [-l]`.  Non-root callers must
  authenticate as the target user; root skips auth.  Sanitized environment,
  direct exec of shell with `-c` (no shell metacharacter evaluation).
* `sudo` — setuid root.  Minimal `/etc/sudoers` parser (`user`/`%group`,
  host field, `(runas)`, `ALL` or exact absolute command, optional
  `NOPASSWD:`).  Authenticates invoking user unless root; requires the target
  to be a root-owned regular file not writable by group/other; sets all IDs
  to 0/empty groups and execs directly (no shell).

**init still spawns `/bin/sh` as root by default** so existing serial test
harnesses keep working.  To require console login, run `/bin/login` from
`/etc/rc` or change init's `execve("/bin/sh", ...)` to `/bin/login`.

## Tests

* `tests/user/permtest.c` + `suidhelper.c` (run `/bin/permtest` as root from
  the serial shell): 25 assertions — file modes 0600/0644/0000, create/mkdir/
  unlink in root 0755 dir, sticky dir, chmod/fchmod/chown of non-owned files,
  /etc/shadow access, mknod device/setuid, kill init/parent, regain root via
  setresuid/setreuid, exec non-executable file, supplementary group access,
  setuid-root exec, setfsuid confinement, root access.  **25 passed, 0 failed.**
* Manual serial tests: `su user -c /bin/id` → uid=1000; `su root -c ...` with
  root password → uid=0; wrong password rejected; `sudo /bin/id` after
  `su user -c ...` with user password → uid=0, wrong password rejected;
  `/bin/login` as user/user → shell with uid=1000 and whoami=user; wrong
  password → Login incorrect and reprompt.
* Existing `tests/user/serial_shell_test.py` still passes.

## Second hardening pass (2026-12-31, later)

### Symbolic links and O_NOFOLLOW

`vfs_resolve_links()` resolves symlinks component-wise after lexical
normalisation: intermediate links are always followed, the final component is
followed for open/stat/access/chdir/chmod/chown/utime and NOT followed for
lstat-style operations (readlink, unlink, rmdir, mknod, mkdir, link source,
rename, symlink destination).  Absolute targets are anchored at the process
chroot through `resolve_path()`, relative targets at the link's directory,
and a 40-link limit returns `-ELOOP`.  `O_NOFOLLOW` is translated to an
internal flag and makes `open` of a final symlink fail with `ELOOP`
(musl's `getspnam_r` TCB lookup works; symlink attack on `/etc/shadow`
via `/permtest/shadowlink` is denied for uid 1000 while the same link is
readable by root; chmod through a symlink to a root-owned file is denied).
Verified: `ln -s` links resolve for cat/su, dangling links -> ENOENT, loops
-> error without hanging.

### Mount flags

`mount_table[]` stores Linux `MS_*` flags; `sys_mount` passes its flags to
`fs_mount_ex()`.  Enforced: `MS_RDONLY` (write/create open, truncate,
parent-checked mutations), `MS_NOEXEC` (exec open), `MS_NODEV` (opening char/
block device nodes), `MS_NOSUID` (exec skips setuid/setgid).  Default
internal mounts have flags 0.

### no_new_privs, scheduling, RLIMIT_NPROC, ELF caps

* `prctl(PR_SET_NO_NEW_PRIVS)` (38) / `PR_GET_NO_NEW_PRIVS` (39) and
  `PR_SET_DUMPABLE`/`PR_GET_DUMPABLE` (3/4).  no_new_privs is inherited across
  fork and makes exec ignore setuid/setgid bits.
* `nice()` and `sched_setparam()` refuse to *raise* priority for
  non-root (no CAP_SYS_NICE); lowering priority still allowed.
* `fork()` enforces `RLIMIT_NPROC` against the number of processes owned by
  the caller's real UID (returns EAGAIN).
* ELF loading rejects images whose total mapped size exceeds 48 MiB or the
  task's RLIMIT_AS, and requires execute permission on the PT_INTERP
  interpreter (`fs_open_exec`).
* errno fixes: `getcwd` returns the length including NUL; `read`/`write`
  validate the fd first (EBADF) and propagate negative errno instead of
  collapsing to -1/EIO; `F_DUPFD` rejects negative minimum fd with EINVAL.

### tmpfs / initramfs ownership and mode

tmpfs nodes store `mode`, `uid`, `gid`; creation uses the caller's
fsuid/fsgid and the mode/umask (no more fixed 0777/0666), and
chmod/fchmod/chown/fchown are implemented.  initramfs extraction keeps the
cpio mode including setuid/setgid/sticky (0xFFF) and sets owners; ramfs files
honour the supplied mode (fixes /init and /lib interpreter execute bits).

### Admin/security completion pass (2027-01-02)

* Filesystem DAC now consults `CAP_DAC_OVERRIDE`, `CAP_DAC_READ_SEARCH`,
  `CAP_FOWNER`, `CAP_FSETID`, `CAP_CHOWN` and `CAP_MKNOD` (with the legacy
  `fsuid==0` root shortcut preserved so `setfsuid()` confinement still
  works); chown/chmod/mknod/utime paths use the corresponding capability
  classes.
* User namespaces: UID/GID maps are recursively translated through nested
  parent namespaces, reject overlapping or non-contained ranges, and drive
  `stat`/`chown` ownership mapping.  UTS hostname/domainname changes are
  gated by capability in the UTS namespace's owning user namespace.
* `syslog` console on/off/level actions, per-task `ioperm`/`iopl`, `vhangup`,
  `pivot_root`, `kexec_load`, `sysfs`/`bdflush`/`idle`/`query_module`,
  `/proc/sys` + `_sysctl`, `perf_event_open` (software/hardware, sampling,
  groups, read_format, mmap ring), BPF maps and socket-filter programs,
  stacked cBPF seccomp filters, and keyring graph/permission/timeout
  operations are implemented.
* A built-in capability LSM with securityfs (`/sys/kernel/security/lsm`) is
  present; pluggable SELinux/AppArmor/Smack policy modules are not.

### Still open (not implemented, by design/scope)

* Parent-map/capability edge cases for deeply nested user namespaces and
  `setns` ownership transitions remain partial; security labels are absent.
* Path-based checks still stat before the driver re-resolves the path, so a
  theoretical TOCTOU window remains (single-CPU non-preemptible syscalls make
  it hard to exercise, but it is not formally eliminated).
* FAT/ISO9660 have no DAC storage; FAT files report synthetic 0644/0755
  root-owned modes (mount options uid=/gid=/umask= not implemented).
* Some legacy syscall errno mappings remain rough (e.g. `readv`/`writev`
  count >16 truncation, `sys_lseek` mapping) and `RLIMIT_NPROC` counts only
  by real UID.
* `prctl` option coverage is incomplete; `/proc/tasks` and several procfs
  views are world-readable; full `/proc/self` parity and pidfd are absent.
* Namespace isolation remains partial (mount propagation, per-netns external
  networking, full user-namespace map/scoping, cgroup controller semantics);
  see [linux-cap.md](linux-cap.md) and [syscall-plan.md](syscall-plan.md).
