# Scepter roadmap and development plan

**Decision date:** 2026-12-27  
**Status:** Milestone 1 is in progress.  
**Scope:** 32-bit x86 PCs, BIOS boot, 486 and later.

This is the single source of truth for the ABI, CPU, boot, userland and hardware
plan. It replaces the former POSIX/hardware roadmap, CPU/boot design note and
musl migration plan. Where the earlier documents disagreed, the decisions below
win.

## 1. Decisions

1. **Userspace C library: musl 1.2.6, vendored in-tree.**
   - The custom static libc and its headers are removed from the build.
   - Current `init` and the surviving coreutils are rebuilt against musl; they
     are not replaced by BusyBox/dash as the product's userland.
   - The musl source is pinned at [third_party/musl](../third_party/musl); the
     MIT license is retained. Builds must not require network access.

2. **Userspace ABI: Linux i386 only.**
   - Use Linux i386 UAPI values and layouts for open flags, `struct stat64`,
     `getdents64`, `mmap2`, signals, termios, errno and time64.
   - Remove the Scepter-private ABI. Old binaries are not expected to keep
     working, and there is no compatibility shim.
   - The private ABI is not kept as a second supported interface.

3. **Time: 64-bit `time_t` (time64).**
   - musl 1.2.6 uses 64-bit `time_t` on i386. The kernel implements the matching
     time64 syscalls and 64-bit metadata paths.
   - The 2038 problem is treated as a current ABI requirement, not deferred.

4. **Linking: static bring-up, dynamic in the first milestone.**
   - Static musl binaries remain useful for isolating kernel ABI failures.
   - Dynamic linking is required in Milestone 1, including `ET_DYN`,
     `PT_INTERP`, `/lib/ld-musl-i386.so.1`, shared `libc.so`, and the auxv values
     the dynamic loader reads.
   - `init` and the selected coreutils ship as dynamic musl binaries by the end
     of the milestone.

5. **CPU policy: 486 minimum; the kernel is built for i386.**
   - Build the kernel for the i386 instruction set so a true 386 can reach CPU
     detection and be stopped. Do not use x87, MMX or SSE in the kernel.
   - Support 486 and later. CPUID-capable CPUs are classified from CPUID; early
     CPUID-less 486s use the 486 alignment-check probe.
   - 386 is outside the supported and tested matrix. The rejection path remains
     as a safety guard; QEMU cannot exercise it.
   - 486SX/no-FPU systems boot and run integer userspace. A missing x87 is not
     emulated in this milestone; x87 use is expected to fault.
   - Use runtime feature gates for APIC, MSR, TSC, PSE and later optional
     features. A 486 uses PIC/PIT and IDE. AHCI remains disabled on CPUs without
     a usable TSC until a PIT-based timeout path is written.

6. **Boot redesign is part of Milestone 1.**
   - Replace the FAT16 boot path with a raw Scepter boot volume, a fixed Boot
     Control Block and A/B kernel slots.
   - Keep the root filesystem separate from the kernel slots. The root remains
     ext2 for now; later root/media filesystems are separate work.
   - The raw boot volume, Boot Control Block and A/B slots replace the FAT16
     stage 2 path; the temporary FAT16 fallback partition has been removed.

7. **FPU/SSE context is required before POSIX/FP validation.**
   - Add per-task x87 state and SSE state where the CPU supports it.
   - No-FPU 486SX systems remain bootable; floating-point support is not added
     through emulation in this milestone.

8. **Post-milestone priority: correctness first.**
   - After Milestone 1: use all usable low RAM, build the clock/timer
     abstraction and the IRQ/resource/DMA layer, then proceed to storage,
     networking, threads and wider hardware.
   - Threads and SMP are separate milestones. Threads are a compatibility
     requirement; SMP is a scaling feature.

9. **Commands: drop incompatible Scepter-only tools, do not shim them.**
   - Drop `ifconfig`, `ping` and `beep`.
   - Adapt `init`, `sh`, `clear`, `top` and `watch` away from the custom
     TTY-clear/foreground-PID interfaces. Use ANSI escapes and Linux tty/job
     control. `stty` uses Linux termios.
   - `mount`, `umount`, `reboot`/`poweroff`/`halt`, `sethostname`, `uname`,
     `free`, `dmesg` and the rest remain candidates where POSIX/Linux interfaces
     can express them.

