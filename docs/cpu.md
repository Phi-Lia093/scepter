# CPU Support

This is the CPU chapter moved out of [drivers.md](drivers.md). It covers CPU
detection and feature reporting, x87 state and software emulation, GDT/TSS/IDT/
TLS policy, exception and privilege behavior, control-register/cache policy,
PAE/NX/PSE/PGE, and the build's instruction-set policy.

Last updated: 2026-12-29.

## 1. Detection and feature reporting

`arch/ia32/cpu/cpu_detect.c` accepts 486-and-later CPUs and rejects 386-class CPUs:

- CPUID-capable CPUs use leaf 0 (vendor and maximum basic leaf), leaf 1
  (family/model/stepping and feature bits), optional leaf 7 (AVX2) and leaf
  0xD (XSAVE state bits), then the extended leaves `0x80000000`/`0x80000001`.
- A CPUID-less 486 is recognized by the writable `EFLAGS.AC` probe. `INVLPG`
  is assumed for 486+, and `CR4` is touched only on family >= 5.
- Invalid CPUID leaf data (`max_leaf < 1` or an out-of-range family) falls back
  to the AC probe instead of trusting the garbage leaf. Non-standard vendor
  strings (Cyrix/Centaur/Transmeta/Geode) are logged and use the same
  conservative fallback.

The feature inventory now covers:

| Group | Detected features |
| --- | --- |
| Basic | FPU, PSE, TSC, MSR, PAE, APIC, SEP, MTRR, PGE, CMOV, CLFLUSH, MMX, FXSR, SSE, SSE2, MONITOR/MWAIT |
| SSE/state | SSE3, SSSE3, SSE4.1, SSE4.2, POPCNT, XSAVE, OSXSAVE, AVX, AVX2, CMPXCHG16B |
| Extended | LAHF/SAHF, SYSCALL/SYSRET, NX, long mode |

The maximum basic/extended leaves and the raw leaf 1/7/0xD words are stored in
`g_cpu_info`. AVX/AVX2 and the SSE4 group are **detection-only**: the kernel
does not enable CR4.OSXSAVE, does not manage XSAVE/YMM state, and does not
expose AVX to userland. SSE3/SSSE3/SSE4 instructions can execute on CPUs with
the existing XMM state path, but the kernel does not report them.

`AT_HWCAP` is emitted as 0 in the auxiliary vector, so the kernel supplies no
feature mask; userland that needs newer features must probe CPUID itself.

### 1.1 x87 presence probe

On a CPUID-capable system the CPUID FPU bit is corroborated by an actual
fault-safe FNINIT/FNSTSW probe. CR0.EM remains the hard gate on the
CPUID-less path. The probe runs in `arch/ia32/cpu/cpu_probe.s` with a real assembly
resume label; a `#NM`/`#UD` during the probe is converted by `arch/ia32/entry/trap.c`
into a jump to that label. The resume label is needed because Clang folded a
C label-as-value expression to address 1 under optimization.

CR0.EM, CR0.NE, and CR0.ET are recorded and logged. CR0.CD and CR0.NW are
cleared so caches remain enabled. CR0.NE/ET are otherwise left as firmware
set them. The boot option `fpu=emu` forces the software-emulation path even
when hardware x87 was detected; it exists for testing and for unusual systems.

## 2. FPU/x87 state and software emulation

Hardware state handling in `arch/ia32/fpu/fpu.c` is eager and unchanged in principle:

- With FXSR: CR4.OSFXSR is enabled, plus CR4.OSXMMEXCPT when SSE is present;
  FXSAVE/FXRSTOR preserve x87, MMX, XMM0-7 and MXCSR in a 512-byte image.
- Without FXSR: FNSAVE/FRSTOR preserve x87/MMX. New tasks receive an
  FNINIT-derived template with MXCSR set to `0x1F80`.
- On no-FPU machines, or under `fpu=emu`, CR0.EM stays set and user x87
  instructions raise `#NM`.

The no-FPU path is implemented by porting the Linux 0.11 `kernel/math`
emulator (Linus Torvalds, 1991): `math_emulate.c`, `add.c`, `mul.c`, `div.c`,
`compare.c`, `convert.c`, `get_put.c` and `ea.c`. Scepter's version
([arch/ia32/fpu/fpu_emu.c](../arch/ia32/fpu/fpu_emu.c)):

- stores the 108-byte emulation state in `task->fpu_state`;
- handles x87 loads/stores, integer/BCD conversion, add/sub/mul/div,
  comparisons, `fninit`/`fnstsw`/control-word operations and the original
  register forms;
- accesses user memory through the process page tables, faulting in pages and
  breaking COW mappings as needed;
