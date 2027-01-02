# `/arch/ia32` architecture split — design and migration plan

Status: **P1 mechanical split implemented** (see [smp-progress.md](smp-progress.md)); this document remains the design/remaining-migration plan.
Companion: [smp-preempt-audit.md](smp-preempt-audit.md).
Baseline: `92036be`.

## 1. Goal and constraints

The project currently has no `arch/` directory.  The README says the old
`arch/<arch>` layer was removed when the tree was consolidated on i386, and
x86-specific headers/code now live directly in `include/`, `kernel/`, `mm/`,
`drivers/`, `lib/` and `Makefile`.

Goal: give the kernel one explicit architecture implementation under
`arch/ia32`, with a stable boundary that generic code uses, *without*
changing bare-metal behaviour, the syscall ABI, the boot protocol, or the
486/PAE/APIC fallbacks.  This split should happen **before** SMP/preemption
work because per-CPU, atomic, barrier, entry, paging and TLB hooks all belong
on this boundary.

Non-goals:

* No second architecture implementation and no runtime function-table
  abstraction.  Compile-time `arch_*` APIs with one selected `ARCH` are
  enough; keep interfaces concrete and small.
* Do not redesign x86 features (PAE/non-PAE, SMEP/SMAP, NX, PIC fallback,
  HPET/PIT fallback, double-fault task gate) in this split.  Preserve them
  exactly; optimisation/cleanup comes later.
* Do not use this as an excuse for a big-bang rewrite.  Every step is a
  mechanical move or an interface extraction, tested on the existing UP
  matrix and with no behaviour change.
* No x86-64/x2APIC/uEFI/ACPI-AML redesign.  Bootloader stays BIOS-only for
  now (see §5 for moving it later).

Success criteria:

1. `ARCH=ia32` is the default and builds `boot/kernel.elf` + `scepter.img`
   that pass the full existing matrix (486/pentium3/max/isapc, initramfs and
   disk root, swap, network, userland tests).
2. Generic directories (`mm/`, `fs/`, `net/`, most of `kernel/`, drivers)
   contain no direct x86 instructions, no `arch/ia32/...` include paths and
   no hard-coded selectors/CR3/port I/O; they call `arch_*` APIs.
3. Arch-private code lives under `arch/ia32/`, selectable by `ARCH`; the
   build has no hidden dependency on a single linker script/header path.
4. The architecture headers are usable by the SMP/per-CPU plan in
   [smp-preempt-audit.md](smp-preempt-audit.md) (atomics, per-CPU, entry,
   GDT/TSS, TLB, timer, IPI).

## 2. What is architecture-specific today (inventory)

These are the files/symbols that make the ia32 boundary; everything else is
candidate generic code.

### Boot and layout

| Current location | Why arch-specific | Proposed destination |
| --- | --- | --- |
| `kernel/boot.s` (`_start`, boot page tables, `paging_use_pae`, higher-half entry) | x86 real/protected mode, PAE/non-PAE, CR0/CR3, fixed VMA | `arch/ia32/boot/start.S` |
| `kernel/linker.ld` (`OUTPUT_FORMAT`, `0xC0100000`, physical load) | ELF32/i386 layout, page alignment | `arch/ia32/linker.ld` |
| `boot/stage1.S`, `boot/stage1.ld`, `boot/stage2.S`, `boot/stage2.c`, `boot/stage2.ld` | 16-bit BIOS chain, E820/VBE, boots the i386 kernel | `arch/ia32/boot/` (can be moved in a separate late commit; adjust `BOOT_DIR`) |
| `include/bootinfo.h`, `include/boot_control_block.h`, `include/bootfs.h` (boot hand-off/disk BCB) | Boot protocol layouts consumed by x86 stage2 | keep `bootinfo.h` with arch boot (or a `boot/` common header); BCB/disk format may stay shared |
| `mm/mminit.c` (E820 sort/reserve, direct-map size, memory zones) | E820, `paging_use_pae`, direct map / highmem split | split: `arch/ia32/mm/mminit.c` (BIOS/E820/direct map/initial page table) + `mm/mminit.c` (allocator/init generic) |
| `include/mm/layout.h`, `include/paging.h`, `include/abi.h` layout constants | 3 GiB/1 GiB split, page size, direct map/fixmap/vmalloc addresses, PTE/swap format, user register frame | `arch/ia32/include/{arch,asm}/...`; eventually opaque `arch_mm_t` |

