# Scepter: POSIX and 32-bit-era hardware roadmap
> **Decision update (2026-12-27):** The userspace and CPU decisions in this
> document have been superseded by
> [the musl/CPU migration plan](musl-cpu-migration-plan.md). In particular, the
> 386 is rejected at boot, the minimum is a 486 (including 486SX/no-FPU boot),
> musl 1.2.6 time64 with dynamic linking is the first milestone, and the
> Scepter-private userspace ABI is retired. The device/hardware survey and
> later hardware phases remain useful background.

**Assessment date:** 2026-12-27  
**Scope:** the current i386/i686 tree in this repository.  
**Goal assessed:** make Scepter usable as a POSIX system and let it boot and run on a broad range of 32-bit-era PC hardware.
## 1. Executive assessment
Scepter is substantially further along than a typical hobby kernel. It boots from
BIOS, runs a higher-half i386 kernel, has paging and COW `fork()`, a VFS with
ext2/minix3, pipes and FIFOs, signals, job-control pieces, a termios-capable
tty, fork/exec, and 144 Linux-numbered syscall handlers. The 128 MiB QEMU
baseline image was booted during this assessment and reached `init` and `sh`.
It is not yet POSIX-conformant, and its hardware support is concentrated on the
single QEMU configuration used for development. The most important findings are:
1. **The syscall numbers are Linux i386 numbers, but the userspace ABI is not
   the Linux i386 ABI.** Open flags, `struct stat`, signal frames, termios and
   other layouts are Scepter-specific. An unmodified Linux/POSIX binary cannot
   run against this kernel.
2. **The C library is a small custom static libc.** It has no dynamic loader
   support, no threads, no socket API, and only a subset of POSIX. The kernel ELF
   loader accepts static `ET_EXEC` only.
3. **There is no FPU/SSE context switching.** The switch path saves general
   registers and EFLAGS, but no x87 or SSE state. Any nontrivial floating-point
   program can corrupt another process's FP state.
4. **Only a fraction of installed RAM is managed.** The buddy allocator is
   initialized from at most `min(total_RAM / 4, 896 MiB)`, so a 1 GiB machine
   manages at most 256 MiB and a 4 GiB machine at most 896 MiB.
5. **The hardware path is QEMU-shaped.** The VBE driver talks only to the
   Bochs/QEMU DISPI ports, not to real VBE BIOS modes. There is one NIC driver
   (RTL8139), no ATA DMA, ATAPI/CD, floppy, SCSI, USB, serial mouse, or sound
   hardware support beyond the PC speaker.
**Recommended direction:** stop expanding the private ABI and make the kernel
implement the Linux i386 syscall ABI, then port musl as the POSIX C library. In
parallel, define a PC-compatible hardware baseline (roughly 1995-2005) and build
the missing platform services: a resource/IRQ/DMA model, real VBE handoff,
ATAPI/floppy/USB storage, FAT32/ISO9660, and a socket-capable network stack.
POSIX certification should be a later validation exercise, not the first goal.
## 2. Verified baseline
The existing image was run headless with `python tools/scepter.py run --headless
--no-build --timeout 10` on QEMU 11.2. It used:
- 128 MiB RAM, PIIX IDE disk, RTL8139 NIC;
- ext2 root on `hda2`, FAT16 boot partition on `hda1`;
- init and a shell reached from the ext2 root.
There is no automated test/CI tree in the repository. There are no QEMU machine
or device matrices, no syscall conformance suite, and no regression tests for
the ABI.
## 3. POSIX and ABI audit
### 3.1 Syscall surface
The syscall dispatcher has 144 handlers and the numbers in
[`include/kernel/syscall.h`](../include/kernel/syscall.h) follow Linux i386
numbers. That is a useful start, but it is only a numbering choice.
Major POSIX/Linux syscall families that are absent:
- all socket calls (`socket`, `bind`, `connect`, `listen`, `accept`, `send*`,
  `recv*`, `shutdown`, `setsockopt`, `getsockopt`, `getsockname`,
  `getpeername`) and `socketpair`;