10. **Testing: QEMU only.**
    - QEMU is the only emulator in the automated and manual test matrix.
    - It covers 486, 486SX/no-FPU, 586/686 and later CPU models plus the
      supported device set.
    - Bochs and 86Box are not used. A true 386 is not a test target, and a
      CPUID-less early 486 is a best-effort compatibility path.

## 2. Current state

### 2.1 Working

- CPU detection in [kernel/cpu_detect.c](../kernel/cpu_detect.c); the kernel is
  compiled i386 and the x87/MMX/SSE code generators are disabled.
- CPU tiers from CPUID and the 486 alignment-check probe; APIC/ACPI paths are
  feature-gated; 486 uses PIC/PIT.
- AHCI is disabled when the CPU has no usable TSC.
- QEMU checks pass for `486,-fpu`, `486`, `pentium` and `pentium3`, including the
  expected PIC/APIC choice.
- musl 1.2.6 is vendored at [third_party/musl](../third_party/musl).
- Linux-style initial stacks with auxv: `AT_PHDR`, `AT_PHENT`, `AT_PHNUM`,
  `AT_PAGESZ`, `AT_BASE`, `AT_ENTRY`, credentials, `AT_RANDOM` and `AT_EXECFN`.
- i386 `set_thread_area`/`get_thread_area`, per-task TLS state, GDT slot 6, TLS
  reload on task switch and TLS inheritance across `fork`; see
  [kernel/tls.c](../kernel/tls.c).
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
- The default build now uses the musl userland. Dynamic musl `init`, `sh` and
  all 69 surviving coreutils (including `[`) are built into `build/musl-root`
  and boot to an interactive shell from the default `scepter.img`; the custom
  crt/libc has been removed. A clean `scepter.py build` builds the musl sysroot
  when missing, rebuilds the userland, and produces a bootable image.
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
  x87/FXSR state, `exec` resets it, and `schedule` swaps it eagerly. A dynamic
  musl test passed x87 state across `fork`/`sleep` on QEMU `486` and `pentium`,
  and both x87 and SSE state on `pentium3`. QEMU `486,-fpu` still boots the
  integer userland to the shell and never executes x87 state instructions.
- Signal delivery now carries the Linux i386 `_fpstate_32` (624 bytes): the
  112-byte legacy FPU header plus the 512-byte FXSAVE image on FXSR CPUs, or
  the legacy header built from FNSAVE on older FPUs. `sigcontext.fpstate`
  points at it, and old `sigreturn`/`rt_sigreturn` restore the saved state
  after the handler returns. A handler that clobbers ST0/XMM0 no longer
  destroys the interrupted process's FPU/SSE state. Dynamic musl tests passed
  x87 state and the `_fpstate` legacy ST on `486`, `pentium` and `pentium3`,
  plus XMM0 state and the `_fpstate` XMM area on `pentium3`; `486,-fpu`
  reports no FPU context and skips.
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
- The FAT16 boot path is gone. The disk now has a raw type-`0xDA` boot volume
  at LBA 2048 with a 4 KiB primary and backup Boot Control Block, CRC32, and
  two 4 MiB kernel slots at `+0x10000`/`+0x410000`; the ext2 root is partition
  2. Stage 2 reads the MBR, validates the primary or backup BCB, checks the
  selected slot's kernel CRC32, loads the ELF32 image and jumps to it. A
  corrupt active slot falls back to the previous-good slot. The raw path,
  primary/backup BCB fallback and active-slot-to-B fallback were tested on
  QEMU 486; the temporary FAT16 fallback was tested before removal and is no
  longer in the image or stage 2.
- Boot protocol v2 adds slot/generation, boot-volume LBA/size and initramfs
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

### 2.2 Not done yet

- The old 16-bit uid/gid and old `set*` compatibility calls still exist
  alongside the 32-bit Linux identity calls.
- Some time64 compatibility calls (`clock_nanosleep_time64`,
  `utimensat_time64`) are stubs that return `ENOSYS`; normal values use the
  32-bit fallback. They need real implementations for post-2038 timestamps.
  The `utime` libc-test already reaches this gap through its `1LL<<32` case.
- Some less-common Linux syscalls and the socket/thread/session subsystems
  remain unimplemented.
- Syscall failure paths for signal delivery (`rt_sigreturn` with a malformed
  frame) return `EFAULT` instead of forcing a `SIGSEGV`.