Current layout facts to preserve and fix first (see audit §3.9): 3 GiB/1 GiB
split, direct map `0xC0000000..0xF7FFFFFF`, vmalloc starts there, kmap/fixmap
actually at `KERNEL_FIXMAP_BASE=0xFFC00000`, while `mm_layout.fixmap_start`
is wrongly `0xFFFF0000` and vmalloc end `0xFFFEFFFF` overlap the kmap window.
The arch layout header and `mm_layout_init()` must become one source of truth
with compile-time `_Static_assert`s for non-overlap.

### CPU, GDT/TSS/IDT, entry, context, FPU, TLS

| Current location | Why arch-specific | Proposed destination |
| --- | --- | --- |
| `kernel/cpu.c` (`gdt[]`, `tss`, `tss_df`, `idt[]`, `gdt_init`, `tss_init`, `idt_init`, `cpu_init`, `set_kernel_stack`, `io_bitmap_load`, `kernel_pgdir_phys`) | GDT/TSS/IDT, selectors, CR3, ring-0 stack, I/O bitmap, double-fault task gate | split `arch/ia32/cpu/{gdt.c,tss.c,idt.c,cpu.c}` (or `arch/ia32/cpu/gdt_tss_idt.c`) |
| `include/gdt.h`, `include/cpu.h`, `include/msr.h`, `include/io.h` | segment/gate descriptors, CR/MSR, in/out, feature bits, `cli/sti/irq_save/hlt` | `arch/ia32/include/asm/{segments,msr,io,processor}.h`, `arch/ia32/include/arch/cpu.h` |
| `kernel/cpu_detect.c`, `kernel/cpu_probe.s` | CPUID, feature probing, 486 detection, exception fixup probe | `arch/ia32/cpu/` (per-CPU detection hook; move global `g_cpu_info` into per-CPU arch data) |
| `kernel/isr.s` (`isr0..31`, `irq0..15`, `isr128`, `isr_common`), `kernel/context.s` (`switch_to`, `enter_userspace`, `first_entry_trampoline`) | register/IRET/segment frames, CR3 switch, TSS assumptions | `arch/ia32/entry/{isr.S,context.S}` |
| `kernel/trap.c`, `kernel/stackframe.c`, `kernel/stackprot.c` | exception vectors/error codes/CR2, initial frame construction, stack canary | split: common trap/signal core generic; arch trap frame decode/fixup/stackframe in `arch/ia32/entry/` |
| `include/abi.h` (`registers_t`), `include/kernel/syscall.h` handlers | frame layout, syscall numbers/entry conventions, `int 0x80` | register frame → `arch/ia32/include/asm/regs.h`; syscall entry/table → `arch/ia32/syscall/`; syscall implementation can stay generic |
| `kernel/fpu.c`, `kernel/fpu_emu.c`, `include/kernel/fpu.h`, `include/kernel/fpu_emu.h` | x87/FXSR, CR0/CR4, global scratch, x87 instruction decoder/emulator | `arch/ia32/fpu/` (emulator may stay close to arch; expose generic `arch_fpu_*`) |
| `kernel/tls.c`, `include/kernel/tls.h` | GDT TLS slots 6–8, `set_thread_area` selectors | `arch/ia32/cpu/tls.c` + arch thread-area API |
| `kernel/panic.c` (partly) | `hlt`, register/stack capture | common panic framework in `kernel/`; arch `arch_halt`/stack dump |
| `kernel/syscall.c` inline asm: reboot port 0x64/outw/hlt (`3826-3837`) | port I/O, triple-fault/reboot policy | `arch/ia32/reboot.c` helpers; syscall code calls `arch_reboot` |
| `kernel/sched.c`: debug-register load (`994-1009`), TLS/FPU/TSS calls (`1048-1080`) | DR0-7, CR3, GDT TLS, TSS esp0, FPU | move to `arch/ia32/context.c` / `arch_thread` helpers |

### Paging, TLB, memory low-level

