# Scepter risks and next actions

## 7. Risks and sequencing notes

- **ABI migration is a breaking change.** Do it once, against Linux/musl
  definitions. Do not let private and Linux definitions drift in parallel.
- **FPU/SSE and memory correctness must be done before meaningful FPU/POSIX
  testing.** Testing on a kernel that corrupts FP state or ignores most RAM
  produces misleading results.
- **The boot redesign is part of Milestone 1 but is separable from the kernel
  ABI work.** The FAT16 boot path has been removed; do not reintroduce two
  permanent boot designs.  Boot-result/attempt bookkeeping, the boot manager,
  the INT 10h VBE path with the DISPI/text fallbacks, and the CHS/E820
  fallbacks are in place.
- **Highmem/PAE touches memory, DMA and user ABI.** The correctness phase
  decided against PAE/highmem for now: all usable low RAM below the 896 MiB
  direct-map ceiling is managed and RAM above it is unmanaged.  Revisit the
  decision in phase 5.5 only if a memory requirement justifies the ABI cost.
- **Do not revive the removed raw `SYS_NET_*` API.** Sockets need a Linux
  socket/protocol layer and readiness integration.
- **Threads and SMP are separate.** Threads are needed for broad POSIX software;
  SMP is a later scaling feature.
- **QEMU-only testing has limits.** It cannot validate a true 386, early
  CPUID-less 486, real VBE cards or physical NICs; these remain documented
  compatibility limits rather than CI gates.


## 8. Immediate next actions

Milestone 1, the correctness foundation (5.1), and the storage/filesystem
portion of 5.2 are complete.  The next roadmap phase is 5.3 POSIX sockets and
networking in
[After Milestone 1](after-milestone-1.md#53-posix-sockets-and-networking).
Remaining 5.2 boot-media/installer work and FAT write support are deferred as
requested.  Known non-blocking follow-ups:

1. libc-test triage: the x87 excess-precision math failures (test-vendor
   version) and `strptime` (musl 1.2.6 vs newer test expectations).  Add the
   Open POSIX Test Suite and LTP subsets.
2. Add `O_NOCTTY` open assignment and non-leader `TIOCNOTTY` per-process detach
   (needs per-process controlling-tty ownership).
3. Correctness-foundation deferrals: LAPIC timer as a clocksource (SMP phase),
   full AML `_PRT` evaluation beyond the PIIX/ICH PIRQ fallback, and shared
   PCI INTx-line handlers.
4. Deferred 5.2 items: FAT write support, USB storage, El Torito/floppy/CD
   install media, installer/rescue media and a userland self-update command.
5. Re-run the wider QEMU matrix (isapc, other RAM sizes, AHCI, VGA text) on
   the current revision.
6. Keep the 386 rejection guard and CPU detection; test only the 486-and-later
   QEMU matrix.
