# Scepter driver, CPU, memory and fallback reference

This document describes the hardware drivers, CPU/architecture support, memory
management, storage stack and their fallback chains as implemented in this
tree. Driver behavior was checked against the source rather than only the
comments. `driver/interface.txt` is a historical overview from an earlier
revision (it still describes older AHCI/PIO defaults and removed network
syscalls); use this document for the current behavior.

## 1. Boot and initialization order

The boot path is:

1. `boot/stage1.S` loads stage 2 from the boot volume's MBR partition.
2. `boot/stage2.c` reads the MBR, finds the `bootfs` partition (type `0xDA`),
   validates the bootfs superblock, BCB v2, `kernel.img` size/CRC and the ELF,
   and optionally loads the hidden initramfs. A failure is fatal and prints
   `BOOT ERROR: boot failure: ...`; there are no A/B slots or previous-good
   images.
3. Stage 2 collects memory information, selects a VBE mode and fills the
   `boot_info_t` structure (memory map, framebuffer, cmdline, boot/root
   partition numbers, kernel/initramfs metadata).
4. The kernel runs `kernel_main()` in this order:
   - `cpu_init()` (GDT, TSS, IDT, exception/IRQ gates, early PIC)
   - `vga_init()`, `serial_init()`, then `cpu_detect()` (386 is rejected),
     `fpu_init()`
   - parse boot protocol v1/v2 data and `console=`/`root=` options, register
     `/dev/ttyS0` (`serial_tty_init`)
   - `mm_init()`, `pagefault_init()`, `sched_init()`, `resource_init()`,
     `cache_init()`
   - character drivers: `tty_init`, `video_init`, `timer_init(100)`,
     `kbd_init`, `mouse_init`, `rtc_init`, `miscdev_init`, `random_init`,
     `pcspk_init`, `kmsg_init`
   - `acpi_init()`/`acpi_enum_devices()`, `interrupt_init()`
   - `clock_init()`, `pci_init()`, `net_init()`, `rtl8139_init()`
   - `block_init()`: IDE, AHCI, floppy, then MBR partition scan
   - VFS drivers: devfs, minix3, ext2, FAT, ISO9660, bootvol, procfs, tmpfs
   - mount the root filesystem, then spawn `/init`.

The init order matters: the PIT counter is available before the APIC/clock
handoff, then `timer_select_sched_source()` chooses LAPIC timer, HPET timer 1
or PIT for scheduling; serial scanning happens before the full PCI registry is
initialized, but the PCI configuration mechanism itself is usable that early.

## 2. Driver model

### 2.1 Device registries

- **Character devices** (`driver/char/char.c`): a dynamically allocated linked
  list keyed by `prim_id`, not a fixed 32-entry table. A small 16-entry
  bootstrap pool covers early registrations before `slab_init()`; after that
  nodes come from `kalloc()`. Each driver supplies `read`, `write`, `ioctl`,
  `poll` and/or blocking hooks; devfs nodes are registered separately.
- **Block devices** (`driver/block/block.c`): a dynamically allocated linked
  list keyed by `prim_id`; partition devices use `scnd_id` as the partition
  number. `bread`/`bwrite` loop over 512-byte blocks and call the driver's
  read/write callbacks. Root-device enumeration uses the full 0-255 ID space
  rather than a 32-entry slice.
- **Devfs** (`fs/devfs.c`): a static 64-node table mounted at `/dev`. Drivers
  register nodes with `devfs_register_device(name, DT_CHRDEV|DT_BLKDEV,
  prim_id, scnd_id)`; block partitions are exposed as `/dev/hda1` ... and
  `/dev/sda1` ...
- **PCI** (`driver/pci/pci.c`): configuration-space access through
  ports `0xCF8`/`0xCFC`, full-bus device enumeration, class/subclass scans,
  BAR sizing/claiming, INTx/PIRQ swizzling and MSI programming.
- **ACPI** (`driver/acpi/*.c`): RSDP search (EBDA then BIOS ROM), RSDT-
  based table lookup, FADT power management and MADT interrupt/CPU
  enumeration. Only the RSDT is used; there is no XSDT/DSDT parser.