| Current location | Why arch-specific | Proposed destination |
| --- | --- | --- |
| `kernel/paging.c`, `include/paging.h`, `include/asm/ldt.h` | PAE/non-PAE page tables, PTE encode/decode, PSE split, PGE, NX/EFER, SMEP/SMAP, CR3/TLB | `arch/ia32/mm/paging.c`, `arch/ia32/include/arch/paging.h` |
| `include/abi.h::mmu_state_t` embedded in `mm_struct` | arch page-table root storage | opaque `arch_mm_t` in `arch/ia32/include/arch/mm_types.h`; generic `mm_struct` includes it by value or pointer |
| `mm/highmem.c`, `include/mm/highmem.h` | fixmap/kmap window, LIFO slots, highmem zeroing | `arch/ia32/mm/highmem.c` (or generic kmap with arch slot ops); per-CPU slots in SMP phase |
| `mm/dma.c`, `include/mm/dma.h` | ISA DMA bounce pool, `VIRT_TO_PHYS` physical addresses, DMA address | generic bounce-pool logic stays `mm/dma.c`; arch `arch_dma_addr`/`arch_dma_alloc` and low-memory constraints in `arch/ia32/mm/dma.c` |
| `mm/vmalloc.c` | virtual allocator uses arch `map_page`/shootdown | generic vmalloc over `arch_kernel_map`/`arch_kernel_unmap`; move only mapping helpers |
| `mm/pagefault.c` | CR2/error-code decode, PTE access, COW refcounts | generic fault policy/COW; arch `arch_fault_info`/PTE helpers; fix arch layout/ref issues first |
| `kernel/paging.c` guard/unmap/map helpers used by `sched.c` stack allocation | shared kernel page-table mutation | generic stack alloc should call `arch_stack_alloc`/`arch_kernel_unmap` with lock/shootdown hooks; remove raw `unmap_page` in `sched.c` |

### Interrupt controllers, timers, clocks, ACPI topology

| Current location | Why arch-specific | Proposed destination |
| --- | --- | --- |
| `kernel/irq.c`, `include/irq.h`, `kernel/pic.c`, `include/pic.h` | IDT IRQ vectors, PIC PIO, mode selection, EOI, IOAPIC routing | `arch/ia32/irq/{irq.c,pic.c,vectors.c}` |
| `kernel/lapic.c`, `include/lapic.h`, `kernel/ioapic.c`, `include/ioapic.h` | per-CPU LAPIC/IOAPIC MMIO, ICR/IPI, EOI, vector routing | `arch/ia32/irq/`; make state per-CPU; fix GSI-base/ISO handling |
| `kernel/timer.c` | PIT mode 2, LAPIC timer periodic/one-shot, HPET timer1, vector 0x70, tick scheduling | split: generic tick/timeout/scheduler tick core (`kernel/time.c` or `kernel/timer.c`), arch clockevent backends (`arch/ia32/time/{pit,hpet,lapic_timer}.c`) |
| `kernel/clock.c`, `include/timer.h`, `include/kernel/timex.h` (time pieces) | HPET/TSC/PIT clocksource, RTC/realtime boot offset, `rdtsc`/`cpuid` | generic timekeeping/clock syscalls + `arch/ia32/time/{clock,tsc,hpet}.c` |
| `driver/acpi/tables.c` MADT parsing (`219-330`), `acpi.c` RSDP discovery, ACPI SCI/PM | x86 firmware tables, MADT CPU/IOAPIC/ISO topology, IOAPIC GSI | `arch/ia32/acpi/madt.c` (persistent CPU/IOAPIC/ISO table), `arch/ia32/acpi/rsdp.c`; ACPI AML/power remains `driver/acpi` but is serialized/BSP-owned |
| ACPI PM/SCI routing (`acpi.c:566-568`, `irq.c:207-229`) | controller mode ordering bug | fix controller init before SCI registration; part of arch early IRQ setup |
| `driver/char/rtc.c`, `kernel/mem.c` CMOS fallback, early serial/VGA | platform PIO/MMIO, CMOS, legacy devices | remain drivers for now (BSP-owned); move early console/PIO primitives behind `arch/io.h` and `arch_console.h` |

### Things that stay generic

`kernel/sched.c` policy (CFS/RT), `process.c`, `signal.c`, `futex.c`,
`syscall.c` implementations (after arch helpers), `mm/{buddy,slab,vma,pagecache,
hugepage,swap}.c` logic, `fs/*`, `net/*`, `driver/*` device logic, `lib/*`
(string/printf/list), `kernel/{sysvipc,event,aio,io_uring,keyctl,inotify,
posix_mq,cgroup,pidns,userns,seccomp,bpf}.c`, namespaces, tests.  They may
temporarily include arch API headers (through the include path), but must not
contain x86 asm, selectors, port I/O, CR/MSR, direct page-table/PTE
manipulation or hardcoded physical layout.

> `kernel/sched.c`, `process.c`, `syscall.c` need targeted edits to call
> `arch_*` instead of direct CR3/TLS/FPU/debug/port/hlt; this is part of P1,
> not a requirement to move the whole scheduler/syscall implementation into
> arch.  The scheduler policy must remain arch-neutral.

## 3. Proposed directory tree

Start with this (names can be adjusted during migration; the boundary matters
more than the exact file split):

