# Scepter current state

## 2. Current state

### 2.1 Working

- CPU detection in [kernel/cpu_detect.c](../../kernel/cpu_detect.c); the kernel is
  compiled i386 and the x87/MMX/SSE code generators are disabled.
- CPU tiers from CPUID and the 486 alignment-check probe; APIC/ACPI paths are
  feature-gated; 486 uses PIC/PIT.
- AHCI is disabled when the CPU has no usable TSC.
- QEMU checks pass for `486,-fpu`, `486`, `pentium` and `pentium3`, including the
  expected PIC/APIC choice.
- musl 1.2.6 is vendored at [third_party/musl](../../third_party/musl).
- Linux-style initial stacks with auxv: `AT_PHDR`, `AT_PHENT`, `AT_PHNUM`,
  `AT_PAGESZ`, `AT_BASE`, `AT_ENTRY`, credentials, `AT_RANDOM` and `AT_EXECFN`.
- i386 `set_thread_area`/`get_thread_area`, per-task TLS state, GDT slot 6, TLS
  reload on task switch and TLS inheritance across `fork`; see
  [kernel/tls.c](../../kernel/tls.c).
- Static musl programs have run under Scepter, including a fork/TLS test that
  ran parent and child and reaped the child. Linux i386 `rt_sigprocmask` is
  implemented.
- Linux open flags are translated at the syscall boundary for `open`, `creat`,
  `dup3`, `pipe2` and `fcntl`. Static musl programs can open and read files.
- Linux `stat64`/`lstat64`/`fstat64`/`fstatat64`, `statx` and `getdents64` are
  implemented and tested with static and dynamic musl: `stat`, direct `statx`
  and directory iteration work. `statx` supplies 64-bit timestamps; musl no
  longer needs the 32-bit-time stat64 fallback.
- `python tools/build_musl.py` reproducibly builds the static and shared i486
  musl sysroot (including the response-file workarounds, compiler runtime
  helpers, `libc.so` and `/lib/ld-musl-i386.so.1`).
- The kernel loads `ET_DYN` executables and `PT_INTERP` interpreters, supplies
  `AT_BASE` and `AT_ENTRY`, and a dynamically linked musl test passed `stat`,
  directory iteration, `fork`/`wait`, and a 1 MiB `malloc` under Scepter.
  The interpreter is loaded at `0xB0000000`. The same dynamic test passed on
  QEMU `486` and `486,-fpu` as well as `pentium3`.
- `MAP_FIXED`, VMA splitting for partial `mprotect`/`munmap`, and partial
  unmapping are implemented. This fixed an interpreter RELRO protection bug that
  made a libc data page read-only across `fork`.
- The ELF loader creates non-overlapping page-granular code VMAs from the
  per-page union of segment permissions. This fixed a COW fault on a `.bss` page
  shared with the preceding read-only segment.
- The tty termios ABI now matches Linux i386 (60-byte layout with `c_line`,
  `c_cc[32]`, input/output speed). `TCGETS`/`TCSETS` and pointer-based
  `TIOCSPGRP`/`TIOCGPGRP` are supported. A dynamic musl `tcgetattr`/`tcsetattr`
  test passed, as did the custom `stty`.
- The default build uses the musl userland. Dynamic musl `init`, `sh` and
  all 69 surviving coreutils (including `[`) were built into `build/musl-root`
  and booted to an interactive shell from the default `scepter.img`; the
  custom crt/libc was removed. (2027-01-01: the 69 custom coreutils were
  replaced by BusyBox 1.36.1, a pinned git submodule linked statically against
  musl; only `init`, `initramfs_init`, `login`, `su`, `sudo` and `testmod`
  remain in `userland/`.  Applet symlinks are emitted into ext2/initramfs by
  the image builders from `build/busybox.links`.) A clean `scepter.py build`
  builds the musl sysroot when missing, builds BusyBox and the userland, and
  produces a bootable image.