- `waitid`, `sigaltstack`, signal-queue/real-time signal support;
- POSIX timers (`timer_create`, `timer_settime`, `timer_gettime`,
  `timer_delete`);
- `msync`, `mremap`, `madvise`, `mincore`;
- Linux `clone`/`futex`/thread/TLS support;
- the `*at` path family (`openat`, `fstatat`, `unlinkat`, `renameat`,
  `mkdirat`, `readlinkat`, `symlinkat`, `linkat`, `fchmodat`, `fchownat`,
  `mknodat`, `utimensat`);
- 64-bit stat/getdents forms used by normal Linux i386 libraries;
- POSIX message queues, named semaphores and shared memory (`mq_*`, `sem_*`,
  `shm_*`).
Some POSIX facilities are optional or realtime extensions, but a practical
"runs POSIX software" target needs at least the socket, thread, timer, signal,
and modern stat families.
### 3.2 The ABI is not Linux i386
The kernel's own open flags in [`include/fs/fs.h`](../include/fs/fs.h) are
`O_RDONLY=1`, `O_WRONLY=2`, `O_RDWR=3`, `O_CREAT=0x100`, `O_TRUNC=0x800`.
Linux i386 uses `O_RDONLY=0`, `O_WRONLY=1`, `O_RDWR=2`, `O_CREAT=0x40`,
`O_TRUNC=0x200`. The userspace header intentionally mirrors the private values
in [`crt/include/fcntl.h`](../crt/include/fcntl.h). Passing Linux flags into
this kernel would therefore be misinterpreted.
The same issue exists in:
- **`struct stat`.** The private stat has size, type, inode, ctime, mtime,
  mode, uid and gid. It lacks `st_dev`, `st_nlink`, `st_rdev`, `st_atim`,
  block counts, and nanosecond timestamps required by POSIX or expected by
  Linux i386. See [`include/fs/fs.h`](../include/fs/fs.h).
- **Signals.** `sigaction` is a 16-byte private layout with a 32-bit mask; there
  is no `SA_SIGINFO`, `siginfo_t`, alternate signal stack, or real-time signal
  range. The signal-return frame is constructed by this kernel, not by the
  Linux i386 ABI. See [`include/kernel/signal.h`](../include/kernel/signal.h).
- **Terminal structures and ioctls** are close to Linux but are still a private
  contract; the foreground object is a PID, not a process group.
- **`mmap` flags and failure convention** are a small custom subset. There is no
  `MAP_FIXED`, `MAP_GROWSDOWN`, `msync`, or `mremap`; `MAP_FAILED` handling is
  done only in the private libc.
A Linux syscall number with a non-Linux struct or flag value is worse than a
clearly private ABI: it invites accidental incompatible binaries.
### 3.3 Process, thread, and signal model
The process model is a single-threaded task with a PID, process groups and
sessions. There is no thread group. `tgkill` explicitly requires `tgid == tid`;
`exit_group` and `set_tid_address` are single-thread approximations. There is no
`clone`, TLS setup, futex or robust-futex handling. Any POSIX threads
implementation is consequently a kernel feature, not a libc patch.
Signals use one pending/blocked bitmask per task and a custom handler frame.
`SA_RESTART` is accepted but not fully honored. There is no controlling-terminal
model connecting a session to a tty, no alternate signal stack, and no
`siginfo`. The tty stores a foreground PID rather than a foreground process
group, so `TIOCSPGRP` and job-control semantics are incomplete. `tcflow()` is
not implemented and `cfgetispeed()`/`cfgetospeed()` return zero; see
[`crt/syscall.c`](../crt/syscall.c).
Credentials (uid/gid/saved ids/supplementary groups) and process groups exist,
but resource limits are only partly enforced. `RLIMIT_AS` and `RLIMIT_NOFILE`
are checked; CPU time, file size, core, process count and other limits are stored
but do not provide full POSIX enforcement.
### 3.4 Memory and timers
`mmap` supports anonymous and file-backed mappings, private/shared VMAs,
demand paging and device mappings. It is missing `msync`, `mremap`, robust
shared-mapping writeback edge cases, and Linux-compatible flag semantics. The
address-space split is 3 GiB user / 1 GiB kernel, which is a reasonable i386
choice, but it also means the kernel must eventually provide highmem or PAE for
machines with more physical RAM.
Time is PIT-tick based (100 Hz). `clock_gettime` has realtime, monotonic and CPU
clock support at tick granularity, but there is no high-resolution clocksource,
no HPET/TSC timer driver, no `clock_settime`, and no POSIX timer objects. All
of this matters to POSIX timing tests and to applications that expect
sub-10 ms sleeps.
### 3.5 Filesystems and executable formats
The VFS has ext2, minix3, tmpfs, devfs and procfs. That is a useful base, but:
- ext2 refuses filesystems with the `HAS_JOURNAL` feature and refuses
  ext3/ext4-specific incompatible features. See
  [`fs/ext2/ext2_super.c`](../fs/ext2/ext2_super.c). A power loss on the
  current filesystem has no journal replay.