```text
arch/ia32/
  README.md                 # this document's short reference + invariants
  linker.ld                 # from kernel/linker.ld; arch-owned load layout
  include/
    arch/
      arch.h                # ARCH_IA32, init hook declarations, page size
      types.h               # arch_phys_t, pfn_t, PAE/non-PAE caps
      atomic.h              # arch atomic ops + memory barriers
      cpu.h                 # CPU detection/feature API, CR/MSR, cli/sti, halt,
                            #   per-CPU accessor, this_cpu(), cpu_id()
      context.h             # arch_thread / switch / first frame / user entry
      paging.h              # arch_mm_t, page-table/TLB API
      mm_types.h            # arch_mm_t (formerly mmu_state_t)
      irq.h                 # irq/vector/EOI/IPI/per-CPU interrupt state
      time.h                # clockevent/clocksource/tick API
      smp.h                 # CPU list, AP startup, IPI send/shootdown
      dma.h                 # DMA address/coherence
      console.h             # early console hooks
      fpu.h                 # x87/FXSR helpers
    asm/
      processor.h           # raw i386 inline helpers, CR/MSR/IDT/GDT types
      io.h                  # in/out, MMIO, I/O bitmaps
      segments.h            # selector constants (arch private)
      pageflags.h           # PTE/PTE bits (or in arch/paging.h)
      regs.h                # exception/syscall frame layout
      ldt.h                 # from include/asm/ldt.h
  boot/
    start.S                 # from kernel/boot.s (boot page tables + higher half)
    trampoline.S            # new: AP real-mode SIPI stub (later phase)
    boot_info.h             # from include/bootinfo.h if kept arch-local
    stage1.S/ld, stage2.S/c/ld   # moved from boot/ in a later mechanical commit
  cpu/
    cpu.c                   # cpu_init, per-CPU GDT/TSS/IDT, selectors
    gdt.c, tss.c, idt.c     # may start as one cpu.c split later
    cpu_detect.c, cpu_probe.S
    tls.c
    stackframe.c, stackprot.c
  entry/
    isr.S                   # exception/IRQ/syscall stubs (may split)
    context.S               # switch_to, enter_userspace, trampoline/first entry
    trap.c                  # exception decode/panic/user fault mapping
    reboot.c                # port/hlt reset helpers
  mm/
    paging.c                # PAE/non-PAE, PTEs, mmu_* + kernel map/unmap
    tlb.c                   # local/remote flush API (IPI in SMP phase)
    highmem.c, dma.c
    mminit.c                # E820/direct map/early memory init wrapper
  irq/
    irq.c, pic.c, lapic.c, ioapic.c
    vectors.c, ipi.c        # SMP phase
    smp.c                   # CPU table/AP bringup (SMP phase)
  time/
    timer.c, clock.c        # PIT/HPET/LAPIC clockevent + HPET/TSC clocksource
    pit.c, hpet.c, tsc.c    # optional split
  acpi/
    rsdp.c, madt.c          # early RSDP + CPU/IOAPIC/ISO topology
  fpu/
    fpu.c, fpu_emu.c
  syscall/
    syscall_table.c         # optional: i386 syscall-number dispatch wrapper
```

### Header layering rule

Two include levels, both under `arch/ia32/include/`:

* `asm/...` — raw i386 mechanisms (inline asm, descriptor/PTE encodings,
  selectors, low-level frame layout).  Generic code must **not** include
  `asm/...` directly; only `arch/` implementation headers and arch C files.
* `arch/...` — architecture API used by generic code (`arch_cpu_*`,
  `arch_mm_*`, `arch_irq_*`, `arch_smp_*`, `arch_time_*`).

During the mechanical migration, it is tempting to put **same-basename
headers** (`cpu.h`, `paging.h`, `irq.h`, `gdt.h`, `io.h`, `uaccess.h`,
`abi.h`, `bootinfo.h`, ...) in `arch/ia32/include/` and add it first in the
include search path.  That lets all ~36 existing `#include "cpu.h"`-style
inclusions resolve with zero call-site changes, which is the fastest safe
path to a buildable split.  Treat it as a **transitional overlay**, not the
final interface:

1. Move/copy the header to `arch/ia32/include/` (same basename), add
   `-I$(ARCH_DIR)/include` before `-I$(ROOT)/include`, and delete the old
   `include/` copy (no duplicate definitions).  Keep `#include "..."` uses
   working.
2. Introduce the canonical `arch/*.h` names and APIs for new work
   (atomics, per-CPU, entry, TLB).
3. Migrate generic includes to `<arch/...>` (or keep the stable arch header
   basenames once their contents are clean arch API, not raw internals);
   enforce with a boundary check that no `arch/ia32/...` path is included
   directly from `mm/ fs/ net/ kernel/` except via public `arch/` headers.