- returns SIGILL/SIGFPE/SIGSEGV through the normal exception/signal path.

The original 0.11 limitations remain: transcendentals such as FSQRT/FSIN/FPTAN
and other unimplemented x87 opcodes are rejected with SIGILL/SIGFPE rather
than computed. The emulator is integer-only kernel code and is included in the
build-time instruction-set check.

## 3. GDT, TSS, IDT, TLS and privilege behavior

The GDT now has 10 entries:

| Entry | Selector | Use |
| ---: | ---: | --- |
| 0 | `0x00` | null |
| 1 | `0x08` | kernel code, flat 4 GiB |
| 2 | `0x10` | kernel data, flat 4 GiB |
| 3 | `0x18` | user code, flat 4 GiB |
| 4 | `0x20` | user data, flat 4 GiB |
| 5 | `0x28` | main 32-bit TSS |
| 6-8 | `0x30`, `0x38`, `0x40` | TLS slots 0-2 |
| 9 | `0x48` | double-fault TSS (task gate) |

The main TSS sets `ss0`/`esp0`, is loaded with `LTR`, and its GDT descriptor is
verified to have been marked busy by the CPU. Rings 1/2 are unused. The TSS
`iomap_base` is set to `sizeof(tss)` (above the TSS limit), so no I/O bitmap is
present: with user IOPL=0, CPL3 port I/O raises `#GP`. There is no `iopl`
syscall; the focused `iotest` confirmed `inb` is denied (child killed by
SIGSEGV).

Vector 8 is a **task gate** selecting the dedicated double-fault TSS and its
8 KiB stack, so a kernel-stack overflow has a separate stack. The handler
prints `*** DOUBLE FAULT (#DF) — dedicated stack active ***` and halts.
`dftest` (software `int $8`) verified this path.

The IDT has 256 entries. `#GP`/`#SS` use error-code stubs; `#PF` has the page
fault path. NMI logs and returns (`cputest` exercises the handler via
software `int $2`); `#MC` logs and panics. `#AC` has a user SIGBUS mapping but
CR0.AM is not enabled and user EFLAGS.AC is not set, so alignment checking is
detection-only. The kernel exception-fixup window is used only by the x87
presence probe.

The user x87 exceptions are emulated only when `!CPU_FEAT_FPU`. The emulator
runs with the process CR3 active and delivers failures through the normal
user-exception path.

### 3.1 TLS

Linux-compatible three-slot TLS is implemented on GDT entries 6-8.
`set_thread_area(-1)` allocates the first free slot for the task and returns
the GDT entry number; an explicit entry must be 6, 7 or 8. `get_thread_area`
validates that the slot is in use. Limits are user supplied up to `0xFFFFF`,
with `limit_in_pages`/`seg_32bit` mapped to GDT granularity. The scheduler
restores all three descriptors on a task switch; fork copies them and exec
clears them. There is no LDT and no `modify_ldt`; musl uses one of the three
slots.

## 4. Control registers, paging and cache policy

- CR0.PG, CR4.PAE and **CR0.WP** are set during boot. CR0.WP makes supervisor
  writes to read-only pages fault, so kernel code can no longer patch a RO
  kernel alias by accident (the `wptest` boot probe verified the fault on 486
  and `max`). CR0.CD/NW are cleared. CR0.NE/ET are observed but not changed.
  CR0.MP is set when an x87 is present.
- CR4.PSE and CR4.PGE are enabled when detected on Pentium-and-later CPUs.
  The direct map from 16 MiB up to the direct-map limit uses 2 MiB PAE pages
  or 4 MiB non-PAE pages; the first 16 MiB and the tail remain 4 KiB. Kernel
  mappings carry the global bit. A kernel-stack guard page in a huge direct-map
  page splits that page into 4 KiB PTEs on demand.
- CR4.OSXSAVE and XSAVE/AVX state management are **not** enabled. AVX/AVX2 are
  detected only.
- NX is enabled when PAE and CPUID.80000001:EDX.NX are available: EFER.NXE is
  set and PTE bit 63 is used for non-executable user VMAs. ELF, `mmap`, stack
  mappings, COW and `mprotect` maintain the NX bit. Non-PAE systems fall back
  to no NX.
- Cache helpers `cpu_wbinvd()` and `cpu_cache_flush_range()` use CLFLUSH when
  advertised and WBINVD otherwise. x86 DMA is cache-coherent, so the current
  kernel has no mandatory explicit cache-flush call site; the helpers are for
  documented future DMA/mode-switch use. MTRR write-combining (for example for
  framebuffers) is not programmed.