- **ISA resources** (`kernel/resource.c`): ownership tables for the 16 legacy
  IRQ lines and 8 ISA DMA channels. IRQ registration claims its line; DMA
  channels 0 and 4 are reserved for refresh/cascade. The floppy driver uses
  channel 2 directly. PCI BAR claims and conflicts are tracked in `pci.c`.

### 2.2 Interrupt dispatcher

`kernel/irq.c` provides a unified IRQ API used by both the APIC and PIC modes.
Drivers register with `irq_register`/`irq_register_named`; EOI and masking go
through the active controller. APIC mode uses the ACPI MADT local-APIC base
and I/O APICs, with the standard ISA timer/keyboard/mouse GSI overrides; it
falls back to the 8259 PIC when the CPU has no usable APIC/MSR or the MADT
initialization fails. Legacy PIC mode remaps IRQ 0-15 to vectors 0x20-0x2F.

### 2.3 Block cache

`driver/block/cache.c` is a 64-entry LRU cache of 512-byte blocks (32 KiB).
`bread` reads through it; `bwrite` is write-through and refreshes the cached
copy. Filesystem metadata and data therefore observe coherent cached reads.
`fsync`/`fdatasync` have no deferred work to flush.

## 3. Fallback chains at a glance

| Subsystem | Primary path | Fallback(s) | Final failure |
| --- | --- | --- | --- |
| CPU support | CPUID (`EFLAGS.ID` probe) and feature bits | 486 AC-flag probe if CPUID is absent | 386-class CPU is rejected and boot halts |
| x87/MMX/SSE state | FXSAVE/FXRSTOR when FXSR is available (also saves XMM/MXCSR) | FNSAVE/FRSTOR on 486-class FPU | No FPU: CR0.EM, x87 instructions fault |
| Interrupt controller | ACPI MADT -> local APIC + I/O APIC | 8259 PIC | PIC mode |
| Clocksource | ACPI HPET | PIT-calibrated TSC | PIT tick count |
| Scheduler tick | LAPIC timer (APIC mode) | HPET timer 1 (IRQ8), then PIT IRQ0 | PIT if neither alternative starts |
| Memory map (stage 2) | BIOS E820 | E801, then INT 15h AH=88 | `boot failure: BIOS memory map unavailable` |
| Memory map (kernel) | Boot protocol E820 entries | CMOS probe only when no boot protocol memory map is available | - |
| Video (stage 2) | VBE INT 10h linear mode | VBE DISPI BIOS sequence | Keep text mode |
| Video (kernel) | Stage-2 framebuffer | Kernel-side DISPI probe | VGA 80x25 text mode |
| Boot disk reads | INT 13h LBA | CHS geometry/read | Boot failure |
| Root selection | `root=UUID=` / `root=LABEL=` probe | `root=/dev/...`, then BCB `root_partition` | `failed to mount root filesystem` |
| Filesystem probe | Registered drivers in order: minix3, ext2, FAT, ISO9660, bootvol | first matching `probe` callback | device has no known filesystem |
| IDE detection | PCI IDE controller (class 01/01) | Legacy ports 0x1F0/0x170 | no IDE disks |
| IDE transfer | LBA48 + bus-master DMA | LBA28, then PIO | I/O error |
| ATAPI CD | Bus-master DMA | PIO | I/O error |
| AHCI | PCI SATA controller (requires TSC), IRQ completion | Polled completion when IRQ is unusable; disabled without TSC | no AHCI disks |
| Floppy | FDC DMA channel 2, polled FDC | media is probed lazily per drive | no media/controller |
| Network | RTL8139 via PCI | Loopback is always present | no NIC (no user socket ABI yet) |
| ACPI shutdown | FADT PM1a/PM1b S5 write | Halts if PM1 is unavailable | manual power-off |
| Console output | Active display (graphics console or VGA text) plus serial | Serial-only once userspace `tty_clear` claims VGA | - |

## 4. CPU and architecture support

### 4.1 Detection and features

`kernel/cpu_detect.c` supports two paths:

- CPUID-capable CPUs: leaf 0 for the vendor string, leaf 1 for family/model/
  stepping and FPU, PSE, TSC, MSR, PAE, APIC, PGE, CMOV, MMX, FXSR, SSE and
  SSE2 feature bits.