4. Do not leave both old and new copies at the end; `git mv` and fix
   includes rather than copying.

Similarly, `include/abi.h` currently mixes syscall-visible numbers (`AT_*`,
user stack constants) with arch register frames and `mmu_state_t`.  Move
`registers_t`/`mmu_state_t` into arch headers first (overlay works), then
split generic constants; `task_struct_t` gets an `arch_thread_t arch;` member
instead of raw `kernel_esp`, `esp/eip`, TLS/FPU/debug fields.  Do this as a
dedicated compile-tested P1c commit, not mixed with locking.

## 4. Architecture API surface (minimum for SMP/preempt work)

Names are illustrative; keep each interface small and implement directly in
`arch/ia32`.  No function pointer tables until a second arch exists.

```c
/* arch/types.h */
typedef uint32_t arch_phys_t;       /* PAE uses 64-bit physical; see below */
typedef uint32_t arch_pfn_t;
#define ARCH_PAGE_SHIFT 12
#define ARCH_PAGE_SIZE  (1u << ARCH_PAGE_SHIFT)
#define ARCH_NR_CPUS    8           /* later configurable */
#define ARCH_MAX_PHYS_PAE   64ULL << 30
#define ARCH_MAX_PHYS_NONPAE 4ULL << 30
```

Use `uint64_t` for physical addresses on PAE (as current code does); do not
assume `phys == virt - KERNEL_VMA` in generic code.

```c
/* arch/atomic.h / generic include/kernel/atomic.h */
arch_atomic_t, arch_atomic_read/set/add/sub/inc/dec/cmpxchg/xchg/fetch_add;
arch_smp_mb/rmb/wmb(); arch_barrier();
/* Implementations: xchg/lock add/lock cmpxchg on i486+; cmpxchg8b only
   needed for 64-bit counters — avoid atomic64 in first pass or require 586+. */

/* arch/cpu.h */
void arch_cpu_init_bsp(void);             /* early GDT/TSS/IDT/GS setup */
void arch_cpu_detect_this_cpu(void);      /* CPUID/features/CR enabling */
void arch_cpu_init_ap(uint32_t cpu);      /* per-CPU GDT/TSS/IDT/LAPIC/FPU */
uint32_t arch_cpu_id(void);
struct pcpu *arch_this_cpu(void);
uint32_t arch_cpu_count(void);
void arch_halt(void);
unsigned long arch_irq_save(void);
void arch_irq_restore(unsigned long);
void arch_irq_disable(void);              /* additive wrappers; never bare sti */
void arch_preempt_disable/enable(void);   /* may live in generic preempt.h */
void arch_reboot(int cmd); void arch_poweroff(void);

/* arch/context.h */
void arch_switch_mm(arch_mm_t *mm);
arch_mm_t *arch_kernel_mm(void);
void arch_switch_to(struct arch_thread *prev, struct arch_thread *next);
void arch_prepare_first_frame(task_t *, entry, user_sp);
void arch_enter_user(void) __attribute__((noreturn));
void arch_fpu_init_cpu(void); void arch_fpu_switch(prev, next);
void arch_set_tls(...); void arch_load_debugregs(...);
void arch_set_kernel_stack(uint32_t esp0); /* current CPU's TSS */

/* arch/paging.h */
arch_mm_t *arch_mm_alloc(void); void arch_mm_destroy(arch_mm_t *);
uint32_t arch_mm_root_phys(arch_mm_t *);
int arch_mm_map_user(arch_mm_t *, vaddr, phys, flags);
int arch_mm_unmap_user(...); int arch_mm_lookup(...);
int arch_kernel_map(vaddr, phys, flags); int arch_kernel_unmap(vaddr, len);
void arch_tlb_flush_page(vaddr); void arch_tlb_flush_range(a,b);
void arch_tlb_flush_all(void); void arch_tlb_shootdown_mm(arch_mm_t *);
void arch_tlb_shootdown_all(void);          /* IPI implementation in SMP phase */
void arch_pte_lock(arch_mm_t *); ...        /* or generic mm locks using arch hooks */
arch_phys_t arch_dma_addr(void *virt);

/* arch/irq.h */
void arch_irq_controller_init_early(void);  /* parse MADT, BSP LAPIC, PIC mask */
int arch_irq_register(int irq, handler_t);  /* controller/vector mapping + EOI */
void arch_irq_enable(int irq); void arch_irq_disable(int irq);
void arch_eoi(int irq_or_vector);           /* arch knows LAPIC vs PIC */
void arch_irq_enter(void); void arch_irq_exit(void); /* nesting/preempt hooks */
void arch_send_ipi(uint32_t cpu, uint32_t vector);
void arch_smp_stop_all(void);

/* arch/time.h */
uint64_t arch_clock_now_ns(void);
uint64_t arch_clock_boot_seconds(void);
void arch_timer_init_this_cpu(uint32_t hz);
void arch_timer_ack(void);                  /* EOI/clockevent ack */
int  arch_timekeeper_cpu(void);             /* designated tick owner */
void arch_busy_wait_ns(uint64_t ns);
uint32_t arch_tsc_hz(void); int arch_tsc_is_invariant(void);

/* arch/smp.h */
int arch_smp_init_topology(void);           /* MADT CPU/APIC list from ACPI */
int arch_smp_start_aps(unsigned max_cpus);
void arch_smp_ap_entry(uint32_t cpu);
int arch_cpu_online(uint32_t cpu);
```

