# Scepter driver, CPU, memory and fallback reference

This document describes the hardware drivers, CPU/architecture support, memory
management, storage stack and their fallback chains as implemented in this
tree. Driver behavior was checked against the source rather than only the
comments. `driver/interface.txt` is a historical overview from an earlier
revision (it still describes older AHCI/PIO defaults and removed network
syscalls); use this document for the current behavior.  Planned UAPI parity work is in
[driver-plan.md](driver-plan.md), with [procfs-plan.md](procfs-plan.md) and
[sysfs-plan.md](sysfs-plan.md) for the Linux procfs/sysfs interfaces.

## 1. Boot and initialization order

The boot path is:

1. `arch/ia32/boot/stage1.S` loads stage 2 from the boot volume's MBR partition.
2. `arch/ia32/boot/stage2.c` reads the MBR, finds the `bootfs` partition (type `0xDA`),
   validates the bootfs superblock, BCB v2, `kernel.img` size/CRC and the ELF,
   and optionally loads the initramfs from the `initrd.img` extent. A failure is fatal and prints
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
- **ACPI** (`driver/acpi/*.c`): RSDP search (EBDA then BIOS ROM, rev 0 and
  rev 2), RSDT/XSDT table validation and lookup, full FADT parsing, MADT
  interrupt/CPU enumeration and a DSDT/SSDT AML namespace evaluator. Sleep
  states, power/sleep buttons, GPE/EC handling, batteries, AC adapters,
  thermal zones, fans and an ACPI-backed APM device are described in
  [acpi.md](acpi.md).
- **ISA resources** (`kernel/resource.c`): ownership tables for the 16 legacy
  IRQ lines and 8 ISA DMA channels. IRQ registration claims its line; DMA
  channels 0 and 4 are reserved for refresh/cascade. The floppy driver uses
  channel 2 directly. PCI BAR claims and conflicts are tracked in `pci.c`.

### 2.2 Interrupt dispatcher

`arch/ia32/irq/irq.c` provides a unified IRQ API used by both the APIC and PIC modes.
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
| CPU support | CPUID (`EFLAGS.ID` probe) and feature bits; see [cpu.md](cpu.md) | 486 AC-flag probe if CPUID is absent | 386-class CPU is rejected and boot halts |
| x87/MMX/SSE state | FXSAVE/FXRSTOR when FXSR is available (also saves XMM/MXCSR) | FNSAVE/FRSTOR on 486-class FPU | No FPU: CR0.EM + Linux-0.11-derived x87 emulation |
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
| Network | RTL8139 PCI Ethernet, loopback, IPv4/IPv6, NDP/SLAAC/DHCPv6, TCP with advanced recovery/timing, AF_PACKET rings/BPF/fanout, rtnetlink get/set, named AF_UNIX | Loopback is always present; DHCPv4/DHCPv6/RS start automatically | no additional NIC drivers; IPv6 forwarding/DAD/IA_PD, full Linux TCP/RACK/CC framework and non-route netlink remain out of scope |
| ACPI shutdown | FADT PM1a/PM1b S5 write | Halts if PM1 is unavailable | manual power-off |
| Console output | Active display (graphics console or VGA text) plus serial | Serial-only once userspace `tty_clear` claims VGA | - |

## 4. CPU and architecture support

CPU detection, the feature inventory, x87/FPU state, GDT/TSS/IDT/TLS policy,
exception and privilege behavior, control-register/cache policy, PAE/NX/PSE/PGE
status, x87 emulation, interrupt/timer selection, and build/ISA policy are
documented in [cpu.md](cpu.md).

## 5. Interrupts, timers and clocks

PIT, scheduler tick sources (LAPIC timer > HPET timer 1 > PIT), HPET, TSC
constancy, timekeeping/RTC, `clock_getres`, and the timer audit are documented
in [timer.md](timer.md). Interrupt controller setup (PIC/APIC/IO-APIC) and the
IRQ dispatch table are described below in this document.

## 6. Memory management

