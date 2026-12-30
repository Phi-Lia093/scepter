# After Milestone 1: correctness first

## 5. After Milestone 1: correctness first

These phases are not prerequisites for the musl milestone, but the order below is
the roadmap after it.

### 5.1 Correctness foundation (highest priority)

**Status: complete (2026-12-27; memory follow-up 2026-12-28) for the
supported 486+ PC platform**, with the two deferrals noted below.  What landed:

- **Memory.** The buddy allocator was first extended from one quarter of RAM
  to all usable low RAM below the 896 MiB direct-map ceiling.  The follow-up
  memory work (2026-12-28) replaces it with a real split/coalesce buddy
  allocator, selects PAE at boot on CPUID-capable CPUs, adds highmem with a
  kmap window and 64-bit physical page addresses on PAE, and manages the full
  E820 usable range up to the 64 GiB PAE limit using dynamically allocated
  metadata.  Non-PAE 486 systems remain limited to RAM below 4 GiB.  A
  `MEM_DMA` zone
  restricts allocations to physical memory below 16 MiB, and a 64 KiB ISA
  bounce-buffer pool is carved from that zone at boot
  ([mm/dma.c](../../mm/dma.c), [mm/buddy.c](../../mm/buddy.c),
  [mm/highmem.c](../../mm/highmem.c), [mm/memtest.c](../../mm/memtest.c)).
- **Time.** [kernel/clock.c](../../kernel/clock.c) provides monotonic and
  realtime nanosecond clocks: HPET first (ACPI HPET table), a TSC calibrated
  against the PIT interrupt, PIT tick fallback last.  All wall-clock paths
  (`clock_gettime`/`clock_gettime64`, `time`, `gettimeofday`, file timestamp
  "now" and `settimeofday`) share the same realtime source.  `nanosleep` and
  `clock_nanosleep` use absolute monotonic deadlines, support `TIMER_ABSTIME`
  and report remaining time on `EINTR` without 32-bit tick wrap.  The
  scheduler tick (and thus wait-queue wakeups) is now selected as LAPIC
  timer > HPET timer > PIT.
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

**Deferred details:** the scheduler tick source now follows LAPIC timer >
HPET timer > PIT; using the LAPIC timer as a per-CPU tick in SMP remains
future work. Full AML `_PRT` evaluation is not implemented — the PIIX/ICH
PIRQ router fallback covers the supported platform. Shared PCI INTx lines
still have only one handler in the dispatch table.

The historical plan for this phase was:

- Make the buddy allocator use all usable low RAM below the direct-map ceiling;
  decide whether PAE/highmem is required. The decision was later made in favour
  of PAE/highmem (2026-12-28). Add a DMA zone and ISA bounce-buffer pool before
  ISA DMA drivers.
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

**Status (2026-12-27): the storage/filesystem portion is implemented; boot
media/installer work is deferred as requested.**

- IDE/ATA is the default test and boot disk.  The ATA driver now supports
  LBA48 and bus-master DMA (with PIO fallback), and detects ATAPI CD-ROM
  devices; ATAPI reads use bus-master DMA (PIO fallback) and the CD is exposed
  as block device 16 and `/dev/cd0`, with 2048-byte logical sectors translated
  to 512-byte block-layer sectors.  A PC 3.5" 1.44 MB floppy driver (drives A
  and B, DMA channel 2) exposes `/dev/fd0` and `/dev/fd1` as block devices 17
  and 18.  AHCI is left in the tree unmodified and is not part of the default
  test/boot disk path.
- `fat` is a read/write FAT12/FAT16/FAT32 driver (fixed root or cluster-chain
  root, 8.3 names, VFAT LFN creation and lookup, case-insensitive lookup,
  FAT12 packed entries, exFAT rejected).  It supports create/write/append/
  truncate, mkdir/rmdir, unlink and rename (including cross-directory renames
  and directory `..` updates), with cluster and directory allocation.
  FAT32 FSInfo free-count/next-free updates, DOS creation/access/write
  timestamps, read-only attribute enforcement (write/truncate/unlink/rename/
  utime are denied) and chmod/utime hooks are implemented.  `iso9660` is a
  read-only basic ISO9660/PVD driver (no Joliet/Rock Ridge, multi-extent or
  interleaved files).
- Root discovery supports `root=UUID=...` and `root=LABEL=...` for ext2, FAT
  and ISO9660 (and `root=/dev/...` for an explicit device); the BCB
  `root_partition` remains the fallback.  Partitions are probed before raw
  disks; ext2 UUIDs are canonical 16-byte UUID strings and FAT uses its
  8-hex-digit volume serial formatted `XXXX-XXXX`.  The userland `mount`
  command can probe the type automatically (`mount /dev/hda1 /mnt`), and the
  mount syscall accepts an empty/`auto` filesystem type for the same probe.
  MBR parsing follows extended EBR chains (types `0x05`/`0x0F`/`0x85`) and
  stores primary and logical partitions dynamically per disk; `scnd_id`
  selects primary 1-4 or logical 5-255 and one partition block device per disk
  exposes all of them.
- The boot volume is a small filesystem (`bootfs`, type 0xDA) with fixed
  files `bcb`, `kernel.img` (8 MiB fixed-size kernel image) and `initrd.img`
  (4 MiB fixed-size initramfs extent, read/write in place).  It is mountable
  as `bootvol`; existing files can be overwritten in place for self-update,
  but creating/deleting files, creating directories and any size change are
  denied.  The boot sequence uses one kernel image: no
  A/B slots or previous-good fallback; any validation/load error is a boot
  failure.  The BCB (v2) records kernel length/CRC, command line, root
  fallback and boot flags.
- `tools/mkimage.py` builds the bootfs image (including `initrd.img`) and
  `tools/bootctl.py` installs a new `kernel.img`/`initrd.img`, reads or
  writes the initrd copy (`--read-initrd`, `--write-initrd`), updating the
  BCB generation/CRC, or validates the boot volume.
- Deferred (as requested): USB mass storage, El Torito, floppy/CD install
  boot media, installer/rescue media, and a userland self-update command.
  FAT write support including FSInfo/timestamps/read-only attributes,
  multi-floppy drives and ATAPI DMA are implemented.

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