- **CR4.SMEP / CR4.SMAP** are enabled when CPUID leaf 7 EBX advertises them
  (bits 7 and 20) and CR4 exists. With SMEP, CPL0 execution of a user page
  faults; with SMAP, CPL0 data access to a user page faults unless EFLAGS.AC=1.
  Kernel copy helpers (`copy_to_user`/`copy_from_user`) and the software x87
  emulator bracket direct user-memory access with `stac`/`clac`; these
  instructions are emitted only when CR4.SMAP was actually enabled, so older
  CPUs (486/Pentium without SMAP) still boot. User mappings are U/S=1, so the
  protection only restricts supervisor accesses; user-mode access is unchanged.
  `smepuser`/`smapuser` userland probes and the `wptest` boot probe verified
  SMEP execution denial, SMAP AC=0 denial / AC=1 allow, and CR0.WP write
  protection on `max` and 486 respectively.
- Other newer control-register features (MTRR write-combining, SMAP-unrelated
  hardening) are not enabled.

## 5. Interrupt controller and timer policy

- ACPI/APIC-capable systems use the local APIC and I/O APIC; otherwise the
  8259 PIC is used. Only the bootstrap processor runs; ACPI CPU entries are
  informational and there is no SMP.
- Scheduler tick priority is **LAPIC timer > HPET timer 1 > PIT**. The LAPIC
  timer is calibrated against a 10 ms monotonic busy-wait and uses vector
  0x70; HPET timer 1 is one-shot on IRQ8 with missed-tick catch-up; the PIT
  counter remains running in mode 2 when its IRQ is masked.  See
  [timer.md](timer.md) for the full timer chapter.
- Timekeeping priority is **HPET > PIT-calibrated TSC > PIT**. The ACPI PM
  timer is not used. TSC is also used for AHCI boot-time waits.

## 6. Build and instruction-set policy

The kernel rules in the top-level `Makefile` use:

```
-m32 -march=i386 -ffreestanding -fno-builtin -fno-stack-protector
-fno-pic -fno-pie -fno-common -mno-red-zone
```

The kernel target adds:

```
-mno-80387 -mno-mmx -mno-sse -mno-sse2
-mgeneral-regs-only -fno-tree-vectorize
```

The i386 baseline is intentional so a real 386 can reach `cpu_detect()` and be
rejected cleanly; switching the whole kernel to `-march=i486` would undermine
that path. Generic kernel code therefore cannot emit x87, MMX, SSE or SIMD.
The only x87 instructions allowed are the explicit state helpers in
`arch/ia32/fpu/fpu.c` and the presence probe in `arch/ia32/cpu/cpu_probe.s`.

`make kernel` requires `llvm-objdump` and runs `tools/check_kernel_isa.sh`
after publishing `boot/kernel.elf`.  The check fails on x87 arithmetic or any
XMM/YMM/MM/ST register use outside the allowed state helpers. It does not flag
two-digit data bytes embedded in `.text`.

## 7. Verification and remaining limits

Focused verification on this revision:

- `486` hardware x87, `fpu=emu` x87 emulation, `pentium3`, `qemu32` and
  `max`: x87 arithmetic/conversion test passed; port I/O denied on all;
  three-slot TLS (`set_thread_area` allocated the two non-musl slots, the next
  returned ESRCH) passed.
- `max`: CPUID logs SSE3/SSSE3/SSE4.1/SSE4.2/POPCNT/XSAVE/AVX/AVX2 and
  LAHF/SAHF/NX/SYSCALL; NX execute denial passed; PSE 2 MiB direct map and PGE
  global kernel mappings were active.
- `cputest`: probe exception fixup PASS and NMI-handler path returned.
- `dftest`: #DF task gate reached the dedicated-stack handler.
- `wptest`: CR0.WP supervisor write to a read-only kernel alias faulted (486
  and `max`). `smapuser`: AC=0 supervisor read of a user page blocked and the
  AC=1 window allowed the read (`rc=3`). `smepuser`: CPL0 execution of a user
  page denied while SMEP was active (`rc=1`).
- 8 GiB `mmtest` on `max`: PSE/PGE/NX, the forced huge-page split check,
  highmem, and the 64 GiB metadata calculation all passed.

Remaining limits: no SMP/AP bring-up, no user threads, no AVX/XSAVE support,
no MTRR programming, `#AC` is detection-only, and `#MC` is a log-and-panic path
rather than recovery.  CR0.WP and SMEP/SMAP are enabled where the CPU supports
them; on CPUs without SMEP/SMAP the kernel falls back to the old behavior.
The software x87 emulator is intentionally the limited Linux 0.11 instruction
set.
QEMU's `-fpu` switch clears the CPUID FPU bit but TCG still executes real x87,
so the actual no-x87 path was forced with `fpu=emu` for testing.
