# After Milestone 1: correctness first

## 5. After Milestone 1: correctness first

These phases are not prerequisites for the musl milestone, but the order below is
the roadmap after it.

### 5.1 Correctness foundation (highest priority)

**Status: complete (2026-12-27) for the supported 486+ PC platform**, with
the two deferrals noted below.  What landed:

- **Memory.** The buddy allocator now manages all usable low RAM below the
  896 MiB direct-map ceiling instead of one quarter of RAM.  The decision is
  **no PAE/highmem for now**: RAM above the ceiling is not managed, and the
  highmem/PAE threshold stays a separate future ABI decision.  A `MEM_DMA`
  zone restricts allocations to physical memory below 16 MiB, and a 64 KiB
  ISA bounce-buffer pool is carved from that zone at boot
  ([mm/dma.c](../../mm/dma.c), [mm/buddy.c](../../mm/buddy.c)).
- **Time.** [kernel/clock.c](../../kernel/clock.c) provides monotonic and
  realtime nanosecond clocks: HPET first (ACPI HPET table), a TSC calibrated
  against the PIT interrupt, PIT tick fallback last.  All wall-clock paths
  (`clock_gettime`/`clock_gettime64`, `time`, `gettimeofday`, file timestamp
  "now" and `settimeofday`) share the same realtime source.  `nanosleep` and
  `clock_nanosleep` use absolute monotonic deadlines, support `TIMER_ABSTIME`
  and report remaining time on `EINTR` without 32-bit tick wrap.  The PIT
  interrupt remains the scheduler tick/wait-queue source.
- **Resources.** PCI devices are registered with BAR sizing, per-device
  claim/release and cross-device BAR conflict checks; INTx uses the
  BIOS-programmed line or a PIIX/ICH PIRQ-link fallback; MSI capability
  discovery/programming is available (`pci_find_capability`,
  `pci_msi_enable`).  ISA IRQ lines and DMA channels have a named ownership
  table; `irq_register_named` claims the line and refuses to replace an
  existing single-handler registration.
- **Kernel write-to-user COW.** `copy_to_user` now faults in missing pages
  and breaks private COW mappings (via `mm_prepare_user_write`) instead of
  rejecting read-only PTEs with `EFAULT`.  Verified with a forked test where
  the child performs syscall writes (gettimeofday) into a shared COW page and
  into a never-touched page; the parent's data remains unchanged.

**Deferred details:** the periodic tick is still the PIT IRQ rather than the
LAPIC timer (the LAPIC is initialized for APIC mode; using it as a per-CPU
clocksource belongs with the SMP work), and full AML `_PRT` evaluation is not
implemented — the PIIX/ICH PIRQ router fallback covers the supported platform.
Shared PCI INTx lines still have only one handler in the dispatch table.

The historical plan for this phase was:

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