- A broad all-musl coreutils smoke run covered process launch, `stat`/`statx`,
  directory I/O, `uname`, `df`/`statfs64`, `free`/`sysinfo`, `ps`, `date`,
  `stty`, `sleep`, file copies, text filters, `xargs`, `id`, `hostname`,
  `mount`, `true`/`false`, `which` and `poweroff` with no unknown syscalls.
- Linux i386 compatibility calls needed by musl were added: `statfs64`/
  `fstatfs64` (268/269), time64 `clock_gettime`/`clock_getres` (403/406),
  `getuid32`/`getgid32`/`geteuid32`/`getegid32` (199..202), Linux `nanosleep`
  (162), `utimensat` (320) and `_llseek` (140).
- Per-task x87/FXSR state is switched at every context switch. CPUs without
  FXSR use `FNSAVE`/`FRSTOR`; FXSR/SSE CPUs use `FXSAVE`/`FXRSTOR` after
  enabling `CR4.OSFXSR` and, when SSE exists, `CR4.OSXMMEXCPT`. The CR4 feature
  itself is now gated to family 5 and later, not 486. `fork` inherits the live
  x87/FXSR state, `exec` resets it, and `schedule` swaps it eagerly. New tasks
  get an FNINIT template with MXCSR reset to `0x1F80`; the FXSAVE image covers
  x87, MMX, XMM0-7 and MXCSR. A userland stress (`fputest`) has passed x87,
  MMX, SSE and SSE2 register state plus MXCSR across `fork`, `sched_yield()`
  and a blocking `waitpid()` on QEMU `486`, `pentium3` and `qemu32`.  Actual
  no-x87 systems (or the `fpu=emu` override) use the Linux 0.11-derived
  software emulator; QEMU's `-fpu` only clears the CPUID FPU bit while TCG
  still executes x87, so the fault-safe presence probe reports the hardware
  that is actually present.
- Signal delivery now carries the Linux i386 `_fpstate_32` (624 bytes): the
  112-byte legacy FPU header plus the 512-byte FXSAVE image on FXSR CPUs, or
  the legacy header built from FNSAVE on older FPUs. `sigcontext.fpstate`
  points at it, and old `sigreturn`/`rt_sigreturn` restore the saved state
  after the handler returns. A handler that clobbers ST0/XMM0 no longer
  destroys the interrupted process's FPU/SSE state. Dynamic musl tests passed
  x87 state and the `_fpstate` legacy ST on `486`, `pentium` and `pentium3`,
  plus XMM0 state and the `_fpstate` XMM area on `pentium3`.  A system with no
  hardware x87 reports no FPU context; its user x87 instructions are handled by
  the software emulator instead of reaching the hardware signal path.
- Linux i386 `rt_sigaction`/`rt_sigreturn` are implemented with the Linux
  `k_sigaction` layout and per-action `sa_restorer`. Signal delivery now builds
  Linux i386 `sigframe`/`rt_sigframe` frames on the user stack; musl's
  `__restore` and `__restore_rt` trampolines return through the old sigreturn
  and the new `rt_sigreturn` frames. `SA_SIGINFO` passes a filled `siginfo_t`
  and `ucontext_t` (including the interrupted gregs). `SA_RESETHAND`,
  `SA_NODEFER`, signal masks, nested handlers and old fallback trampolines are
  preserved. A dynamic musl test passed both a simple handler and an
  `SA_SIGINFO` handler that checked `si_signo`/`si_code` and `REG_EIP`.
- Linux `rt_sigpending`/`rt_sigsuspend` and `sigaltstack`/`SA_ONSTACK` are
  implemented. Linux `sigset_t` uses bit `N-1` for signal N while the kernel
  stores bit N; all Linux signal syscall masks now convert at the boundary.
  `sigsuspend` defers restoring the saved mask until the pending signal has
  been delivered, and restores it if the signal is ignored or stops the task.
  A dynamic musl test passed a signal on an alternate stack, a blocked pending
  signal, and `sigsuspend` delivering an already-pending signal (handler ran,
  `sigsuspend` returned `EINTR`).