- There is no kernel FAT/FAT32 driver, no ISO9660, UDF, or NTFS. FAT16 is read
  only by the boot loader to find the kernel; it is not a mountable root
  filesystem.
- The root filesystem is selected by a fixed set of IDE/AHCI block-device IDs
  and an MBR partition number from the boot info. There is no initramfs, no
  `root=UUID=`/label discovery, and no install media.
- The ELF loader handles static `ET_EXEC` images only; dynamic `ET_DYN` images,
  `PT_INTERP`, shared libraries and lazy binding are absent. See
  [`kernel/elf.c`](../kernel/elf.c). There is no `#!` script binary format, so
  `execve()` of a script fails even though the shell can source scripts itself.
- The build links userspace at `0x08000000` with a fixed static layout. `fork`
  and address-space management assume that layout.
- Times and offsets are 32-bit. That is period-appropriate but leaves a 2 GiB
  file limit and the 2038 problem unless a 64-bit ABI is introduced later.
### 3.6 Networking
Networking is a raw-frame interface with ARP replies and ICMP echo replies in
the kernel, plus custom `SYS_NET_*` syscalls for sending/receiving frames. There
is no UDP, TCP, DHCP, DNS, socket object, `poll` integration for sockets, or
POSIX socket API. The custom raw-frame ABI is not a substitute for sockets and
is not used by POSIX programs.
### 3.7 Userspace and libc
The custom static libc provides enough C for the bundled command set, but not
the POSIX library surface. Missing or incomplete areas include stdio beyond the
basic wrappers, locale/wide-character functions, regex, glob/fnmatch, math,
search/sort variants, `getpwnam`/`getgrnam`, `sysconf` completeness, dynamic
linking, and the pthread API. The shell supports pipes, redirection,
conditionals and background jobs, but it is a small custom shell, not a
conformance shell such as `dash` or an `ash`/BusyBox shell.
**Bottom line:** Scepter currently offers a POSIX-shaped subset of process,
file and terminal functionality with a private ABI. It does not offer a POSIX
programming environment that unmodified software can target.
## 4. Hardware audit
The table is deliberately relative to a "32-bit-era PC" target, roughly a
1995-2005 PC-compatible machine: BIOS, i586 or later, ISA/PCI, IDE/ATAPI,
floppy, PS/2, VGA/VBE, 10/100 Ethernet, and optionally USB 1.1, CardBus and
AC'97/Sound Blaster audio.
| Subsystem | What exists now | Material gap for period hardware |
| --- | --- | --- |
| Boot | 512-byte MBR, LBA INT 13h, FAT16, ELF32 loader, BIOS handoff, E820 | LBA BIOS required; no CHS fallback, El Torito CD, floppy, USB, Multiboot/GRUB, or UEFI. Stage 2 is capped at 16 KiB and has no initramfs. |
| CPU | i686 target; idt/irq, GDT/TSS, PIC and APIC/IO-APIC, ACPI parsing | Built with `-march=i686`, so 386/486 are excluded. No FPU/SSE save/restore. No SMP. No CPU feature runtime dispatching. |
| Memory | E820, 4 KiB paging, 3 GiB/1 GiB split, buddy/slab, COW | Only `min(RAM/4, 896 MiB)` is placed in the buddy allocator. No highmem, no PAE, no ISA DMA address constraints or bounce buffers, no physical-memory direct map beyond the managed window. |
| Timers | PIT at 100 Hz, RTC, APIC timer infrastructure | No HPET or TSC clocksource, no calibration, no high-resolution timer wheel; 10 ms minimum tick. |
| Interrupts | PIC and I/O APIC, PCI INTx line, IRQ registration | No ACPI `_PRT`/PIRQ routing, no PCI resource manager, no MSI/MSI-X, no ISA PnP. RTL8139 accepts only IRQ 0-15. |
| Console/video | VGA text mode; Bochs/QEMU DISPI VBE only | Real VBE BIOS mode setting is absent. On period hardware the kernel falls back to 80x25 text. The boot-info framebuffer fields are defined but never consumed. |
| Input | PS/2 keyboard and PS/2 mouse; serial console | No serial mouse, USB HID, laptop touchpad-specific handling, or multi-seat/tty input abstraction. |
| Storage | IDE PIO LBA28 (4 disks), AHCI SATA, MBR partitions | No ATA DMA, ATAPI CD, floppy, SCSI, USB mass storage, LBA48, GPT, or removable-media change handling. IDE uses busy-wait PIO. |
| Filesystems | ext2, minix3, tmpfs, devfs, procfs | No kernel FAT32, ISO9660, ext3 journal, or root-by-UUID/initramfs. The root must be ext2/minix3 on a primary MBR partition. |
| Networking | RTL8139 only; raw Ethernet frames; ARP and ICMP echo | No NE2000, 3c905, Intel e1000, or other common era NICs; no TCP/UDP/socket stack. |
| Audio | PC speaker only | No Sound Blaster 16, AdLib/OPL, AC'97, or OSS-like PCM device. |
| Power | ACPI shutdown; reboot path | No APM fallback on older BIOSes, no ACPI sleep states, no battery/thermal interface. |
| Laptop/bus | PCI only | No CardBus/PCMCIA, docking, or laptop power-management support. |
### 4.1 The highest-impact hardware blockers
1. **FPU/SSE state is not saved.** The context-switch code in
   [`kernel/context.s`](../kernel/context.s) saves `EFLAGS` and general
   registers only. A POSIX system will run floating-point code; this is a
   correctness bug before it is a compatibility feature.
