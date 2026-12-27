# Scepter musl and CPU migration plan

**Decision date:** 2026-12-27

This document records the decisions made for the userspace migration and the
CPU baseline, and turns them into an implementation order. It supersedes the
corresponding recommendations in
[the POSIX/hardware roadmap](posix-and-hardware-roadmap.md) and
[the CPU/boot note](cpu-baseline-and-boot-redesign.md).

## Decisions

1. **Replace the custom crt/libc with musl 1.2.6.**
   - The custom static libc and its headers are removed from the build.
   - Current `init` and the surviving commands are compiled and linked against
     musl instead of being rewritten as BusyBox replacements.
   - musl is vendored into the tree at a pinned revision so builds do not need
     network access. The MIT license is retained.
2. **Use the Linux i386 userspace ABI only.**
   - Remove the Scepter-private open flags, `struct stat`, signal frames,
     termios and mmap semantics.
   - All userspace is rebuilt against the Linux i386 ABI. Old binaries are not
     expected to keep working.
   - Use Linux i386 UAPI layouts as the source of truth.
3. **Use time64.**
   - musl 1.2.6 uses 64-bit `time_t` on i386. The kernel implements the
     matching time64 syscalls and `statx`-style 64-bit metadata paths where
     musl requires them.
   - The 2038 problem is treated as a present-day ABI issue, not deferred.
4. **Static and dynamic musl in the first milestone.**
   - Basic bring-up may use static binaries first, but dynamic linking is part
     of this migration: the kernel must support `ET_DYN`, `PT_INTERP`, the musl
     interpreter at `/lib/ld-musl-i386.so.1`, and the shared `libc.so`.
   - `init` and the selected coreutils are expected to ship as dynamic musl
     binaries by the end of the milestone.
5. **CPU policy.**
   - Build the kernel for the i386 instruction set so a real 386 can reach the
     detection code and be stopped cleanly.
   - 386 is outside the supported and tested matrix. Keep the boot-time
     rejection as a safety guard; do not test a true 386.
   - Support 486 and later. CPUID-capable CPUs are classified from CPUID.
     CPUID-less 486s are accepted using the 486 alignment-check-flag probe.
     QEMU's 486 model does not exercise this early-486 path, so it remains a
     best-effort compatibility path rather than a tested configuration.
   - A 486SX/no-FPU system must still boot and run integer userspace. x87
     instructions are expected to fault; x87 emulation is a later project, not
     a requirement for this milestone.
   - Use feature-gated paths for APIC/MSR/TSC and later optional features.
     A 486 uses PIC/PIT and IDE. AHCI is disabled on CPUs without a usable TSC
     until a PIT-based timeout path exists.
6. **Do not keep a Scepter shim layer for affected commands.**
   - Commands that depend on Scepter-only interfaces are dropped from the first
     musl image instead of being carried by a compatibility library.
   - Current affected commands: `ifconfig` and `ping` (raw Scepter network
     calls), and `beep` (custom PC-speaker ioctl).
   - `init`, `sh`, `clear`, `top` and `watch` are adapted away from the custom
     TTY-clear ioctl; the shell uses the Linux tty/job-control path instead of
     the old foreground-PID ioctl.
   - `mount`, `umount`, `reboot`/`poweroff`/`halt`, `sethostname`, `stty`,
     `uname`, `free`, `dmesg` and the rest remain candidates for the musl
     image because they can be expressed through Linux/POSIX interfaces.
7. **Testing tools.**
   - QEMU is the only emulator in the test matrix. It covers 486, 486SX/no-FPU,
     586/686 and later CPU models as well as the device matrix.
   - Bochs and 86Box are not used. The kernel's 386 rejection code is a safety
     guard, not a tested target.

## Status at the start of the migration

- CPU detection is implemented in `kernel/cpu_detect.c`.
- The kernel build is i386 (`-march=i386`) and disables x87/MMX/SSE code
  generation.
- CPUID and the 486 alignment-check probe distinguish 386, 486, 586 and 686+
  classes.