- Linux i386 `openat`, `mkdirat`, `fchownat`, `unlinkat`, `renameat`,
  `renameat2`, `linkat`, `symlinkat`, `readlinkat`, `fchmodat` and `faccessat`
  are implemented for absolute paths and `AT_FDCWD` relative paths. Relative
  paths through another directory fd still return `ENOSYS`. A dynamic musl
  test passed directory creation, file creation, access/chmod/chown, rename,
  hard and symbolic links, readlink, fstatat and unlink/rmdir. This also fixed
  readlink returning the byte count instead of success and ext2 fast-symlink
  truncation/unlink, which had been treating target bytes in `i_block[]` as
  block pointers.
- Both tty0 (VGA) and ttyS0 (serial) now store a foreground process group
  and deliver ISIG signals to that group. `TIOCSPGRP`/`TIOCGPGRP` use the
  pointer ABI on both devices. The shell puts simple commands and pipeline
  stages in their own process groups (setting the group in both parent and
  child to close the fork/exec race) and sets the foreground group around
  foreground jobs. A dynamic musl test passed `tcsetpgrp`/`tcgetpgrp` and a
  negative-PID `kill` that terminated a child process group. Shell pipelines
  still work. `pause` (29) was also added because musl's `pause()` used it.
- File-backed VMAs now hold a refcounted `open_file_t` reference instead of
  relying on the original fd number. `fork` and `vma_split_at` take additional
  references, page faults read through the held file, and shared writeback on
  `munmap`/exit uses it. A dynamic musl test mmapped a file, closed the fd,
  reopened a different file (which took the same fd number), then faulted the
  old mapping; the page still came from the original file. fd allocation also
  now chooses the lowest free descriptor, matching Linux and exercising the
  reuse case.
- A real additional musl shared library (`libfoo.so`) loaded through
  `dlopen("/lib/libfoo.so", RTLD_NOW)`, resolved `dlsym(handle, "foo")` and
  returned 42 for `foo(21)` on QEMU 486. This exercises file-backed mmap
  lifetime, the interpreter's loader, `MAP_FIXED`/`mprotect` and `dlclose`
  beyond the interpreter/libc itself.
- Boot protocol v2 adds generation, boot-volume LBA/size and initramfs
  address/size/CRC fields and is accepted by the kernel alongside v1. Stage 2
  CRC-checks and loads an optional raw initramfs after the kernel (at physical
  0x00800000) and hands it through boot info; the kernel reserves the range
  from the buddy allocator. A 2 MiB initramfs boot on QEMU 486 verified the
  stage-2 CRC/load, the v2 fields, and the `[MM] initramfs reserved` range.
  The default image boots to the shell with v2 and no initramfs.
- The 486-era boot fallbacks are implemented and tested. Stage 1 and stage 2
  read through INT 13h LBA first and fall back to CHS geometry when LBA is
  unavailable. Stage 2 also falls back to E801 and then INT 15h AH=88 when
  E820 returns nothing. Test-only switches force the paths on QEMU:
  `--force-chs`/`--force-e820` in the Boot Control Block, and
  `-DSCEPTER_FORCE_STAGE1_CHS=ON` for stage 1. Forced stage-1 CHS, forced
  stage-2 CHS and forced E801 all booted to the shell on QEMU 486. A `-vga
  none` boot leaves VBE absent and the kernel keeps 80x25 text mode.
- User-mode CPU exceptions are converted to Linux signals instead of killing
  the kernel. `#UD` maps to `SIGILL`, `#DE`/`#NM`/`#MF`/`#XF` to `SIGFPE`,
  `#DB`/`#BP` to `SIGTRAP`, `#AC` to `SIGBUS`, and `#GP`/`#SS`/`#NP`/`#TS` and
  related faults to `SIGSEGV`. The exception frame is translated to the
  syscall/IRQ frame shape for `do_signal`, then the rewritten user context is
  copied back before `iret`. A dynamic musl test confirmed `ud2` delivers
  `SIGILL`, division by zero delivers `SIGFPE`, and an x87 instruction on
  QEMU `486,-fpu` delivers `SIGFPE` instead of panicking the kernel.