Physical memory, the runtime `mm_layout` address plan, the buddy/slab/vmalloc
allocators, highmem, DMA bounce pools, the block-device cache sizing and the
swap subsystem (`swapon`/`swapoff`, partition and file swap) are documented
in [mem.md](mem.md), including the gzip-cpio **initramfs** initial root and its chroot to the disk root (see [mem.md section 6](mem.md#6-initramfs-initial-root)).


## 7. Storage stack

See [storage.md](storage.md) for the detailed storage chapter: device numbering,
IDE/AHCI/floppy drivers, MBR/EBR and GPT partition tables, media detection and
reprobe, root filesystem discovery and the filesystem list.

## 8. Video, console and input

See [video.md](video.md) for the detailed VGA/VBE graphics, framebuffer, TTY/
termios, serial and input device chapter.

## 9. Networking

See [net.md](net.md) for the networking chapter (interfaces, packet path,
ARP/IPv4/ICMP/UDP/TCP, DHCP/DNS, Linux socket ABI and current gaps).

## 10. ACPI and power

The detailed chapter is [acpi.md](acpi.md). In short, `driver/acpi/` finds
the RSDP in the EBDA or BIOS ROM area (ACPI 1.0 rev 0 and ACPI 2.0+ rev 2),
validates RSDT/XSDT-referenced tables, parses the full FADT and the MADT, and
evaluates the DSDT/SSDT AML namespace for sleep types, thermal zones,
batteries, AC adapters and fans. `/proc/acpi` lists tables and power devices;
`/proc/acpi_sleep` enters S1/S5; the power button triggers a clean S5
shutdown; `/dev/apm_bios` is an APM 1.2 compatibility device. S3/S4 resume,
APM BIOS INT 15h calls and ACPI tables above 4 GiB are not supported.

## 11. Hardware support matrix

| Subsystem | Present | Material gaps |
| --- | --- | --- |
| CPU | 486+ detection (CPUID or AC probe), full basic/extended feature reporting, x87/MMX/SSE/SSE2 state and software x87 emulation, 3-slot TLS, GDT/TSS/IDT with #DF task gate, runtime PAE/legacy paging, NX/PSE/PGE, CR0.WP and SMEP/SMAP; see [cpu.md](cpu.md) | No 386 support, SMP, AVX/XSAVE support or MTRR write-combining; shared-VM user threads exist but no kernel threads; #AC remains detection-only |
| Interrupts | PIC, local APIC, I/O APIC, ACPI MADT (incl. x2APIC entries), MSI programming, PCI INTx/PIRQ, ISA IRQ/DMA ownership | No full AML `_PRT`, MSI-X or multi-CPU dispatch |
| Timers | LAPIC timer (vector 0x70) / HPET timer 1 / PIT scheduler tick priority, PIT mode-2 latchable counter, RTC, HPET/TSC/PIT clocksource, clock_getres, interval timers; see [timer.md](timer.md) | No tickless idle or SMP per-CPU tick distribution |
| Memory | E820->E801/88 boot chain, real buddy (DMA/lowmem/highmem zones), dynamic metadata, slab, vmalloc/ioremap with runtime layout, VMAs, COW/page fault, PAE highmem/kmap, 64-bit physical pages, DMA zone/bounce, unified file page cache, MAP_SHARED coherence/writeback, mlock/mlockall with RLIMIT_MEMLOCK accounting, MADV_REMOVE/fallocate hole punch, transparent contiguous hugepage backing via MADV_HUGEPAGE, RAM-sized block cache, swapon/swapoff (partition/file swap); see [mem.md](mem.md) | No reclaim shrinkers; PAE limited to 64 GiB physical addresses; non-PAE CPUs limited to RAM below 4 GiB; NUMA/SMP memory policy intentionally absent |
| Video | VGA text, stage-2 INT10 VBE, DISPI fallback, framebuffer console, `/dev/fb0` | No hardware-accelerated 2D/3D or multi-monitor |
| Input | PS/2 keyboard/mouse, serial tty | No USB HID, touchpad or serial mouse |
| Storage | IDE default (LBA48/LBA28, DMA/PIO), ATAPI CD (DMA, PIO fallback), AHCI unchanged, floppy A/B with media format detection (1.44M/1.2M/720K/360K/320K/180K/160K/2.88M), MBR primary + extended/logical with EBR loopback/bounds safety, GPT (protective MBR, header/entry CRC), media update reprobe ioctl, write-through cache; see [storage.md](storage.md) | No SCSI, USB storage, floppy/CD install boot |
| Filesystems | ext2, minix3, FAT12/16/32, ISO9660, bootfs, devfs, procfs, tmpfs, cgroupfs | No exFAT, ext3 journal, Joliet/Rock Ridge, backup FSInfo, ISO multi-extent |
| Network | loopback/RTL8139, IPv4/IPv6, ARP/NDP/SLAAC/DHCPv4/DHCPv6, ICMP/UDP/TCP, Linux socket ABI, AF_PACKET/BPF/fanout, NETLINK_ROUTE, HTTPS | No additional NIC drivers; IPv6 forwarding/DAD/IA_PD and full Linux TCP/CC/netlink write surface remain out of scope |
| Sound | PC speaker | No SB16/AdLib/AC'97/PCM audio |
| Power | ACPI S1/S5 via evaluated `_Sx`, FADT reset register reboot, power/sleep button, GPE/EC events, batteries (`_BIF`/`_BIX`/`_BST`), AC (`_PSR`), thermal zones (`_TMP`/`_CRT`/`_PSV`/`_HOT`), fans (`_FAN`/`_FST`), `/proc/acpi`, `/proc/acpi_sleep`, ACPI-backed `/dev/apm_bios`; see [acpi.md](acpi.md) | No S3/S4 resume or hibernate; APM is an ACPI compatibility layer, not a BIOS INT 15h driver; no third-party power daemon policy |
| Laptop/bus | PCI, ACPI battery/AC/thermal/fan devices, Embedded Controller region transport | No CardBus/PCMCIA or docking; EC/GPE paths not exercisable under QEMU (no EC) |

## 12. Explicit non-support and deferred work

Not implemented: USB storage/HID, SCSI, other floppy densities, El Torito or floppy/CD install
boot, installer/rescue media, UEFI, SMP, physical addresses beyond the 64 GiB
PAE limit, physical RAM above 4 GiB on non-PAE CPUs,
`arch_prctl`, io_uring, memfd, seccomp/BPF, NE2000/3c90x/e1000, USB NICs,
audio beyond PC speaker, APM BIOS INT 15h calls, ACPI S3/S4 suspend/resume
(no real-mode wake trampoline), ACPI tables above the 4 GiB 32-bit ioremap
limit, and the full AML language (IndexField/BankField and conditional
top-level definitions are skipped). ATA/AHCI DMA and ATAPI DMA are
implemented; the ATA driver's PIO fallback remains available for controllers
without bus-master IDE.

## 13. Source map

| Area | Source |
| --- | --- |
| Boot loader and bootfs/BCB | `arch/ia32/boot/stage1.S`, `arch/ia32/boot/stage2.c`, `include/bootfs.h`, `include/boot_control_block.h` |
| CPU, GDT/TSS/IDT, TLS, x87 emulation | `arch/ia32/cpu/cpu.c`, `arch/ia32/cpu/cpu_detect.c`, `arch/ia32/cpu/cpu_probe.s`, `arch/ia32/fpu/fpu_emu.c`, `arch/ia32/fpu/fpu.c`, `arch/ia32/cpu/tls.c`, `arch/ia32/irq/irq.c`, `arch/ia32/irq/pic.c`, `arch/ia32/irq/lapic.c`, `arch/ia32/irq/ioapic.c` |
| FPU | `arch/ia32/fpu/fpu.c` |
| Timers/clocks | `arch/ia32/time/timer.c`, `arch/ia32/time/clock.c`, `driver/char/rtc.c` |
| Memory | `arch/ia32/mm/mem.c`, `arch/ia32/mm/mminit.c`, `mm/buddy.c`, `arch/ia32/mm/highmem.c`, `mm/memtest.c`, `mm/slab.c`, `mm/pagefault.c`, `mm/vma.c`, `mm/vmalloc.c`, `mm/dma.c`, `arch/ia32/mm/paging.c`, `arch/ia32/boot/start.s` |
| Interrupt/resource/PCI/ACPI | `arch/ia32/irq/irq.c`, `kernel/resource.c`, `driver/pci/pci.c`, `driver/acpi/*.c` |
| Block layer | `driver/block/block.c`, `driver/block/cache.c`, `driver/block/part_mbr.c` |
| Storage controllers | `driver/block/ide.c`, `driver/block/ahci.c`, `driver/block/floppy.c`, `driver/block/part_mbr.c`, `driver/block/part_gpt.c` |
| Filesystems | `fs/vfs.c`, `fs/ext2/`, `fs/minix3/`, `fs/fat/`, `fs/iso9660/`, `fs/bootvol/`, `fs/devfs.c`, `fs/procfs.c`, `fs/tmpfs.c` |
| Video/console | `driver/char/vga.c`, `driver/video/`, `driver/char/tty.c`, `driver/char/serial*.c`, `lib/printk.c` |
| Input/other char | `driver/char/kbd.c`, `driver/char/mouse.c`, `driver/char/miscdev.c`, `driver/char/random.c`, `driver/char/pcspk.c`, `kernel/kmsg.c` |
| Network | `net/net.c`, `net/loopback.c`, `net/proto.c`, `driver/net/rtl8139.c` |
| Syscall ABI | `kernel/syscall.c`, `include/kernel/syscall.h`, `kernel/uaccess.c`; see `docs/syscalls.md` and `docs/linux-cap.md` |