2. **RAM is mostly unused.** The memory initialization in
   [`mm/mminit.c`](../mm/mminit.c) caps the buddy region at a quarter of RAM,
   then at 896 MiB. A 256 MiB machine only gives the allocator 64 MiB, and a
   2 GiB machine only 512 MiB. This also limits page cache, DMA buffers and
   process memory.
3. **Real VBE hardware is not supported.** [`driver/video/vbe.c`](../driver/video/vbe.c)
   checks only the Bochs/QEMU DISPI ID and programs DISPI registers. A period
   S3, Matrox, ATI or Intel card will not be switched to a linear framebuffer.
   The proper path is to set a VBE mode from the real-mode stage 2 loader and
   pass the mode, linear framebuffer address, pitch and masks through
   `boot_info_t`, with a text-mode fallback.
4. **No general IRQ/resource layer.** Period machines assign PCI IRQs through
   PIIX/PIRQ routing and BIOS/ACPI tables. Drivers currently trust the PCI
   interrupt-line byte. ISA devices need fixed IRQs and DMA channels. Adding
   more drivers without a resource manager will create conflicts and fragile
   per-driver workarounds.
5. **No ISA DMA allocator.** Floppy, Sound Blaster, and some NE2000/parallel
   hardware need buffers below 16 MiB and an 8237 DMA channel. The current
   buddy allocator has no DMA-zone or bounce-buffer API.
### 4.2 Scope recommendation
- Define the primary target as **PC-compatible, BIOS, i586+, approximately
  1995-2005**. Keep 386/486 support as an explicit optional goal; using
  `-march=i686` today excludes them even if the rest of the kernel would work.