- The non-Linux 900-series `SYS_NET_*` private ABI and the old `ifconfig`/`ping`
  commands are gone. The private-layout legacy syscalls were also removed:
  legacy signal action/mask/suspend/pending, old stat/fstat/lstat,
  statfs/fstatfs, getdents, old mmap and old nanosleep. `SYS_SIGRETURN` 119
  remains because musl's non-SA_SIGINFO restorer uses it. The 32-bit identity
  calls (`setreuid32`, `setregid32`, `setresuid32`/`getresuid32`,
  `setresgid32`/`getresgid32`, `setuid32`/`setgid32`) now dispatch; a dynamic
  musl test dropped to uid 1234/gid 4321 and confirmed the 32-bit get/set
  path, while privileged set attempts failed as expected.
- `rt_sigtimedwait` (Linux 177 and time64 421), `sigwaitinfo` and `sigwait`
  are implemented. The kernel consumes one pending signal from the requested
  set, fills the Linux siginfo, supports a NULL timeout (wait forever) and a
  PIT-based relative timeout, and returns `EAGAIN` on timeout or `EINTR` when
  another deliverable signal arrives. `send_signal` now also wakes the timer
  wait queue, so signal waits and `nanosleep` react without waiting for the
  next tick. A dynamic musl test passed `sigwaitinfo`, a 30 ms timeout on an
  empty set and `sigwait`.
- `SA_RESTART` is now honored for `read`, `write`, `readv`, `writev`,
  `waitpid`, `wait4` and `ioctl`. The syscall entry records the number and
  post-`int 0x80` EIP; on a catchable `SA_RESTART` signal with an `-EINTR`
  return, the saved signal frame is rewound to the 2-byte syscall instruction
  with the original argument registers. A dynamic musl test verified that a
  blocked pipe read restarted after a handled signal and returned the data,
  while `nanosleep` correctly returned `EINTR` instead of restarting.
- Controlling terminals now have tty session ownership on both `tty0` and
  `ttyS0`, `TIOCSCTTY`/`TIOCNOTTY`, background-read `SIGTTIN`, `TOSTOP`
  background-write `SIGTTOU`, session-leader exit hangup, and foreground
  restoration. `init` claims its console with `TIOCSCTTY`; the shell sets its
  own group as the foreground group at startup. A dynamic test verified the
  foreground group, `TIOCSCTTY` `EPERM` from a non-leader, `SIGTTIN` and
  `SIGTTOU` stops, a new session acquiring the free `tty0`, and reacquisition
  after the first session leader exited. The ioctl layer was also fixed to
  preserve driver errno values instead of flattening everything to `ENOTTY`.
- Directory-fd `*at` resolution works. `open_file_t` records the resolved
  absolute path when a file is opened, and the `*at` wrappers resolve relative
  paths against the dirfd's path (rejecting non-directory fds with `ENOTDIR`).
  `openat`, `fstatat`, `statx`, `utimensat`, `mkdirat`, `mknodat`,
  `fchownat`, `unlinkat`, `renameat`, `linkat`, `symlinkat`, `readlinkat`,
  `fchmodat`, `faccessat` and `futimesat` were exercised through a directory
  fd on ext2, including dot-dot traversal, hard links, symlinks, FIFOs and
  timestamp updates.
- Stage-2 VBE handoff works.  Stage 2 first tries the real INT 10h VBE BIOS
  (controller info, mode scan, SetMode with the linear-framebuffer bit) using
  low-memory buffers and the E820-style real-mode call; if that is absent or
  unusable it falls back to the VBE DISPI port pair (0x01CE/0x01CF) at the
  display device's PCI memory BAR.  Mode, framebuffer address, pitch, bpp and
  colour masks pass through the v2 boot info (`boot_mode`, `fb_*`).
  `video_init()` uses that framebuffer directly; with no stage-2 mode it
  tries the DISPI path itself and otherwise keeps 80x25 text mode.  QEMU
  reports `stage2: VBE INT10 0400x0300x20` and `[VIDEO] boot VBE 1024x768x32`;
  with `-vga none` both VBE paths are absent and the kernel keeps 80x25 text
  mode.  `486`, `486,-fpu`, `pentium` and `pentium3` all reach the shell.
