# Scepter test matrix and acceptance

## 6. Test matrix and acceptance

### 6.1 QEMU matrix

- **CPU:** 486SX/no-FPU (`486,-fpu`), 486, Pentium, Pentium III. QEMU's default
  32-bit CPU may be added as an extra. Do not add a 386 target.
- **Machines:** `isapc`, i440fx/`pc`, optionally `q35` for later 32-bit systems.
- **RAM:** 32 MiB, 64 MiB, 128 MiB, 512 MiB and 1 GiB as the memory work permits,
  plus 2/4/8 GiB PAE/highmem runs.
- **Disk/boot:** IDE (default test/boot) and AHCI; bootfs volume + ext2 root;
  ATAPI CD-ROM and floppy drives A/B; USB storage is still later.
- **Devices:** VGA text, QEMU VBE/real VBE path, RTL8139, PS/2 and serial.
- **Explicitly outside the automated matrix:** true 386, CPUID-less early 486,
  Bochs and 86Box. The 386 rejection guard remains in code.

Status: the four CPU cases above boot to a shell on 486/i440fx/128 MiB with
IDE and the default VGA/VBE path.  `--force-chs`, `--force-e820`,
`-vga none`, initramfs and command-line boot were also exercised on QEMU 486.
`isapc`, AHCI, other RAM sizes and the remaining device combinations are not
re-run on every revision; treat them as matrix coverage to expand.

### 6.2 Required tests

1. Boot smoke tests for each QEMU CPU case, including 486SX/no-FPU.
2. CPU/feature reporting and PIC/APIC/PIT/IDE fallback checks.
3. Static and dynamic musl builds; interpreter and shared library loading.
4. Shell, coreutils smoke commands, fork/exec, wait and process/signal tests.
5. Linux tty tests: termios, foreground process group, job control and
   controlling terminals.
6. FPU/SSE context-switch stress tests, including `fork` and signal delivery.
7. Boot tests: bootfs/BCB and kernel.img CRC validation, boot failure on a
   corrupt image, image size > 1 MiB, initramfs, command line, missing VBE and
   486-era BIOS fallbacks.
8. ABI compile-time assertions against Linux/musl headers and a syscall
   conformance suite.
9. POSIX tests: musl libc-test, Open POSIX Test Suite subset, LTP subset and
   real POSIX programs.
10. Future memory/DMA/socket/thread tests as those phases land.
11. Memory stress: `mmtest` (real buddy order 0-10, refcounts, DMA, highmem
    kmap, above-4-GiB pages, randomized allocate/free) and `memstress` (large
    user mappings, page faults and fork/COW) across PAE and non-PAE CPUs and
    RAM sizes.
12. Scheduler tick source fallback (LAPIC timer/HPET/PIT), mlock/mlockall
    semantics, and dynamic block/char registration above 32 devices.

### 6.3 Milestone 1 acceptance

All met as of 2026-12-27:

- Dynamic musl `init` and coreutils boot to a shell from the raw boot volume.
- The 486, 486SX/no-FPU, Pentium and Pentium III QEMU cases pass their smoke
  tests; 486SX/no-FPU runs integer userspace.
- FPU/SSE context tests pass; 486SX/no-FPU behavior is documented.
- Boot fallback tests pass (Milestone 1; the A/B fallback was later
  superseded by the single-kernel bootfs in phase 5.2).
- No private user-visible ABI remains for the migrated userland.
- The custom crt/libc is no longer in the default build.

Test-suite status on this revision: libc-test functional + static twins pass
except `strptime` (musl 1.2.6 vs newer test expectations); regression and API
pass; math has 20 of 199 failures from i386/x87 excess precision in the
test-vendor build (not a kernel fault).  Open POSIX Test Suite and LTP are not
vendored yet.