Generic layers own policy: scheduler classes, timer wheel/sleep logic, IRQ
handler registration semantics, wait queues, memory allocator, VFS, etc.
Arch owns mechanisms: registers/segments, page-table format, controller
specifics, AP startup, clock hardware.

### ACPI/early boot considerations for the API

* `boot_info_t` currently has only E820/Boot/VBE/initramfs fields and stage2
  does not pass RSDP.  Two options for P1/P6: (a) keep RSDP scanning in the
  kernel (EBDA/BIOS ROM scan currently works on QEMU), or (b) add an RSDP
  pointer (and reserved AP trampoline low-memory page) to `boot_info_t`
  behind a version bump.  For SMP, reserve a low-memory trampoline page
  explicitly; stage2 currently claims low memory and no page is handed over.
  Prefer adding an `arch_boot_info_t` extension/versioned fields over
  guessing memory.
* ACPI/MADT discovery currently runs at `kernel/kernel.c:421` **after**
  timers/drivers.  Move early topology discovery (RSDP/MADT, CPU/APIC list,
  IOAPIC list/ISO entries) into `arch_ia32` early boot; `driver/acpi` AML/
  power remains where it is, with BSP ownership/locking.
* ACPI SCI registration must happen after the interrupt controller is
  selected; fix `acpi_init`/`interrupt_init` ordering and the GSI-base/ISO
  mapping while moving this code.

## 5. Build-system changes

Current facts (`Makefile`): `KERNEL_SOURCES` wildcard includes
`kernel/*.c kernel/*.s mm/*.c lib/*.c driver/*/*.c fs/* ... net/*`; CFLAGS
`-I$(ROOT)/include -I$(ROOT)/kernel`; linker script `kernel/linker.ld`; stage
1/stage 2 are separate `BOOT` targets with `-m16`; `gen_kallsyms.sh` works on
the linked ELF; `check_kernel_isa.sh` scans `.text`.

Proposed variables (minimal churn):

```make
ARCH ?= ia32
ARCH_DIR := $(ROOT)/arch/$(ARCH)

ARCH_KERNEL_SOURCES := $(wildcard $(ARCH_DIR)/kernel/*.c $(ARCH_DIR)/entry/*.c \
    $(ARCH_DIR)/cpu/*.c $(ARCH_DIR)/mm/*.c $(ARCH_DIR)/irq/*.c \
    $(ARCH_DIR)/time/*.c $(ARCH_DIR)/acpi/*.c $(ARCH_DIR)/fpu/*.c)
KERNEL_SOURCES := $(ARCH_KERNEL_SOURCES) $(wildcard mm/*.c lib/*.c ...)
KERNEL_CFLAGS  += -I$(ARCH_DIR)/include -DARCH_$(shell echo $(ARCH) | tr a-z A-Z)
KERNEL_ASFLAGS += -I$(ARCH_DIR)/include
KERNEL_LDFLAGS := ... -T $(ARCH_DIR)/linker.ld ...
BOOT_DIR ?= $(ARCH_DIR)/boot
STAGE1_BIN ... $(BOOT_DIR)/...
```

* Existing `$(BUILD)/kernel/obj/%.o: %.c` / `%.s` rules work for relative
  `arch/ia32/...` paths; `.d` dependency includes work unchanged; only remove
  moved files from their old wildcard locations.
* If the bootloader is moved under `arch/ia32/boot`, update `STAGE1_*`,
  `STAGE2_*`, linker scripts and `tools/` references.  This can be a separate
  mechanical commit after the kernel split; keeping `boot/` for one release is
  acceptable if `BOOT_DIR` is a variable.  For "all x86 under arch", move it
  eventually.