- The libc-test harness (`tools/run_libc_test.py`) now runs plain and static
  functional twins (107 tests), regression (54), API and math.  Functional
  passes except `strptime` (musl 1.2.6 vs newer test-suite expectations); the
  syscall/regression/API suites pass, including `dlopen`/`dlsym`/`dlclose`.
  All syscall handlers now live in `kernel/syscall.c`; the former
  `kernel/syscall_new.c` and its header were merged into it, and
  [docs/syscalls.md](../syscalls.md) records the 174-number dispatch table.
  `daemon-failure` exposed a missing `RLIMIT_NOFILE` check in `dup()`/`open()`
  (now enforced); `lseek-large` led to 64-bit file offsets
  (`open_file_t.offset`, `fs_seek`, per-fs offsets, `_llseek`); `execle-env`
  led to quote/brace-aware `;` splitting and `{ ...; }` groups in `sh`;
  `raise-race` needed `tkill` (238) and was then excluded as a pthreads/RT
  signal test.
- `TIOCSPGRP` now validates that the new foreground process group exists in
  the caller's session; `rt_sigreturn`/`sigreturn` force `SIGSEGV` on a
  malformed frame instead of returning `EFAULT`.
- The legacy 16-bit uid/gid syscall numbers have been removed.  musl's
  `SYS_getuid32`/`SYS_setuid32`/group/chown/fsuid fixups all dispatch; the
  kernel now also implements the 32-bit `getgroups32`/`setgroups32`,
  `lchown32`/`fchown32`/`chown32` and `setfsuid32`/`setfsgid32` calls that
  musl selects.  A dedicated identity test passed.