Correctness-foundation checks on this revision: the selected clocksource was
HPET on the default 486/486,-fpu/512 MiB/1 GiB runs, calibrated TSC on an
`isapc` Pentium III run, and PIT on an `isapc` 486,-fpu run; each booted to
the shell.  A dedicated test passed for syscall writes into a forked COW
buffer and into a never-touched page, and the 32-bit identity syscall set
(`getuid32`/`setuid32`/groups/chown/fsuid) passed its identity test.

Memory/FPU checks on this revision (2026-12-28): `mmtest` passed on PAE at
128 MiB, 1/2/4/8 GiB and on 486 at 128 MiB/1 GiB, including the above-4-GiB
allocation/kmap phase on 4/8 GiB runs.  `memstress` (256 MiB mapping plus a
64 MiB fork/COW region) passed on 486/1 GiB, PAE/1 GiB and PAE/2 GiB.  The
final 486/128 MiB libc run passed all 54 functional, 54 regression and API
tests except the known `strptime` failure; the final PAE/1 GiB functional run
had the same single known failure.  `fputest` passed x87, MMX, SSE, SSE2 and
MXCSR state across fork/yield/wait on 486, pentium3 and qemu32, and skipped
correctly on `486,-fpu`.

Scheduler/memory-locking/device checks (2026-12-28): the focused `mlocktest`
userland run (with `sleep 2` and `/proc/uptime`) passed on 486, pentium3 and
`isapc`; the selected scheduler source was HPET timer 1 on 486, LAPIC timer on
pentium3, and PIT on `isapc`, and uptime advanced from 0 to 2 seconds in each
run.  The `devtest` command line registered 64 extra block and 64 extra char
devices, passed the registry check, and still mounted the root filesystem.
The 8 GiB run allocated the buddy metadata dynamically (7.5 MiB at 16 MiB
physical) and the `mmtest` 64 GiB metadata calculation reported about 52 MiB.

CPU/x87/privilege checks (2026-12-29): `fpu=emu` forced the Linux 0.11-derived
x87 emulator on 486 and produced correct add/mul/div/sub/compare/conversion
results; hardware x87 passed on 486/pentium3/qemu32/max.  CPL3 `inb` was denied
by SIGSEGV after the TSS I/O-bitmap fix, and `set_thread_area(-1)` allocated
the two non-musl GDT TLS slots before returning ESRCH for a third.  On the
`max` CPU, SSE3/SSSE3/SSE4.1/SSE4.2/POPCNT/XSAVE/AVX/AVX2 and
LAHF/SAHF/NX/SYSCALL were detected, NX execution denial passed, and PSE/PGE
reported active.  `cputest` verified the probe exception fixup and NMI-handler
path; `dftest` reached the dedicated-stack #DF handler.  An 8 GiB `max`-CPU
`mmtest` passed with PSE/PGE/NX, the forced huge-page split check, highmem and
the 64 GiB metadata calculation.  The build also runs the no-x87/SIMD
disassembly check.

Initramfs/matrix checks (2026-12-30): `python tools/scepter.py matrix` boots
the 128 MiB maximum-feature matrix on `486`, `pentium`, `pentium3`, `qemu32`
and `max` with a gzip-cpio initramfs mounted as `/`, the disk root chrooted
from it, and an 8 MiB swap partition on `/dev/hdb1` enabled/disabled by the
disk root; all five models PASS. `mmtest` at 8 GiB passes with the new owner
array and metadata sizing; the file-swap and block-swap self-tests PASS;
normal boot reaches the shell.

CR0.WP/SMEP/SMAP checks (2026-12-29): `wptest` confirmed a supervisor write to
a read-only kernel alias faults with CR0.WP set (486 and `max`); `smapuser`
reported `rc=3` (AC=0 user read blocked, AC=1 window allowed); `smepuser`
reported `rc=1` (CPL0 execution of a user page denied while SMEP is active).
The normal `486`/`pentium3`/`max` CPU test runs still pass with the new CR4
bits enabled.