- Treat non-x86 32-bit systems (Alpha, PowerPC, SPARC, MIPS, ARM) as out of
  scope. Reintroducing an architecture layer is a separate project.
- Treat UEFI and 64-bit CPUs as out of scope until the 32-bit PC path is solid.
- Add PAE and highmem if machines above roughly 896 MiB are in the "most
  hardware" definition. At minimum, fix the allocator to use all low memory
  below the direct-map ceiling before adding highmem.
## 5. Recommended target architecture
### 5.1 ABI and C library
**Choose the Linux i386 syscall ABI, not a new private one.** The kernel already
uses the numbers and has both `mmap` and `mmap2`. The project can take the
Linux i386 UAPI definitions as the single source of truth for flag values,
structures, signal numbers, errno values and ioctl numbers, and add compile-time
assertions against them. Existing Scepter-specific wrappers should be treated
as an internal compatibility layer only.
Then port **musl** rather than extending the custom libc indefinitely. musl is
small, permissively licensed, and has an i386 port; its Linux syscall surface is
much smaller and cleaner than glibc's. A realistic sequence is:
1. make the kernel accept Linux i386 open/mmap/stat/signal/termios semantics;
2. bring up a minimal static musl `hello` and `ls` (needs TLS setup and a
   working thread pointer even for a single-threaded process);
3. add dynamic `ET_DYN` loading and a dynamic linker;
4. add threads with `clone`/futex/TLS and per-thread signal state;
5. run dash/BusyBox and a POSIX test suite, then replace init and the custom
   coreutils where practical.
If binary compatibility is *not* a requirement, a private ABI plus a POSIX libc
is possible, but it permanently limits the available software and makes every
port a libc port. That is the lower-value path given the existing Linux-numbered
syscall table.
### 5.2 Platform layer
Before adding many devices, introduce four small internal APIs:
- **Device/resource manager:** enumerate PCI and ISA PnP devices, track I/O
  ports, MMIO windows, IRQs and DMA channels; assign resources where the BIOS
  has not; route PCI interrupts via PIRQ/ACPI; match drivers by vendor/device ID
  or class.
- **DMA API:** allocate coherent and streaming buffers with a device-address
  mask; provide the low-16-MiB zone and bounce buffers for ISA DMA; never expose
  a raw direct-map virtual address to a device without translation.
- **Clock/IRQ API:** timer source abstraction (PIT, LAPIC timer, HPET, TSC),
  monotonic/realtime clocks derived from one calibrated source, per-IRQ
  acknowledge/mask semantics, and interrupt-safe wait queues.
- **Power/boot service API:** ACPI power off and APM fallback; firmware handoff
  for VBE and memory map; root/initramfs discovery.
This layer is what turns "a driver for the QEMU device" into "support for most
PCs of the era." Each new driver then becomes a resource consumer rather than a
new pile of hard-coded ports and IRQ assumptions.
### 5.3 Boot and root filesystem
For period hardware, keep the BIOS loader but add:
- a VBE mode-set and framebuffer handoff in stage 2;
- CHS fallback when INT 13h LBA extensions are absent;
- El Torito CD and floppy/USB boot media;
- a multiboot/GRUB path as an alternate loader for user convenience and for
  loading an initramfs;
- an initramfs with drivers/modules if the kernel image grows, followed by root
  discovery by UUID/label.
Add kernel FAT32 and ISO9660 support. ISO9660 is necessary for period CD-ROM
install/run media, and FAT32 is the common filesystem on late-period Windows
machines and USB sticks. Add a read-only or journal-replaying ext3 path, or
clearly document ext2-only root requirements and provide an installer that
formats ext2.
## 6. Phased implementation plan
Sizes are relative engineering effort, not calendar commitments.
### Phase 0: Freeze decisions and build a test harness (small)
- Choose the Linux i386 ABI and the 1995-2005 PC baseline, including whether
  386/486 and >896 MiB RAM are required.
- Add a QEMU matrix (machines, CPU models, RAM sizes, IDE/AHCI, NICs, VGA, USB)
  and a serial-log boot smoke test.
