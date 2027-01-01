# Scepter roadmap and development plan

**Decision date:** 2026-12-27
**Status:** Milestone 1, the correctness foundation (5.1), and the
storage/filesystem portion of phase 5.2 are implemented (2026-12-27).
Remaining 5.2 boot-media/installer work is deferred; phase 5.3 (POSIX
sockets) is the next roadmap phase.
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
- The boot volume was later simplified (phase 5.2) to a `bootfs` filesystem
  with fixed files `bcb`, `kernel.img` and `initrd.img`; there are no A/B
  slots or fallback images and a boot error is a boot failure.  `bootvol`
  lets the running system update kernel.img/bcb in place while denying
  creation, deletion and size changes.  `tools/mk_bootpart.sh` builds the
  boot volume and `tools/validate_image.sh` validates it.  Stage 2 sets VBE
  through the real INT 10h BIOS and keeps the DISPI and text fallbacks.
- Per-task x87/MMX/SSE/SSE2 state is saved and restored with FNSAVE/FRSTOR or
  FXSAVE/FXRSTOR (XMM and MXCSR included), including across fork, context
  switches and signal delivery.  New tasks get a clean FNINIT/MXCSR template.
  The 486SX no-FPU case boots and now runs user x87 through the Linux
  0.11-derived software emulator.
- The custom crt/libc and the private user-visible syscall ABI are gone; the
  default image uses the musl userland.

Known non-blocking test-suite limitations are tracked in
[current state](roadmap/current-state.md#22-known-limitations) and
[next actions](roadmap/next-steps.md).

**Correctness foundation (5.1) is complete (2026-12-27), with the memory
follow-up completed on 2026-12-28:** the real buddy allocator manages the full
E820 usable range, with PAE selected by CPUID on capable CPUs, a highmem kmap
window and 64-bit physical addresses above 4 GiB, while 486 CPUs keep the
two-level fallback.  A DMA zone and ISA bounce pool remain; HPET/calibrated
TSC/PIT clocksources and unified realtime/monotonic clocks are in place; PCI
BAR/interrupt routing (INTx/PIRQ/MSI) and ISA IRQ/DMA ownership exist; and
kernel write-to-user faults break COW and fault in missing pages.  The legacy
16-bit uid/gid syscalls are removed.

**Storage/filesystems (5.2) implemented:** IDE/ATA is the default disk with
LBA48 and bus-master DMA (PIO fallback), ATAPI CD-ROM over DMA (`/dev/cd0`),
and a 1.44 MB floppy driver for drives A/B (`/dev/fd0`, `/dev/fd1`);
read/write FAT12/FAT16/FAT32 (LFN, FSInfo, timestamps, read-only attribute)
and basic read-only ISO9660 drivers; root discovery by UUID/label
(ext2/FAT/ISO) and `/dev/...`; userland mount
auto-probing (including `/dev/hda1` as `bootvol`); the two-file
`bootfs`/`bootvol` boot volume and single-kernel boot sequence.  USB/El
Torito/installer/rescue media and floppy/CD boot remain deferred.

## Next actions

1. Continue hardening the phase 5.3 networking layer now that IPv6 NDP/SLAAC/
   DHCPv6, AF_PACKET rings/BPF/fanout, basic rtnetlink setters, named AF_UNIX
   and the advanced TCP feature set are present: add IPv6 DAD/forwarding/IA_PD,
   complete Linux TCP/RACK/CC behavior, multi-address/policy routing and
   filesystem-inode AF_UNIX semantics; remaining 5.2 boot-media and installer
   work stays deferred unless prioritized.
2. Triage the libc-test math failures (x87 excess precision in the test
   vendor build) and the `strptime` musl 1.2.6/test-suite version mismatch.
3. Add the Open POSIX Test Suite and LTP subsets to the test matrix.
4. Follow up 5.1 deferrals: per-CPU LAPIC timer scheduling for SMP, AML
   `_PRT`, shared PCI INTx handlers.
5. Keep the 386 rejection guard and the QEMU-only 486+ testing matrix.