- Controlling-terminal coverage is partial: `O_NOCTTY` open assignment,
  non-leader `TIOCNOTTY`/per-process detach, pgrp-session validation and the
  full job-control test matrix remain. tty session ownership, `TIOCSCTTY`,
  `TIOCNOTTY`, background `SIGTTIN`, `TOSTOP`/`SIGTTOU` and session-leader
  hangup now work.
- Additional shared-library coverage is still narrow: one `dlopen`/`dlsym`
  test has been run; broader library and dlclose/reload coverage remains.
- The vendored musl `libc-test` is now driven by `tools/run_libc_test.py`.
  The 53-test non-threaded dynamic functional subset passes 51 tests. `utime`
  now passes its normal, `UTIME_NOW`, `UTIME_OMIT`, fd-based and unlinked-file
  cases but its post-2038 `1LL<<32` check still fails on the time64 stub.
  `strptime` fails on `%s` and short `%z` (musl 1.2.6/test-suite expectation
  mismatch). `popen` now passes after the shell `-c`/job-control and kill
  signal-name fixes. The static twins, math, regression and API targets, plus
  Open POSIX Test Suite, LTP and real POSIX programs, have not yet been run.
- The raw boot path, boot-info v2/initramfs handoff and CHS/E820 fallbacks
  work, but real VBE mode setting from stage 2 and boot-result/attempt-counter
  bookkeeping are still missing.
- The buddy allocator manages at most `min(RAM/4, 896 MiB)`.
- There are no Linux sockets, no threads/futex and no SMP.
- The missing hardware support is detailed in section 2.3.

### 2.3 Hardware gaps

| Subsystem | Present | Material gap |
| --- | --- | --- |
| Boot | BIOS MBR, LBA INT 13h + CHS fallback, raw boot volume BCB/A-B slots, ELF32 stage 2, E820/E801/AH=88 fallback, v2/initramfs handoff | No real VBE setup, boot-result bookkeeping, El Torito, floppy/USB boot, or UEFI |
| CPU | CPU detection, PIC, APIC/IO-APIC, ACPI parsing, x87/FXSR context | No SMP, no PAE/highmem; 486+ only |
| Memory | E820, 4 KiB paging, buddy/slab, COW, 3 GiB/1 GiB split | Only a quarter of RAM is managed; no DMA zone or highmem |
| Timers | PIT at 100 Hz, RTC, APIC timer infrastructure | No calibrated TSC/LAPIC/HPET clocksource, no POSIX timers |
| Interrupts | PIC and I/O APIC, PCI INTx lines, IRQ registration | No PIRQ/ACPI `_PRT`, PCI resource manager, MSI/MSI-X or ISA PnP |
| Console/video | VGA text; Bochs/QEMU DISPI VBE | No real VBE BIOS mode setting |
| Input | PS/2 keyboard and mouse, serial console | No USB HID, serial mouse or touchpad-specific support |
| Storage | IDE PIO LBA28, AHCI, MBR | No ATA DMA, ATAPI CD, floppy, SCSI, USB storage, LBA48 or GPT |
| Filesystems | ext2, minix3, tmpfs, devfs, procfs | No kernel FAT32, ISO9660, ext3 journal or root-by-UUID |
| Networking | RTL8139; raw frames; ARP/ICMP echo | No NE2000/3c90x/e1000, TCP/UDP/DHCP/DNS or socket API |
| Audio | PC speaker | No SB16/AdLib/AC'97/OSS-style PCM |
| Power | ACPI shutdown | No APM fallback, sleep states or battery/thermal interface |
| Laptop/bus | PCI | No CardBus/PCMCIA or docking support |

## 3. Support policy and hardware baseline

- **Architecture:** 32-bit x86 only. Non-x86 ports, UEFI and x86-64 are out of
  scope until the 32-bit BIOS path is solid.
- **CPU floor:** 486. The kernel is i386-compiled for the 386 rejection guard;
  the musl userland is built for i486.
- **386:** rejected at boot as a safety guard; not tested or supported.
- **486SX/no-FPU:** boots and runs integer userspace; x87 instructions fault.
  No x87 emulator is required in Milestone 1.
- **586 and later:** full musl target; use CPUID/TSC/APIC/PSE features when
  present and keep PIC/PIT fallbacks.
