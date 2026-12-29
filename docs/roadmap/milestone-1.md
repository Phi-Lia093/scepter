# Milestone 1: Linux ABI, musl, boot redesign and FPU correctness

## 4. Milestone 1: Linux ABI, musl, boot redesign and FPU correctness

**Status: complete (2026-12-27).**  The exit criteria in 4.6 are met; the
remaining non-blocking limitations are listed in
[Current state](current-state.md#22-known-limitations).  Note: the A/B boot
slot design described in 4.3 was later superseded by phase 5.2's single-file
`bcb` + `kernel.img` bootfs layout; 4.3 is retained as the Milestone 1 plan.

Milestone 1 is complete only when dynamic musl `init` and the selected coreutils
boot from the new raw boot volume, the boot fallback tests pass, and the
FPU/SSE/POSIX validation described in [Testing](testing.md) passes.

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
   in [include/kernel/syscall.h](../../include/kernel/syscall.h) is not enough by
   itself; layouts and flags must match.

### 4.2 musl build and dynamic loading

1. Build and install static and shared musl with target i486 and time64.
   Include the compiler runtime helpers in
   [runtime/compiler_rt.c](../../runtime/compiler_rt.c).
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
  address, pitch and masks through boot info. Keep a text-mode fallback.  This
  is implemented: stage 2 tries the real INT 10h VBE BIOS (mode scan and
  SetMode with the linear-framebuffer bit) and falls back to the DISPI ports
  plus the display's PCI memory BAR; the kernel uses the handed-over mode or
  its own DISPI attempt and otherwise stays in 80x25 text mode.
- Update [tools/mkimage.py](../../tools/mkimage.py) and
  [tools/scepter.py](../../tools/scepter.py) to write the boot volume, both slots,
  control blocks, checksums and root selector.
- Add a boot manager utility (`bootctl`, in [tools/bootctl.py](../../tools/bootctl.py))
  that writes the inactive slot, validates it, switches only after validation,
  and keeps the previous slot as a rollback target. The kernel marks a
  booted slot good once init is spawned.
- The root filesystem remains separate. FAT32/ISO9660 and root discovery by
  UUID/label are later kernel filesystem work; they are not boot-loader
  requirements.
- GRUB/Multiboot2 remains an optional alternate boot protocol for loose-file
  development, not a reason to add filesystems to stage 2.

Boot acceptance tests: corrupt primary control block, fall back to backup;
corrupt active slot, fall back to previous-good slot; images larger than 1 MiB;
initramfs handoff; command-line handoff; missing VBE falls back to text; and
stage 2 works with the raw layout.  Verified on QEMU 486: raw layout, backup
control-block fallback, corrupt active-slot fallback, attempt-limit fallback,
initramfs, command line, CHS and E801/AH=88 fallbacks, and a `bootctl`
install-to-inactive-slot plus rollback.  VBE is set through INT 10h and the
missing-VBE text fallback was verified with `-vga none`.

### 4.4 FPU/SSE context

- Save and restore per-task x87 state with `FSAVE`/`FRSTOR` on 486/Pentium
  systems.
- On CPUs with FXSR/SSE, enable the required CR4 state and use
  `FXSAVE`/`FXRSTOR`, including the MXCSR state.
- Preserve FPU/SSE state across context switches, kernel entry/exit paths that
  use FP state, signals and `fork`.
- Add a context-switch stress test with multiple processes using x87 and SSE
  where available.
- On a no-FPU 486SX, integer userspace still boots.  The original Milestone 1
  plan left x87 use to fault; the later CPU-enhancement work added the Linux
  0.11-derived software x87 emulator (see [CPU support](cpu.md)).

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

All criteria are met as of 2026-12-27:

- The kernel supports the Linux i386 ABI needed by dynamic musl `init` and the
  surviving coreutils, with no private user-visible ABI.
- Static and dynamic musl binaries run; the dynamic loader and shared `libc.so`
  work from `/lib` (including `dlopen`/`dlsym`/`dlclose`).
- The raw boot volume, A/B slots, control block, boot manager and fallback tests
  work, including the 486-era BIOS fallbacks.
- Per-task x87/SSE context tests pass.
- The QEMU matrix in [Testing](testing.md) passes; 486SX/no-FPU boots integer
  userspace and can use the software x87 emulator (smoke tests verified on
  486, 486,-fpu, pentium, pentium3; see
  [Current state](current-state.md#22-known-limitations) for un-rerun matrix
  combinations).
- The custom crt/libc is removed from the default build.
