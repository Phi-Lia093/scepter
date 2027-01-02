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
| P0 | baseline, config scaffolding (`ARCH`, `CONFIG_*`, `QEMU_SMP`/`MACHINE`), P0 test | **done** | `d5b3fb8` | `bash tools/test_p0.sh` (+ `P0_MATRIX=1`) |
| P1 | mechanical `/arch/ia32` split (no behaviour change) | **done** | `ba91784` | `bash tools/test_p1.sh` (+ `P1_MATRIX=1`) |
| P2 | atomics/spinlocks/mutex/waitqueue/refcount/preempt-count/per-CPU CPU0 + lockdep-lite | **done** | `f38f1a6` | `bash tools/test_p2.sh` (+ `P2_MATRIX=1 P2_DEBUG_MATRIX=1`) |
| P3 | lock coverage under UP non-preemptible | **in progress (P3.1–P3.8 done)** | see git log | `bash tools/test_p3.sh` (+ `P3_MATRIX=1 P3_DEBUG_MATRIX=1`) |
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

## P1 — mechanical `/arch/ia32` split

Delivered in the P1 commit:

* `arch/ia32/` now owns the i386 implementation: `boot/` (stage1/stage2,
  `start.s`, `mem.c`), `cpu/` (GDT/TSS/IDT init, detection/probe, TLS,
  `machine.c` low-level helpers), `entry/` (`isr.s`, `context.s`, `trap.c`,
  `stackframe.c`, `stackprot.c`), `fpu/` (`fpu.c`, `fpu_emu.c`), `irq/`
  (`irq.c`, `pic.c`, `lapic.c`, `ioapic.c`), `time/` (`timer.c`, `clock.c`),
  `mm/` (`paging.c`, `mminit.c`, `highmem.c`, `mem.c`), `include/` (arch
  headers + `arch/machine.h`, `arch/ldt.h`), `linker.ld`, `README.md`.
* `Makefile`: `ARCH_DIR`/`ARCH_SRC_DIR`, `arch/$(ARCH)` source wildcard,
  `-I$(ARCH_DIR)/include` before generic `include/`, per-arch linker path;
  bootloader paths now `arch/ia32/boot/`.
* Header overlay: `cpu.h`, `paging.h`, `irq.h`, `gdt.h`, `io.h`, `msr.h`,
  `abi.h`, `timer.h`, `uaccess.h`, `mm/layout.h`, `mm/highmem.h`, ... moved
  from `include/` into `arch/ia32/include/`; old copies removed.  Remaining
  `include/` root: `bootinfo.h`, `bootfs.h`, `boot_control_block.h`,
  `errno.h` plus generic `include/{kernel,mm,fs,...}` headers.
* Generic call sites cleaned of x86 mechanisms: `sched.c` debug registers ->
  `arch_load_debugregs`; `process.c` CR3 writes + `panic.c` frame pointer/halt
  + `kernel.c` early halt + `syscall.c` reboot ports/hlt + `driver/acpi` halt/
  triple-fault + `driver/block/ahci.c` TSC/barrier -> `arch/ia32/cpu/machine.c`
  helpers; `arch/ldt.h` is a public arch type header.
* `tools/check_arch_boundary.sh`: requires arch files, rejects old duplicate
  locations, inline asm and `asm/`/`arch/ia32/` includes outside arch.
* `tools/test_p1.sh`: config invariant + boundary + clean kernel/bootloader
  rebuild from arch sources + image + validate + headless UP boot smoke;
  `P1_MATRIX=1` adds the model matrix.
* `arch/ia32/README.md` describes layout/boundary; README source paths and
  implementation docs updated to the new locations.

### P1 verification record

Run: `P1_MATRIX=1 bash tools/test_p1.sh` — **PASS (9 checks)**.

* Default config unchanged (`ARCH=ia32 CONFIG_SMP=0 CONFIG_NR_CPUS=8
  CONFIG_PREEMPT=none ...`); `ARCH_DIR` resolves to `/arch/ia32`.
* `[arch-boundary] PASS`: no inline asm, `.s` or private arch includes outside
  `arch/ia32`; old locations removed; required arch files present.
* Clean `make -B kernel`, `make -B bootloader` and `make -B kmods` used the
  new arch paths/include overlay; image validation PASS; headless UP boot
  smoke reached
  `[KERNEL] Initialization complete` without panic/unknown-syscall.
* Model matrix: `486`, `pentium`, `pentium3`, `qemu32`, `max` all `-> PASS`.
* Kernel SHA-256 `ac498c5b18eb331f0bb8b430e55c6c901feef7396f210c123f4e56acb6f705fc`
  (differs from P0 only through source/link order and the small extracted
  helper functions; no intended behaviour change); image SHA-256
  `b0915d2d09f7883821e946803141f75f66c6ba6529baecb098aebf6daa1861b6`.
* Logs/baseline: `build/p1-boundary.log`, `p1-build.log`, `p1-boot.log`,
  `p1-kmods.log`, `p1-image.log`, `p1-validate.log`, `p1-serial.log`,
  `p1-matrix.log`, `p1-baseline.txt`.

### P1 deviations / follow-ups (deferred, tracked for later Parts)

* `mm/mminit.c`, `mm/highmem.c`, `mm/mem.c` were moved whole to `arch/ia32/mm`
  rather than split into generic/arch halves in P1; split with P2/P3 memory
  locking work. `mm/dma.c`, `mm/vmalloc.c`, `mm/pagefault.c`, `mm/hugepage.c`
  remain generic using the overlay APIs.
* `arch/ia32/time/{timer.c,clock.c}` remain whole (hardware + generic tick/
  timekeeping mixed); split when per-CPU timers are introduced (P5).
