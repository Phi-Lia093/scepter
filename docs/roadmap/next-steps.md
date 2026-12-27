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
- **Highmem/PAE touches memory, DMA and user ABI.** Decide it in the correctness
  phase, before many drivers exist.
- **Do not revive the removed raw `SYS_NET_*` API.** Sockets need a Linux
  socket/protocol layer and readiness integration.
- **Threads and SMP are separate.** Threads are needed for broad POSIX software;
  SMP is a later scaling feature.
- **QEMU-only testing has limits.** It cannot validate a true 386, early
  CPUID-less 486, real VBE cards or physical NICs; these remain documented
  compatibility limits rather than CI gates.


## 8. Immediate next actions

Milestone 1 is complete.  The correctness foundation in
[After Milestone 1](after-milestone-1.md#51-correctness-foundation-highest-priority)
is the next active work.  Known non-blocking follow-ups:

1. Start the correctness foundation: use all usable low RAM in the buddy
   allocator, define the clock/timer abstraction, add PCI/IRQ/DMA resource
   tracking, and finish the remaining COW paths.
2. libc-test triage: the x87 excess-precision math failures (test-vendor
   version) and `strptime` (musl 1.2.6 vs newer test expectations).  Add the
   Open POSIX Test Suite and LTP subsets.
3. Add `O_NOCTTY` open assignment and non-leader `TIOCNOTTY` per-process detach
   (needs per-process controlling-tty ownership).
4. Re-run the wider QEMU matrix (isapc, other RAM sizes, AHCI, VGA text) on
   the current revision.
5. Keep the 386 rejection guard and CPU detection; test only the 486-and-later
   QEMU matrix.
