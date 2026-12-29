# CPU Support and Audit

This is the CPU chapter moved out of [drivers.md](drivers.md). It covers CPU
detection and feature reporting, x87/FPU state, GDT/TSS/IDT/TLS policy,
exception and privilege behavior, control-register/cache policy, PAE/NX
status, interrupt/timer selection, and the build's instruction-set policy.

Last audit: 2026-12-29. This audit/documentation turn made no CPU code
changes; the implementation plan for the gaps is in
[Next-turn implementation plan](#3-next-turn-implementation-plan).

## 1. Implemented behavior

### 1.1 Detection and feature reporting

`kernel/cpu_detect.c` has two detection paths:

- CPUID-capable CPUs: leaf 0 supplies the vendor string and maximum basic leaf;
  leaf 1 supplies family/model/stepping and the FPU, PSE, TSC, MSR, PAE, APIC,
  PGE, CMOV, MMX, FXSR, SSE and SSE2 feature bits.
- CPUID-less 486 systems: the kernel writes and reads `EFLAGS.AC` (bit 18).
  A 386 lacks that writable flag and is rejected; a 486 continues with
  family 4 and no CPUID.

`INVLPG` is assumed for every accepted CPU (486+), and the synthetic
`CPU_FEAT_CR4` bit is set only for family >= 5 so a real 486 never touches
CR4 during normal kernel operation. The tier is reported as 486, 586 or 686+.
`kernel_main` halts if `cpu_detect()` fails.

The feature bit inventory is:

| Feature | Current status |
| --- | --- |
| `CPU_FEAT_FPU` | Detected from CPUID.1:EDX bit 0, or from CR0.EM on CPUID-less 486. Used to decide whether x87 state exists. |
| `CPU_FEAT_TSC` | Detected; used by timekeeping and AHCI boot waits. |
| `CPU_FEAT_MSR` | Detected; used only for the APIC base MSR. No MTRR or other MSR setup. |
| `CPU_FEAT_PAE` | Detected; used for 64-bit PTEs/highmem up to the 64 GiB PAE limit. |
| `CPU_FEAT_APIC` | Detected; used by the LAPIC/IOAPIC path when available. |
| `CPU_FEAT_CMOV` | Detected and logged; the kernel is compiled for i386 and does not emit CMOV. |
| `CPU_FEAT_PSE` | Detected but not enabled/used (all mappings are 4 KiB). |
| `CPU_FEAT_PGE` | Detected but CR4.PGE is not set. |
| `CPU_FEAT_MMX`, `FXSR`, `SSE`, `SSE2` | Used for per-task x87/MMX/XMM state; CR4.OSFXSR and, with SSE, CR4.OSXMMEXCPT are enabled. |
| `CPU_FEAT_CR4` | Synthetic (family >= 5); gates all CR4 access. |
| `CPU_FEAT_INVLPG` | Synthetic; 486+ instruction used by paging. |

The following CPUID information is not parsed or reported:

- CPUID.1:EDX SEP (bit 11), MTRR (bit 12), CLFLUSH (bit 19), and
  MONITOR/MWAIT (bit 29).
- CPUID.1:ECX SSE3 (bit 0), SSSE3 (bit 9), CMPXCHG16B (bit 13), SSE4.1
  (bit 19), SSE4.2 (bit 20), POPCNT (bit 23), XSAVE (bit 26), OSXSAVE
  (bit 27), and AVX (bit 28).
- Leaf 5 MONITOR/MWAIT data and leaf 0xD XSAVE/AVX state information.
- Extended leaves `0x80000000` and `0x80000001`: maximum extended leaf, NX
  (EDX bit 20), SYSCALL/SYSRET (EDX bit 11), long mode (EDX bit 29), and
  LAHF/SAHF (ECX bit 0).
- Leaf 7 and other newer feature leaves.

Neither the maximum basic leaf nor the maximum extended leaf is stored in
`cpu_info_t`. `AT_HWCAP` is emitted as 0 in the auxiliary vector
(`kernel/process.c`), so userland gets no kernel feature mask; userland that
needs SSE3/SSE4/AVX/etc. must probe CPUID itself, subject to the OSXSAVE/AVX
caveat below.

### 1.2 FPU/x87 state

`kernel/fpu.c` keeps eager per-task x87 state:

- With FXSR, CR4.OSFXSR is enabled and CR4.OSXMMEXCPT is enabled when SSE is
  present. FXSAVE/FXRSTOR preserve x87, MMX, XMM0-7 and MXCSR in a 512-byte
  image. New tasks receive a template built from FNINIT and with MXCSR set to
  the architectural default `0x1F80`.
- Without FXSR, FNSAVE/FRSTOR preserve the x87/MMX state.
- With no FPU, CR0.EM remains set, no x87 state instruction runs, and x87/XMM
  user instructions fault.
- CR0.MP is set, and CR0.EM/TS are cleared when an FPU is present. The kernel
  performs no lazy FPU switching (TS is not set on task switch).

The `fputest` userland test passed x87, MMX, SSE and SSE2 and MXCSR state
across fork/yield/wait on QEMU `486`, `pentium3` and `qemu32`, and skipped the
floating-point phases on `486,-fpu`.

Detection limits are documented in the audit below: the CPUID FPU bit is
treated as authoritative, CPUID-less systems only trust CR0.EM, and there is
no `FNINIT`/status-word corroboration.

### 1.3 GDT, TSS, IDT and TLS

`kernel/cpu.c` builds a 7-entry GDT:

| Entry | Selector | Use |
| ---: | ---: | --- |
| 0 | `0x00` | null |
| 1 | `0x08` | kernel code, flat 4 GiB |
| 2 | `0x10` | kernel data, flat 4 GiB |
| 3 | `0x18` | user code, flat 4 GiB |
| 4 | `0x20` | user data, flat 4 GiB |
| 5 | `0x28` | 32-bit TSS |
| 6 | `0x30` (user `0x33`) | per-task TLS data segment |

The TSS descriptor is installed with access `0x89` (available 32-bit TSS) and
`LTR` is executed; the CPU marks the descriptor busy as part of `LTR`. The
kernel does not re-read the descriptor to verify that bit. `ss0` is the kernel
data selector and `esp0` is updated on privilege transitions. Rings 1 and 2 are
unused (`ss1`/`ss2`/`esp1`/`esp2` remain zero).

TLS uses one shared GDT slot (entry 6). `set_thread_area` accepts
`entry_number == -1` or `entry_number == 6`; `get_thread_area` requires 6.
The user-provided limit is accepted up to `0xFFFFF`, with `limit_in_pages` and
`seg_32bit` converted to the GDT granularity bits. The initial TLS descriptor
is a flat 4 GiB data segment (limit `0xFFFFF`, G=1); a task's actual limit is
the value supplied to `set_thread_area`. There is no LDT, no `modify_ldt`
syscall, and no Linux-style three-GDT-slot TLS allocation; musl only needs the
single slot.

User EFLAGS starts at `0x202`: IOPL=0. There is no `iopl` syscall.
`set_thread_area`/`get_thread_area` are the only segment-area syscalls in the
syscall table.

The TSS has **no I/O permission bitmap installed**. `tss_init` zeroes the
whole structure and sets `ss0`/`esp0`; the resulting `iomap_base` field is 0,
while the TSS limit is `sizeof(tss)-1` (103). That means the CPU has a
non-empty bitmap view overlapping the TSS fields, rather than the intended
"no bitmap" encoding (`iomap_base >= TSS limit`). No userland I/O policy has
been defined around this. This is an open correctness/security issue rather
than a completed feature.

The IDT has 256 entries: CPU exceptions are interrupt gates, IRQ gates are
installed by `irq_init`, and vector 0x80 is the DPL=3 syscall gate. `#GP` (13)
and `#SS` (12) use the error-code stubs (`ISR_ERR`), as do the other
architectural error-code vectors.

### 1.4 Exceptions

`kernel/trap.c` maps CPU exceptions to user signals (for example `#DE`/`#NM`/
`#MF`/`#XM` to `SIGFPE`, `#DB`/`#BP` to `SIGTRAP`, `#PF` to the page-fault
path) and panics for unhandled kernel-mode exceptions. `#DF` (8), NMI (2) and
`#MC` (18) use ordinary IDT interrupt gates on the current stack; there is no
dedicated double-fault stack or task gate. `#AC` (17) has a signal mapping, but
CR0.AM is not enabled and user EFLAGS.AC is not set, so alignment checking is
currently detection-only (the `EFLAGS.AC` probe in `cpu_detect`).

### 1.5 Control registers, cache and paging features

- CR0.PG is set during boot; CR4.PAE is set on PAE-capable CPUs.
- CR0.WP is not set. CR0.CD and CR0.NW are not modified by the kernel; the
  firmware state is inherited (normally both clear). There is no explicit cache
  control policy.
- CR4.OSFXSR and CR4.OSXMMEXCPT are enabled when applicable (see FPU).
- CR4.PGE and CR4.PSE are not set, despite the corresponding CPUID bits being
  detected. CR4.OSXSAVE is not set and XSAVE/AVX is not enabled.
- There is no NX/EFER setup. PAE page entries use no execute-disable bit;
  `mm/pagefault.c` notes NX as future work.
- There are no `WBINVD`/`CLFLUSH` helpers or MTRR programming. Framebuffers
  and other MMIO are mapped as ordinary uncached/PAT-default mappings; MTRR
  write-combining is not set up. No code explicitly relies on cache
  invalidation for DMA.
- No SMEP/SMAP or other newer control-register features are enabled.

### 1.6 Interrupt controller, timers and clocks

This is the current CPU-facing policy; the driver-level detail remains in
[drivers.md section 5](drivers.md#5-interrupts-timers-and-clocks).

- When ACPI/APIC support is usable, the kernel uses the local APIC and I/O
  APIC; otherwise it falls back to the 8259 PIC. Only the bootstrap processor
  is started; ACPI CPU entries are informational.
- Scheduler tick source priority is **LAPIC timer > HPET timer 1 > PIT**. The
  LAPIC timer is calibrated against a 10 ms monotonic busy-wait and programmed
  in periodic mode; HPET timer 1 is a one-shot IRQ8 source; the PIT counter
  stays running when its IRQ is masked.
- Timekeeping clocksource priority is **HPET > PIT-calibrated TSC > PIT tick
  count**. HPET and TSC clock reads are monotonic/latch-safe as implemented.
- The ACPI PM timer is not used. TSC calibration against the PIT is used both
  for the clocksource and by AHCI boot-time waits.
- The focused 2026-12-28 tests selected LAPIC timer on `pentium3`, HPET timer
  1 on `486`, and PIT on `isapc`; `sleep`/`/proc/uptime` advanced correctly.

### 1.7 Build and instruction-set policy

The toolchain defaults (`cmake/i386-toolchain.cmake`) include:

```
-m32 -march=i386 -ffreestanding -fno-builtin -fno-stack-protector
-fno-pic -fno-pie -fno-common -mno-red-zone
```

The kernel target adds:

```
-mno-80387 -mno-mmx -mno-sse -mno-sse2
```

The i386 baseline is intentional: a real 386 must be able to reach
`cpu_detect()` and be rejected cleanly, so switching the whole kernel to
`-march=i486` would undermine that boot path. The no-x87/no-SIMD flags keep
generic kernel code from using floating point or vector instructions; the
explicit FPU state helpers in `kernel/fpu.c` are the intentional x87 users.
An objdump scan of the current kernel ELF for common x87 arithmetic and
SIMD mnemonics found only the FPU state helpers (FNINIT/FNSAVE/FRSTOR/FXSAVE/
FXRSTOR); it did not find x87 arithmetic or SIMD instructions in generic
kernel code.

Not yet specified: `-msoft-float`, `-mgeneral-regs-only`, and
`-fno-tree-vectorize`. The current flags already suppress x87/MMX/SSE/SSE2,
but the audit plan pins the remaining compiler-level guarantees and adds a
disassembly check.

## 2. Audit against the enhancement suggestions

Status values: **Done** means implemented and documented here; **Partial**
means some relevant work exists but the suggestion is incomplete; **Missing**
means no implementation.

| # | Suggestion | Status | Current behavior / gap |
| ---: | --- | --- | --- |
| 1 | Enumerate additional CPUID features | **Partial** | Basic leaf 1 features above; SEP, MTRR, CLFLUSH, MONITOR/MWAIT, SSE3/SSSE3/SSE4.1/SSE4.2, CMPXCHG16B, LAHF/SAHF, POPCNT, XSAVE/OSXSAVE/AVX and extended leaves are not parsed. Max leaves are not stored. |
| 2 | FPU detection gap | **Partial** | CPUID-less 486 uses CR0.EM; CPUID-capable systems trust CPUID.1:EDX.FPU and never execute x87 during detection. No CR0.NE/ET policy, no FNINIT/status-word probe, and no cross-check of CPUID FPU against actual presence. |
| 3 | Cache-control policy | **Missing** | No WBINVD/CLFLUSH helpers, no MTRR setup, and CR0.CD/NW are not explicitly managed. The policy is effectively "leave firmware bits and use normal memory attributes", but this is not enforced or documented beyond this audit. |
| 4 | Exception-handling gaps | **Partial** | `#GP`/`#SS` error-code stubs exist; `#PF` has a handler; `#AC` has a user signal mapping. `#DF` has no dedicated stack/task gate, NMI and `#MC` use the generic exception path, and CR0.AM is not enabled. |
| 5 | TSS / privilege details | **Partial** | TSS `ss0`/`esp0` and `LTR` are set; rings 1/2 are unused; `LTR` marks the descriptor busy by hardware. There is no I/O permission bitmap policy and `iomap_base=0` is an open issue; there is no `iopl` syscall. |
| 6 | TLS segment details | **Partial** | One GDT TLS slot (entry 6), user-provided limit <= `0xFFFFF`, no LDT and no three-slot Linux-style allocator. musl works with the single slot; this is a compatibility limitation. |
| 7 | PAE/NX | **Partial** | PAE is implemented (64 GiB physical limit). NX is not enabled; extended CPUID is not parsed and EFER.NXE is not set. |
| 8 | APIC / timer policy | **Done** | LAPIC/IOAPIC with PIC fallback; scheduler tick priority LAPIC > HPET > PIT; timekeeping HPET > calibrated TSC > PIT; TSC calibration policy; ACPI PM timer not used; APs not started. |
| 9 | CPUID-less 486 edge cases | **Partial** | EFLAGS.AC detects 486 vs 386; CR0.EM is respected. No CPUID-leaf sanity check, no vendor whitelist/blacklist for Cyrix/Transmeta/Geode, and no FNINIT/status probe for CPUID-capable CPUs with a questionable FPU bit. |
| 10 | Compiler flags documentation | **Partial** | `-m32 -march=i386` plus `-mno-80387/-mno-mmx/-mno-sse/-mno-sse2` are present and documented here. Missing: `-msoft-float`, `-mgeneral-regs-only`, `-fno-tree-vectorize`, and an automated disassembly check. `-march=i486` is intentionally not used because of the 386 rejection path. |

Additional audit findings not in the suggestion list:

- `AT_HWCAP` is 0; no CPU feature mask is exported through the auxiliary
  vector.
- `CR0.WP` is not set, so kernel writes to read-only pages are not trapped.
- `CPU_FEAT_PGE` and `CPU_FEAT_PSE` are detected but not enabled/used.
- AVX must not be assumed even if the CPU supports it: CR4.OSXSAVE is not set
  and the XSAVE/AVX state area is not managed. SSE3/SSSE3/SSE4 can execute
  through the existing XMM state path, but the kernel does not report them.

## 3. Next-turn implementation plan

This plan covers the **next turn only after this documentation turn**. The
current turn deliberately changes no CPU code.

### Priority 0 — privilege/security correctness

1. **Disable the accidental TSS I/O bitmap.** Set `iomap_base` to
   `sizeof(tss)` (or the architectural no-bitmap encoding) and verify CPL3
   `in`/`out` instructions generate `#GP`. Decide and document the I/O policy:
   no userland I/O by default. Add an `iopl` syscall only if there is a
   concrete userland requirement; do not grant IOPL=3 globally.
2. Confirm and document the TSS busy bit by reading the GDT descriptor after
   `LTR` in a boot self-check (or rely on and document the architectural
   behavior if a self-check is not worth the boot path).

### Priority 1 — CPU detection and FPU correctness

3. Extend `cpu_info_t`/`cpu_detect.c` with maximum basic and extended leaves
   and the missing CPUID features: SEP, MTRR, CLFLUSH, MONITOR/MWAIT, SSE3,
   SSSE3, CMPXCHG16B, SSE4.1, SSE4.2, POPCNT, XSAVE/OSXSAVE/AVX, and extended
   NX/LM/SYSCALL/LAHF-SAHF. Log the new groups; do not enable AVX/XSAVE yet.
   Add leaf 0xD feature reporting and record leaf 7 presence for future use.
4. Harden FPU detection: inspect CR0.NE/ET, cross-check CPUID.1:EDX.FPU against
   CR0.EM, and add an `FNINIT`/status-word probe only when CR0.EM is clear and
   the probe can be made fault-safe. Preserve the no-x87 guarantee during
   detection. Add explicit tests for `486,-fpu`, CPUID-capable 486 with FPU
   bit 0, and the CPUID-less path.
5. Add CPUID-less/vendor sanity: record vendor and, for known problematic
   Cyrix/Transmeta/Geode parts, treat corrupt leaf 1 data conservatively.
   Do not make a vendor whitelist the gate for normal Intel/AMD/QEMU CPUs.

### Priority 1 — paging security

6. Enable NX on PAE CPUs that advertise CPUID.80000001:EDX.NX: set EFER.NXE,
   use PTE bit 63, mark non-executable mappings, and keep a fallback when NX
   is absent. Test execute-denied mappings and the existing user/COW paths.

### Priority 1/2 — exception hardening

7. Add a dedicated `#DF` stack path (TSS task gate or a separately configured
   double-fault handler stack) so a kernel-stack overflow produces a useful
   diagnostic instead of a triple fault. Add minimal NMI and `#MC` logging
   paths that do not recurse through the normal exception path. Decide whether
   to enable CR0.AM/`#AC`; if not, document it as intentionally detection-only
   and keep the current signal mapping.

### Priority 2 — cache and compiler policy

8. Add explicit cache-maintenance helpers and policy: `WBINVD` fallback on
   CPUs without CLFLUSH, CLFLUSH where advertised, leave CR0.CD/NW clear, and
   use them only at documented DMA/mode-switch points. Treat MTRR framebuffer
   write-combining as a separate follow-up unless needed by the video driver.
9. Add `-fno-tree-vectorize` and evaluate `-mgeneral-regs-only`/
   `-msoft-float` for the kernel target. Keep the i386 baseline for the 386
   rejection path rather than switching to `-march=i486`. Add a build-time
   disassembly check that fails if generic object code contains x87 or
   SIMD instructions outside `kernel/fpu.c`.

### Priority 2 — TLS compatibility

10. Decide whether to implement three Linux-style GDT TLS slots
    (`GDT_ENTRY_TLS_MIN..MAX`) or keep the single-slot implementation. If
    adding slots, make task switch update all task TLS entries, cap
    `set_thread_area` allocation to the Linux-compatible number, and keep
    `modify_ldt` unsupported without claiming full Linux TLS parity.

### Testing for the next turn

- CPUID feature logging on `486`, `pentium3`, `qemu32` and `isapc`.
- `486,-fpu` no-FPU detection and `fputest`/FPU-state regression.
- CPL3 port I/O must `#GP` after the TSS bitmap fix.
- NX execute-denied fault, if enabled, and existing `mmtest`/`memstress`.
- Scheduler tick source regression on LAPIC/HPET/PIT.
- `set_thread_area`/TLS slot-limit test if TLS slots change.
- Build/disassembly check for x87/MMX/SSE leakage.