- CPUID-less 486 systems: writes and reads `EFLAGS.AC` (bit 18). A 386 lacks
  the alignment-check flag and is rejected; a 486 continues with family 4.
  `INVLPG` is always assumed for 486+, and `CR4` is only used when family >= 5.
  No x87 instruction is executed during detection; the no-FPU case is
  determined from CPUID or `CR0.EM`.

`kernel_main` stops with a message if `cpu_detect()` fails. The target CPU
floor is 486; the build rejects 386-only assumptions.

### 4.2 GDT, TSS, IDT and TLS

`kernel/cpu.c` builds a 7-entry GDT: null, kernel code/data, user code/data,
a 32-bit TSS and a per-task TLS data segment. Selectors 0x08/0x10 are kernel
code/data, 0x18/0x20 user code/data, 0x28 the TSS and 0x30 (user 0x33) the TLS
segment. `tss.esp0` is updated on privilege changes so each task has its own
kernel stack. The IDT has 256 entries covering CPU exceptions, IRQ gates and
the `int 0x80` syscall gate.

`kernel/tls.c` updates the TLS GDT entry on task switches. Userland uses the
i386 `set_thread_area`/`get_thread_area` syscalls; there is no `arch_prctl`.

### 4.3 FPU/x87

`kernel/fpu.c` keeps eager per-task FPU state. On FXSR-capable CPUs it enables
`CR4.OSFXSR` and, when SSE is present, `CR4.OSXMMEXCPT`, then uses
FXSAVE/FXRSTOR. A single 512-byte FXSAVE image preserves the x87 registers,
MMX state, XMM0-7 and MXCSR. New tasks receive an FNINIT-derived template with
MXCSR reset to the architectural default `0x1F80`; the stale state left by
firmware is never inherited. CPUs without FXSR use FNSAVE/FRSTOR (which also
covers MMX through the x87 state). On no-FPU machines CR0.EM stays set and no
x87 state instruction is executed. The kernel itself is compiled without
x87/MMX/SSE, so 486SX-class systems can run kernel code.

`fpu_init` logs the active set (x87/MMX, plus SSE and SSE2 when CPUID reports
them). `fork` copies the live state, `exec` resets it to the template, and
`schedule` saves/restores it eagerly on every task switch. The userland
`fputest` stress passed x87, MMX, SSE and SSE2 register state plus MXCSR
across `fork`, `sched_yield()` and a blocking `waitpid()` on QEMU `486`
(x87), `pentium3` (SSE) and `qemu32` (SSE2); `486,-fpu` correctly skips the
floating-point phases.

### 4.4 What is not supported

No SMP/AP bring-up (only the bootstrap processor runs) and no user
threads/shared address spaces. ACPI CPU entries are enumerated for
information but are not used to schedule APs. PAE manages physical addresses
up to the 64 GiB PAE limit; non-PAE 486 systems are limited to RAM below 4 GiB.
The buddy metadata is allocated dynamically from lowmem, so the kernel image
no longer grows with the supported RAM span.

## 5. Interrupts, timers and clocks

- **PIT** (`kernel/timer.c`): channel 0 is programmed at 100 Hz and registers
  `/dev/pit0`. The PIT counter is kept running even when its IRQ is masked, so
  `timer_read_count()` (AHCI/floppy/clock busy-waits) stays usable. The PIT
  input clock is 1,193,182 Hz.
- **Scheduler tick source** (`kernel/timer.c`): selected after the interrupt
  controller and clocksource are ready in priority order LAPIC timer, HPET
  timer, PIT. LAPIC timer calibration uses a 10 ms monotonic busy-wait and
  programs periodic mode on vector 0x20; the PIT I/O-APIC route is then
  masked. If the LAPIC timer cannot start, HPET timer 1 is programmed in
  one-shot mode, routed to IRQ8/GSI8 and rearmed from its IRQ handler; the
  PIT counter remains alive while its IRQ is masked. If neither starts, the
  normal PIT IRQ0 tick remains. Logs report `[TICK] scheduler source: ...`.
- **Clocksource** (`kernel/clock.c`): priority HPET (from the ACPI HPET table),
  then a TSC calibrated against the PIT with interrupts temporarily disabled,
  then PIT tick count. Clock reads are latch-safe for HPET and monotonic.
- **RTC** (`driver/char/rtc.c`): CMOS time is captured at init and exposed
  through `/dev/rtc0`; `settimeofday()` adjusts a RAM offset rather than
  writing the CMOS chip.