* ACPI MADT CPU/IOAPIC topology parsing remains in `driver/acpi/tables.c`;
  move to `arch/ia32/acpi` with AP bring-up (P6) and fix the SCI/GSI issues
  found by the audit there.
* `bootinfo.h`/bootfs/BCB headers remain in generic `include/` for the BIOS
  bootloader; move/version with the boot protocol/AP-trampoline work.
* `task_struct_t`/`mm_struct_t` still embed i386 fields (`mmu_state_t`,
  kernel_esp/FPU/TLS); opaque `arch_thread_t`/`arch_mm_t` extraction is P1c
  follow-up and do not enable concurrency before it.
* `arch/ia32/boot/stage2.c` still includes `include/bootinfo.h`; stage2 CFLAGS
  use `-I include` (no arch overlay); moving bootinfo requires adding the
  arch include to stage2 flags.
* Audit/design docs (`smp-preempt-audit.md`, `arch-ia32.md`) retain baseline
  pre-P1 paths as evidence; this progress file is authoritative for the
  current tree.

## P2 — concurrency primitives and first IRQ-shared locks

Delivered in the P2 commit:

* **Arch primitives:** `arch/ia32/include/arch/atomic.h` (`atomic_t`, lock
  add/sub/inc/dec/xadd/cmpxchg/xchg, barriers, `arch_cpu_relax`),
  `arch/ia32/include/arch/percpu.h` + `arch/ia32/cpu/percpu.c` (CPU0 static
  `cpu_local[]`, `arch_cpu_id()==0`, `arch_this_cpu()`), generic
  `include/kernel/{atomic,percpu,preempt}.h` and `kernel/preempt.c`
  (`preempt_count`, `in_atomic`, `in_interrupt`, `might_sleep`).
* **Locking:** `include/kernel/spinlock.h` ticket spinlocks with
  preempt-disable, irqsave/restore, trylock and debug magic/owner/class;
  `include/kernel/lockdep.h` + `kernel/lockdep.c` lockdep-lite (order,
  identity/LIFO, IRQ-without-irqsave checks, selftest; `CONFIG_DEBUG_LOCKS`
  enabled); `include/kernel/mutex.h` + `kernel/mutex.c` sleepable mutex;
  `include/kernel/wait.h` + `kernel/wait.c` lock-backed waitqueue primitives
  (`waitq_*`); `include/kernel/refcount.h` atomic refcount.
* **First lock conversions:** global ticket locks around all `mm/buddy.c`
  allocator state, slab caches (`kalloc/kfree/add_slab/slab_stats`),
  `kernel/kmsg.c` ring access, and `lib/printk.c` whole-line output.
  Class order: SLAB(75) -> BUDDY(80) -> PRINTK(119) -> KMSG(120);
  MUTEX(40)/WAIT(45) exist for primitives.
* **Selftest:** `kernel/concurrency_selftest.c`, called from `kernel_main`
  after `sched_init`: atomics/refcount/spinlock+irqsave/trylock/mutex/
  waitqueue/preempt-count and lockdep order selftest.  Expected markers:
  `[CONC] selftest PASS ...` and, in debug builds,
  `[LOCKDEP] order selftest PASS (violations=1)`.
* **Config:** `CONFIG_DEBUG_LOCKS=1` is now accepted and builds the lockdep
  kernel; `CONFIG_SMP=1`, `CONFIG_PREEMPT!=none`, `CONFIG_SMP_BRINGUP_BKL=1`
  remain gated.  `tools/test_p0.sh` no longer expects DEBUG_LOCKS=1 to fail;
  `tools/check_arch_boundary.sh` now knows the P2 arch files.

### P2 verification record

Run: `P2_MATRIX=1 P2_DEBUG_MATRIX=1 bash tools/test_p2.sh` — **PASS (9
checks)**.

* Config: defaults unchanged, `CONFIG_DEBUG_LOCKS=1` accepted, SMP/PREEMPT/
  BKL still rejected; arch boundary PASS.
* Default build: clean kernel + initramfs/image, validate PASS; boot reaches
  `[KERNEL] Initialization complete` with `[CONC] selftest PASS` and no
  `[LOCKDEP]` warnings (disabled build prints `[LOCKDEP] disabled`).
* Default model matrix: `486`, `pentium`, `pentium3`, `qemu32`, `max` all PASS
  with no lock/atomic/selftest warnings in matrix logs.
* DEBUG_LOCKS build: clean lockdep kernel + image; boot reaches init with
  `[LOCKDEP] order selftest PASS (violations=1)` and `[CONC] selftest PASS`;
  no lock-order/identity/IRQ violations, no `[ATOMIC] might_sleep` warnings.
* DEBUG_LOCKS model matrix: all five models PASS with lockdep enabled and no
  warnings in the matrix logs (buddy/slab/printk/kmsg exercised by boot,
  modules and swap).
* Default kernel restored at end of test.  Final kernel SHA-256
  `bb20d90e90b8bf398568c6545cfd0840f00677ea389504e3a2e81d070012b98f`,
  image SHA-256 `4c8fbd5bb61b2068d0e42c33870c454136e4353687bde9ac4eb01ba5578595e0`
  (`build/p2-baseline.txt`; logs `build/p2-*`, `build/matrix-*`).

### P2 deviations / follow-ups (P3+)

* Only buddy, slab, kmsg and printk are converted.  `mm/dma.c`,
  `mm/highmem.c`, kernel page tables/resource tables, VFS, IPC, event/AIO,
  networking, drivers, scheduler and waitqueues still use the old implicit
  IF=0/sleep_on model; P3 converts them using the new APIs.