- **P6/Pentium III and later:** PAE, PGE and SSE remain optional, feature-gated
  paths. SSE context is saved only when the CPU supports it.
- **Hardware target:** PC-compatible BIOS machines from the 486 era through
  roughly 1995-2005, with the 486 as the software floor. This includes ISA/PCI,
  IDE/ATAPI, PS/2, VGA/VBE, Ethernet and optional USB/audio of that period.
- **Test hardware:** QEMU only for automated and manual validation. Physical
  hardware results may be recorded later but are not a gate.
- **Prebuilt Linux binaries:** no promise beyond the ISA they were built for.
  Scepter's own musl userland targets i486; an arbitrary prebuilt i686 binary is
  not part of the contract.

## 4. Milestone 1: Linux ABI, musl, boot redesign and FPU correctness

Milestone 1 is complete only when dynamic musl `init` and the selected coreutils
boot from the new raw boot volume, the boot fallback tests pass, and the
FPU/SSE/POSIX validation described in section 6 passes.

### 4.1 Linux i386 ABI foundation

1. **UAPI header set.** Define one Linux i386 UAPI source of truth for:
   - `open` flags and `*at` path calls;
   - `struct stat64`/`fstatat64`, `getdents64`, `statx` fields;
   - `mmap2`/`mprotect`/`munmap`/`mremap`/`msync` flags and error conventions;
   - signal numbers, `sigaction`, `siginfo_t`, `SA_RESTART`, `sigaltstack` and
     `rt_sigreturn`;
   - `termios` and Linux tty ioctls;
   - time64 clock/timer types and syscalls;
   - errno, uname, sysinfo, getrandom, limits and scheduler calls.
2. **Open flags and file metadata.** Translate Linux flags at the syscall
   boundary, keep internal filesystem flags private, and remove the private
   userspace headers once the custom libc is gone.
3. **Linux syscall set required by static and dynamic musl programs.**
   - File: `open`/`openat`, `read`, `write`, `close`, `lseek`, `stat`/`fstat`/
     `lstat`, `statx`/`fstatat64`, `getdents64`, and the `*at` calls used by the
     surviving tools.
   - Memory: `brk`, `mmap2`, `munmap`, `mprotect`, `mremap`, `msync`.
   - Process: `fork`/`clone` (starting with process-only clone), `execve`,
     `wait4`/`waitid`, `exit_group`, `set_tid_address`, `set_robust_list`.
   - Signals: `rt_sigaction`, `rt_sigprocmask` (done), `rt_sigreturn`,
     `rt_sigpending`, `sigaltstack`; Linux i386 signal frame layout.
   - Time: time64 `clock_gettime`, `clock_getres`, `clock_nanosleep`,
     `nanosleep` and POSIX timers.
   - Misc: `uname`, `sysinfo`, `getrandom`, `sethostname`, `mount`/`umount2`,
     `reboot`, `getrlimit`/`setrlimit`.
4. **Signals.** Implement user-supplied restorers and `rt_sigreturn`,
   `SA_SIGINFO`, alternate signal stacks and `SA_RESTART`; preserve FPU/SSE
   state across signal delivery and return.
5. **Terminal semantics.** Make the foreground object a process group, implement
   controlling terminals and `TIOCSPGRP`/`TIOCGPGRP`/`tcsetpgrp`, and match
   Linux termios layouts and line discipline flags used by the shell and `stty`.
6. **ABI checks.** Add compile-time assertions against musl/Linux i386 UAPI and
   a small syscall conformance suite. The existing Linux-numbered syscall table
   in [include/kernel/syscall.h](../include/kernel/syscall.h) is not enough by
   itself; layouts and flags must match.

### 4.2 musl build and dynamic loading

1. Build and install static and shared musl with target i486 and time64.
   Include the compiler runtime helpers in
   [runtime/compiler_rt.c](../runtime/compiler_rt.c).
2. Provide a repeatable Windows path (MSYS2 make, Clang/LLD, response-file link
   workaround) and a native Linux/macOS path.
3. Add the shared `libc.so` and `/lib/ld-musl-i386.so.1` interpreter to the
   image. Supply `_dlstart` and the dynamic loader's auxv values.
4. Extend the kernel ELF loader to accept `ET_DYN`, handle `PT_INTERP`, map the
   interpreter and shared libraries at their chosen bases, and preserve the
   static `ET_EXEC` path for bring-up.