Timer checks (2026-12-29): 486 selects HPET timer 1 (one-shot, missed-tick
catch-up), `pentium3`/`max` select the LAPIC timer on vector 0x70, and
`isapc` 486 falls back to PIT; all boot to the timer script with `sleep` and
`/proc/uptime` advancing.  `clock_getres(CLOCK_MONOTONIC)` reported 10 ms on
the PIT run.  See [timer.md](../timer.md).

Storage checks on this revision: the bootfs boot path was verified with
`bootctl --install` (generation bump) and a corrupted `kernel.img` produced
`BOOT ERROR: boot failure: kernel.img checksum mismatch`.  A storage run with
a FAT12 floppy (drives A and B), FAT16 and FAT32 disks and an ISO9660 CD
attached to IDE passed FAT12/16/32 reads, fd0/fd1 reads, ISO9660 reads over
ATAPI DMA, bootvol mount/denial checks and in-place bootvol writes.  The ATAPI
CD path logged `ATAPI DMA read active` with no PIO fallback.  A dedicated FAT
write test (FAT12 on fd0, FAT16/FAT32 on IDE) created, wrote, appended,
truncated, renamed (including across directories and with LFN), mkdir/rmdir,
unlink and remounted successfully on all three variants.  That test also
verified nonzero DOS timestamps, `utime` timestamp setting, read-only attribute
enforcement (write-open/unlink/rename/utime denied, `chmod` toggling) and
FAT32 FSInfo free-count/next-free updates.  `ftruncate` through musl's
`ftruncate64` syscall was fixed and exercised by that test.  Root
discovery was verified with `root=LABEL=ScepterRoot` and a canonical ext2
UUID, plus FAT label/serial and ISO label matching.  The userland
`mount /dev/hda1 /mnt` auto-probe was verified for bootfs, FAT and ISO9660.
An extended-MBR test disk exposed primary `hdb1` and logical `hdb5`-`hdb7`;
`mount /dev/hdb5 /mnt` read and wrote its ext2 filesystem.  The IDE path
exercised LBA48 and bus-master DMA reads/writes (no PIO fallback was logged).


kmod / test relocation (2026-12-30): the kernel no longer parses `mmtest`,
`swaptest`, `devtest`, `cputest`, `dftest`, `wptest`, `fpu=emu` or
`SYS_SMAPPROBE`/`SYS_SMEPPROBE`; all of those test hooks were removed. Tests
now live in `tests/` as kmod sources built by `tools/build_kmods.py`
(`ksmoke`, `memsmoke`, `mmstress`) and are loaded only through userland
`insmod` during `python tools/scepter.py matrix` (128 MiB: initramfs root,
test kmods, disk-root chroot, swap, across 486/pentium/pentium3/qemu32/max).
`python tools/scepter.py run --headless` boots the full-featured machine
(initramfs + disk-root chroot + swap) with no test kmods embedded.  The loader
rejects malformed/incompatible ELFs, only resolves exported KALLSYMS symbols
and supports R_386_32/R_386_PC32; see docs/modding.md.