* New `mutex`/`waitq` primitives are selftested but the legacy
  `sleep_on`/`wake_up` and all existing waiters are not yet migrated
  (P3).  `mutex_lock`/`mutex_unlock` currently wake a waiter under the
  internal lock and rely on UP/non-preempt scheduling; P3 adds the full
  condition/wait protocol and per-CPU remote wake handling.
* `irq_enter()/irq_exit()` exist but are not yet wired into the real IRQ
  entry path; doing so requires moving `schedule()` out of `timer_isr` and
  the EOI/preemption rework in P4 (otherwise IRQ nesting would leak across a
  context switch).
* `might_sleep()` currently only reports under `CONFIG_DEBUG_LOCKS`; no
  sleeping API is called under spinlocks in the converted paths (boot and
  matrix debug runs are clean).  Full atomic-context audit is P3/P4.
* Lockdep-lite is an order/identity/IRQ-state checker, not a dependency-graph
  or held-lock cycle detector; per-CPU lockdep state is static and CPU0 only.
* Per-CPU data is CPU0-only (`arch_cpu_id()` returns 0, `cpu_local[]` static);
  `current`, TSS/GDT/LAPIC/timers remain global.  Per-CPU selection and
  `current` conversion are P5.
* `CONFIG_DEBUG_LOCKS` changes `lockdep`/magic checks but not the ABI.

## P3 — lock coverage (in progress)

### P3.1 — waitqueues + scheduler/tasklist core (done)

Delivered in the P3.1 commit:

* **Lock-safe legacy wait queues:** `wait_queue_head_t` now owns a ticket
  spinlock (`LOCK_CLASS_WAIT`, 115); `init_waitqueue_head()` initializes it.
  `sleep_on()` registers the stack waiter and marks the task `TASK_BLOCKED`
  under the queue lock, drops it before `schedule()`, then cleans up under the
  lock.  `wake_up()` removes/clears waiters and wakes each task under the
  queue lock via `sched_wake_task()`.  No waiter node is left wakeable after
  `sleep_on()` returns.  `task->wait`, `timer_wq`, `select_wq`, `lock_wq`,
  pipe/event/tty/char/AHCI/net queues all use the same initializer.
* **Scheduler/tasklist core lock:** `sched_lock` (`LOCK_CLASS_SCHED`, 118)
  protects `task_list`, `next_pid`, `current`/task-state transitions,
  scheduler class/accounting updates, `pick_next_task()` and task lookup.
  `add_task`, `remove_task`, `find_task_by_pid`, `sched_reserve_pid`,
  `alloc_task` pid assignment and the `pick_next_task()` wrapper take it with
  irqsave.  `schedule()` holds it across reap collection/pick/state/
  `current`/TSS/CR3/TLS/FPU/debug-reg updates, drops it **before**
  `switch_to()` and before freeing reaped tasks.  `reap_thread_zombies_locked`
  moves zombie tasks to a local list; `free_reaped_tasks` runs destructors
  outside the lock (closing files/wait queues must not nest in sched lock).
* **Lock order:** waitqueue (115) -> sched (118); mutex internal wait lock is
  116.  `sched_wake_task`/`sched_block_current` are the only task-state hooks
  taken under a waitqueue lock; `find_task_by_pid` is not called under sched
  lock.
* **Stress test:** `tests/user/p3_stress.c` runs as a custom `/init`
  (initramfs) and exercises 12 rounds of fork/exit/usleep/wait, blocking
  pipe read/write (4096 bytes each), pause woken by 3 SIGUSR1 signals, 8
  select(0) timer waits and a 15 ms nanosleep; prints `P3STRESS PASS (0
  failures)` and powers off via reboot.  `tools/test_p3.sh` builds it with
  the musl toolchain, creates a custom initramfs/image, and runs it on both
  default and `CONFIG_DEBUG_LOCKS=1` kernels, then runs optional model
  matrices and restores the default kernel/initramfs/image.

### P3.1 verification record

Run: `P3_MATRIX=1 P3_DEBUG_MATRIX=1 bash tools/test_p3.sh` — **PASS (9
checks)**.

* Config defaults unchanged; SMP/PREEMPT/BKL still gated; arch boundary PASS;
  default clean build/image/validate PASS.
* Default stress boot: `P3STRESS BEGIN`, `P3STRESS PASS (0 failures)`,
  `[CONC] selftest PASS`; no lockdep/atomic/panic markers.
* Default model matrix: all 5 models PASS with no lock warnings.
* DEBUG_LOCKS stress boot: `P3STRESS PASS (0 failures)`,
  `[LOCKDEP] order selftest PASS (violations=1)`, `[CONC] selftest PASS`;
  no lock-order/identity/IRQ violations or `[ATOMIC]` warnings during the
  fork/pipe/signal/sleep stress.
* DEBUG_LOCKS model matrix: all 5 models PASS with no lock warnings.
* Default kernel/image restored at end.  Kernel SHA-256
  `e4d03ccfadbfae508b21c58f575a942f4f190d82a3e943cc02813f3dcbc89186`,
  image SHA-256 `3cc7a40e9577f4ac81142ec272f603b3b2de9aa9cb93ec4b504fc7c2e0a6f95d`,
  stress init SHA-256 `8ed3a66597d994eb19521bc48dc812dd5a5e6f85dea3b7c5340b6627661d2121`
  (`build/p3-baseline.txt`; logs `build/p3-*`).

### P3.2 — timer tick/accounting + task-list reader snapshots (done)

Delivered in the P3.2 commit:

* **Timer tick/accounting under lock:** `timer_tick()` now scans the task list,
  ages READY tasks and decrements ITIMER_REAL/VIRTUAL/PROF counters under
  `sched_lock`; expired timer signals are collected into a bounded local
  array and sent only after dropping the lock (send_signal looks up the task
  and wakes wait queues).  `sched_tick()` holds `sched_lock` across vruntime/
  slice/accounting and `sched_update_min_vruntime()` (its only caller).
* **Raw task-list walk helpers:** `tasklist_lock_irqsave()` /
  `tasklist_unlock_irqrestore()` expose the tasklist/scheduler lock for raw
  readers (same lock as `sched_lock` for now; no lookup/send/schedule while
  held; P5 splits domains).  `find_task_by_pid()`/add/remove/pid stay as in
  P3.1.
* **Signal/task-list snapshots:** `signal_queue_info()` counts queued signals
  under the tasklist lock; `send_signal_group()`/`send_signal_all()` and all
  `sys_kill()` branches snapshot matching target pids under the lock and call
  `send_user_signal()` only after dropping it.  `sys_kill` preserves
  EPERM/ESRCH and pid=0/-1/<-1/tgid selection semantics (targets capped at
  1024 per call; see deferred note).  `pidns_find_tgid()`/`pidns_find_tid()`
  non-root scans take the tasklist lock.
* **Stress additions:** `tests/user/p3_stress.c` now also runs 3
  `setitimer(ITIMER_REAL)` children (5 ms first expiry, 2 ms repeat, 2
  SIGALRM handler wakeups each) and 3 `kill(0, SIGUSR1)` rounds targeting
  parent + 4 children (20 ms settle, each child pauses until the group
  signal).  It still runs the P3.1 fork/exit/usleep/wait/pipe/pause/select
  phases and prints `P3STRESS PASS (0 failures)`.

### P3.2 verification record

Run: `P3_MATRIX=1 P3_DEBUG_MATRIX=1 bash tools/test_p3.sh` — **PASS (9
checks)**.

* Default stress boot: `P3STRESS PASS (0 failures)` incl. ITIMER_REAL and
  kill(0) phases; no lockdep/atomic/panic markers.
* DEBUG_LOCKS stress boot: `P3STRESS PASS (0 failures)`,
  `[LOCKDEP] order selftest PASS (violations=1)`; no lock-order/identity/IRQ
  or `[ATOMIC]` warnings during timer-signal collection, group kill,
  wait/sleep and scheduler locking.
* Default and DEBUG_LOCKS model matrices: all five models PASS, no lock
  warnings.
* Kernel SHA-256 `19ec69823cebdbcb49b5148d3d73a37686ab6a2e1fd56977445922b33e84ff57`,
  image SHA-256 `3503f7bbd686c25a2a11f5c873cecfd3017a3ec9d55773579c8663e56f5a68ab`,
  stress init SHA-256 `a0649c60fe9a900f9a8cdd109028895aa9eee17ad2e8e1bec6b3cd01e251d9a0`
  (`build/p3-baseline.txt`; logs `build/p3-*`).

### P3.2 deviations / remaining P3 work

* `send_signal_info()` and signal delivery still mutate/read
  `pending`/`sigqueue`/`sighand` without a per-task signal lock; a signal
  lock and pending-queue refcount/wake protocol is P3.3.  Snapshot target
  arrays are capped at 1024 pids (additional tasks beyond the cap are not
  signalled by one call; to be replaced by refcounted task lists in P3.3/P5).
* `timer_tick()` still calls subsystem tick hooks (`serial_tty_tick`,
  `acpi_tick`, `futex_timeout_tick`, `posix_timer_tick`, `net_timer_tick`,
  `perf_timer_tick`, `vfs_poll_wakeup`) outside its lock; their state locks
  are part of P3.3+.
* Exit/reap handshake, `process.c`/signal-delivery `task_list_head()` raw
  readers, `cgroup`/`futex`/`sysvipc`/`posix_timer`/`syscall` iterations and
  `pidns_table` state remain for P3.3.
* MM/VMA/pagecache/swap, VFS/files/pipe/events/block, IPC/AIO/net/futex/PI/
  ptrace and remaining drivers/console/panic are still pending (P3.4+).

### P3.1 deviations / remaining P3 work

* Condition checks remain outside the waitqueue lock (legacy callers still
  rely on IF=0 for the check/sleep atomicity); full condition-lock +
  `TASK_WAKING`/refcounted-waiter protocol is required before P4 preemption
  and P5 SMP.  Waiters are still stack nodes (removed before return).
* `timer_tick()`, signal/kill paths, `task_list_head()` raw iterations
  (signal/process/pidns/cgroup/futex/sysvipc/posix_timer/syscall) and
  `find_task_by_pid()` returning an unpinned pointer are not fully locked;
  P3.2 covers timer tick, signals, exit/reap handshake and task-list readers.
* MM/refcounts/VMA/page tables/pagecache/swap (P3.2), VFS/files/pipe/events/
  block (P3.3), IPC/AIO/net/perf/futex/PI/ptrace (P3.4), and remaining
  drivers/console/panic (P3.5) are still pending; P3 is not complete.
* `sched_lock` is one combined tasklist+scheduler lock in P3.1 (class 118,
  "outer" tasklist class is not separately modeled yet); P5 splits
  tasklist/pid/rq with per-CPU runqueues and pins lookup results.
* `wake_up()` takes `sched_lock` once per waiter while holding the queue
  lock; fine for UP/P3.1, optimize/hand-off in P5.

### P3.3 — signal-state lock for send/pending/queue/wait syscalls (done)

Delivered in the P3.3 commit:

* **Signal lock:** new `LOCK_CLASS_SIGNAL=112` (`signal_lock_irqsave()` /
  `signal_unlock_irqrestore()` in `kernel/signal.c`, public in
  `kernel/signal.h`).  It is outer to tasklist/sched (118) and waitqueue
  (115), and inner to future IPC/event classes (110).  RT siginfo nodes are
  allocated *before* taking the lock and freed *after* dropping it;
  `signal_queue_info_locked()` only counts/links under the lock.
* **Send path:** `send_signal_info()` preallocates an RT siginfo node, takes
  the signal lock, and calls `send_signal_info_locked()` (find_task_by_pid,
  permission/disposition checks, queueing, pending bit, SIGCONT/SIGSTOP
  state transitions and wakeups all under the lock).  `send_sigchld_info` has
  a locked variant used for nested SIGCONT/SIGCHLD sends; public wrapper takes
  the lock.  `signal_pending_deliverable()` reads pending/blocked under the
  lock.
* **Queue/consume paths:** `signal_queue_flush()` detaches nodes under the
  lock and frees them outside; `signal_dequeue_siginfo()`/`_locked()` remove
  one queued siginfo and update the real-time pending bit atomically, freeing
  the node outside the lock.
* **Signal syscalls:** `rt_sigaction` old/new action copies read/update
  `sighand` under the lock with user copies outside; `rt_sigprocmask`,
  `rt_sigpending`; `pause`, `sigsuspend` setup/restore, condition checks;
  `sigtimedwait_common` pending consume/dequeue under the lock with sleep
  outside; `sigreturn_force_segv` pending set.  `do_signal()` dequeues through
  the locked helper.
* **Stress addition:** `tests/user/p3_stress.c` runs 2 `sigtimedwait` rounds
  on blocked `SIGRTMIN+1` (child sends the queued RT signal after 5 ms;
  parent waits up to 2 s and checks siginfo/signo, then unblocks), in addition
  to the ITIMER_REAL, kill(0), pause, pipe, wait and fork phases.

### P3.3 verification record

Run: `P3_MATRIX=1 P3_DEBUG_MATRIX=1 bash tools/test_p3.sh` — **PASS (9
checks)**.

* Default stress boot: `P3STRESS PASS (0 failures)` including RT sigtimedwait;
  no lockdep/atomic/panic markers.
* DEBUG_LOCKS stress boot: `P3STRESS PASS (0 failures)`,
  `[LOCKDEP] order selftest PASS (violations=1)`; no lock-order/identity/IRQ
  or `[ATOMIC]` warnings across signal send/queue/dequeue, ITIMER, group kill,
  pause/select and scheduler/waitqueue locks.
* Default and DEBUG_LOCKS model matrices: all five models PASS, no lock
  warnings.
* Kernel SHA-256 `4c7b21edb4533d0373ef5f6883dd4a4544aaea6c67d144da13557cd22d0faa5a`,
  image SHA-256 `062b6b7326a97fcc7a1e51e8098a6b0786682e12eeb73f85f72236ce7d75ca9b`,
  stress init SHA-256 `07212551946cddf19c0db22fb38115611ca05baa29696be337d5ecd08bd37379`
  (`build/p3-baseline.txt`; logs `build/p3-*`).

### P3.3 deviations / remaining P3 work

* `do_signal()` still clears `task->pending`/reads handler/blocked fields and
  builds signal frames outside the signal lock; `event.c` signalfd,
  `rseq.c`, `ptrace.c`, `seccomp.c`, `arch/ia32/entry/trap.c` and some
  `syscall.c` pending reads/writes are not yet converted.  Full delivery
  locking (copy handler state under lock, user frame setup outside, avoid
  holding signal lock across do_exit/schedule/user copies) is P3.4.
* Signal delivery can call `do_exit`/`schedule`/user-copy paths, so the
  signal lock is deliberately not held across those; task refs and a
  `TASK_WAKING`/condition protocol remain P3.4/P5 work.
* Exit/reap handshake and remaining task-list readers (`process.c` exit
  group/children/wait loops, signal delivery task-list loops, cgroup/futex/
  sysvipc/posix_timer/syscall) remain; P3.4 continues this.
* `pidns_table` state, MM/VMA/pagecache/swap, VFS/files/events/block,
  IPC/AIO/net/futex/PI/ptrace and remaining drivers/console/panic are still
  pending (P3.4+).
* `pidns_test`/event/signalfd regression should be covered when P3.4
  converts their pending/sigqueue accesses.

### P3.4 — signal delivery path + external pending consumers (done)

Delivered in the P3.4 commit:

* **Locked pending helpers:** `signal_pending_mask()`, `signal_raise_pending()`,
  `signal_take_pending()` and `signal_take_deliverable()` (take pending bit +
  dequeue siginfo atomically under the signal lock, free the dequeued node
  after dropping it; `signal_take_deliverable` also checks the blocked mask
  and returns -1/0/1 so callers can refill default siginfo).
* **`do_signal()` delivery path:** signal selection/consume uses
  `signal_take_deliverable()`; ptrace restart sets the replacement pending
  bit via `signal_raise_pending()`; handler lookup, `SA_RESETHAND` reset,
  handler flags/mask/restorer snapshot and `sigsuspend_active` handling are
  done under the signal lock; the final `blocked |= add` and STOP state field
  updates take the lock.  User-frame construction, user copies, ptrace stop,
  `do_exit`, `schedule` and `wake_up` run outside the signal lock.
* **sigreturn blocked masks:** `sys_sigreturn` / `sys_rt_sigreturn` restore
  `current->blocked` (and altstack on rt frame) under the signal lock after
  user-frame copies.