- **HPET timer**: timer 1 is used only for the scheduler tick (one-shot,
  IRQ8/GSI8); HPET timer 0/legacy replacement mode is not enabled, leaving
  the PIT counter available.
- **Interval timers/signals**: real-time and prof timers are implemented in
  process state and delivered through the signal path.

## 6. Memory management

`mm/mminit.c` derives managed memory from the E820 map. It reserves the
complement of the usable regions (including unlisted PCI/MMIO holes), E820
reserved ranges and the hidden initramfs range, then hands the remainder to
the buddy allocator. `mem_detect_highest_end()` extends the managed range to
the top of usable RAM, not just to the direct-map ceiling. The boot loader
selects PAE at CPUID detection; a 486 without PAE keeps the two-level path.
Boot page tables initially map 1 GiB at 0xC0000000 (2 MiB of page tables for
PAE, 1 MiB for legacy); the temporary identity map is dropped after the far
jump.

- **Address split:** kernel virtual base 0xC0000000 (3 GiB), user space up to
  0xC0000000, user stack top at 0xC0000000; default user text at 0x08000000.
- **Direct map:** up to 896 MiB of physical RAM (`KERNEL_DIRECT_MAP_LIMIT`).
  The vmalloc region is reserved at 0xF8000000-0xFFBFFFFF and the fixmap
  region starts at 0xFFC00000.
- **PAE/highmem:** PAE is used when CPUID reports it (`paging_use_pae`); page
  tables then use 64-bit entries and physical page addresses are 64-bit.
  Non-PAE 486 systems keep 32-bit entries and are limited to physical RAM
  below 4 GiB. Pages above the direct map are highmem. User pages and
  page-fault/COW allocations prefer the highmem zone; page tables, DMA buffers
  and kernel objects stay in lowmem.
- **Kmap window:** `mm/highmem.c` provides a 16-slot fixmap window at
  0xFFC00000. `kmap_page()` returns `PHYS_TO_VIRT()` for lowmem and otherwise
  maps the page with interrupts disabled; mappings are LIFO and short-lived,
  so blocking filesystem I/O is done through a lowmem scratch page before the
  kmap copy. The window page table is preallocated during `mm_init()`.
- **Real buddy allocator:** `mm/buddy.c` uses per-order free bitmaps,
  split/coalesce with the buddy XOR relation, explicit DMA/lowmem/highmem
  zones (no coalescing across zone boundaries), 16-bit per-page reference
  counts and block-order metadata. `MAX_ORDER` is 10 (4 MiB maximum single
  allocation). Allocations must be freed once as a block; the kernel stack,
  task structure, user stacks, ELF loader, page fault handler and COW paths
  were updated accordingly.
- **Metadata:** the buddy bitmaps, order bytes and 16-bit refcounts are
  dynamically allocated at boot from usable lowmem (preferably above the
  16 MiB ISA DMA boundary, and never over the initramfs). Metadata is sized to
  the actual page count; the kernel image itself stays small (about 3.6 MiB on
  the tested build) and the DMA zone remains available. PAE supports the
  64 GiB physical address limit; non-PAE CPUs cap at 4 GiB.
- **Zones/flags:** `MEM_MAP` (pre-mapped direct-map lowmem), `MEM_PHY`
  (physical lowmem for DMA/PTE use), `MEM_DMA` (physical below 16 MiB for ISA
  DMA), and the highmem allocation path (`page_alloc_user_page()`).
- **Allocators:** buddy page allocator, slab for small kernel objects,
  `vmalloc`/`ioremap` for MMIO and vmalloc mappings, and per-process VMAs.
  `mm/pagefault.c` handles lazy allocation, COW and write-protect faults.
- **ISA DMA bounce pool:** 16 pages (64 KiB) are carved from the DMA zone at
  `mm_init()` time and shared by DMA drivers. Floppy uses a 512-byte bounce
  slot; IDE/AHCI allocate their own physically contiguous buffers.