- Correctness-foundation phase 5.1 is complete, and the follow-up PAE/highmem
  work is now also implemented: the real buddy allocator (split/coalesce,
  DMA/lowmem/highmem zones, refcounts) manages the full E820 usable range,
  with the boot loader selecting PAE (64-bit page-table entries) on CPUID
  and legacy two-level paging on 486 CPUs. Pages above the 896 MiB direct map
  are highmem; a 16-slot fixmap kmap window provides temporary access, and
  physical page addresses are 64-bit on PAE up to the 64 GiB PAE limit. Buddy
  metadata is allocated dynamically at boot from lowmem (not from the kernel
  image), and the kernel ends near 3.6 MiB; a `MEM_DMA` zone and 64 KiB ISA
  bounce-buffer pool remain. `mmtest` exercises order 0-10 split/coalesce,
  refcounts, DMA, highmem kmap, pages above 4 GiB, the computed 64 GiB
  metadata size and randomized allocation; `memstress` exercises large
  mappings and COW at 1/2 GiB. The scheduler tick source is now selected in
  priority order LAPIC timer > HPET timer 1 > PIT; the clocksource is HPET,
  calibrated TSC, or PIT fallback with unified realtime/monotonic clocks and
  deadline-based nanosleep. `mlock`/`munlock`/`mlockall` and `MAP_LOCKED`
  now fault and track locked VMAs, and block/char registries are dynamic
  lists rather than 32-entry tables. PCI devices are registered with BAR
  claiming/conflict checks, INTx/PIRQ routing, MSI programming and ISA
  IRQ/DMA ownership; and `copy_to_user` faults in missing pages and breaks COW
  mappings.  Details and deferrals are in
  [After Milestone 1](after-milestone-1.md#51-correctness-foundation-highest-priority).
- Storage phase 5.2 (storage/filesystem portion) is implemented.  The ATA
  driver uses LBA48 and bus-master DMA with PIO fallback and detects ATAPI
  CD-ROMs (block device 16, `/dev/cd0`); ATAPI reads use bus-master DMA with
  PIO fallback.  A 3.5" 1.44 MB floppy driver uses DMA channel 2 and exposes
  `/dev/fd0` and `/dev/fd1` (block devices 17 and 18) with lazy media
  detection.  `fat` reads and writes FAT12/FAT16/FAT32 (8.3, VFAT LFN,
  create/write/append/truncate, mkdir/rmdir/unlink/rename, DOS timestamps,
  FAT32 FSInfo, read-only attribute enforcement, chmod/utime); `iso9660` reads
  basic ISO9660/PVD.  Root discovery accepts `root=UUID=...` /
  `root=LABEL=...` (ext2, FAT, ISO9660) and `root=/dev/...`, with the BCB
  `root_partition` fallback; userland `mount` and the mount syscall auto-probe
  the filesystem type.  MBR parsing now follows extended EBR chains and keeps
  all primary/logical partitions in per-disk dynamic lists; `scnd_id` selects
  primary 1-4 or logical 5-255, and root discovery probes every partition.
  Verified in QEMU: FAT12 floppy (fd0, plus fd1 with a second image), FAT16
  and FAT32 disks, ISO9660 CD through ATAPI DMA, ext2 root, root=LABEL on
  ext2/FAT/ISO, root=UUID on ext2/FAT, FAT write tests on all three FAT
  variants, `mount /dev/hda1 /mnt`, an extended-MBR test disk with logical
  partitions 5-7 mounted and written through `/dev/hdb5`, and a userland test
  of bootvol restrictions and in-place bcb/kernel writes.  IDE remains the
  default disk; AHCI is unchanged.
- Storage chapter extracted to [storage.md](../storage.md). Floppy formats
  extended to 1.44M/1.2M/720K/360K/320K/180K/160K/2.88M with lazy media type
  detection (data rate + geometry probing), EBR chains get loopback/bounds/
  overlap safety, GPT partition support added (`part_gpt.c/h`, protective MBR,
  header/entry CRC verification, GUID type mapping, `/dev/hdaN` nodes), and a
  media update mechanism (`block_media_update`, `BLOCK_IOCTL_MEDIA_UPDATE`)
  reprobes all floppy media and all disk partition tables.
- The boot volume is now a `bootfs` filesystem (`include/bootfs.h`) with
  fixed files `bcb`, `kernel.img` and `initrd.img` (the initramfs is the
  regular in-place read/write `initrd.img` extent with a fixed 4 MiB
  capacity).  The
  bootloader validates the bootfs superblock, BCB v2 CRC, kernel CRC and ELF,
  then boots; there are no A/B slots or retry/fallback images and an error is
  reported as a boot failure.  `bootvol` lets the kernel/userland mount the
  volume and overwrite existing files in place, denying file/directory
  creation, deletion and size changes.  `tools/mkimage.py` and
  `tools/bootctl.py` use the new layout; a bootctl install bumped the BCB
  generation and booted correctly on QEMU.
- Kernel command-line parsing now handles `root=` in addition to `console=`;
  filesystem probe callbacks supply volume labels and UUIDs without mounting.

### 2.2 Known limitations

Milestone 1 exit criteria and the correctness foundation (5.1) are met.  The
following are non-blocking and remain as follow-up work:

- `libc-test` math: about 20 of 199 tests fail because the test binaries are
  compiled for i386/x87 and compare an 80-bit excess-precision intermediate
  as a double (`-ffloat-store` is ignored by clang; `fenv` and `sqrt` fail this
  way).  This is a test-vendor/compiler precision issue, not a kernel fault.
  `strptime` fails on `%s`/short `%z` (newer test-suite behavior musl 1.2.6
  does not implement).  Open POSIX Test Suite and LTP subsets are not in the
  tree and have not been run.
- Controlling-terminal coverage still omits `O_NOCTTY` open assignment and
  non-leader `TIOCNOTTY` per-process detach; the current model has
  session-level (not per-process) controlling-tty ownership.  The tested
  matrix covers session ownership, `TIOCSCTTY`/`TIOCNOTTY`, `SIGTTIN`,
  `TOSTOP`/`SIGTTOU`, foreground pgrp, session-leader hangup, pgrp-session
  validation and reacquisition.
- Some less-common Linux syscalls and the socket/thread/session subsystems
  remain unimplemented.
- The scheduler tick source is selected as LAPIC timer > HPET timer > PIT;
  full ACPI AML `_PRT` evaluation is still not implemented (PIIX/ICH PIRQ
  routing is the fallback), and shared PCI INTx lines still have one handler
  in the dispatch table.
- CPU audit work is implemented and documented in [cpu.md](../cpu.md):
  full CPUID/AVX2/NX reporting, fault-safe FPU corroboration, Linux-0.11-derived
  x87 emulation for no-FPU systems, a TSS I/O-bitmap fix, dedicated #DF stack,
  PSE/PGE/NX, three-slot TLS, a build-time no-x87/SIMD check, CR0.WP and
  SMEP/SMAP (AC=0 default, stac/clac around direct user copies).  Remaining
  limits are no SMP/threads/AVX/XSAVE/MTRR write-combining; #AC is
  detection-only.
- PAE/highmem is implemented up to the 64 GiB physical address limit with
  dynamic buddy metadata. A non-PAE 486 remains limited to physical RAM below
  4 GiB. RLIMIT_MEMLOCK is not charged for locked pages.
- Storage limits: ISO9660 is basic PVD only (no Joliet, Rock Ridge,
  multi-extent or interleaved files); the floppy driver is 3.5" 1.44 MB
  drives A/B only; FAT has no exFAT, no backup-FSInfo update, no long-name
  case-only rename update and no directory-into-its-own-subtree protection.
  FAT timestamps have DOS two-second/date-only semantics.  No USB storage,
  El Torito, installer/rescue media or userland self-update command yet.
  AHCI is left unchanged and is not the default test/boot disk.
- There are no Linux sockets, no threads/futex and no SMP.

Initramfs and memory audit (2026-12-30): a gzip-compressed cpio initramfs is
mounted as the initial root (`/`), providing /init, /bin/sh, /bin/mount and
musl libs; the disk root is mounted at /mnt and the initramfs /init chroots
into it according to /etc/initramfs.conf. The memory audit items were
implemented: gfp-style zone fallback, page-owner tags, allocation-site
counters, buddy double-free/refcount debug checks, per-zone watermarks, a
shrinker list (block cache), reclaim retry compaction, kmap debug tracking,
RLIMIT_AS/RLIMIT_MEMLOCK charging, and initramfs range freeing. `python
tools/scepter.py matrix` runs the 128 MiB maximum-feature matrix (initramfs
root, disk chroot, swap) across 486/pentium/pentium3/qemu32/max; swapoff
syscall numbers are Linux 87/115.
- The QEMU matrix smoke tests cover the four CPUs at 128 MiB, plus
  `486,-fpu` at 512 MiB and 1 GiB, the `isapc` TSC/PIT clocksource fallbacks,
  storage runs with FAT12 floppy drives A and B, FAT16/FAT32 disks, an
  ISO9660 CD over ATAPI DMA and the bootfs volume, plus FAT write/delete/
  mkdir/rename, FSInfo, timestamp and read-only attribute tests on all three
  FAT variants; AHCI and the remaining device combinations have not all been
  re-run on this revision.
- The missing hardware support is detailed in section 2.3.  The complete
  driver, CPU, memory and fallback-chain reference is
  [docs/drivers.md](../drivers.md); the syscall reference is
  [docs/syscalls.md](../syscalls.md).

### 2.3 Hardware gaps

| Subsystem | Present | Material gap |
| --- | --- | --- |
| Boot | BIOS MBR, LBA INT 13h + CHS fallback, bootfs single kernel.img (no A/B fallback), BCB v2 CRC, bootctl manager, ELF32 stage 2, E820/E801/AH=88 fallback, v2/initramfs handoff, INT 10h VBE + DISPI fallback | No El Torito, floppy/USB boot, installer/rescue media, or UEFI |
| CPU | CPU detection, full feature reporting, x87 software emulation, 3-slot TLS, GDT/TSS/IDT, PIC/APIC/IO-APIC, runtime PAE/NX/PSE/PGE, CR0.WP and SMEP/SMAP; see [cpu.md](../cpu.md) | No SMP, user threads, AVX/XSAVE support or MTRR write-combining; #AC detection-only |
| Memory | E820, 4 KiB paging, real buddy with dynamic metadata, runtime mm_layout, PAE highmem/kmap, 64-bit physical pages, slab, COW, mlock/mlockall, DMA zone + 64 KiB bounce pool, RAM-sized block cache, swapon/swapoff partition/file swap; see [mem.md](../mem.md) | No reclaim shrinkers; PAE limited to 64 GiB physical addresses; non-PAE RAM limited to below 4 GiB; no RLIMIT_MEMLOCK charging |
| Timers | LAPIC timer (vector 0x70)/HPET timer 1/PIT scheduler tick priority, PIT mode-2 latchable counter, RTC, HPET/TSC/PIT clocksource, clock_getres, interval timers; see [timer.md](../timer.md) | No tickless idle, POSIX timer devices or SMP per-CPU tick distribution |
| Interrupts | PIC and I/O APIC, PCI INTx via config/PIRQ, MSI programming, ISA IRQ/DMA ownership, BAR claiming/conflicts | No full AML `_PRT`, MSI-X or ISA PnP; shared INTx single handler |
| Console/video | VGA text; stage-2 INT 10h VBE BIOS linear mode; DISPI VBE fallback | Real VBE card coverage beyond QEMU not validated |
| Input | PS/2 keyboard and mouse, serial console | No USB HID, serial mouse or touchpad-specific support |
| Storage | IDE/ATA PIO LBA28+LBA48 and bus-master DMA, ATAPI CD over DMA (PIO fallback), floppy drives A/B with media format detection (eight 512-byte formats), MBR primary + extended/logical (EBR loopback/bounds safety), GPT (CRC-validated header/entries), media update reprobe ioctl; AHCI unchanged (not default); see [storage.md](../storage.md) | No SCSI, USB storage, floppy/CD install boot |
| Filesystems | ext2, minix3, read/write FAT12/16/32 (LFN, FSInfo, timestamps, read-only attribute), ISO9660 (basic, read-only), tmpfs, devfs, procfs, bootfs mount (`bootvol`), root UUID/LABEL, mount auto-probe | No exFAT/backup FSInfo, ext3 journal, Joliet/Rock Ridge or ISO multi-extent |
| Networking | RTL8139; raw frames; ARP/ICMP echo | No NE2000/3c90x/e1000, TCP/UDP/DHCP/DNS or socket API |
| Audio | PC speaker | No SB16/AdLib/AC'97/OSS-style PCM |
| Power | ACPI S1/S5 sleep, FADT reset reboot, power/sleep buttons, GPE/EC events, AML-based battery/AC/thermal/fan reporting via `/proc/acpi`, ACPI-backed `/dev/apm_bios` | No S3/S4 resume, APM BIOS INT 15h, tables above 4 GiB; see [acpi.md](../acpi.md) |
| Laptop/bus | PCI | No CardBus/PCMCIA or docking support |


Kernel modules (2026-12-30): ELF32 `ET_REL` `.kmod` loading was added
(`kernel/kmod.c`): insmod/rmmod syscalls (128/129), a build-generated KALLSYMS
table (`/proc/kallsyms`, root-only), `kmod_init`/`kmod_exit` lifecycle
callbacks, userland `insmod`/`rmmod`, and `tools/build_kmods.py`. No
production driver kmods exist; all test code lives in `tests/` as kmods
(`ksmoke.c`, `memsmoke.c`, `mmstress.c`) and is never loaded by `scepter.py
run`. The old in-kernel test hooks (mmtest/swaptest/cputest/dftest/wptest/
devtest, CPU probe self-tests, mm/memtest.c, SMAP/SMEP probe syscalls) were
removed from the kernel. `python tools/scepter.py matrix` runs the 128 MiB
maximum-feature matrix with initramfs, the test kmods, disk-root chroot and
swap; `scepter.py run` boots the full-featured machine (initramfs + chroot +
swap) without any test kmods. See [modding.md](../modding.md).