5. Verify static musl, then dynamic musl, then a dynamically linked shell and
   coreutils. The debug path remains: static binary first, dynamic binary
   second.

### 4.3 Raw boot volume and stage 2 redesign

Adopt the raw boot design in this milestone:

- A dedicated raw **boot volume** partition with no filesystem. Stage 2 no
  longer reads FAT16.
- A fixed, versioned, checksummed **Boot Control Block** at the start of the
  boot volume, with a backup copy. It describes the active slot, previous-good
  slot, slot states, image type, kernel and initramfs offsets/lengths, CRC32,
  command line, root selector and boot-result/attempt fields.
- Two kernel slots, recommended 4 MiB each but with the slot size stored in the
  control block, not hard-coded in stage 2. A 1 MiB slot is possible but is not
  the default. The loader hard-codes only the Boot Control Block LBA and stage
  2's location.
- The kernel remains an ELF32 image inside a slot; the existing ELF program
  header loader is retained. The initramfs is a separate raw blob, not a
  filesystem.
- Starting layout: LBA 0 is stage 1, LBA 1..32 holds stage 2, and the boot
  volume begins at LBA 2048 as an MBR partition of type `0xDA`. In the boot
  volume, `+0x0000` is the primary Boot Control Block (4 KiB), `+0x1000` the
  backup, `+0x2000` is reserved/alignment, `+0x010000` is slot A and
  `+0x410000` is slot B; the last two assume the recommended 4 MiB slots.
  These are concrete starting offsets, not stage-2 constants.
- Control-block fields: magic, version, header size, generation, active and
  previous-good slots, root partition/selector, per-slot state/type/kernel
  offset/length/CRC32/initramfs offset/length/CRC32/command line/boot-result and
  attempt counter, followed by a CRC32 of the control block.
- Stage 2 validates the primary/backup control block, selects the active or
  previous-good slot, checks CRCs, loads the ELF segments and `.bss`, loads the
  initramfs, and fills boot-info version 2.
- Add the BIOS fallbacks required by the 486-era floor: CHS reads when INT 13h
  LBA extensions are unavailable and E801/INT 15h-style memory fallbacks when
  E820 is absent.
- Set a VBE mode from real mode when available and pass mode, linear framebuffer
  address, pitch and masks through boot info. Keep a text-mode fallback. Real
  VBE card coverage and later card-specific work remain part of this plan, but
  the kernel must no longer depend on Bochs/QEMU DISPI alone for boot display.
- Update [tools/mkimage.py](../tools/mkimage.py) and
  [tools/scepter.py](../tools/scepter.py) to write the boot volume, both slots,
  control blocks, checksums and root selector.
- Add a boot manager utility (for example `bootctl`) that writes the inactive
  slot, validates it, switches only after validation, and keeps the previous
  slot as a rollback target. Init marks a successful slot good.
- The root filesystem remains separate. FAT32/ISO9660 and root discovery by
  UUID/label are later kernel filesystem work; they are not boot-loader
  requirements.
- GRUB/Multiboot2 remains an optional alternate boot protocol for loose-file
  development, not a reason to add filesystems to stage 2.

Boot acceptance tests: corrupt primary control block, fall back to backup;
corrupt active slot, fall back to previous-good slot; images larger than 1 MiB;
initramfs handoff; command-line handoff; missing VBE falls back to text; and
stage 2 works with the raw layout.

### 4.4 FPU/SSE context

- Save and restore per-task x87 state with `FSAVE`/`FRSTOR` on 486/Pentium
  systems.
- On CPUs with FXSR/SSE, enable the required CR4 state and use
  `FXSAVE`/`FXRSTOR`, including the MXCSR state.
- Preserve FPU/SSE state across context switches, kernel entry/exit paths that
  use FP state, signals and `fork`.
- Add a context-switch stress test with multiple processes using x87 and SSE
  where available.
- On a no-FPU 486SX, integer userspace still boots. x87 use is expected to fault;
  no emulator is part of Milestone 1. The `#NM` trap is delivered as `SIGFPE`
  through the normal Linux signal frame.

### 4.5 Replace init and coreutils

- Keep the old custom libc only until the first all-musl shell boot is
  reproducible, then remove it from the build and tree.
- Compile `init` and the surviving coreutils against musl. Dynamic is the
  default at the end of the phase; static builds remain a debugging option.