* **External pending consumers:** signalfd read consumes via
  `signal_take_pending` and poll checks via `signal_pending_mask`; `rseq`
  SIGSEGV, ptrace SIGSTOP, seccomp SIGSYS and trap exception pending sets use
  `signal_raise_pending`; legacy `signal`/`sigaction`/`sigprocmask`/
  `sigsuspend`/`sigpending` and `sys_idle` in `syscall.c` use the signal lock
  helpers with user copies outside.

### P3.4 verification record

Run: `P3_MATRIX=1 P3_DEBUG_MATRIX=1 bash tools/test_p3.sh` — **PASS (9
checks)** with the same stress image (existing pause/SIGUSR1 handler frames,
ITIMER_REAL delivery, kill(0), sigtimedwait/RT and signal masks exercise the
delivery path).

* Default and DEBUG_LOCKS stress: `P3STRESS PASS (0 failures)`.
* DEBUG_LOCKS: `[LOCKDEP] order selftest PASS (violations=1)`; no lock
  warnings or `[ATOMIC]` reports through handler delivery/sigreturn/RT wait.
* Default and DEBUG_LOCKS model matrices: all five models PASS.
* Kernel SHA-256 `f6e73d7ee328cb9b0ae0ce192ef1c7da3fe4dd1f5ef20195c342b06ce9c7468d`,
  image SHA-256 `d9e27fd5f645e95455f13db694200fae20465f9aa544db6602c98583bd4f088e`,
  stress init SHA-256 `07212551946cddf19c0db22fb38115611ca05baa29696be337d5ecd08bd37379`
  (`build/p3-baseline.txt`; logs `build/p3-*`).

### P3.4 deviations / remaining P3 work

* `do_signal()` still updates `task->state` for STOP under the signal lock
  (scheduler reads task state under `sched_lock`); STOP/READY state locking
  and the exit/reap handshake are P3.5.  `altstack` fields read in do_signal
  and `sys_sigaltstack` writes remain outside the signal lock.
* `sys_tkill`/`sys_tgkill`/`sys_rt_tgsigqueueinfo` and similar callers still
  read task state/sighand without pinning; exit/reap and remaining
  `task_list_head()` readers (`process.c` exit group/children/wait loops,
  pidns kill-all/table, cgroup/futex/sysvipc/posix_timer/syscall) are P3.5.
* `signal_pending_deliverable()` is called from futex/sysvipc/aio/event code
  that does not yet hold higher-class subsystem locks; when those are
  converted (P3.6+) verify SIGNAL=112 ordering (or use pending helpers
  outside their locks).
* MM/VMA/pagecache/swap, VFS/files/pipe/events/block, IPC/AIO/net/futex/PI/
  ptrace and remaining drivers/console/panic are still pending (P3.5+).
* No new stress phase was needed for P3.4 (the existing signal handler /
  sigtimedwait phases cover the delivery path); the init hash is unchanged.

### P3.5 — remaining read-mostly task-list readers (done)

Delivered in the P3.5 commit:

* **cgroup:** `cg_has_tasks`, tasks/procs generation (snapshots ids under the
  tasklist lock, formats/allocates outside it), `cgroup.procs` migration and
  freezer wait-tick resets take the tasklist lock around task-list walks.
* **POSIX timers / SysV IPC / futex PI:** `posix_timer_owner_ticks` aggregate
  scan, `sem_clear_undo`, SysV sem waiters count and `futex` `pi_recompute`
  boost scan take the tasklist lock.
* **syscall/process readers:** `sys_getpriority`, `sys_setpriority` pgrp/uid
  loops, legacy `ioprio_set/get` loops, `count_user_procs`, fork/clone
  RLIMIT_NPROC counts and `process_group_in_session` take the tasklist lock.
* **pidns kill-all:** `pidns_kill_all` snapshots target pids under the
  tasklist lock and sends SIGKILL after dropping it.
* **Stress:** `tests/user/p3_stress.c` adds `sysinfo()` procs count and
  `getpriority(PRIO_PGRP)`/`setpriority(PRIO_PGRP)` calls, exercising the
  converted syscall/process readers in addition to all prior signal/timer/
  wait/pipe phases.

### P3.5 verification record

Run: `P3_MATRIX=1 P3_DEBUG_MATRIX=1 bash tools/test_p3.sh` — **PASS (9
checks)**.

* Default and DEBUG_LOCKS stress: `P3STRESS PASS (0 failures)`.
* DEBUG_LOCKS: `[LOCKDEP] order selftest PASS (violations=1)`; no lock
  warnings or `[ATOMIC]` reports across the new task-list reader paths.
* Default and DEBUG_LOCKS model matrices: all five models PASS.
* Kernel SHA-256 `6840c3c2f34240cd246a868c788cd17066c107bcc09603c07c3f4ca5a3bd840f`,
  image SHA-256 `f38f4089dd56373c42aafc4bb314e20a669d3addeaf2062c7939237d63a23d2b`,
  stress init SHA-256 `b289ffca34ff26811fd73b9a936f191bdadb4555da4f38be688959ed9cb7d38a`
  (`build/p3-baseline.txt`; logs `build/p3-*`).

### P3.5 deviations / remaining P3 work

* The two task-list walks in `do_exit_common` (exit_group thread teardown and
  fatal-signal/thread-group teardown) still iterate without the tasklist lock
  because their bodies perform `robust_list_walk`, user copies, mm puts and
  wakeups; exit/reap handshake + children-list/wait4/waitid locking is P3.6.
* `task_list_head()` is now used under a lock everywhere except those exit
  loops; remaining readers of `task->children` (wait4/waitid, exit reparent)
  and `pidns_table` state are P3.6.
* Task lookups still return unpinned pointers (P5 refs); scheduler state
  transitions (STOP/READY/ZOMBIE) need consistent sched-lock coverage in
  P3.6/P5.
