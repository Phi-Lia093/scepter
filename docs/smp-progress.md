# SMP + kernel preemption implementation progress

Target: implement [smp-preempt-audit.md](smp-preempt-audit.md) P0–P8 and
[arch-ia32.md](arch-ia32.md), **one Part per turn/commit**, with one test
script per Part and the existing UP matrix green at every gate.  Do not enable
a later Part's feature early.  Each Part must leave the default build at the
last verified mode (UP, non-preemptible) until its own gate says otherwise.

## Rules for each Part

1. One focused commit: code + its Part test + progress update.
2. Run `bash tools/test_p<NN>.sh` (including its part-specific checks).
3. At phase gates also run the baseline matrix / full regression listed in
   [smp-preempt-audit.md](smp-preempt-audit.md) §8.
4. Record the commit, test command, result and any deviations here before
   moving to the next Part.
5. If a gate fails, do not start the next Part; fix/revert within the gate.
6. No feature work outside the SMP/preemption/arch plan while this track is
   active.

## Status

| Part | Scope (short) | Status | Commit | Test |
| --- | --- | --- | --- | --- |
| P0 | baseline, config scaffolding (`ARCH`, `CONFIG_*`, `QEMU_SMP`/`MACHINE`), P0 test | **done** | see git log | `bash tools/test_p0.sh` (+ `P0_MATRIX=1`) |
| P1 | mechanical `/arch/ia32` split (no behaviour change) | pending | | |
| P2 | atomics/spinlocks/mutex/waitqueue/refcount/preempt-count/per-CPU CPU0 + lockdep-lite | pending | | |
| P3 | lock coverage under UP non-preemptible | pending | | |
| P4 | UP preemption (voluntary then tick) | pending | | |
| P5 | per-CPU model, still CPU0 online | pending | | |
| P6 | AP trampoline/INIT-SIPI, parked APs, IPIs/TLB shootdown | pending | | |
| P7 | concurrent user tasks on APs; explicit bring-up lock if needed | pending | | |
| P8 | remove scaffold, fine-grained SMP + SMP preemption | pending | | |

## P0 — baseline and scaffolding

Delivered:

* `Makefile`: `ARCH ?= ia32`, `CONFIG_SMP ?= 0`, `CONFIG_NR_CPUS ?= 8`,
  `CONFIG_PREEMPT ?= none`, `CONFIG_DEBUG_LOCKS ?= 0`,
  `CONFIG_SMP_BRINGUP_BKL ?= 0`, `QEMU_SMP ?= 1`, `MACHINE ?=`,
  `QEMU_EXTRA_ARGS ?=`; `make config`; `CONFIG_DEFINES` passed to kernel
  CFLAGS.  Non-default reserved values fail early with a clear message so a
  requested configuration can never silently build the old kernel.  `SMP=2`
  on `make run` maps to QEMU `-smp 2` without touching build `CONFIG_SMP`.
* `tools/run.sh`: optional `SMP` (default 1), `MACHINE`, and
  `QEMU_EXTRA_ARGS`; defaults still launch one CPU and the same image.
* `tools/test_p0.sh`: config checks, guard checks, clean kernel rebuild,
  initramfs/image build, structural image validation, headless UP boot smoke;
  `P0_MATRIX=1` runs 486/pentium/pentium3/qemu32/max matrix.
* `docs/locking.md` (from the audit commit) is the locking-policy baseline.

`build/p0-baseline.txt` (not committed) records git revision, kernel/image
SHA-256, config and test result for this baseline.  Baseline artifacts:
`build/p0-config.txt`, `build/p0-build.log`, `build/p0-serial.log`,
`build/p0-matrix.log` when matrix is run.

### P0 verification record

Run: `P0_MATRIX=1 bash tools/test_p0.sh` — **PASS (7 checks)**.

* Default config: `ARCH=ia32 CONFIG_SMP=0 CONFIG_NR_CPUS=8
  CONFIG_PREEMPT=none CONFIG_DEBUG_LOCKS=0 CONFIG_SMP_BRINGUP_BKL=0
  QEMU_SMP=1`; all reserved non-default flags rejected early.
* Clean rebuild with `CONFIG_DEFINES`: `build/kernel/kernel.elf` SHA-256
  `c798de546532b98e01089d2769b77595cd095e39e9579f608bf6428326bdf2d4`,
  identical to the pre-P0 binary (zero kernel behavior change).  `make
  initramfs` + `make image INITRAMFS=build/initramfs.cpio.gz
  CMDLINE=console=ttyS0` succeeded; image SHA-256
  `755e0fff1f6b7a2bde6f82719bacb7b67ac63b2cba6add7f3108a7f1002b75d8`.
* `tools/validate_image.sh scepter.img`: PASS (MBR/bootfs/BCB/CRC/ext2).
* Headless UP boot smoke (`NO_BUILD=1 HEADLESS=1 TIMEOUT=12 NO_SWAP=1
  SERIAL_CONSOLE=1`): reached `[KERNEL] Initialization complete`; no
  panic/triple-fault/unknown-syscall markers.
* Model matrix: `486`, `pentium`, `pentium3`, `qemu32`, `max` all `-> PASS`
  (`build/matrix-<model>.log`; `build/p0-matrix.log`).
* Baseline metadata (not committed): `build/p0-baseline.txt`,
  `build/p0-config.txt`, `build/p0-build.log`, `build/p0-serial.log`,
  `build/p0-run.log`, `build/p0-validate.log`, `build/p0-matrix.log`.
* Recorded git revision at run time: `ae8290b` (P0 commit immediately
  follows; baseline metadata contains the exact revision/SHA-256 values).

### Notes for P1

* `ARCH` is validated but no `arch/` sources exist yet; P1 adds
  `arch/ia32/` and changes `KERNEL_SOURCES`/include/linker paths, then lifts
  none of the P2+ guards.
* `QEMU_EXTRA_ARGS` is word-split by `read -r -a` in `tools/run.sh` (no shell
  evaluation); use it for `-cpu max`/`-accel ...` during later tests.
* `tools/run_matrix.sh` is still single-CPU; P6 extends it to pass
  `-smp`/machine for SMP gates when `CONFIG_SMP=1` becomes available.

## P1–P8 — pending

Each Part's exact deliverables, gates and risks are in the audit plan:
§7 (P0–P8), §6.5/§6.6 (memory/AP boot), §6.8/§6.9 (locking/transitional
lock), [arch-ia32.md](arch-ia32.md) §6 (mechanical steps S0–S8).