* `check_kernel_isa.sh` remains; add an arch-aware allowlist/path and a
  separate check for `-m16` trampoline objects (do not feed real-mode code to
  the same disassembly heuristic).  Add a static check that generic dirs do
  not contain `arch/ia32` includes or x86 asm (allowlist `asm/`/`arch/` only).
* `ARCH=ia32` is the only value now; unknown `ARCH` must fail with a clear
  message.  `-march=i386`, no FPU/SIMD flags remain in `ARCH_CFLAGS`, so
  `KERNEL_CFLAGS` = common hardening + arch-specific ISA.
* Kallsyms generation is symbol-driven and should need no change except the
  linker script/source list.  `boot/kernel.elf` remains the published path so
  image/run scripts stay unchanged.
* Adding `SMP`/`NR_CPUS`/`PREEMPT` variables belongs to the SMP plan; the
  arch split should not turn them on (defaults preserve UP/non-preemptible).
  `tools/run.sh` should later accept `SMP=<n>` (add `-smp "$SMP"`) and
  optional `QEMU_EXTRA_ARGS`; defaults stay exactly as today.

## 6. Mechanical migration order (each step buildable/testable)

Every step: `make kernel` + clean `scepter.img` + `tools/validate_image.sh` +
QEMU smoke/matrix; no SMP/preempt toggles yet.  Keep commits small, use
`git mv` (preserve history), and avoid changing behaviour in the same commit
as a move.

**S0 — Layout fixes and preparation.**
Fix `mm_layout`/fixmap overlap and add static assertions; fix the page-ref and
pagecache invalidation bugs in place (they are pre-existing correctness bugs
and are prerequisites to a trustworthy baseline).  Record baseline
`make kernel`, matrix, test counts, clean image hash.  No file moves.

**S1 — Skeleton and include overlay.**
Create `arch/ia32/{include/arch,include/asm,boot,cpu,entry,mm,irq,time,acpi,fpu,syscall}`.
Move `kernel/linker.ld` → `arch/ia32/linker.ld`; move arch headers into
`arch/ia32/include/` with same basenames as the compatibility overlay; add
`-I$(ARCH_DIR)/include` before `-I$(ROOT)/include`; update linker path;
remove the old header copies.  Build must be bit-behaviour equivalent.  (A
good first commit is linker.ld + include path + `ARCH` variable, no C files
moved yet.)

**S2 — Assembly/boot entry.**
Move `kernel/boot.s` → `arch/ia32/boot/start.S`, `kernel/context.s` →
`arch/ia32/entry/context.S`, `kernel/isr.s` → `arch/ia32/entry/isr.S`,
`kernel/cpu_probe.s` → `arch/ia32/cpu/cpu_probe.S`; update Makefile; keep
symbol names.  Gate: matrix + user mode + signals + syscalls pass.

**S3 — CPU/GDT/TSS/IDT/trap/FPU/TLS.**
Move `cpu.c`, `cpu_detect.c`, `trap.c`, `stackframe.c`, `stackprot.c`,
`tls.c`, `fpu.c`, `fpu_emu.c`; split `cpu.c` only when labels/interfaces are
ready.  Move `include/{gdt,cpu,irq,pic,lapic,ioapic,msr,io}.h` etc. into arch
include; generic includes still resolve via overlay.  Gate: 486/isapc/max,
TLS, FPU emulation, exceptions/DF/NMI/SMEP/SMAP tests pass.

**S4 — Paging/highmem/mm init.**
Move `paging.c` and `highmem.c`; split `mminit.c` E820/direct map into
`arch/ia32/mm/mminit.c`, leave buddy/slab/pagecache/vmalloc generic.  Move
`mmu_state_t`/`registers_t` out of `include/abi.h` into arch headers (initial
same-name overlay for `abi.h` is fine), and add opaque `arch_mm_t`/`arch_thread_t`
in a follow-up commit.  Gate: mm tests, 8 GiB PAE mmtest, swap, fork/exec.

**S5 — IRQ/timer/clock/ACPI topology.**
Move `irq.c`, `pic.c`, `lapic.c`, `ioapic.c`; split timer hardware backends
from generic tick/timer core; move HPET/TSC clocksource helpers; move MADT
CPU/IOAPIC parsing into arch; fix ACPI SCI/IOAPIC GSI-base/ISO issues found in
the audit as separate bugfix commits with tests.  Move early IRQ init ordering
only when the API exists.  Gate: matrix (LAPIC/HPET/PIT, 486/PIC), sleep/timer
tests, network/block/input interrupts, ACPI poweroff.