- **Verification:** the `mmtest` kernel command line runs order 0-10
  split/coalesce checks, refcount, DMA, highmem kmap (including 8 nested
  slots), above-4-GiB allocation/mapping, the computed 64 GiB metadata size,
  and 8,000 randomized allocate/free operations with overlap and leak checks.
  `memstress` in the userland test image maps/touches 256 MiB and forks a
  64 MiB COW region. `mmtest` passed on PAE at 128 MiB, 1/2/4/8 GiB and on
  486 at 128 MiB/1 GiB; the 8 GiB run allocated 7.5 MiB of metadata
  dynamically and the 64 GiB span calculation reported about 52 MiB.
  `memstress` passed on 486/1 GiB and PAE at 1/2 GiB. A focused userland test
  (`mlocktest`) verified `mlock`/`munlock`, unmapped-range `ENOMEM`,
  `MAP_LOCKED`, and `mlockall(MCL_CURRENT|MCL_FUTURE)`. The `devtest`
  command line registers 64 extra block and 64 extra char devices and checks
  root mount still succeeds; it passed.
- **Memory locking:** `mlock`/`munlock` split VMAs at the requested boundaries,
  mark `VM_LOCKED`, and `mlock` faults every page in the range. `mlockall`
  supports `MCL_CURRENT` and `MCL_FUTURE`; future mappings and `MAP_LOCKED`
  carry `VM_LOCKED`, and `MAP_LOCKED` populates its pages immediately. Fork
  clears locks/`MCL_FUTURE` in the child and `exec` clears them in the
  process. There is no swap/eviction and no RLIMIT_MEMLOCK charging.
- **Memory limits:** no swap, no eviction. Initramfs is reserved in memory but
  there is no unpacker yet.

## 7. Storage stack

### 7.1 Device numbering and registration

`block_init()` runs IDE first, then AHCI, then floppy, then the MBR scanner.
Block IDs are:

| ID | Device | Notes |
| ---: | --- | --- |
| 0-3 | `/dev/hda`..`/dev/hdd` | IDE/ATA raw disks |
| 4-7 | `/dev/hda1`..`/dev/hddN` | One IDE partition block device per disk; `scnd_id` selects primary 1-4 and logical 5-255 |
| 8-11 | `/dev/sda`..`/dev/sdd` | AHCI raw disks; not the default test/boot disk |
| 12-15 | `/dev/sda1`..`/dev/sddN` | One AHCI partition block device per disk; `scnd_id` selects primary 1-4 and logical 5-255 |
| 16 | `/dev/cd0` | ATAPI CD-ROM; 2048-byte logical sectors |
| 17 | `/dev/fd0` | 1.44 MB floppy drive A |
| 18 | `/dev/fd1` | 1.44 MB floppy drive B |

The default boot/test image is attached through IDE. AHCI is compiled and
initialized when a SATA controller is present, but remains unchanged and is
not the default disk. Partition devices are registered only for valid MBR
entries.

### 7.2 IDE/ATA

`driver/block/ide.c` scans PCI for IDE controllers (class 01, subclass 01),
uses native BARs when advertised, falls back to legacy ports 0x1F0/0x170 when
no PCI IDE controller is found, and identifies master/slave devices with
IDENTIFY. Drives support:

- LBA48 when IDENTIFY advertises it, otherwise LBA28.
- Bus-master DMA via a 32 KiB physically contiguous buffer and one PRDT
  entry; PIO fallback if DMA is unavailable or fails.
- ATAPI packet commands for CD-ROMs; READ(10) data transfers use bus-master
  DMA with a PIO fallback. READ CAPACITY is handled to obtain the 2048-byte
  sector count.

### 7.3 AHCI

`driver/block/ahci.c` is present and its scope is unchanged: PCI SATA
discovery, per-port command lists/FIS areas, 128 KiB DMA bounce buffers,
IDENTIFY and LBA48/LBA28 DMA read/write. AHCI is disabled at init when the CPU
has no TSC (486-class systems use IDE); otherwise its boot-time waits use the
TSC calibrated against the PIT. Runtime completion uses the port interrupt and
`poll` fallback when the IRQ is unusable. It is not part of the default
boot/test disk path and has no NCQ/MSI-X support.

### 7.4 Floppy

`driver/block/floppy.c` implements 3.5" 1.44 MB drives A/B (80 cylinders, 2
heads, 18 sectors/track), using DMA channel 2 and a 512-byte bounce slot below
16 MiB. It polls the FDC rather than requiring IRQ6, initializes the controller
on first use, and probes media lazily per drive. It registers `/dev/fd0` and
`/dev/fd1` even when a drive has no media. No other floppy formats are
supported.