- APIC initialization is gated on the CPU APIC/MSR feature bits; 486 systems
  fall back to PIC.
- AHCI is disabled when the CPU has no TSC.
- QEMU checks passed for a 486SX/no-FPU CPU, a 486, a Pentium and a Pentium III:
  each booted to the shell, with the expected CPU tier and PIC/APIC choice.
- 386 is not in the test matrix. The rejection path remains as a best-effort
  safety guard; QEMU cannot exercise it.
- The custom crt/libc is still present and still builds; it has not yet been
  replaced by musl. The minimal compiler-runtime helpers added for musl are in
  `crt/libc/compiler_rt.c`.
- musl 1.2.6 source has been vendored at `third_party/musl`.
- The kernel now builds Linux-style initial stacks with auxv, including
  `AT_PHDR`/`AT_PHENT`/`AT_PHNUM`, `AT_ENTRY`, `AT_RANDOM`, credentials and
  `AT_EXECFN`.
- i386 `set_thread_area`/`get_thread_area`, per-task TLS state and GDT slot 6
  are implemented. The scheduler reloads the TLS base on task switches and fork
  inherits it.
- A static musl program ran under Scepter and printed via inherited fd 1; a
  second static musl test forked, ran both parent and child with TLS, and
  reaped the child successfully.
- The ELF loader now creates non-overlapping page-granular code VMAs using the
  per-page union of segment permissions. This fixed a pre-existing COW fault
  where a .bss page shared with the preceding read-only segment was reported
  with the wrong VMA permissions.
- Linux i386 `rt_sigprocmask` (64-bit user signal-set view over the existing
  32-bit kernel mask) is implemented; the musl fork test now runs without
  unknown-syscall diagnostics.
- Still pending for a full musl init/coreutils image: Linux open flags and
  other UAPI layouts, signal action/restorer compatibility, termios and tty
  job-control semantics, the dynamic linker path, and the actual build
  replacement.

## Work plan

### Phase A - finish the CPU tier foundation

1. Keep the 386 rejection code as a safety guard, but do not add a 386 target
   to the test matrix.
2. Add a CPU-info command/diagnostic for the eventual musl system, or expose the
   detected tier/features through `/proc/cpuinfo` once procfs has a Linux shape.
3. Replace the current "disable AHCI without TSC" fallback with PIT-based
   timeout helpers if 486 AHCI support is required.
4. Decide whether 486SX no-FPU x87 faults should deliver SIGFPE or simply panic
   until the Linux signal frame is implemented; document the interim behavior.

### Phase B - Linux i386 ABI foundation

1. Define one Linux i386 UAPI header set for:
   - `open` flags and `struct stat64`/`fstatat64`, `getdents64`;
   - `mmap2`/`mprotect`/`munmap`/`mremap`/`msync` flags;
   - signal numbers, `sigaction`, `siginfo_t`, `SA_RESTART`, `rt_sigreturn`;
   - `termios` and the Linux tty ioctls;
   - time64 syscalls and compatibility types;
   - `errno`, `uname`, `sysinfo`, `getrandom`, limits and scheduler calls.
2. Implement Linux-compatible process startup:
   - `argc`/`argv`/`envp` plus auxv;
   - `AT_PHDR`, `AT_PHENT`, `AT_PHNUM`, `AT_PAGESZ`, `AT_BASE`, `AT_ENTRY`,
     `AT_EXECFN`, `AT_HWCAP`;
   - `set_thread_area`/TLS and `set_tid_address`/`set_robust_list` behavior.
3. Implement the Linux i386 syscall set needed by static musl programs:
   - file: `openat`, `read`/`write`, `close`, `lseek`, `statx`/`fstatat64`,
     `getdents64`, `*at` path calls used by the surviving tools;
   - memory: `brk`, `mmap2`, `munmap`, `mprotect`, `mremap`, `msync`;
   - process: `fork`/`clone`, `execve`, `wait4`/`waitid`, `exit_group`, signal
     actions and masks;
   - time: time64 clocks and timers, `nanosleep`/`clock_nanosleep`;
   - misc: `uname`, `sysinfo`, `getrandom`, `sethostname`, `mount`/`umount2`,
     `reboot`, `getrlimit`/`setrlimit`.