- Add syscall ABI tests and compile-time checks against Linux i386 UAPI layouts.
- Add a system-call coverage report to CI.
**Exit:** a documented ABI target; a boot smoke test plus at least one
floating-point and one POSIX behavioral test that run on every change.
### Phase 1: Correctness foundation (small-medium)
- FPU/SSE state: CPUID, CR0/CR4 setup, `FXSAVE`/`FXRSTOR` for SSE-capable
  CPUs, x87 fallback for 386/486 if in scope; preserve state across signals.
- Memory: make the buddy allocator manage all usable RAM below the direct-map
  ceiling; design highmem/PAE before adding more kernel mappings; add a DMA
  zone and ISA bounce-buffer pool.
- Clocks: calibrate TSC/LAPIC/HPET if present, keep PIT fallback, expose
  consistent monotonic/realtime clocks and nanosleep accounting.
- Interrupt/resource layer: PCI resource tracking, PIRQ/ACPI `_PRT`, ISA IRQ
  and DMA allocation, PCI INTx/APIC routing.
**Exit:** FP/scheduler stress test passes; a 1-2 GiB VM reports and allocates
essentially all usable RAM; ISA and PCI interrupts are assigned without
hard-coded per-driver assumptions.
### Phase 2: Linux i386 ABI and a real libc (medium-large)
- Adopt Linux flag values and structures: `open`, `mmap`, `stat64`/`getdents64`,
  `sigaction`/`sigreturn`, termios/ioctl, errno and socketcall details.
- Implement missing base syscalls: `waitid`, `sigaltstack`, POSIX timers,
  `msync`, `mremap`, `*at` path calls, large-file/64-bit stat forms.
- Bring up musl: static first, TLS setup, then dynamic loader, `ET_DYN`,
  `PT_INTERP`, PIE and shared libraries.
- Define signal/tty semantics for a real shell and job control; implement
  controlling terminals, foreground process groups, `tcflow` and correct
  restart behavior.
**Exit:** unmodified musl-linked static and dynamic programs run; dash/BusyBox
start; the Open POSIX Test Suite subset covering files, processes, signals and
timers passes.
### Phase 3: Install media and era storage (medium-large)
- Add ATAPI CD-ROM, floppy and USB UHCI/OHCI mass storage; add ATA DMA and LBA48
  for IDE.
- Add FAT32, ISO9660 and an initramfs; make root discovery explicit and
  removable-media aware.
- Add El Torito/floppy/USB boot paths; make the boot loader hand off VBE
  framebuffer information.
- Add read-only root support for install/rescue media and an installer that can
  create an ext2 root.
**Exit:** Scepter boots from HDD, CD and USB on a period PC and from the
corresponding QEMU devices; root can be on ext2, FAT32 or ISO9660 as
appropriate.
### Phase 4: POSIX sockets and networking (medium-large)
- Implement the socket object model and i386 `socketcall` ABI plus direct
  socket syscalls, `poll`/`select`, nonblocking behavior and `SIGPIPE`.
- Add IPv4, UDP, TCP, DHCP client and DNS resolver; AF_UNIX for local IPC.
- Add RTL8139 reliability work, then NE2000, 3c90x and Intel e1000 drivers
  behind a common NIC interface.
- Decide between porting lwIP and extending the in-kernel stack. lwIP is the
  pragmatic choice for TCP/IP, DHCP and DNS; AF_UNIX and the socket ABI still
  need kernel integration.
**Exit:** `ping`, a DHCP client, DNS lookup, a TCP client/server, and a shell
pipeline using sockets work on QEMU and at least one physical NIC.
### Phase 5: POSIX threads and concurrency (large)
- Extend the process model to thread groups; implement `clone`, TLS
  (`set_thread_area`/GS on i386), futexes, per-thread signal masks and pending
  sets, thread-directed signals, robust futex lists, and exit semantics.
- Add SMP only after uniprocessor threading is correct; it requires locking,
  per-CPU data, IPIs, and reworking the "interrupts disabled while blocking"
  assumptions.