Storage/kmod/initrd regression pass (2026-12-30, tests/: tests/mkdisk_tests.py,
tests/user/storetest.c): fixed procfs pb_printf `%x` on 32-bit long (kernel
addresses with the high bit set looped forever and overflowed the kernel
stack; /proc/kallsyms now reads correctly), GPT header CRC offset (16, not
20), EBR logical-overlap check excluding the extended container, restored
RLIMIT_AS enforcement in mmap and RLIMIT_MEMLOCK charging in mlock, and floppy
detection (DSR data-rate register, correct 250k/300k rates, cylinder-41
boundary probe, stale-IRQ drain). Verified: GPT disk (1 partition parsed,
/dev/hdb1 mounted, ext2 content read), malicious EBR self-loop disk (chain
terminated, valid logical partition hdc5 mounted and read), bootvol mounted at
/boot listing bcb/kernel.img/initrd.img, /proc/kallsyms readable, floppy
1.44M/720K/1.2M/360K detected and 360K media detection, media-update ioctl
reprobes all disks, RLIMIT_AS/MEMLOCK limits enforced. Kernel tree contains no
test code; tests live in tests/ (kmods) and tests/user + tests/*.py.


TTY/graphics/input work (2026-12-31): drivers.md video/console/input chapter
extracted to docs/video.md.  Multi-VT tty (tty1..tty12, /dev/tty0 active),
per-port /dev/ttyS0..N, `vts=N` kernel option, Ctrl+Alt+F1..F12 VT switching,
PS/2 keyboard extended keys/arrows/F-keys and /dev/input0 input events,
fbdev runtime mode switch + extra ioctls, default init shell on /dev/tty1, and
shell fixes (prompt flush, raw mode clears ISIG so Ctrl-C doesn't kill the
shell, arrow history).  Interactive serial test `tests/user/serial_shell_test.py`
passes (prompt/echo/history/Ctrl-C/still alive).  Known limits: serial tty
counts follow detected UARTs (max 4); PS/2 key repeat and VT-scoped input
buffering are not implemented (keyboard input goes to the active VT).

Cursor/ANSI/termios (2026-12-31): graphics-console software cursor now blinks
(500 ms half-period, ticked from timer_tick); VGA cursor enable; DECTCEM
`sC?25h/l`; extended ANSI (ED/EL/IL/DL/ICH/DCH/SU/SD/DECSTBM/DECSC-DECRC/SGR
90-107/reverse/DSR/DA/RIS); termios ioctls TCFLSH/TCSBRK/TCXONC/IXON software
flow control/TIOCINQ/FIONREAD/TIOCOUTQ/TIOCSWINSZ+SIGWINCH/modem-line
TIOCM*/TIOCGSOFTCAR/TIOCSSOFTCAR/TIOCGSID.  Screendumps verified the cursor
toggles (384-byte cell diff every 500 ms); serial shell test still passes.


Security pass (2026-12-31): DAC permission enforcement in VFS (fsuid/fsgid +
supplementary groups, parent W|X, sticky bit, chmod/chown ownership, exec X,
setuid/setgid exec + AT_SECURE, new inode ownership), credential transition
fixes, kill permission, sigreturn CS/SS/EFLAGS hardening, mmap/mprotect fd
access checks, pread/pwrite bounce buffers, kallsyms root-only, prlimit
ownership, pipe fs_id guards, close_range unsigned compare, access() real IDs,
path search checks.  Added su/sudo/login + /etc/passwd, group, shadow ($6$),
sudoers (tools/mkusers.py) and setuid modes in mkimage.  tests/user/permtest
(25 checks) PASS on serial console; su/sudo/login manual flows verified;
serial_shell_test still passes.  See docs/security.md.


Second security pass (2026-12-31): symlink resolution + O_NOFOLLOW (symlink
to /etc/shadow denied for uid 1000; dangling/loop handled; chmod via symlink
denied), mount MS_RDONLY/NOSUID/NODEV/NOEXEC, no_new_privs + dumpable prctl,
nice/sched priority restriction, RLIMIT_NPROC, ELF size/AS caps + interpreter
X check, getcwd/read/write/F_DUPFD errno fixes, tmpfs/initramfs per-inode
mode/uid/gid + chmod/chown, mkimage lib/ execute bits.  permtest 25/25 still
passes after boot+image fixes (ramfs mode handling for /init and /lib was
required); su/sudo/login still verified earlier in the session.