### 7.5 Partitions and MBR

`driver/block/part_mbr.c` parses primary MBR entries and follows EBR chains
for extended partitions (`0x05`, `0x0F`, `0x85`). Partition metadata is a
dynamic linked list per disk; primary partitions keep numbers 1-4 and logical
partitions are numbered from 5 upward. One partition block device is
registered per disk and `scnd_id` selects any primary or logical partition on
that disk. Devfs exposes `/dev/hda1`..`/dev/hdaN` with multi-digit support
(e.g. `hdb10`). The extended container itself is exposed as its primary
number, while its logical partitions are exposed as 5, 6, ...; GPT, other
partition schemes and EBR chains outside the 128-link safety limit are not
supported. A QEMU test disk with a primary partition, an extended container
and logical partitions 5-7 was detected as `hdb1/hdb2/hdb5/hdb6/hdb7`;
`mount /dev/hdb5 /mnt` read and wrote the ext2 filesystem successfully.

### 7.6 Root filesystem discovery

`kernel/kernel.c` parses `root=` and `console=` from the boot command line.
Root selection is:

1. `root=UUID=...` or `root=LABEL=...`: probe every primary/logical
   partition device first, then non-partition devices with `scnd_id=0`, then
   raw IDE/AHCI disks in a second pass. This avoids treating a partitioned
   disk as a whole filesystem.
2. `root=/dev/...`: resolve the device name (including multi-digit logical
   names such as `/dev/hda5`) through devfs and try that device/partition.
3. Any failure falls back to the BCB `root_partition` (default 2, range
   1-255) on the first registered partition device that probes successfully.

Probe callbacks run in filesystem registration order: minix3, ext2, FAT,
ISO9660, bootvol. A successful probe returns a label/UUID where the driver
supports one, and the first matching filesystem is mounted at `/`. Userland
`mount` and the mount syscall pass `auto`/empty type to the same probe path,
so `mount /dev/hda1 /mnt` mounts the bootfs volume as `bootvol`.

### 7.7 Filesystems

| Driver | Access | Notes |
| --- | --- | --- |
| ext2 | read/write | Root filesystem; hard links, symlinks, chmod/chown/utime, truncate |
| minix3 | read/write | Hard links, symlinks, metadata operations |
| FAT12/16/32 | read/write | 8.3 + VFAT LFN, create/delete/rename, FSInfo, DOS timestamps, read-only attribute, chmod/utime; no exFAT |
| ISO9660 | read-only | Basic PVD, multi-block directories; no Joliet/Rock Ridge/multi-extent |
| bootvol (`bootfs`) | in-place write only | Exactly `bcb` and `kernel.img`; creation/deletion/mkdir/size changes denied |
| devfs | pseudo | Device nodes |
| procfs | pseudo | `/proc/version`, `uptime`, `meminfo`, `cpuinfo`, `loadavg`, `stat`, `tasks`, `mounts` |
| tmpfs | pseudo/read-write | In-memory files under `/tmp` |

The boot volume is a separate `bootfs` (MBR type `0xDA`) partition with a
superblock and fixed `bcb`/`kernel.img` extents. The kernel's `bootvol` driver
mounts it (probeable, no label/UUID) and permits in-place writes for
self-update; the hidden initramfs is not exposed as a file.

## 8. Video, console and input

- **VGA text** (`driver/char/vga.c`): 80x25, cursor and scrolling, `/dev/vga0`.
  It is the final fallback when no linear framebuffer is available.
- **VBE** (`driver/video/vbe.c`, `gfxcon.c`): stage 2 attempts VBE INT 10h
  linear modes first; it then tries a VBE/DISPI BIOS sequence. If both fail
  the screen stays in text mode. The kernel consumes a stage-2 framebuffer if
  present, otherwise probes DISPI itself, and finally keeps VGA text. The
  framebuffer console is `/dev/fb0` (char device 14) with Linux framebuffer
  ioctls and `mmap` support (`driver/video/fbdev.c`).
- **Console routing:** `printk` writes to the active display backend (VGA text
  or graphics console) and to serial, and mirrors output into the kernel log
  ring buffer. Once userspace claims the display (`tty_clear`), kernel display
  output stops and serial-only logging remains. `/dev/kmsg` (char 16) exposes
  the ring buffer.