**S6 — Generic call-site cleanup.**
Replace remaining direct x86 assumptions in generic files: `sched.c`
debug/TLS/FPU/TSS/CR3 calls → `arch_*`; `process.c` CR3 writes →
`arch_switch_mm`; `syscall.c` reboot ports/hlt → `arch_*`; `mm/*`
`PHYS_TO_VIRT`/`VIRT_TO_PHYS`/layout constants → arch helpers; `sched.c`
stack guard → `arch_stack_*`; `panic.c` halt/stack → arch.  Move
`include/abi.h` generic constants appropriately.  Gate: grep boundary report,
full matrix.

**S7 — Bootloader/`boot/` move (optional order).**
Move `boot/stage1.*`, `stage2.*`, linker scripts into `arch/ia32/boot/`;
update `BOOT_DIR`/Makefile/tools.  This can be done at S1-S2 or last; it is
mechanical and independent of kernel behavior.  Gate: full image build,
stage1/stage2 force options, matrix validation.

**S8 — Final boundary enforcement/documentation.**
No duplicate arch headers in `include/`; no generic file includes
`arch/ia32/...` directly; no x86 inline asm outside `arch/ia32/`
(except documented generic helpers? ideally none); `ARCH` variable works;
`check_kernel_isa.sh` plus boundary check wired into `make kernel`; update
README/docs that still say the arch layer is gone.  Gate: all tests and
static checks.

### Do not mix into P1

* Do not enable SMP/preemption/APs, per-CPU `current` macro, spinlocks or
  TLB shootdown in the mechanical split; those are P2+ (see audit plan).
  Only reserve/include the hook points (`arch_*`, `struct pcpu`) so they are
  not blocked.  Exception: the layout/page-ref/pagecache bug fixes should be
  separate commits before or alongside S0.
* Do not rename symbols/headers gratuitously; use compatibility overlays and
  git mv, test after each group.
* Do not move drivers en masse.  Platform drivers can stay in `driver/` and
  consume arch I/O/DMA APIs; moving them is a later, independent cleanup.

## 7. Verification for the arch split

* Same full matrix as baseline; `make kernel` / `make image` / validate;
  `ARCH=ia32` explicit and default; unknown ARCH fails.
* `nm`/kallsyms symbol parity sanity; no missing object from wildcard/source
  move; linker map inspect.
* Boundary audit script: list x86 asm/port/CR/selector/`PHYS_TO_VIRT`/layout
  hits outside `arch/ia32`; require review/allowlist; generic code only uses
  `arch/*`/`asm/*` include paths.
* QEMU matrix: 486/PIC/non-PAE, pentium3/max/PAE/SMEP/SMAP, isapc, boot both
  initramfs and disk root, swap, network, block, userland tests, poweroff.
* Check `tools/check_kernel_isa.sh` still blocks x87/SIMD; adapt for trampoline
  object later.
* Only after this split is green, begin P2 primitives and P3 lock coverage;
  use the API surface in §4 instead of adding architecture dependencies to
  generic code.

## 8. Open decisions / recommendations

1. **Header style:** use same-basename overlay for the mechanical split, then
   migrate to `<arch/...>`/`<asm/...>`; do not maintain both copies long-term.
   Enforce `asm/*` only in arch implementation.
2. **Task/mm arch state:** move to embedded `arch_thread_t`/`arch_mm_t` in
   P1c, but keep it simple (no opaque allocation) so scheduler/process edits
   stay manageable.  Do not mix with per-CPU `current` (P5).
3. **Bootloader:** move `boot/` under `arch/ia32/boot/` either early or last;
   keeping `BOOT_DIR` configurable is the low-risk path.  The boot protocol is
   x86-specific and should not masquerade as generic forever.
4. **ACPI:** keep generic AML/power in `driver/acpi`; move RSDP/MADT/APIC
   topology discovery to `arch/ia32/acpi` early.  Do not let APs execute AML/EC
   until serialized.
5. **SMP/preempt flags:** the arch split defaults remain the current UP,
   non-preemptible build.  Add `ARCH ?= ia32`; SMP/NR_CPUS/PREEMPT variables
   come from the audit plan after P2/P3.
6. **Legacy 486 support:** preserve it throughout the split (non-PAE/PIC/PIT/
   HPET fallback).  If it is later dropped, do so as a deliberate, documented
   product decision, not as a side effect of arch cleanup.

The split is mechanical and low-risk only if done in small steps with the
full matrix green at each gate.  Its payoff is a clean place for the
spinlocks, per-CPU data, entry stubs, AP trampoline, TLB shootdown and timer
backends described in [smp-preempt-audit.md](smp-preempt-audit.md).