* MM/VMA/pagecache/swap, VFS/files/events/block, IPC/AIO/net/futex/PI/
  ptrace and remaining drivers/console/panic are still pending (P3.7+).

### P3.6 — exit-group/exec state locks, resource/DMA IRQ-shared state (done)

Delivered in the P3.6 commit:

* **Scheduler state helpers:** `sched_set_state()`, `sched_mark_zombie()`,
  `sched_set_exit_code()` (all take `sched_lock` with irqsave).  Used for
  exit-group sibling state, exec thread teardown, final do_exit zombie state,
  vfork wakeup, and signal STOPPED->READY transitions (the latter under the
  signal lock, order 112 -> 118).
* **Exit-group / exec task-list snapshots:** the `do_exit_common()` group
  teardown loop and the exec sibling-teardown loop collect task pointers
  under `tasklist_lock` (cap 256), then run robust-list walk,
  user-clear-tid copy, `mm_put_task` and wakeups outside the lock; zombie
  state/exit-code writes use the sched helpers.  No task-list walk runs with
  user copies/destructors under the tasklist lock.
* **Resource/DMA locks:** `kernel/resource.c` uses `resource_lock`
  (`LOCK_CLASS_RESOURCE=100`, irqsave) for IRQ/DMA ownership claim/release/
  alloc and owner reads; `mm/dma.c` uses `dma_lock` (`LOCK_CLASS_DMA=76`,
  irqsave) for the bounce-pool slot map, including `dma_bounce_free_pages`.
  No raw `irq_save` remains in those files.
* **Stress addition:** `tests/user/p3_stress.c` runs two fork+`execl("/bin/echo")`
  rounds and requires the child to terminate normally (WIFEXITED), exercising
  the exec group snapshot and exit_group teardown.  All prior signal/ITIMER/
  kill/RT/sysinfo/priority/wait/pipe phases remain.

### P3.6 verification record

Run: `P3_MATRIX=1 P3_DEBUG_MATRIX=1 bash tools/test_p3.sh` — **PASS (9
checks)**.

* Default and DEBUG_LOCKS stress: `P3STRESS PASS (0 failures)`.
* DEBUG_LOCKS: `[LOCKDEP] order selftest PASS (violations=1)`; no lock
  warnings or `[ATOMIC]` reports through exec/exit_group, signals/timers,
  sysinfo/priority and all prior phases.
* Default and DEBUG_LOCKS model matrices: all five models PASS.
* Kernel SHA-256 `215ff39f5c558a72277b0065b177494ce42d098d9439bf47dd14b8e761b679b7`,
  image SHA-256 `7b712679a033606c2b2d444e536f8c511b2198d35459ec9c37e1689b180f5483`,
  stress init SHA-256 `b2d3fbb4d0672ed939b52e641a1b437565ad5c3bc37b54b92473d92a89d2d08d`
  (`build/p3-baseline.txt`; logs `build/p3-*`).

### P3.6 deviations / remaining P3 work

* Exit/reap handshake is **not complete**: `do_exit_common()` children
  reparent/auto-reap loop, `wait4()`/`waitid()` scans of `parent->children`
  and child reaping, `fork` error cleanup and the scheduler zombie sweep/free
  protocol still run without a children-list lock; task lookups still return
  unpinned pointers (P5 refs).  P3.7 covers these.
* The group/exec snapshot cap is 256 tasks; a group larger than that would
  leave siblings unmarked in one pass (to be replaced by refcounted task
  pinning in P3.7/P5).
* `pidns_table` state (`pidns_create`/`parent`/`alloc_nr`/`mark_dead`) remains
  unlocked; task-state writes in wait4 stop/continue reporting and other
  rare paths still need the sched helpers.
* `mm/highmem.c` still uses nested irq_save slots (needs per-CPU/refcounted
  kmap in P5/P6); AHCI and other driver state, pagecache/VMA/swap, VFS/files/
  events, IPC/AIO/net/futex PI/ptrace and console/panic remain P3.7+.
* Exec child completion is checked as WIFEXITED (not exact exit code) because
  the busybox echo child in this initramfs can return non-zero; exec itself
  runs and the parent reaps it normally.

### P3.7 — children-list lock and exit/reap/children handshake (done)

Delivered in the P3.7 commit:

* **Per-parent `children_lock`** (`LOCK_CLASS_CHILDREN=6`, outermost):
  added to `task_struct_t`, initialized for the kernel task and every
  allocated task.  `task_children_add()` / `task_children_del()` wrap
  sibling-list insertion/removal under the parent's lock.
* **Exit/reparent:** `do_exit_common()` snapshots its children under
  `task->children_lock`, then (outside the lock) handles ptrace detach,
  auto-reaps zombie children, sends pdeathsig, finds init/subreaper and moves
  surviving children with `task_children_del`/`task_children_add`; the exiting
  leader removes itself from its parent's children list under the parent's
  lock.  Reparenting now links into the reaper's list atomically with its
  `children_lock`.
* **Wait/reap:** `sys_wait4()` and `sys_waitid()` snapshot `parent->children`
  under the children lock each loop iteration (cap 512), scan the snapshot,
  and reap through `task_children_del` + `remove_task` + `free_task` outside
  the children lock.  `fork` adds children through `task_children_add`;
  `fork_cleanup_failed` removes via the parent helper.
* **Ptrace:** trace-child, attach and restore-parent sibling moves use the
  parent helpers (no raw `list_del/list_add_tail` on task children lists).
* **Stress additions:** two orphan rounds (child exits, grandchild reparented
  to PID 1 and reaped by `waitpid(-1)` with status 42) and two zombie
  auto-reap rounds (grandchild exits before its parent; parent exit reaps the
  zombie; `waitpid(-1, WNOHANG)` returns ECHILD), plus all prior phases.