**Exit:** pthread creation, mutex/condvar, TLS, signal delivery, and
multi-threaded stress tests pass; a threaded build of a real application works.
### Phase 6: Hardware breadth and power (medium)
- Finish the VBE real-mode mode set and fallback card paths; test text, VGA and
  VBE modes.
- Add USB UHCI/OHCI + HID for keyboard/mouse, serial mouse, and CardBus/PCMCIA
  where worthwhile.
- Add APM power-off and battery fallback; validate ACPI shutdown/reboot on
  period firmware.
- Add sound only after storage/network/input are reliable: SB16/AdLib and AC'97
  with an OSS-compatible device interface.
- Add PAE for >4 GiB only if it is a real requirement; it affects page tables,
  DMA masks, kernel direct maps and user ABI testing.
**Exit:** a published compatibility matrix with per-machine boot, storage,
input, display, network and power results.
## 7. Test matrix and acceptance criteria
Use QEMU configurations that look like period machines rather than only the
current default, plus at least one physical machine from each supported class:
- **CPU:** i486 (if in scope), Pentium/Pentium MMX, Pentium II/III, Athlon,
  Core 2, and QEMU's default 32-bit CPU.
- **Machines:** `isapc`, i440fx/`pc`, and optionally `q35` for later 32-bit
  systems.
- **RAM:** 32 MiB, 64 MiB, 128 MiB, 512 MiB, 1 GiB, 2 GiB, 4 GiB.
- **Disk/boot:** IDE PIO, IDE DMA, ATAPI CD, floppy, AHCI, USB storage, HDD/CD/
  USB boot.
- **Display:** VGA text, Bochs VBE, a real VBE card or emulated VBE with the
  BIOS path exercised.
- **Network:** RTL8139, NE2000, 3c90x, e1000/pcnet.
- **Input:** PS/2, serial mouse, USB HID.
- **Firmware:** ACPI and APM-only systems; old BIOS without LBA extensions.
For POSIX, do not claim conformance from the bundled utilities alone. Use:
1. Open POSIX Test Suite for process, file, signal, timer and terminal
   semantics;
2. LTP for Linux-ABI behavior once the Linux ABI is adopted;
3. musl libc-test for the libc surface;
4. dash/BusyBox and a few real POSIX programs (e.g. make, awk, sed, Lua) as
   integration tests;
5. targeted tests for FPU context, threads, sockets, highmem and DMA address
   masks.
## 8. Risks and sequencing notes
- **ABI migration is a breaking change.** Do it before more software is written
  against the private ABI. Keep the old libc only as a compatibility layer if
  needed; do not let two ABI definitions drift.
- **The FPU fix and memory fix are prerequisites for meaningful POSIX tests.**
  Running a test suite on a kernel that corrupts FP state or ignores most RAM
  will produce misleading failures.
- **Highmem/PAE touches every DMA and page-table path.** Decide early whether
  >896 MiB is in scope; retrofitting it after many drivers is costly.
- **Do not add drivers before the resource manager.** Period hardware requires
  PnP/PIRQ and ISA DMA; per-driver workarounds will not scale.
- **Network sockets should not be built on the current raw `SYS_NET_*` API.**
  They need a proper socket layer, protocol stack and readiness integration.
- **Threads and SMP are separate milestones.** Threads are a compatibility
  requirement for much POSIX software; SMP is a hardware-scaling feature.
## 9. Immediate next tasks
1. Record the ABI decision (Linux i386) and hardware baseline (PC-compatible
   1995-2005) in the README and build configuration.
2. Add CI boot tests and a `-march`/CPU baseline choice.
3. Implement FPU/SSE state save/restore and a context-switch stress test.
4. Fix the buddy allocator to use all usable RAM below the direct-map limit;
   design the highmem/DMA strategy.
5. Adopt Linux i386 UAPI constants/structs and port a minimal static musl
   program.
6. Implement real-mode VBE handoff, then add ATAPI CD, floppy and USB storage
   with FAT32/ISO9660 and initramfs.
7. Add the resource/DMA/IRQ layer before the next wave of NIC and input
   drivers.
8. Implement sockets and port lwIP; then take on thread groups and futex.