- Drop `ifconfig`, `ping` and `beep`, with no shim.
- Adapt `init`, `sh`, `clear`, `top` and `watch` to ANSI and Linux tty semantics.
  `init`/`sh` use `tcsetpgrp`/`TIOCSPGRP` rather than the old foreground-PID
  ioctl. `stty` uses Linux termios.
- Rebuild the root image with the shared libraries, the musl interpreter and the
  boot volume. The root filesystem remains ext2 at this point.

### 4.6 Milestone 1 exit criteria

- The kernel supports the Linux i386 ABI needed by dynamic musl `init` and the
  surviving coreutils, with no private user-visible ABI.
- Static and dynamic musl binaries run; the dynamic loader and shared `libc.so`
  work from `/lib`.
- The raw boot volume, A/B slots, control block, boot manager and fallback tests
  work, including the 486-era BIOS fallbacks.
- Per-task x87/SSE context tests pass.
- The QEMU matrix in section 6 passes; 486SX/no-FPU boots integer userspace.
- The custom crt/libc is removed from the default build.

## 5. After Milestone 1: correctness first

These phases are not prerequisites for the musl milestone, but the order below is
the roadmap after it.

### 5.1 Correctness foundation (highest priority)

- Make the buddy allocator use all usable low RAM below the direct-map ceiling;
  decide whether PAE/highmem is required. Add a DMA zone and ISA bounce-buffer
  pool before ISA DMA drivers.
- Define a clock/timer abstraction: PIT fallback, calibrated TSC/LAPIC/HPET when
  present, monotonic/realtime clocks and correct sleep/nanosleep accounting.
- Add the resource layer: PCI resource tracking, PIRQ/ACPI `_PRT`, ISA IRQ/DMA
  allocation, PCI INTx/MSI routing, and no per-driver hard-coded IRQ/port
  assumptions.
- Finish the remaining kernel write-to-user COW paths made necessary by the
  memory audit. The 486 `CR0.WP` write-protection concern applies only to the
  rejected 386 tier; the software COW behavior still has to be correct on every
  supported CPU.

### 5.2 Storage, install media and real VBE

- Add ATA DMA and LBA48; add ATAPI CD-ROM, floppy and USB UHCI/OHCI mass storage.
- Add kernel FAT32 and ISO9660, root discovery by UUID/label, and initramfs
  consumption as appropriate.
- Add El Torito/floppy/USB boot media and real VBE mode setting/fallback paths.
- Provide read-only rescue/install media and an installer that can create an
  ext2 root.

### 5.3 POSIX sockets and networking

- Add the socket object model and Linux i386 socket ABI, including `poll`/`select`,
  nonblocking behavior and `SIGPIPE`.
- Add IPv4, UDP, TCP, DHCP client, DNS resolver and AF_UNIX IPC.
- Add common period NIC drivers (NE2000, 3c90x, Intel e1000) behind a common NIC
  interface. RTL8139 remains the first driver.
- Prefer porting lwIP for TCP/IP, DHCP and DNS rather than extending the current
  raw-frame syscalls; the socket ABI still lives in the kernel.

### 5.4 Threads, futex and concurrency

- Extend the process model to thread groups; implement `clone`, futexes,
  per-thread TLS and signal state, thread-directed signals, robust futex lists
  and correct `exit`/`exit_group`.
- Port pthreads. Only after uniprocessor threading is correct, add SMP: locking,
  per-CPU data, IPIs and reworking the "interrupts disabled while blocking"
  assumptions.

### 5.5 Hardware breadth and power

- Real VBE fallback paths and display validation beyond QEMU.
- USB UHCI/OHCI + HID for keyboard/mouse, serial mouse, CardBus/PCMCIA where
  worthwhile.
- APM power-off/reboot fallback alongside ACPI; battery/thermal interfaces later.
- Audio after storage/network/input: SB16/AdLib and AC'97 with an OSS-compatible
  device interface.
- PAE only if the memory requirement justifies it; it affects page tables, DMA
  masks, kernel direct maps and the user ABI.

### 5.6 Conformance and real software

Do not claim POSIX conformance from the bundled utilities alone. Use musl
libc-test, an Open POSIX Test Suite subset, LTP for Linux-ABI behavior, and real
POSIX programs as integration tests. Optional external shells or BusyBox/dash
may be used as test clients, but they are not the planned replacement for the
current `init`/coreutils.

## 6. Test matrix and acceptance