### P3.7 verification record

Run: `P3_MATRIX=1 P3_DEBUG_MATRIX=1 bash tools/test_p3.sh` — **PASS (9
checks)**.

* Default and DEBUG_LOCKS stress: `P3STRESS PASS (0 failures)` including
  reparent/auto-reap and exec/exit_group.
* DEBUG_LOCKS: `[LOCKDEP] order selftest PASS (violations=1)`; no lock
  warnings or `[ATOMIC]` reports.
* Default and DEBUG_LOCKS model matrices: all five models PASS.
* Kernel SHA-256 `15b157f634e62bb34d8c8bd7c3c1c8ec3d6cc2687468053f264710ec47cdb785`,
  image SHA-256 `e82c401ec7e351123dbad43f60fd4e66a26599e510c8bdf6f858e89108d21bdc`,
  stress init SHA-256 `bc62c1128089784f44595654bf0f543d7c2d4ad3d5e35fe405ba8b0f159f1ecc`
  (`build/p3-baseline.txt`; logs `build/p3-*`).

### P3.7 deviations / remaining P3 work

* Children/wait snapshots return unpinned `task_struct` pointers (safe on
  UP/IF=0; P5 must add task refs/pinning and revalidate after sleeping).
  Snapshot caps are 256 (exit) / 512 (wait); larger sets are not fully
  handled in one pass.
* `pidns_table` state (`pidns_create`/`parent`/`alloc_nr`/`mark_dead`) is
  still unlocked; `sys_tkill`/`tgkill`/`rt_sigqueueinfo` task reads are not
  pinned; wait stop/continue flag updates still use direct task writes.
  P3.8 covers pidns/task-state leftovers.
* `mm/highmem.c` retains nested irq_save kmap slots (needs per-CPU kmap in
  P5/P6); AHCI/driver state, pagecache/VMA/swap, VFS/files/events, IPC/AIO/
  net/futex PI/ptrace and console/panic remain P3.8+.

### P3.8 — pidns table lock and remaining task-state transitions (done)

Delivered in the P3.8 commit:

* **PID namespace table lock:** `pidns_lock` (`LOCK_CLASS_PIDNS=113`, between
  signal 112 and waitqueue 115).  `pidns_root_id()` publishes Root only after
  initializing entry 0 under the lock; `pidns_create`, `pidns_parent`,
  `pidns_alloc_nr`, requested-TID `next_nr` updates,
  `pidns_is_dead`/`mark_dead` all take it.  `pidns_init_child_tids`,
  `pidns_find_tgid/tid`, `pidns_nr_in/tgid_in` and `pidns_kill_all` remain
  task-list/lock-reader paths; callers must not hold pidns lock across them.
* **Ptrace state transitions:** ptrace tracee exit/release, resume, attach
  STOPPED->READY, KILL and DETACH use `sched_set_state()` so task state is
  changed under `sched_lock`; signal STOPPED/READY transitions were already
  converted in P3.6.
* **Stress addition:** a child unshares `CLONE_NEWPID`, forks a grandchild
  (namespace PID 1) which exits 55 and is reaped with `waitpid(-1)`; exercises
  `pidns_create`/`pidns_alloc_nr`/table locking and namespace teardown (skipped
  without failing if unshare is denied), plus all earlier phases.

### P3.8 verification record

Run: `P3_MATRIX=1 P3_DEBUG_MATRIX=1 bash tools/test_p3.sh` — **PASS (9
checks)**.

* Default and DEBUG_LOCKS stress: `P3STRESS PASS (0 failures)`.
* DEBUG_LOCKS: `[LOCKDEP] order selftest PASS (violations=1)`; no lock
  warnings or `[ATOMIC]` reports (including the pidns root/child path).
* Default and DEBUG_LOCKS model matrices: all five models PASS.
* Kernel SHA-256 `a15368ce7a0e9342af4c513b88bb5e457db667bdb4c629d4f64b1b9a037cc769`,
  image SHA-256 `f3b4ee2844d0719df9ee2269b1d85504deb458b66c7847fb2279d3203c075d7c`,
  stress init SHA-256 `434349ea2445b07f08ff980147cbe020ff611783bbb35956a518f8d7c984ea62`
  (`build/p3-baseline.txt`; logs `build/p3-*`).

### P3.8 deviations / remaining P3 work

* Task lookups still return unpinned pointers; `sys_tkill`/`tgkill`/
  `rt_sigqueueinfo` read task state/sighand without refs; wait stop/continue
  flags (`stop_reported`/`continued`) are direct writes; per-CPU/task pinning
  is P5.  PID namespace group/session edge translation remains incomplete as
  documented in `docs/syscall-plan.md`.
* `mm/highmem.c` retains nested irq_save kmap slots (needs per-CPU kmap in
  P5/P6); AHCI/driver state remains.
* Core MM shared state (pagecache, VMA/mmap, page tables/COW, swap) and VFS/
  files/pipe/events/block, IPC/AIO/net/futex PI/ptrace and console/panic are
  still pending.  P3.9 starts the MM side: pagecache + VMA/mmap locking.
* P3 is not yet at its gate: all tests are green and lockdep is clean, but
  lock coverage of the remaining subsystems and a full no-raw-irq audit are
  still required before P4.

## P3.9–P8 — pending

Each Part's exact deliverables, gates and risks are in the audit plan:
§7 (P0–P8), §6.5/§6.6 (memory/AP boot), §6.8/§6.9 (locking/transitional
lock), [arch-ia32.md](arch-ia32.md) §6 (mechanical steps S0–S8).