- **TTY** (`driver/char/tty.c`): `/dev/tty0` (char 2), ANSI terminal on the
  active display backend; `serial_tty.c` provides `/dev/ttyS0` (char 17) with a
  line discipline and termios, polling input through the selected scheduler
  tick (LAPIC timer/HPET/PIT).
- **Serial** (`driver/char/serial.c`): up to four UARTs, PCI UARTs first,
  then legacy COM1-COM4; polled I/O at 115200 8N1 (no UART IRQ), MMIO UARTs
  are skipped. `/dev/serial0`..`/dev/serial3` are char devices 10-13;
  `serial0` is the kernel log output.
- **PS/2 keyboard** (`driver/char/kbd.c`): IRQ1, set-1 scancodes, modifiers,
  128-byte buffer, `/dev/kbd0` (char 3). Shift, Caps Lock and Ctrl+letter
  control mapping are supported; Alt and function-key translation are not.
- **PS/2 mouse** (`driver/char/mouse.c`): IRQ12, packet buffering,
  `/dev/mouse` (char 15).
- **Other char devices:** `/dev/rtc0` (4), `/dev/null` (5), `/dev/zero` (6),
  `/dev/random` and `/dev/urandom` (7/8), `/dev/pcspk` (9), `/dev/pit0` (1),
  `/dev/mouse` (15), `/dev/kmsg` (16). The RNG is an xorshift128-style pool
  seeded from RTC/PIT/kernel-layout jitter and interrupt timing; it is not a
  hardware entropy source. The PC speaker uses PIT channel 2 and auto-silences
  from the timer tick.

## 9. Networking

`net/` provides an interface registry, a packet pool, loopback (`lo`,
127.0.0.1/8) and a small protocol layer that answers ARP requests and ICMP
echo requests. `driver/net/rtl8139.c` supports the PCI RTL8139 (vendor/device
10EC:8139) with an 8 KiB RX ring, four 2 KiB TX buffers, the PCI interrupt
line (IRQ 11 under QEMU) and raw-frame processing. Ethernet frames that are
not consumed by ARP/ICMP are queued for
future userspace use. The old custom `SYS_NET_*` user ABI was removed; there is
no Linux socket ABI, TCP/UDP, DHCP or DNS yet. No NE2000/3c90x/e1000 drivers
are present.

## 10. ACPI and power

`driver/acpi/` finds the RSDP in the EBDA (`0x40E` segment) or BIOS ROM area
(0xE0000-0xFFFFF), validates it and parses the RSDT to locate FACP (FADT) and
APIC (MADT) tables. It does not parse the XSDT or DSDT. `acpi_shutdown()` writes
S5 to the FADT PM1a/PM1b control block (SLP_TYP is currently assumed 0 for the
tested ACPI implementations); if PM1 is unavailable it halts with a message.
The reboot syscall uses the keyboard-controller reset port, and the ACPI
reboot helper additionally offers a triple-fault fallback. There is no APM,
sleep state or battery/thermal support.

## 11. Hardware support matrix

| Subsystem | Present | Material gaps |
| --- | --- | --- |
| CPU | 486+ detection (CPUID or AC probe), x87/MMX/SSE/SSE2 state, TLS, GDT/TSS/IDT, runtime PAE/legacy paging selection | No 386 support, SMP or user threads |
| Interrupts | PIC, local APIC, I/O APIC, ACPI MADT, MSI programming, PCI INTx/PIRQ, ISA IRQ/DMA ownership | No full AML `_PRT`, MSI-X or multi-CPU dispatch |
| Timers | LAPIC timer / HPET timer 1 / PIT scheduler tick priority, PIT counter, RTC, HPET/TSC/PIT clocksource, interval timers | No POSIX timer devices; no SMP per-CPU tick distribution |
| Memory | E820->E801/88 boot chain, real buddy (DMA/lowmem/highmem zones), dynamic metadata, slab, vmalloc/ioremap, VMAs, COW/page fault, PAE highmem/kmap, 64-bit physical pages, DMA zone/bounce, mlock/mlockall | No swap; PAE limited to 64 GiB physical addresses; non-PAE CPUs limited to RAM below 4 GiB |
| Video | VGA text, stage-2 INT10 VBE, DISPI fallback, framebuffer console, `/dev/fb0` | No hardware-accelerated 2D/3D or multi-monitor |
| Input | PS/2 keyboard/mouse, serial tty | No USB HID, touchpad or serial mouse |
| Storage | IDE default (LBA48/LBA28, DMA/PIO), ATAPI CD (DMA, PIO fallback), AHCI unchanged, floppy A/B, MBR primary + extended/logical (scnd_id selectable), write-through cache | No SCSI, USB storage, GPT or other floppy formats |
| Filesystems | ext2, minix3, FAT12/16/32, ISO9660, bootfs, devfs, procfs, tmpfs | No exFAT, ext3 journal, Joliet/Rock Ridge, backup FSInfo, ISO multi-extent |
| Network | loopback, RTL8139, ARP/ICMP | No socket ABI, TCP/UDP, DHCP, DNS, other NICs |
| Sound | PC speaker | No SB16/AdLib/AC'97/PCM audio |
| Power | ACPI S5 shutdown, keyboard-controller reboot | No APM, sleep states, battery/thermal |
| Laptop/bus | PCI | No CardBus/PCMCIA or docking |