### 6.1 QEMU matrix

- **CPU:** 486SX/no-FPU (`486,-fpu`), 486, Pentium, Pentium III. QEMU's default
  32-bit CPU may be added as an extra. Do not add a 386 target.
- **Machines:** `isapc`, i440fx/`pc`, optionally `q35` for later 32-bit systems.
- **RAM:** 32 MiB, 64 MiB, 128 MiB, 512 MiB and 1 GiB as the memory work permits.
- **Disk/boot:** IDE and AHCI; raw boot volume + ext2 root;
  later ATAPI/floppy/USB.
- **Devices:** VGA text, QEMU VBE/real VBE path, RTL8139, PS/2 and serial.
- **Explicitly outside the automated matrix:** true 386, CPUID-less early 486,
  Bochs and 86Box. The 386 rejection guard remains in code.

### 6.2 Required tests

1. Boot smoke tests for each QEMU CPU case, including 486SX/no-FPU.
2. CPU/feature reporting and PIC/APIC/PIT/IDE fallback checks.
3. Static and dynamic musl builds; interpreter and shared library loading.
4. Shell, coreutils smoke commands, fork/exec, wait and process/signal tests.
5. Linux tty tests: termios, foreground process group, job control and
   controlling terminals.
6. FPU/SSE context-switch stress tests, including `fork` and signal delivery.
7. Raw boot tests: primary/backup control block, corrupt active slot fallback,
   image size > 1 MiB, initramfs, command line, missing VBE and 486-era BIOS
   fallbacks.
8. ABI compile-time assertions against Linux/musl headers and a syscall
   conformance suite.
9. POSIX tests: musl libc-test, Open POSIX Test Suite subset, LTP subset and
   real POSIX programs.
10. Future memory/DMA/socket/thread tests as those phases land.

### 6.3 Milestone 1 acceptance

- Dynamic musl `init` and coreutils boot to a shell from the raw boot volume.
- The 486, 486SX/no-FPU, Pentium and Pentium III QEMU cases pass their smoke
  tests; 486SX/no-FPU runs integer userspace.
- FPU/SSE context tests pass; 486SX/no-FPU behavior is documented.
- Boot fallback tests pass.
- No private user-visible ABI remains for the migrated userland.
- The custom crt/libc is no longer in the default build.

## 7. Risks and sequencing notes

- **ABI migration is a breaking change.** Do it once, against Linux/musl
  definitions. Do not let private and Linux definitions drift in parallel.
- **FPU/SSE and memory correctness must be done before meaningful FPU/POSIX
  testing.** Testing on a kernel that corrupts FP state or ignores most RAM
  produces misleading results.
- **The boot redesign is part of Milestone 1 but is separable from the kernel
  ABI work.** The FAT16 boot path has been removed; do not reintroduce two
  permanent boot designs.  The remaining work is real VBE handoff and
  boot-result bookkeeping; the CHS/E820 fallback tests are now covered.
- **Highmem/PAE touches memory, DMA and user ABI.** Decide it in the correctness
  phase, before many drivers exist.
- **Do not revive the removed raw `SYS_NET_*` API.** Sockets need a Linux
  socket/protocol layer and readiness integration.
- **Threads and SMP are separate.** Threads are needed for broad POSIX software;
  SMP is a later scaling feature.
- **QEMU-only testing has limits.** It cannot validate a true 386, early
  CPUID-less 486, real VBE cards or physical NICs; these remain documented
  compatibility limits rather than CI gates.

## 8. Immediate next actions

1. Continue the POSIX suites (`tools/run_libc_test.py`) and fix the remaining
   Linux ABI edge cases: `popen`, `strptime`, `utime`, then static/regression/
   math and the Open POSIX/LTP subsets.
2. Expand shared-library coverage beyond the single `dlopen`/`dlsym` test,
   including partial `munmap` and `MAP_FIXED` interactions.
3. Make the remaining old 16-bit uid/gid and `set*` compatibility calls
   Linux-correct (or drop them); the 32-bit Linux identity calls are present.
4. Finish the boot redesign: real VBE mode setup and boot-result/attempt
   bookkeeping (CHS/E820 fallbacks are implemented and tested).
5. Keep the 386 rejection guard and CPU detection; test only the 486-and-later
   QEMU matrix.
6. After Milestone 1, begin the correctness foundation in section 5.1.
