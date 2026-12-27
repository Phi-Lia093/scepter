# Scepter roadmap and development plan

**Decision date:** 2026-12-27
**Status:** Milestone 1 and the correctness foundation (5.1) are complete
(2026-12-27). Phase 5.2 (storage, install media and real VBE) is the next
active work.
**Scope:** 32-bit x86 PCs, BIOS boot, 486 and later.

This is the single source of truth for the plan. It is split into focused
documents so each is short and readable:

| Document | Contents |
| --- | --- |
| [Decisions and support policy](roadmap/decisions.md) | ABI, boot, CPU, toolchain, testing decisions; 486+ hardware baseline |
| [Current state](roadmap/current-state.md) | What works, known limitations, hardware gaps |
| [Milestone 1](roadmap/milestone-1.md) | ABI, musl, boot redesign, FPU/SSE plan and exit criteria |
| [After Milestone 1](roadmap/after-milestone-1.md) | Correctness, storage, networking, threads, hardware phases |
| [Testing](roadmap/testing.md) | QEMU matrix, required tests, acceptance criteria |
| [Risks and next actions](roadmap/next-steps.md) | Sequencing notes and the immediate queue |

## Milestone 1 outcome

Milestone 1 is complete under its exit criteria:

- Dynamic musl `init` and the surviving coreutils boot to a shell from the raw
  boot volume on 486, 486SX/no-FPU, Pentium and Pentium III QEMU CPUs.  The
  root stays ext2; the boot volume is raw.
- Static and dynamic musl binaries run; `/lib/ld-musl-i386.so.1` and
  `libc.so` load from `/lib`; `dlopen`/`dlsym`/`dlclose` work.
- A/B slots, the control block and boot-result/attempt bookkeeping work,
  including fallback to the previous-good slot and to the backup control
  block.  `tools/bootctl.py` is the boot manager (`--install`, `--rollback`,
  `--validate`, `--show`).  Stage 2 sets VBE through the real INT 10h BIOS and
  keeps the DISPI and text fallbacks.
- Per-task x87/SSE state is saved and restored with FNSAVE/FRSTOR or
  FXSAVE/FXRSTOR, including across variants and signal delivery.  The 486SX
  no-FPU case boots integer userspace.
- The custom crt/libc and the private user-visible syscall ABI are gone; the
  default image uses the musl userland.

Known non-blocking test-suite limitations are tracked in
[current state](roadmap/current-state.md#22-known-limitations) and
[next actions](roadmap/next-steps.md).

**Correctness foundation (5.1) is complete (2026-12-27):** all low RAM below
the 896 MiB direct-map ceiling is managed with a DMA zone and ISA bounce
pool; HPET/calibrated TSC/PIT clocksources and unified realtime/monotonic
clocks are in place; PCI BAR/interrupt routing (INTx/PIRQ/MSI) and ISA
IRQ/DMA ownership exist; and kernel write-to-user faults break COW and fault
in missing pages.  The legacy 16-bit uid/gid syscalls are removed.

## Next actions

1. Start phase 5.2 (storage, install media, real VBE): ATA DMA/LBA48,
   ATAPI CD-ROM, floppy/USB storage, kernel FAT32/ISO9660, install media.
2. Triage the libc-test math failures (x87 excess precision in the test
   vendor build) and the `strptime` musl 1.2.6/test-suite version mismatch.
3. Add the Open POSIX Test Suite and LTP subsets to the test matrix.
4. Follow up 5.1 deferrals: LAPIC timer clocksource (SMP), AML `_PRT`, shared
   PCI INTx handlers.
5. Keep the 386 rejection guard and the QEMU-only 486+ testing matrix.