## 12. Explicit non-support and deferred work

Not implemented: USB storage/HID, SCSI, GPT, El Torito or floppy/CD install
boot, installer/rescue media, UEFI, SMP, physical addresses beyond the 64 GiB
PAE limit, physical RAM above 4 GiB on non-PAE CPUs, RLIMIT_MEMLOCK charging,
`arch_prctl`, socket ABI, TCP/UDP/DHCP/DNS, NE2000/3c90x/e1000, USB NICs,
audio beyond PC speaker, APM, and ACPI XSDT/DSDT evaluation. The ACPI S5
SLP_TYP value is assumed rather
than parsed from `_S5`. ATA/AHCI DMA and ATAPI DMA are implemented; the ATA
driver's PIO fallback remains available for controllers without bus-master
IDE.

## 13. Source map

| Area | Source |
| --- | --- |
| Boot loader and bootfs/BCB | `boot/stage1.S`, `boot/stage2.c`, `include/bootfs.h`, `include/boot_control_block.h` |
| CPU, GDT/TSS/IDT, TLS | `kernel/cpu.c`, `kernel/cpu_detect.c`, `kernel/tls.c`, `kernel/irq.c`, `kernel/pic.c`, `kernel/lapic.c`, `kernel/ioapic.c` |
| FPU | `kernel/fpu.c` |
| Timers/clocks | `kernel/timer.c`, `kernel/clock.c`, `driver/char/rtc.c` |
| Memory | `kernel/mem.c`, `mm/mminit.c`, `mm/buddy.c`, `mm/highmem.c`, `mm/memtest.c`, `mm/slab.c`, `mm/pagefault.c`, `mm/vma.c`, `mm/vmalloc.c`, `mm/dma.c`, `kernel/paging.c`, `kernel/boot.s` |
| Interrupt/resource/PCI/ACPI | `kernel/irq.c`, `kernel/resource.c`, `driver/pci/pci.c`, `driver/acpi/*.c` |
| Block layer | `driver/block/block.c`, `driver/block/cache.c`, `driver/block/part_mbr.c` |
| Storage controllers | `driver/block/ide.c`, `driver/block/ahci.c`, `driver/block/floppy.c` |
| Filesystems | `fs/vfs.c`, `fs/ext2/`, `fs/minix3/`, `fs/fat/`, `fs/iso9660/`, `fs/bootvol/`, `fs/devfs.c`, `fs/procfs.c`, `fs/tmpfs.c` |
| Video/console | `driver/char/vga.c`, `driver/video/`, `driver/char/tty.c`, `driver/char/serial*.c`, `lib/printk.c` |
| Input/other char | `driver/char/kbd.c`, `driver/char/mouse.c`, `driver/char/miscdev.c`, `driver/char/random.c`, `driver/char/pcspk.c`, `kernel/kmsg.c` |
| Network | `net/net.c`, `net/loopback.c`, `net/proto.c`, `driver/net/rtl8139.c` |
| Syscall ABI | `kernel/syscall.c`, `include/kernel/syscall.h`, `kernel/linux_abi.c`, `kernel/uaccess.c`; see `docs/syscalls.md` |