Syscall ABI unification (2026-12-31): the Linux i386 ABI is now the only
syscall ABI.  Internal VFS open flags are the Linux O_* values (no translation);
kernel/linux_abi.c and include/kernel/linux_abi.h were removed (stat64/statx/
statfs64 formatting is static helpers in kernel/syscall.c, DT_* mapping local
to process.c); all sys_*_kernel helpers were removed and old-style path calls
delegate to their *at cores (open->openat, stat64->fstatat64, mkdir->mkdirat,
unlink->unlinkat, rename->renameat, link->linkat, symlink->symlinkat,
readlink->readlinkat, chmod->fchmodat, access->faccessat, mknod->mknodat,
chown->fchownat, utimes->utimes_apply).  lstat64/fstatat64 AT_SYMLINK_NOFOLLOW
use the new fs_lstat().  Removed non-Linux syscalls 452/453/454 (testmod sym
now reads /proc/kallsyms); removed the legacy flat executable loader (ELF32
only); renamed kernel-side ABI mirror structs (*_k) to Linux UAPI names;
kernel_termios/kernel_winsize -> linux_termios/linux_winsize; refreshed stale
crt/ comments.  Verified: serial_shell_test passes, permtest 25/25, testmod
sym printk works, ls -l shows symlink type via lstat, su/cat through symlink,
and mkdir/echo/touch/chmod/chown/mv/cp/stat/rm/rmdir smoke test.

ACPI/power (2026-12-31): added `docs/acpi.md` and rewrote `driver/acpi/`
(rsdp/tables/acpi/aml/power; old shutdown.c merged).  Verified in QEMU 11.2:
default PC (`-cpu max`) boots to the shell, `/proc/acpi` lists FACP/APIC/HPET/
WAET and the validated `_S1`/`_S3`/`_S4`/`_S5` packages (S3 = 1/1, S4 = 2/2,
S5 = 0/0, S1 = 0/0 from QEMU DSDT), `/proc/acpi_sleep` accepts `s5` and the VM
powers off, and QEMU monitor `system_powerdown` is handled by the timer-tick
PM1 poll and performs a clean S5 shutdown (PM1 status 0x0101).  A custom SSDT
injected with `-acpitable file=...` (battery PNP0C0A + `_BIF`/`_BST`, AC
ACPI0003 `_PSR`, fan PNP0C0B `_FAN`/`_FST`, ThermalZone `_TMP`/`_CRT`/`_PSV`/
`_HOT`) was parsed by the AML interpreter and all four devices were discovered
and reported in `/proc/acpi` (battery state discharging, remaining 3500,
voltage 11500, model TestBat; thermal 27.0 C).  q35 (`-M q35`) with the
244-byte FADT exercises the 64-bit FADT fields/GAS blocks.  QEMU/SeaBIOS
publishes RSDT-only RSDP rev 0 and no EC, so XSDT/RSDP rev 2, EmbeddedControl
fields and GPE method dispatch were not executable there; S3/S4 entry is
rejected with ENOSYS by design.  q35 boot (`-M q35`, 244-byte FADT rev 3)
reported the extended PM1/GPE0 blocks (GPE0=0x620 len 16), reset register
0xcf9 value 0x0f, all `_Sx` values and powered off on a monitor
`system_powerdown` (status 0x0101 -> clean S5).  `serial_shell_test` passed
(prompt/echo/history/ctrl-c/alive) and permtest reported 25 passed, 0 failed.
The same image also booted to the shell on `-cpu 486` (PIC mode) and
`-cpu pentium` (APIC mode) with ACPI initialized and the same `_Sx` results.

BusyBox userland (2027-01-01): BusyBox 1.36.1 is now the git submodule
`third_party/busybox` (commit 1a64f6a, tag 1_36_1), built statically against
the musl sysroot via `tools/build_busybox.py` (clang i386-linux-musl driver,
`tools/busybox.config`, Linux UAPI headers from `third_party/linux-uapi`).
The 69 custom coreutils in `userland/` were deleted; only `init`,
`initramfs_init`, `login`, `su`, `sudo` and `testmod` remain.  BusyBox applet
symlinks are written by mkimage as ext2 fast symlinks (absolute target
`/bin/busybox`, so they survive the initramfs chroot) and by mkinitramfs as
cpio symlinks; tmpfs/initramfs gained symlink creation/readlink support.
The default `scepter.img` (initramfs -> chroot -> `/init` -> `/bin/sh`)
reaches a `/ $` prompt with `PATH=/bin:/sbin:/usr/bin:/usr/sbin`; verified
`ls`, `cat`, `id`, `uname -a`, `busybox | head -1`, pipelines
(`echo hi | wc -l`, `ls / | head -3`, `cat /proc/acpi | head -2`), nested
`busybox sh -c 'echo ... | wc -c'`, and `/proc/acpi` still works.

