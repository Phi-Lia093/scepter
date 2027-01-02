# `arch/ia32` — i386 architecture implementation

This directory owns all i386-specific code for Scepter: boot entry and BIOS
bootloader, GDT/TSS/IDT/entry/context stubs, FPU/TLS, PAE/non-PAE paging and
TLB helpers, PIC/LAPIC/IOAPIC/IRQ and timer/clock hardware, early memory/E820
and boot memory detection.

Boundary rules (see [docs/arch-ia32.md](../../docs/arch-ia32.md)):

* Generic code (`kernel/`, `mm/`, `fs/`, `net/`, `driver/`, `lib/`) must not
  contain inline x86 assembly, `.s` files, raw selectors/CR/MSR/port I/O, or
  `#include "asm/..."`/`"arch/ia32/..."` paths.
* Generic code uses public arch APIs under `arch/ia32/include/arch/*.h`
  (`machine.h`, `ldt.h`, ...); existing architecture headers (`cpu.h`,
  `paging.h`, `irq.h`, ...) are resolved through this directory's `include/`
  overlay, which the Makefile puts before the generic `include/`.
* Hardware mechanisms belong here; policy (scheduler classes, VFS, IPC,
  allocators, pagecache, waitqueues) stays in generic code.  P2 added
  `include/arch/atomic.h`, `include/arch/percpu.h` and `cpu/percpu.c` (CPU0
  static per-CPU data); P5+ adds per-CPU GS selection/IPI/SMP and AP startup.

Current layout (P1 mechanical split):

```text
boot/    start.s (higher-half entry/page tables), stage1/stage2 (BIOS),
         stage*.ld
cpu/     cpu.c (GDT/TSS/IDT init, kernel stack/TSS/I/O bitmap), cpu_detect.c,
         cpu_probe.s, tls.c, machine.c (halt/TSC/CR3/debugregs/reboot helpers)
entry/   isr.s (exceptions/IRQ/syscall stubs), context.s (switch/user entry),
         trap.c, stackframe.c, stackprot.c
fpu/     fpu.c, fpu_emu.c (x87/FXSR + software emulator)
irq/     irq.c, pic.c, lapic.c, ioapic.c
time/    timer.c (PIT/HPET/LAPIC timer + scheduler tick), clock.c
         (HPET/TSC/PIT clocksource, realtime)
mm/      paging.c (PAE/non-PAE, mmu_*), mem.c (E820/CMOS fallback),
         mminit.c (E820/direct map), highmem.c
include/ same-basename compatibility headers (cpu.h, paging.h, irq.h, ...),
         abi.h, mm/layout.h, mm/highmem.h, arch/machine.h, arch/ldt.h
linker.ld
```

`tools/check_arch_boundary.sh` enforces the boundary; `tools/test_p1.sh`
verifies the split (build, bootloader, image, boot, optional matrix).
Remaining P1 follow-ups (deferred to later Parts as planned): split
`mminit.c`/`timer.c`/`clock.c` into generic/arch pieces, move the MADT
CPU/IOAPIC parser from `driver/acpi`, embed `arch_thread_t`/opaque
`arch_mm_t` in generic structs, and move the rest of the boot/data formats.
See [docs/arch-ia32.md](../../docs/arch-ia32.md) and
[docs/smp-progress.md](../../docs/smp-progress.md).