4. Implement Linux i386 signal frames:
   - user-supplied restorer and `rt_sigreturn`;
   - `SA_SIGINFO`, alternate signal stack, `SA_RESTART`;
   - correct signal return through the signal trampoline.
5. Implement Linux tty semantics:
   - foreground process group rather than foreground PID;
   - controlling terminal, `TIOCSPGRP`/`TIOCGPGRP`, `tcsetpgrp`;
   - termios layouts and line discipline flags the shell and `stty` use.
6. Add an ABI conformance check that compiles tiny assertions against the
   kernel headers and musl headers.

### Phase C - musl integration

1. Vendor `musl-1.2.6` under a pinned in-tree directory.
2. Build both static and shared musl:
   - target i486 with time64;
   - compiler runtime helpers for 32-bit division and C complex operations;
   - shared `libc.so` with `_dlstart` and the `/lib/ld-musl-i386.so.1` install
     path.
3. Add a repeatable Windows build path for musl (MSYS2 make, Clang/LLD,
   response-file link workaround) and a Linux/macOS path that uses the native
   tools.
4. Extend the ELF loader:
   - accept `ET_DYN`;
   - handle `PT_INTERP`;
   - load and map the interpreter and shared libraries at their chosen bases;
   - supply the auxv values the dynamic loader reads;
   - preserve the static `ET_EXEC` path for bring-up.
5. Put the shared object/interpreter in the image at `/lib` before any
   dynamically linked command runs.

### Phase D - replace the userland

1. Remove the custom libc from the build; keep only Scepter-specific device
   paths that have been ported to the new support layer.
2. Compile `init` and the surviving coreutils with musl.
   - Dynamic by default at the end of the phase.
   - Static builds remain useful for isolating kernel ABI failures.
3. Drop `ifconfig`, `ping` and `beep`.
4. Remove custom TTY-clear and foreground-PID ioctls from `init`, `sh`,
   `clear`, `top` and `watch`:
   - use ANSI clear sequences;
   - use `tcsetpgrp`/`TIOCSPGRP` in the shell;
   - use Linux termios for `stty`.
5. Rebuild the root image with musl's shared libraries and interpreter.
6. Keep the old custom libc source only until the first all-musl shell boot is
   reproducible; then remove it.

### Phase E - verification and documentation

1. QEMU matrix:
   - 486 no-FPU, 486, Pentium, Pentium III;
   - static and dynamic init/coreutils;
   - shell, coreutils smoke commands and process/signal/tty tests.
2. 386 and CPUID-less 486 configurations are outside the automated test matrix;
   QEMU has no 386 model and its 486 model exposes CPUID. The 486 floor is
   covered by the QEMU 486 and 486,-fpu cases.
3. Add a static/disassembly check that the pre-detection boot path does not
   gain 486+/P5+ instruction requirements, preserving the 386 guard as a
   side benefit.
4. Update the POSIX/hardware roadmap and CPU/boot note to reference this plan
   for the changed decisions.
5. Keep the remaining roadmap work (real VBE, ATAPI/floppy/USB storage,
   FAT32/ISO9660, sockets/lwIP, threads/futex, SMP) as later phases. They are not
   prerequisites for the musl migration, but the Linux socket/thread ABI
   requirements should be recorded before those drivers are scheduled.

## Immediate next actions

1. Start Phase B with the Linux i386 ABI header set, process bootstrap auxv,
   and TLS. These are the first blockers for running any musl binary.
2. Vendor musl 1.2.6 and make the static object-package build repeatable before
   adding the dynamic loader.
3. Keep the 386 rejection guard and the CPU detection code in place; test only
   the 486-and-later QEMU matrix.