Along the way an i386 signal-return bug was found and fixed: `restore_sigcontext`
forced GS/FS/ES/DS to 0x23, clobbering the TLS selector restored by SIGCHLD
handlers in busybox ash/hush; the next syscall then faulted at `call *%gs:16`
(address 0x10) in musl's `__syscall_cp_c`.  Sigreturn now restores the saved
GS/FS/ES/DS when they name the user-data or TLS GDT slots (indices 4, 6..8)
and falls back to 0x23 otherwise.  Before the fix pipelines faulted
intermittently (1/6..5/12 runs); after the fix 15/15 pipeline runs completed
with no pagefault.  `serial_shell_test` passed (prompt/echo/history/ctrl-c/
still alive) and permtest reported 25 passed, 0 failed on the BusyBox image
(`/bin/su` and `/bin/sudo` still setuid 04755, `/bin/login` 0755,
`/bin/busybox` 0755).  The image contains 8 regular Scepter files plus 399
BusyBox applet symlinks in the ext2 root; the initramfs is 1.69 MB gzipped
(capacity 4 MB).  Clean `python tools/scepter.py build` succeeds end to end
(musl sysroot, BusyBox 1.36.1 static build, custom userland, mkusers, kmods).

BusyBox terminal editing (2027-01-01): the VGA virtual terminal's backspace
handler erased the cell (`vt_write_cell(..., ' ', ...)`) and then moved left.
BusyBox ash/hush line editing relies on BS only moving the cursor, so
LARROW/RARROW made characters disappear (and the line state looked frozen).
`vt_putchar` now treats BS as cursor-left only.  Verified on the default VGA
console with QEMU monitor `sendkey left/right` and `screendump`: typing
`echo abc`, LEFT then RIGHT moves the block cursor over/off the last char
while the char remains when the hardware cursor blinks off; inserting text
mid-line and editing a 135-character line wrapped over two rows both work,
and the shell stays responsive afterwards (serial-console arrow editing also
passed).  Also fixed the "BusyBox recompiles every run" problem:
`build_busybox.py` rewrote the Kbuild fixdep patch, compiler wrapper and
`.config` every invocation, causing kbuild to rebuild all objects;
they are now written only when contents change and the applied config is
remembered in `.scepter-config-applied`.  A second `scepter.py build` only
prints `make: 'busybox.links' is up to date.` and `build_busybox.py` output
shrinks from compile noise to two lines.

Build speed / Linux UAPI audit (2027-01-01): `build_busybox.py` now short-circuits
before starting MSYS make when a content fingerprint (submodule rev, config,
UAPI headers, musl sysroot libs, wrapper, patched kbuild files, script itself,
outputs) matches `build/busybox-stamp`.  Measured: an up-to-date
`python tools/build_busybox.py` fell from ~28 s to 0.14 s ("[busybox] up to
date: ... skipping make"), and an incremental `python tools/scepter.py build`
fell from ~33 s to 1.5 s.  Created `docs/linux-cap.md`: an x86/i386-only Linux
UAPI capability audit derived from `asm/unistd_32.h` versus
`include/kernel/syscall.h`/`kernel/syscall.c`: 442 i386 syscall names, 178
dispatched (one ENOSYS stub: clock_nanosleep_time64), 264 without handlers;
tables cover process/signals/time/memory/files/network/IPC/scheduling/modules,
x86-specific ABI (int 0x80 only, no vDSO/vsyscall/x86-64/x32, TLS via
set/get_thread_area, auxv pairs), ioctl and /proc/UAPI surfaces, plus
appendices with the full supported and missing syscall lists.  README,
docs/syscalls.md and docs/drivers.md link to it.
