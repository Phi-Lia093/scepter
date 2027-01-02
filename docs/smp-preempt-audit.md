# SMP + kernel preemption: audit and staged implementation plan

Status: **audit / design only — no SMP or preemption code has been enabled.**
Baseline: `92036be` (`ipc: complete SysV IPC, AIO, events, memfd and io_uring scope`).

This document deliberately treats SMP and kernel preemption as one project:
neither can be enabled safely on its own, and enabling either before the
foundations below is a data-corruption and deadlock risk.  The companion
document [arch-ia32.md](arch-ia32.md) describes the mechanical `/arch/ia32`
split that should happen first.

## 0. Executive summary

Scepter is currently a **single CPU, non-preemptible, lockless kernel**:

* Only the bootstrap processor runs.  ACPI/MADT reports other CPUs but the
  parser only prints them (`driver/acpi/tables.c:219-330`); there is no AP
  trampoline, no INIT/SIPI, no IPI, no per-CPU timer and no CPU-id map.
* User mode is preempted by the scheduler tick.  Kernel mode is not:
  syscall and IRQ entry stubs execute `cli` and the kernel normally runs with
  `IF=0`.  `schedule()` is called cooperatively by blocking syscalls and
  directly from `timer_isr()` (`kernel/timer.c:66-128`).
* There are **no spinlocks, no atomic types, no mutexes and no per-CPU data**.
  `irq_save()/irq_restore()` (`include/cpu.h:155-171`) only protect against
  interrupts on the one CPU.  All core state — `current`, the task list, the
  scheduler, wait queues, buddy/slab, page cache, VFS, IPC tables, block
  cache, drivers and printk — is ordinary mutable global memory.
* The current timer/preemption path already contains a deliberate workaround:
  the LAPIC timer vector sends EOI *before* `timer_isr()` because
  `timer_isr()` calls `schedule()` and may switch away; the generic
  `irq_dispatch()` still sends EOI *after* the handler
  (`kernel/irq.c:294-300`).  This is exactly the kind of hidden ordering
  dependency that must be removed before SMP/preemption.
* `switch_to` swaps CR3, FPU, debug registers, TLS GDT slots and a single
  global TSS (`kernel/context.s`, `kernel/sched.c:1011-1080`,
  `kernel/cpu.c:18-175`).  All of those become per-CPU or per-thread objects.

The audit also found several concrete defects that are bugs even on one CPU
or that make the current model silently unsafe; they must be fixed before
locking work is overlaid on them.  The most important are: the computed
vmalloc range overlaps the kmap fixmap window; `page_ref_dec_or_free()` does
not decrement; page-cache invalidation can free a page that PTEs still map;
`files_put_task()` temporarily installs another task's fd table into global
`current->files`; futex waiters are not linked into `wait_node` and can be
freed by `reap_thread_zombies()`; `page_alloc_flags()` ignores most `ALLOC_*`
flags and zeroes highmem through `PHYS_TO_VIRT`; and ACPI SCI is enabled
before the APIC controller is selected, so its IRQ is never routed through
the I/O APIC.  Details and references are in §3.9, §4 (S-25..S-33) and the
fix list in §6.10.

**Recommendation:** do not add `-smp` or enable `sti` in kernel mode until the
gates in §7 are met.  Execute the work as a sequence of small, independently
revertible changes:

1. **P0**: freeze features, record a baseline, add build/test scaffolding.
2. **P1**: mechanical `/arch/ia32` split (no behaviour change).
3. **P2**: atomic/spinlock/mutex/waitqueue/preempt-count/per-CPU primitives and
   debug assertions.
4. **P3**: protect core state (scheduler, wait queues, timers, allocators,
   mm/page tables/page cache, task and file refcounts) on one CPU.
5. **P4**: UP kernel preemption, first voluntary reschedule points and then
   timer-driven preemption; fix all atomic/sleeping contexts.
6. **P5**: per-CPU CPU model, per-CPU GDT/TSS/IDT setup, per-CPU current,
   per-CPU idle task/runqueue, timer split and IPI primitives; still one CPU
   online.
7. **P6**: boot secondary CPUs into parked idle and validate startup, local
   timers, IPIs, TLB shootdown and stop/park.
8. **P7**: run user tasks on APs.  Every remaining kernel path is protected
   by real locks.  A temporary coarse lock ("BKL") is **allowed only behind
   a build flag as a bring-up scaffold** (§6.9), never as the final design.
9. **P8**: remove coarse fallback, complete fine-grained SMP, per-CPU
   scheduler/load balancing, affinity, full SMP preemption, stress.

Each phase has a gate and can be reverted independently.  There is no
"big-bang rewrite" milestone.

---

## 1. Scope and non-goals

In scope:

* SMP on x86 APIC systems, targeting QEMU `-smp 2` and `-smp 4` (design limit
  `NR_CPUS=8`), 32-bit xAPIC, flat logical destination mode, LAPIC timer per
  CPU, I/O APIC interrupt routing.
* Kernel preemption in kernel mode, initially voluntary, then tick-driven,
  with RT/FIFO/RR and CFS scheduling on multiple CPUs.
* TLB shootdown, per-CPU memory allocator/page-cache/kmap correctness,
  per-CPU time/tick accounting, task lifetime safety, cross-CPU wakeups and
  signal delivery.
* A portable kernel core behind `/arch/ia32` (see companion document).

Out of scope (explicit non-goals, do not accidentally assume them):

* x86-64/x32, x2APIC, x2APIC IPI, 64-bit entry paths, >8 CPUs, NUMA, CPU
  hotplug, CPU power management/C-states/tickless.
* A second architecture implementation.  `/arch/ia32` is an abstraction
  boundary with one implementation now; do not add function-pointer
  indirection everywhere just for a hypothetical port.
* Preempting the idle/FPU-emulation/exception-fixup paths in the first
  release; these are audited and either kept non-preemptible or excluded.
* Real-time guarantees, lock-free algorithms, RCU.  Use well-understood
  locking and handshakes first.

Hardware support rule: SMP requires APIC + ACPI MADT + local APIC timer.
Non-APIC machines (486/Pentium-era) and `-M isapc` stay **UP** and keep the
existing PIC/HPET/PIT paths.  A kernel built with SMP support must still boot
and run identically with one CPU (`-smp 1`).  `nosmp`/`maxcpus=N` options are
required for bisection.

---

## 2. How this audit was done

Read-only inspection of the tree at `92036be`:

* boot path: `boot/stage1.S`, `boot/stage2.S`, `boot/stage2.c`,
  `kernel/boot.s`, `kernel/linker.ld`, `kernel/kernel.c`;
* CPU/entry: `kernel/cpu.c`, `cpu_detect.c`, `cpu_probe.s`, `context.s`,
  `isr.s`, `trap.c`, `fpu.c`, `fpu_emu.c`, `tls.c`, `stackframe.c`,
  `stackprot.c`, `panic.c`, `clock.c`, `timer.c`;
* interrupt/timer: `kernel/irq.c`, `pic.c`, `ioapic.c`, `lapic.c`,
  `driver/acpi/tables.c`, `driver/acpi/acpi.c`;
* scheduling/lifetime: `kernel/sched.c`, `spawn.c`, `process.c`, `signal.c`;
* memory/storage: `kernel/paging.c`, `mm/mminit.c`, `mm/buddy.c`,
  `mm/slab.c`, `mm/vma.c`, `mm/pagefault.c`, `mm/pagecache.c`,
  `mm/highmem.c`, `mm/hugepage.c`, `mm/swap.c`, `driver/block/*`;
* IPC/events/VFS: `kernel/sysvipc.c`, `aio.c`, `event.c`, `io_uring.c`,
  `futex.c`, `keyctl.c`, `inotify.c`, `posix_mq.c`, `memfd.c`, `fs/vfs.c`,
  `kernel/pipe.c` (where present), `net/*`;
* build/test: `Makefile`, `tools/run.sh`, `tools/validate_image.sh`,
  `tools/check_kernel_isa.sh`, `tools/build_initramfs.sh`, `tests/user/*`.

Four independent read-only audits (boot/arch, locking/scheduler, memory/block,
IPC/VFS/build) were also commissioned; their concrete findings are folded into
the evidence below.  Nothing was run under `-smp`; `smp` is not yet a build
option.  This is a static audit plus knowledge of the existing test matrix.

---

## 3. Current state and boot/entry flow

### 3.1 Boot and initialisation

1. `boot/stage1.S` → `stage2.S`/`stage2.c` loads the ELF kernel and passes a
   `boot_info_t` pointer (E820, drive, initramfs, cmdline) in `EAX`.
2. `kernel/boot.s::_start` builds boot page tables (PAE or non-PAE), enables
   paging, enters the higher half, removes the identity map, switches to the
   boot stack, calls `kernel_main(boot)`.
3. `kernel_main` (`kernel/kernel.c:306`) runs in a fixed order:
   `cpu_init()` (GDT/TSS/IDT/PIC early), VGA/serial, `cpu_detect()`, `fpu_init()`,
   `mm_init`, `pagefault_init`, `sched_init`, `resource_init`, `cache_init`,
   drivers/timer, `acpi_init`/`acpi_enum_devices`, `interrupt_init`,
   `clock_init`, `timer_select_sched_source`, PCI, net, block, VFS,
   `spawn_init("/init")`, then `sti; hlt; schedule()` forever.
4. There is no second-CPU path anywhere.  `boot.s` assumes one stack, one BSP
   and one CR3 creation.  `stage2` knows nothing about APs.
5. The first `sti` after all setup is at `kernel/kernel.c:525/537/544`; all
   early boot and all syscall work runs with interrupts disabled.

**Consequences for SMP:** ACPI/MADT, APIC/IOAPIC and per-CPU setup must move
much earlier (at least the MADT CPU/APIC inventory and a mapped local APIC
before any AP is started).  The current late ACPI/APIC init order cannot be
kept unchanged: drivers register IRQs before the controller is switched to
APIC mode today, relying on a remap pass.  With APs, IRQ routing and per-CPU
IDT/LAPIC must be established before APs are released and before concurrent
device IRQs are possible.

### 3.2 CPU, GDT, TSS and IDT

* `kernel/cpu.c` has **one static GDT** (`gdt[GDT_ENTRIES]`, line 18), **one
  main TSS** (`tss`, line 25), **one double-fault TSS** (`tss_df`, line 31)
  and **one IDT** (`idt`, line 179).  `gdt_init()`/`tss_init()` load them once.
* `tss.esp0` is the only ring-0 stack pointer the CPU uses on ring-3→ring-0
  transitions.  `set_kernel_stack()` writes this global TSS from `schedule()`
  (`kernel/sched.c:1055-1060`).  Two CPUs would overwrite each other's
  `esp0` immediately.
* TLS slots are GDT entries 6–8 (`tls_switch()` mutates the shared GDT on
  every switch).  A per-CPU GDT is mandatory; user TLS slots must be per-CPU
  and user GS (0x33) must be saved/restored around kernel entry.
* The double-fault path uses a task gate selecting the global `tss_df` and a
  single `df_sp` stack.  On SMP each CPU needs its own #DF TSS/stack; sharing
  one task gate/TSS is unsafe.
* `isr.s` IRQ stubs save/restore `CR3` in each frame and switch to kernel
  segments.  There is no per-CPU segment/stack/percpu base.  IDT gates can be
  shared (read-only) but must be loaded on each CPU; TSS, GDT, per-CPU GS and
  IDT base are per-CPU.

### 3.3 Interrupt flow and EOI

* `irq_init()` installs 16 IRQ stubs at vectors 0x20–0x2f
  (`kernel/irq.c:251-266`, `kernel/isr.s`).
* `irq_dispatch(irq, cs)` calls the registered handler, then calls
  `interrupt_eoi(irq)` (`kernel/irq.c:294-300`).  The comment at
  `kernel/irq.c:245-248` still says EOI is after the handler.
* The LAPIC scheduler vector 0x70 has its own `lapic_timer_entry`
  (`kernel/timer.c:173-203`).  It calls `lapic_send_eoi()` **before**
  `timer_isr()` (line ~186), because `timer_isr()` calls `schedule()` and may
  switch away for a long time.  HPET timer 1 (IRQ8) and PIT IRQ0 still go
  through `irq_dispatch` (EOI after handler), so scheduling away from those
  handlers would delay EOI; the scheduler source is chosen to avoid that on
  APIC systems, but this is a fragile hidden invariant.
* `timer_isr()` (line 66) does far too much to be called from hard IRQ with
  preemption: increments the global tick, entropy, per-task accounting,
  interval/POSIX timers, network timers, perf, PC speaker, wake of
  `timer_wq`, global `vfs_poll_wakeup()`, `sched_tick()`, then `schedule()`.
  Every one of these touches global state with no lock.
* All IRQ stubs execute `cli`; handlers run with IF=0 and do not nest.
  `irq_user_return()` may deliver signals on return to user mode.  There is
  no `irq_enter/irq_exit`, no per-CPU IRQ nesting count and no `need_resched`
  deferred preemption path.
* `interrupt_init()` (`kernel/irq.c:166`) detects APIC from MADT only after
  most drivers are up; `init_apic_from_madt()` programs every IOAPIC redir
  entry with `lapic_get_id()` (the BSP's ID) as destination.  All device
  interrupts therefore target the BSP.  There is no IRQ affinity, no IPI
  vectors, no TLB shootdown IPI, no reschedule IPI, no stop/park IPI.
* `g_int_mode`, `g_irq_handlers[]`, the override table and all
  LAPIC/IOAPIC/PIC state are globals.  There is no handler registration
  serialisation once APs/IRQs are active.

### 3.4 Syscall and exception entry

* `isr128` (`kernel/isr.s`) saves a full register frame **on the current
  task's kernel stack**, including the CR3 value, switches to kernel data
  segments, and calls `syscall_handler`.  On return it restores CR3 from the
  frame and `iret`s.  This is correct for a single CPU with per-task kernel
  stacks, but assumes a single global TSS.esp0 and that the saved CR3 remains
  valid (no concurrent `exec`/mm teardown).
* `syscall_handler` (`kernel/syscall.c:6568`) calls `aio_progress()` at the
  start, then `ptrace_syscall_entry`, dispatch, then `do_signal`; it never
  enables interrupts.  All syscalls are therefore non-preemptible and
  mutually exclusive on one CPU only *by accident of IF=0*.
* Exception stubs (`isr.s::isr_common`, `kernel/trap.c`) build a frame and
  may deliver signals/kill a task.  `#PF`, `#GP`, `#UD`, `#NM` and page-fault
  COW paths can allocate memory, take page faults recursively, or sleep on
  swap/block I/O in some paths; they cannot be treated as atomic in an SMP
  or preemptive kernel without explicit rules.
* `do_signal()` runs on return to user; signal delivery to another CPU's
  currently running task has no IPI/wake primitive today.  `send_signal`
  writes the target task's pending mask/queues without a lock.
* `kernel/process.c` and `syscall.c` contain direct CR3 writes (e.g.
  `process.c:148`, `process.c:1620`) and port-I/O/halt in syscall code
  (`syscall.c:3826-3837`, reboot); these must become arch helpers.

### 3.5 Scheduler, wait queues and task lifetime

* Globals in `kernel/sched.c:29-40`: `static task_struct_t kernel_task;`,
  `static LIST_HEAD(task_list);`, `static uint64_t sched_min_vruntime;`,
  `task_struct_t *current = &kernel_task;`, `static uint32_t next_pid = 1;`.
  `current` is exported in `include/kernel/sched.h:377`.
* `pick_next_task()` (`kernel/sched.c:857-975`) scans the entire `task_list`
  twice per class; `sched_pick_rt()`/`sched_pick_normal()` do the same.
  `sched_update_min_vruntime()` also scans the global list every tick
  (`kernel/sched.c:800-814`).  The fallback when no task is runnable is the
  single global `kernel_task` (`sched.c:972-976`).
* `sched_tick()` takes no lock and updates `current` and the global minimum
  vruntime; RT and CFS bookkeeping live in the task struct without per-CPU
  runqueues.  Affinity is a CPU-0 mask only (`cgroup_task_cpus_allowed`).
* `schedule()` (`sched.c:1011-1080`) is non-reentrant: it first calls
  `reap_thread_zombies()`, then picks `next`, updates states, sets `current`,
  updates the single TSS esp0, loads TLS/debug/FPU state, then calls
  `switch_to`.  There is no preemption count, no runqueue lock, no `on_cpu`
  flag, no migration protocol.
* `sleep_on()` (`sched.c:683-702`) pushes a **stack-local** `wait_queue_t`
  onto a `wait_queue_head_t` and relies on `IF=0` to make list insertion,
  `state=TASK_BLOCKED`, and `schedule()` atomic against IRQ wakeups.  This is
  broken on SMP: another CPU can wake between insertion and state change and
  lose the wakeup.  `wake_up()` (`sched.c:709-731`) walks and mutates the
  list without a lock, changes the woken task's `sched_vruntime` and removes
  nodes while an IRQ on another CPU may be doing the same.
* Waiters exist in every subsystem: `timer_wq`, global `select_wq` (used by
  pipes, sockets, eventfd, inotify, AIO, io_uring, futex, block, etc.),
  `current->wait`, per-object wait queues (`eventfd`, timerfd), `futex`
  lists, POSIX MQ, etc.  All of them depend on the same unlocked
  `sleep_on`/`wake_up`.
* Task lifetime is unsafe even conceptually: `do_exit_common()` sets
  `TASK_ZOMBIE` (`process.c:195-196`) and later calls `schedule()`; another
  CPU could observe the zombie and call `free_task()` (parent `wait4`,
  `do_exit` auto-reap, `reap_thread_zombies()` at `sched.c:979-991`) while
  the exiting task is still executing on its kernel stack.  `free_task()`
  (`sched.c:528-556`) frees the kernel stack/guard, fds, mm and task struct.
  There is no `on_cpu`, no completion handshake for exit, no safe
  "release after final switch" mechanism.
* `mm_get_task`/`mm_put_task` (`sched.c:495-525`) and fork/exec use plain
  `refcount++/--` (`process.c:323,405,422,443,457,596,606,685,712,729,1584`).
  `open_file`, `files_struct`, `fs_struct`, `sighand`, `nsproxy` refcounts are
  likewise plain integers (`fs/vfs.c:313-405`).  With two CPUs these are
  classic use-after-free/leak races.
* `alloc_task()` (`sched.c:385-490`) allocates the kernel stack and unmaps a
  guard page in the shared kernel direct map (`sched.c:474-476`); `free_task`
  remaps it before freeing.  That mutates shared kernel page tables and
  requires a page-table lock + TLB shootdown (or removal of the guard trick
  in favour of an always-unmapped vmalloc guard).
* FPU state is swapped eagerly in `schedule()` (`sched.c:1068-1070`), debug
  registers are loaded globally (`sched.c:994-1009`), and TLS mutates GDT
  slots (`sched.c:1061`).  These become per-CPU/thread operations; eager FPU
  is acceptable initially, but no CPU may run another task's state.

### 3.6 Time, clocks and tick

* `timer_ticks`/time state is global; `clock.c` uses PIT/HPET/TSC and
  `rdtsc`/`cpuid` inline asm.  TSC is explicitly single-CPU
  (`docs/timer.md` §1.4).  HPET is one global comparator; timer 1 is used for
  the scheduler when LAPIC is absent.  `timer_select_sched_source()` starts
  exactly one local timer and installs one vector.
* On SMP, each CPU needs its own LAPIC timer interrupt for local scheduling
  and preemption.  The global "jiffies"/timekeeping, sleep-wakeup timers,
  POSIX timers and network/perf timers must not be advanced once per CPU:
  either a designated timekeeping CPU advances them, or per-CPU tick counts
  are combined with a lock.  `timer_ticks` is read for timeouts everywhere.
* `TSC` calibration and use for AHCI waits assume one CPU; with SMP require
  invariant TSC or use HPET, and calibrate each CPU's LAPIC timer against a
  global clocksource (HPET invariant across CPUs).  `clock_busy_wait_ns` and
  `rdtsc` must be per-arch helpers.
* `clock_init()`/HPET mapping currently runs late; APs need the HPET/clock
  calibration available before their local timers are programmed, or use a
  simple PIT/LAPIC calibration on the AP with a common deadline.

### 3.7 Memory management

* Address split: user < 3 GiB, kernel direct map at `KERNEL_VMA` (3 GiB);
  PAE or non-PAE; lowmem direct map + highmem via a small global kmap slot
  array.  `paging_use_pae` is a global.  `kernel_page_table` is a global
  physical root.
* Per-mm `mmu_init()` (`kernel/paging.c:550-563`) points PAE PDPT[3] at the
  single shared `boot_page_directory` (or copies non-PAE PDE[768..1023]).
  Kernel mappings are shared across all address spaces, which is good, but
  the **same kernel page directory is mutated at runtime** for stack guards
  (`alloc_task`/`free_task`), direct-map splits (`unmap_page`/`map_page`),
  vmalloc, etc.  All such mutations need a shared kernel page-table lock and
  TLB shootdown to every CPU.
* `flush_tlb()` (`paging.c:466-472`) reloads the local CR3 only; `invlpg` is
  local.  There is no `mm_cpumask`, no TLB shootdown IPI, no lazy-TLB
  protocol.  `mmu_map_user`, `mmu_unmap_user`, `mprotect`, COW, `mremap`,
  `exec`, `exit`, swap and VMA teardown all perform local-only invalidations.
  Threads sharing an mm can be on different CPUs: one CPU's PTE change is
  invisible to the other until a shootdown.
* `mmu_state`/`mm_struct`, VMA lists, `page_refs` (16-bit metadata),
  `vm_shm_id` and page table walks have no locks.  Two CPUs can fault the
  same page/COW entry concurrently and allocate/install duplicate pages or
  double-free.  `mmu_map_user()` allocates page-table pages with the buddy
  allocator while holding no mm lock; allocation/eviction may block.
* `mm/pagecache.c` has unsynchronised global hash buckets (`pc_hash[PC_BUCKETS]`),
  LRU list, `pc_count`/`pc_dirty`, and `open_file_t *file` references
  (`mm/pagecache.c:32-39`).  `pagecache_get_page()`/eviction/writeback can
  block on block I/O; a global spinlock cannot surround that.  `open_file`
  refcounts are non-atomic (`fs/vfs.c:313-401`).  Page cache is shared by
  all processes; races are immediate with SMP.
* Buddy allocator globals (`mm/buddy.c:27-45`) are protected only by
  `irq_save()` at entry points (e.g. lines 379, 494, 516, 590, 611, 624, 650,
  702, 792, 859, 934).  That is a local-CPU IRQ guard, not a lock: two CPUs
  can allocate the same block.  The same applies to slab (`mm/slab.c:47-48`),
  DMA/highmem (`mm/dma.c`, `mm/highmem.c`), `mm/hugepage.c`.
* Highmem `kmap` uses a small global slot table and `irq_save`; under
  preemption an IRQ-disabled region does not stop preemption (if enabled
  later), and two CPUs can take the same slot.  Per-CPU kmap slots or a
  spinlock are required; `kmap` users must not sleep while mapped.
* Page fault path (`mm/pagefault.c`) is the hottest concurrent path: user
  accesses from two CPUs (threads) and kernel copy/userspace access
  (`mm_task_user_page`) can race on the same PTE.  It also uses global
  `current` and PTE helpers directly.
* Swap/block reclaim and hugepage/shrinker paths allocate/free pages while
  possibly doing synchronous PIO/DMA; they cannot run under a spinlock and
  need explicit sleepable context plus page/object refcounts.

### 3.8 Storage, VFS, IPC, events, drivers, net

These are currently **entirely unlocked global tables**; the exact list is
the lock-coverage matrix in §6.8.  Representative evidence:

* `fs/vfs.c`: static `mount_table[MAX_MOUNT_POINTS]`, mount namespace/hide
  tables, `fs_drivers[]`, global resource/file refcounts (`open_file_put`,
  `fs_file_get`).  `fs_mount`, `fs_open`, `fs_close`, `dup`, `fork`, `exec`
  together mutate shared `files_struct`/`open_file` objects from multiple
  CPUs.
* `mm/pagecache.c` (see above); `driver/block/cache.c` has global `lru_list`,
  cache entries and writeback with no lock; `driver/block/block.c:98-198`
  has global `blk_io_waiters` and an I/O-priority admission scheduler that
  calls `schedule()` between sectors.  IDE/AHCI/floppy use PIO/DMA polling
  loops and interrupt handlers; they assume one in-flight request and one
  CPU.  A blocking I/O call may sleep while holding callers' state.
* `kernel/sysvipc.c`: `vqs[]`, `vsems[]`, `shms[]`, `next_id` static tables;
  operations mutate queue/segment/semaphore lists with global sleeps.
* `kernel/event.c`: global `epoll_objs`, per-fd event objects, timerfd/POSIX
  timers; `kernel/aio.c` static contexts/jobs; `kernel/io_uring.c` ring
  objects; `kernel/futex.c` global wait/PI lists; `kernel/inotify.c` global
  watches; `kernel/keyctl.c` global key table; `kernel/posix_mq.c` queues;
  `kernel/bpf.c`, `kernel/perf` state; `net/*` interface/socket/packet tables.
  `event_signal_fd`, `wake_up(&select_wq)` and `futex_wake` are called from
  arbitrary contexts and mutate shared task state.
* `kernel/process.c` and `signal.c`: `fork/exec/exit` walk and mutate the
  global task list, child/sibling lists, `files_struct`, `fs_struct`,
  `sighand`, `nsproxy`, `mm`, pid namespace and signal queues.  `exec`
  kills sibling threads and may free old mm while another CPU could be in
  `copy_to_user`/pagefault for it.  `wait4/waitid` frees children and reaps
  tasks.  Ptraced targets can be stopped/resumed across CPUs.
* `kernel/spawn.c`/`sched.c`: task creation/initial context, kernel stacks.
* `kernel/printk.c`, `kmsg.c`, `panic.c`, serial/VGA/keyboard/tty: console
  rings and device state use local `irq_save` or no lock; APs calling
  `printk` concurrently would interleave/corrupt logs and serial output.
  `panic` must stop all other CPUs via NMI/IPI before printing/halting.
* `driver/acpi` tables/`g_madt` are read after boot (mostly immutable), but
  `acpi_init`/`acpi_enum_devices` and the MADT printer currently run late and
  are not designed to be shared with AP bringup.  ACPI AML/EC access is not
  implemented; no cross-CPU AML lock is needed yet, but document it.

### 3.9 Additional concrete defects found (fix before concurrency work)

These are not merely SMP races: several corrupt/crash the current UP kernel
under unlucky timing and will be exercised by any serious stress test.

* **MM layout overlap and highmem bugs.** `mm_layout.fixmap_start` is
  `0xFFFF0000` (`mm/mminit.c:59`), so `vmalloc_end` becomes `0xFFFEFFFF`
  (`mminit.c:63`), while `KERNEL_FIXMAP_BASE`/highmem kmap actually lives at
  `0xFFC00000` (`include/paging.h:26`, `include/mm/highmem.h:23-24`).  The
  kmap window is therefore inside the computed vmalloc range; `paging.h:25`
  separately says vmalloc ends at `0xFFBFFFFF`.  Unify layout descriptors and
  add compile-time disjointness assertions before the arch split.
  `page_alloc_gfp(ALLOC_HIGH|ALLOC_ZERO)` zeroes via `PHYS_TO_VIRT(phys)`
  (`mm/buddy.c:889-893`), invalid for highmem, and `page_alloc_flags()` does
  not honour `ALLOC_HIGH/ALLOC_ZERO/ALLOC_ATOMIC` (`mm/buddy.c:588-620`).
* **Page reference/lifetime bugs.** `page_ref_dec_or_free()` does not
  decrement at all; it directly calls `page_free_phys()` (`mm/buddy.c:759-762`).
  `pagecache_invalidate_path()` unconditionally `pc_unlink_entry()`s and frees
  the physical page even when PTEs still map it (`mm/pagecache.c:124-136,
  430-449`), contradicting its own comment.  `pagecache_get_page()` returns
  an unpinned entry (`mm/pagecache.c:230-269`); eviction can free/reuse it
  between lookup and the caller's `page_ref_inc()` (`mm/pagefault.c:96-104`,
  `mm/pagecache.c:324-331`).  Fix ref semantics and add an entry pin/refcount
  before enabling concurrency.
* **FD table / event-object lifetime.** `files_put_task()` swaps the caller's
  fd table into global `current->files` while closing (`kernel/sched.c:331-338`);
  `fs_close()` drops the last file reference before removing the fd entry
  from the table (`fs/vfs.c:1270-1288`); `fs_get_event_object()` returns a
  raw event pointer without pinning its file (`vfs.c:1391-1397`), and callers
  block on that raw object.  A close/dup2 from another thread can free an
  `open_file_t`, event object, pipe, socket or AIO/io_uring state while a
  syscall still holds the pointer.  Make fd tables explicit objects with a
  lock; remove/replace entries before dropping last refs; pin files/objects
  across blocking calls.
* **Waitqueue/reaping UAFs.** Waiters are stack objects (`kernel/sched.c:683-731`,
  `sched.h:479-485`).  `futex_waiter`/`blk_io_req` waiters do not set
  `wait_node` (`futex.c:151-177`, `block.c:126-148`), but
  `reap_thread_zombies()` frees any zombie whose `wait_node` is NULL
  (`sched.c:979-991`); group exit marks siblings zombie (`process.c:95-110`).
  A tick can therefore free a task whose stack futex/block waiter is still
  linked.  `find_task_by_pid()` returns a raw pointer after an unlocked scan
  (`sched.c:656-667`) used by signal/ptrace/futex/PID lookups.  Redesign waiter
  ownership and task refs in P2/P3; do not leave stack nodes wakeable after
  return.
* **Futex key and signal wakeup.** Futex waiters are keyed only by bare
  user virtual address (`futex.c:57-65, 133-148`), with no mm/address-space
  key; `FUTEX_PRIVATE_FLAG` is ignored, so unrelated processes at the same
  address can wake/requeue each other and collide in `pi_states`.  Also
  `send_signal_info()` wakes only `&task->wait`/`timer_wq`
  (`signal.c:402,417,431-432`), not the pipe/tty/lock/AHCI queue the task is
  actually sleeping on; signal delivery to blocked waits can stall until an
  unrelated wakeup.  Add a per-task signal wake mechanism and interruptible
  wait helpers as part of the waitqueue redesign.
* **Non-preemptible assumptions in drivers/block.** `blk_io_yield_point()` and
  `sleep_on()` schedule from IRQ-off contexts (`driver/block/block.c:198`,
  `sched.c:693`), and AHCI explicitly sleeps while IRQ-disabled
  (`driver/block/ahci.c:166-167, 482-513`).  AHCI has one command slot/bounce
  buffer per port shared by IRQ and task without a lock (`ahci.c:36-43,
  387-417`); IDE has a global 32 KiB DMA buffer and one PRDT (`ide.c:21,27`);
  the block LRU evicts/writebacks by recursively calling `bwrite()`/`cache_insert()`
  (`cache.c:61-93,176-210`).  These must be split into device mutexes, request
  ownership, IRQ completion and sleepable waits before SMP/preempt.
* **ACPI/APIC bring-up defects.** ACPI SCI is registered from `acpi_init()`
  before `interrupt_init()` selects APIC (`kernel.c:421-427`,
  `driver/acpi/acpi.c:566-568`), so `irq_register_named()` unmasks it via the
  PIC path; when APIC mode is later enabled only IRQ0/1/12 are mapped, and a
  typical SCI GSI (9) is never routed through the IOAPIC.  The MADT parser
  only prints CPU entries; `init_apic_from_madt()` handles one IOAPIC, ignores
  GSI base in `ioapic_map_irq()` (`ioapic.c:144-183`), and loses ISO
  polarity/trigger flags.  These must be fixed before AP/IOAPIC routing is
  considered.
* **Kernel mapping sharing for non-PAE.** Non-PAE `mmu_init()` copies the
  kernel PDEs once (`paging.c:561-564`); kernel mappings added later
  (`map_page`/vmalloc/guard) will not appear in already-created address
  spaces.  PAE points PDPT[3] at the shared `boot_page_directory`.  Both
  models need one documented shared kernel-mapping rule; prefer a shared
  kernel page directory on both, or explicitly synchronize copies.  Combined
  with PGE global pages, guard/vmalloc changes require all-CPU invalidation.
* **Other global RMWs that need locks/atomic IDs:** `next_pid` (`sched.c:40`),
  `next_ns_id` (`sched.c:46`), namespace tables (`userns/pidns/cgroup` lazy
  root init), `next_key_id` (`keyctl.c:67`), `next_mnt_ns_id`
  (`vfs.c:52`), `sysvipc.c:48`, AIO `next_ctx`/jobs, `xattr_table`
  (`syscall.c:5085`), `acct_path` (`syscall.c:3052`), ACL/BPF/net tables.
  Network RX (RTL8139 IRQ `rtl8139.c:120`) and socket/timer/table code
  (`net/socket.c:63-65`, `net.c:19-23,71-93`) are an IRQ-shared cluster that
  must be locked or deferred.
* **Signal/stop/affinity semantics for SMP:** `sys_sched_setaffinity()` is a
  no-op returning 0 (`syscall.c:2999-3018`); `getcpu`/rseq hardcode CPU 0
  (`syscall.c:4196-4203`, `rseq.c:31-35`); cgroup cpuset is CPU-0 only.
  These need a real task CPU mask/per-CPU ids before user-visible SMP.

### 3.10 What the current tests do and do not cover

Current `make run` boots single-CPU QEMU; `tools/run.sh` has no `-smp`
option, no `-M` option (machine is default), and no kernel command line for
`nosmp`.  The test matrix (`tools/run_matrix.sh`) covers 486/pentium3/max
and isapc, but not concurrency.  `tests/user/*` exercise functionality
(fork/wait, futex, IPC, AIO, io_uring, eventfd, mmap/COW, procfs), not:
* concurrent syscalls on multiple CPUs,
* simultaneous page faults/COW on the same page,
* lock contention/deadlock, lost wakeups,
* AP bringup, IPIs, TLB shootdown,
* kernel preemption of long syscalls or IRQ load,
* task exit while another CPU runs/reaps it.

No lockdep or sanitizer exists; a race can hide until a heavy stress test.
The build has a single `.config`-less Makefile; adding `CONFIG_SMP`,
`CONFIG_PREEMPT`, `CONFIG_PREEMPT_VOLUNTARY`, `CONFIG_NR_CPUS` and
`CONFIG_SMP_BRINGUP_BKL` flags should default to the current behaviour.

---

## 4. Blocking findings, prioritized

Severity scale: **P0** = must be fixed before any SMP or kernel preemption;
**P1** = must be fixed before AP user execution / tick preemption;
**P2** = required to finish the feature or to make failures debuggable.

| ID | Severity | Finding | Evidence | Required action |
| --- | --- | --- | --- | --- |
| S-01 | P0 | Single `current`, `kernel_task`, `task_list`; no per-CPU CPU state | `kernel/sched.c:29-40`, `include/kernel/sched.h:377` | Per-CPU `struct pcpu`; `current` as per-CPU accessor; per-CPU idle task; task list lock |
| S-02 | P0 | Single TSS.esp0, single GDT/TLS and #DF TSS; `set_kernel_stack()` global | `kernel/cpu.c:18-175`, `sched.c:1055-1060` | Per-CPU GDT/TSS/#DF stack; per-CPU TLS; per-CPU `esp0`; per-CPU kernel GS |
| S-03 | P0 | No locks/atomics/per-CPU; `irq_save` only local | `include/cpu.h:155`, all core globals | Spinlock/mutex/atomic/barrier primitives, lock assertions, preempt count |
| S-04 | P0 | `sleep_on`/`wake_up` rely on IF=0; lost wakeup/list corruption on SMP | `sched.c:683-731` | Wait-queue spinlock + state transition protocol; wakeup under lock; `TASK_WAKING`/recheck loop; per-CPU resched IPI |
| S-05 | P0 | Scheduler scans global list, no runqueue lock, no preemption/CPU ownership | `sched.c:806-975`, `1011-1080` | Per-CPU runqueue locks, task `on_cpu`/`cpu` state, `need_resched`, preempt count, reaper handshake |
| S-06 | P0 | Task lifetime UAF: zombie can be freed while still on CPU/stack | `process.c:195-196`, `sched.c:528-556`, `979-991` | Exit/final-switch handshake (`on_cpu`, `on_rq`, `TASK_DEAD`), parent reap only after final switch; refcounts |
| S-07 | P0 | Shared non-atomic refcounts for open_file/files/fs/sighand/nsproxy/mm and fork/exec races | `fs/vfs.c:313-401`, `process.c:323/405/422/443/457/596/606/685/712/729/1584`, `sched.c:495-525` | Atomic `refcount_t`; per-object locks; no use-after-free; fork/exec/exit serialization |
| S-08 | P0 | Timer ISR calls `schedule()` and does global work; EOI before/after inconsistent | `timer.c:66-128,173-203`; `irq.c:294-300`; `isr.s` | Split hard-IRQ accounting from preemption; EOI after handler; `need_resched` and schedule at `irq_exit`; per-CPU timer state |
| S-09 | P0 | No AP bringup; MADT CPU list only printed; APIC/ACPI init late, LAPIC/IOAPIC globals, all IRQs to BSP | `driver/acpi/tables.c:219-330`, `kernel/lapic.c:14`, `kernel/irq.c:60-150`, `kernel/kernel.c:420-439` | Early ACPI/MADT CPU+APIC discovery; per-CPU LAPIC; AP trampoline + INIT/SIPI; IPIs; AP-local timers |
| S-10 | P0 | TLB invalidation is local only; no mm cpumask/shootdown; shared kernel page-table mutations | `paging.c:45-47,466-472,560-635`; `sched.c:474-476`; `mm/pagefault.c` | TLB shootdown IPI; per-mm page-table locking; kernel page-table lock; COW/fault serialization |
| S-11 | P0 | Buddy/slab/pagecache/kmap are only local-IRQ protected/global | `mm/buddy.c:27-45` & lock sites; `mm/slab.c:47`; `mm/pagecache.c:35-39`; `mm/highmem.c` | Per-allocator spinlocks; per-CPU caches (optional); sleepable vs atomic split; refcounts |
| S-12 | P0 | Block cache/request layer, VFS mount table, fd/file tables, IPC/event/AIO/keyring/inotify/net tables unlocked | `driver/block/cache.c:31`, `block.c:98-198`, `fs/vfs.c:49-52`, `kernel/sysvipc.c:35-48`, `event.c`/`aio.c`/`keyctl.c` static tables | Lock inventory (§6.8), coarse locks first, no sleeping under spinlocks, blocking I/O release policy |
| S-13 | P1 | AP startup entry requires identity map / low-memory trampoline; current page tables drop identity map and no AP boot PD exists | `kernel/boot.s` higher-half entry clears PDPT[0]/PDE[0] | Low-memory trampoline + dedicated `ap_boot_pgdir` (identity maps low page, shares kernel mappings), INIT-SIPI-SIPI, A20/CR4/EFER/paging setup, stack/GDT handoff |
| S-14 | P1 | One global `timer_ticks`/timekeeping/TSC; LAPIC calibration and HPET are single-CPU; all timer work on one tick | `timer.c:66-128,150-196`, `clock.c`, `docs/timer.md` | Per-CPU local tick vs global timekeeper; invariant TSC or HPET; atomic jiffies; timer locking |
| S-15 | P1 | `irq_save` disables IF but with preemption enabled does not disable preemption; no preempt count / `might_sleep` / atomic-context checks | `include/cpu.h:155`, all `irq_save` users | `preempt_disable` in spinlocks; `in_atomic()`/`might_sleep()`; check every blocking call site; no sleep under spinlock/IRQ |
| S-16 | P1 | `exec`/`exit` tear down mm while others may use it; `process_vm`, ptrace, signals, futex PI modify remote tasks without locks | `process.c` exit/exec, `signal.c`, `futex.c`, `ptrace.c` | Per-mm/`mmap_lock`, task refs, signal locks, remote resched IPIs; stop all threads of group on exec/exit |
| S-17 | P1 | `panic`/printk/kmsg/serial/VGA have no multi-CPU stop or console locks | `kernel/panic.c`, `lib/printk.c`, `kernel/kmsg.c`, `driver/char/serial.c` | `smp_send_stop()` NMI/IPI; console/log lock; per-CPU panic state; no console lock held across IRQ |
| S-18 | P1 | Block/IDE/AHCI/floppy paths poll with interrupts off, sleep/schedule in I/O loops, and assume one in-flight request; I/O IRQ handlers touch shared state | `driver/block/ide.c` loops; `block.c` schedule calls; AHCI/floppy IRQ | Per-device locks, request ownership, interrupt-driven completion, no sleep-in-IRQ; test concurrently with CPU stress |
| S-19 | P1 | FPU eager swap and debug regs/TLS switch are per-CPU operations; no per-thread FPU context locking needed initially but no CPU may carry stale state | `sched.c:994-1080`, `fpu.c` | Keep eager FPU, make save/restore arch per-CPU; ensure IRQ doesn't use FPU; TLS per-CPU GDT; debug regs per switch |
| S-20 | P2 | `next_pid`, `next_ctx`, `next_key_id`, `next_mnt_ns_id`, `msg/sem/shm id` are plain globals; PID/ID allocation races | `sched.c:40`, `aio.c:70`, `keyctl.c:67`, `sysvipc.c:48`, `vfs.c:52` | Atomic/lock-protected ID allocators; namespace-aware; test parallel fork/msgget |
| S-21 | P2 | `irq_save`/`sti` usage is inconsistent: `sti()` can enable early; `cli` assumptions hidden | `include/cpu.h:145-171`, `kernel/kernel.c:525` | `local_irq_save/restore` discipline; no bare `sti()` in kernel paths; arch wrappers |
| S-22 | P2 | No lockdep/assertions/magic; failures are silent corruption | no locks today | Lockdep-lite (per-CPU held-lock stack, order classes, `DEBUG_SPINLOCK`), `BUG_ON` for IRQ/preempt misuse, optional stress/build flags |
| S-23 | P2 | `mmu_init` assumes shared `boot_page_directory`; per-CPU CR3/TLB assumptions undocumented | `paging.c:550-563`, `context.s`, `boot.s` | Document kernel mapping sharing invariant, make root switch arch API, enforce shootdown on kernel PTE writes |
| S-24 | P2 | No `/arch/ia32` boundary; x86 code interleaved in generic files | `kernel/*`, `mm/*`, `include/*.h`, `Makefile` | Execute [arch-ia32.md](arch-ia32.md) split before concurrency work |
| S-25 | P0 | `mm_layout` vmalloc overlaps kmap fixmap; highmem `ALLOC_ZERO` zeroes via direct map | `mm/mminit.c:59-63`, `include/paging.h:25-26`, `mm/buddy.c:588-620,889-893` | Unify layout/disjointness assertions; fix highmem zero/GFP flags before arch split |
| S-26 | P0 | `page_ref_dec_or_free` does not decrement; pagecache invalidation frees mapped pages; `pagecache_get_page` returns unpinned entry | `mm/buddy.c:759-762`, `mm/pagecache.c:124-136,230-269,430-449`, `mm/pagefault.c:96-104` | Fix refcount/free semantics, pin pagecache entries, make cache lookup/eviction/ref atomic |
| S-27 | P0 | fd-table/file/event-object lifetime: `files_put_task` uses global `current->files`; close removes ref before fd; raw event pointers | `kernel/sched.c:331-338`, `fs/vfs.c:313-347,1270-1288,1391-1397`, `event.c`/`aio.c`/`io_uring.c` | Explicit `files_struct*` APIs, per-files lock, remove-before-put, pin file/object across blocking, atomic refs |
| S-28 | P0 | Stack waiters not integrated with reaping: futex/block waiters lack `wait_node`, group zombie can be freed while waiter on stack; `find_task_by_pid` raw | `sched.c:656-667,683-731,979-991`; `futex.c:151-177`; `block.c:126-148`; `process.c:95-110` | Waiter/task lifetime redesign: heap/refcounted waiters or safe `wait_node`; task refs for lookups; on_cpu exit handshake |
| S-29 | P0 | ACPI SCI enabled before APIC mode; IOAPIC GSI base/ISO flags ignored; MADT CPU list discarded | `kernel.c:421-427`, `driver/acpi/acpi.c:566-568`, `tables.c:219-330`, `irq.c:60-150`, `ioapic.c:144-183` | Early topology parse/store; register SCI after controller init; GSI-base/ISO-aware routing; per-CPU APIC table |
| S-30 | P0 | Non-PAE per-mm copies of kernel PDEs miss later kernel mappings; PGE means kernel PTE changes need shootdown; guard pages unmap shared direct map | `paging.c:561-564,159-241`; `sched.c:463-477,533-541`; `boot.s` | Shared kernel-root model or explicit sync; kernel page-table lock + shootdown; replace/guard-safe stack scheme |
| S-31 | P1 | Block/AHCI/IDE/floppy unsafe: sleep with IRQ off, single command slot/bounce buffer/global DMA/PRDT, recursive block-cache writeback, no locks | `block.c:126-198`, `ahci.c:36-43,166-167,387-417,482-513`, `ide.c:21,27`, `cache.c:61-93,176-210` | Per-device mutexes + request ownership + IRQ completion; pin/unlock cache around writeback; no sleep under IRQ-off spinlock |
| S-32 | P1 | Signals do not wake actual wait queues; raw `current->pending` used in pipe/char/locks/idle; `sys_idle` busy-spin | `signal.c:402,417,431-432`, `pipe.c:69,104-106`, `char.c:109-118`, `locks.c:173,331`, `syscall.c:3195-3201` | Per-task signal wakeup mechanism, interruptible waits rechecking deliverable mask; fix sys_idle blocking |
| S-33 | P1 | Futex key ignores mm/address space; PI boosts/global scans mutate remote task/scheduler state unlocked | `futex.c:57-65,133-148,279-326` | Key wait/PI state by `{mm,uaddr}`; lock PI/rq/task; remote resched IPI; redesign PI ownership refs |

---

## 5. Invariants to establish before enabling anything

These are the acceptance invariants, in the order they must become true.
They are intentionally written so that a debug build can assert them.

**I1 — CPU ownership.** Every per-CPU field is accessed only by that CPU or
with special handshake; `current`, runqueue, TSS.esp0, GDT/TLS, per-CPU
timer/IRQ state, idle task and stack are per-CPU.  No code writes another
CPU's per-CPU data except through documented IPI/handshake helpers.

**I2 — Kernel exclusion and preemption.** Every shared object has a lock
whose rules are written down.  Spinlocks disable preemption; interrupt-shared
locks are taken with `irqsave`; no spinlock is held across sleeping, page
faults, `copy_to_user`, blocking I/O, `schedule()` or console output.  Sleepable
locks (mutexes) may sleep but never in IRQ/atomic context.  `preempt_count`
and `might_sleep()` check this in debug builds.

**I3 — Wakeup protocol.** `sleep_on`/wait queues are race-free: condition
check and waiter insertion happen under the same wait-queue lock; a wake
either sees the waiter or the sleeper re-checks after changing state; wake
from another CPU sends a reschedule IPI when needed; no lost wakeups.

**I4 — Task lifetime.** A task is never freed while it may still execute or
while another CPU can still dereference it.  Exit marks dead, performs a
final non-returning switch, and only then may a reaper/task reaper release
the kernel stack/mm/files.  Tasks that may be in `wait_on`/wake lists are
removed under the relevant locks before free.

**I5 — Address-space consistency.** Any PTE/VMA change is serialized for that
mm; remote CPUs running that mm receive TLB shootdown before memory is
reused; kernel page-table mutations use the shared kernel-table lock and
shootdown; COW/fault races install exactly one page and account refs
atomically.  Page-table pages and stack guards cannot be freed until all
CPUs have invalidated.

**I6 — Interrupt ordering.** EOI is sent only after the handler has
quiesced the device (or per-controller documented exception); the tick
handler never calls `schedule()` while it still owns controller state; any
reschedule is deferred to `irq_exit`/return path.  IRQ entry/exit tracking is
per-CPU and IRQs never nest unintentionally.

**I7 — No global lockless mutation.** Before APs run user tasks, every
kernel path reachable concurrently is either protected by a documented lock
or executed under the temporary bring-up lock (if used).  "It worked on one
CPU" is not evidence.

**I8 — Deterministic boot/fallback.** `-smp 1`/`nosmp` keeps current UP
behaviour; APIC-less hardware stays UP; AP failure/timeout degrades with a
clear log, never hangs the BSP; SMP/preemption can be disabled by build
flags for bisection.

---

## 6. Target concurrency model

### 6.1 Primitives (introduce in P2, keep API small)

In `arch/ia32/include/arch/atomic.h` (or generic `include/kernel/atomic.h`
using arch operations):

```c
typedef struct { volatile int32_t v; } atomic_t;
atomic_read/set, atomic_add/sub/inc/dec/return, atomic_cmpxchg, atomic_xchg,
atomic_test_and_set, atomic_clear, atomic_fetch_add;
```

`cmpxchg`/`xchg`/`lock`-prefixed operations work on 486+; provide compiler
barriers and x86 `mfence`/`sfence`/`lfence` helpers, plus `smp_mb/rmb/wmb`
and `barrier()`.  `atomic_set`/plain reads only for own-CPU or after
synchronization.  Add `refcount_t` with `refcount_inc`, `refcount_dec_and_test`,
`refcount_inc_not_zero` (saturating underflow detection), backed by atomics.

`include/kernel/spinlock.h`:

```c
typedef struct {
    uint16_t next, owner;       /* ticket lock; fair and simple on 32-bit x86 */
#ifdef CONFIG_DEBUG_SPINLOCK
    uint32_t magic; uint16_t owner_cpu; int irq_state;
#endif
} spinlock_t;
#define SPINLOCK_INIT {0,0,...}
void spin_lock(spinlock_t *);
void spin_unlock(spinlock_t *);
unsigned long spin_lock_irqsave(spinlock_t *);
void spin_unlock_irqrestore(spinlock_t *, unsigned long flags);
int spin_trylock(spinlock_t *);
```

Rules: `spin_lock` increments `preempt_count`; `irqsave` version saves/
disables local IF and increments hardirq/preempt nesting; unlock reverses
exactly.  No sleeping while any spinlock is held.  On UP builds, a lock still
keeps the same API and debug semantic (so bugs surface before SMP).
`spin_lock_nested`/class IDs for lockdep-lite; every lock has a name and a
static lock-class ID.

Sleepable locks (`include/kernel/mutex.h`):

```c
typedef struct { atomic_t owner; wait_queue_head_t wait; spinlock_t wait_lock;
                 uint32_t magic; } mutex_t;
void mutex_init(); void mutex_lock(); int mutex_trylock(); void mutex_unlock();
```

Implement owner handoff with wait queue state `TASK_WAKING` (avoid lost
wakeup); `mutex_lock` may sleep only in sleepable context.  Start with coarse
per-subsystem mutexes; add rwlock/rwsem only if a measured contention problem
justifies it.  Do not introduce lock-free data structures in this project.

Waitqueues (`include/kernel/wait.h`): replace the current stack-local
`wait_queue_t` with a `wait_queue_entry_t` whose lifetime is controlled under
the waitqueue spinlock; helper macros `wait_event(wq, cond)` and
`wait_event_interruptible` check the condition under the lock and use a
`TASK_WAKING` state to serialise concurrent wakeups.  The old `sleep_on` can
remain as a wrapper during migration only if it is fixed; never add new
callers.

Debug: `preempt_count` per CPU, `in_interrupt()`, `in_atomic()`,
`might_sleep()` (warn/BUG if called with preempt disabled or IRQ), lockdep-lite
tracks up to N held locks per CPU and checks ordering class + irq state; a
`CONFIG_DEBUG_LOCKS` build with `panic_on_warn` for tests.  Add a boot
self-test for ticket lock and atomic operations.

### 6.2 Per-CPU model (P5, designed now so arch split can reserve room)

```c
/* generic fields in include/kernel/percpu.h; arch-private in arch/ia32 */
struct pcpu {
    uint32_t cpu_id, apic_id;
    struct task_struct *current;   /* replaces global current */
    struct task_struct *idle;      /* per-CPU idle task */
    struct rq rq;                  /* per-CPU runqueue (P7+) */
    uintptr_t kernel_stack_top;    /* TSS.esp0 for this CPU */
    uint32_t preempt_count;
    uint32_t irq_nesting;
    uint32_t need_resched;
    uint64_t ticks;                /* local tick counter */
    uint64_t last_vruntime_min;
    uint32_t ipi_pending;
    ...                            /* arch: lapic_base, tss, gdt, tlb shootdown */
};
extern struct pcpu cpu_local[NR_CPUS];
```

* Access via `this_cpu()`/`get_cpu_local()` using a fixed per-CPU segment
  (GS) selector.  `current` becomes `#define current (this_cpu()->current)`
  (smoke-tested that no source takes `&current` and no local named `current`
  conflicts); convert all writes in `sched.c` and early init carefully.
  Early boot uses CPU0's static area and initializes GS before any use of
  `current`.  Access with preemption/IRQ disabled as required; do not migrate
  with a raw per-CPU reference held across a sleep.
* **GDT per CPU** (`gdt[NR_CPUS][...]`): same kernel/user selectors, per-CPU
  TSS descriptor (index 5), per-CPU TLS slots (indices 6–8), per-CPU
  double-fault TSS (index 9), and a per-CPU kernel GS/data descriptor (new
  index 10, selector 0x50) whose base is `&cpu_local[cpu]`.  On kernel entry,
  load kernel GS selector; on return to user, restore saved user GS (0x33)
  from the frame.  User TLS slots are only valid on the CPU currently running
  that task (updated on switch in that CPU's GDT); a task migrating CPUs must
  have its TLS slots reloaded on the target CPU as part of `switch_to`
  (same pattern as FPU/debug regs).
* **TSS per CPU**: `tss[cpu]`, `tss.esp0` updated from `next->kernel_stack +
  KERNEL_STACK_SIZE` in `schedule()` on that CPU; #DF TSS and stack per CPU.
  `ltr` each CPU with its own selector (same selector index).  Set
  `iomap_base` above limit (no I/O bitmap) exactly as today.
* **IDT**: gate table can be global (read-only after boot); load IDTR on each
  CPU.  Per-CPU vectors remain same numbers (0x20–0x2f, LAPIC timer 0x70,
  IPI vectors reserved e.g. 0xF0–0xFE); never reuse CPU exception ranges.
* `kernel_task` becomes CPU0's idle task; create `cpu_idle[cpu]` per CPU.
  `pick_next_task` must never return another CPU's idle task; idle tasks have
  pid 0 but are per-CPU and not in the global runnable task list scan in the
  same way.  AP idle loop enters scheduler with its own kernel stack; kernel
  stacks must be allocated and mapped in the shared kernel page table before
  the AP runs.
* Keep `NR_CPUS` small and static at first (`8`); per-CPU arrays in `.bss`
  are simple and avoid early allocator dependencies.  Later move to
  dynamically allocated per-CPU areas only if boot memory needs it.

### 6.3 Scheduler for SMP (P5/P7)

State: keep `TASK_READY/RUNNING/BLOCKED/ZOMBIE` and add (`on_cpu`,
`cpu`, `on_rq`, `migrate_disable`, `last_cpu`, `preempt` metadata as needed),
`state` transitions under `rq`/`task_lock`.  Each task has one `rq` owner when
queued; `on_cpu` set while actually running.  `pid`/`tgid` lookup uses a
locked table (or locked task list) and task refcounts for lookups from other
CPUs.

Initial SMP scheduler (before load balancing):

* Per-CPU `rq` with lock; RT priority queues and CFS structure.  To limit
  rewrite risk, the first version can retain the global `task_list` *only as
  a migration scan under a global task-list lock*, but the running/current
  and runqueue state must be per-CPU and each task may be runnable on at most
  one CPU.  A global lock around `pick_next_task` is acceptable for the first
  SMP milestone (correctness first) but must be replaced by per-CPU
  runqueues before claiming scalability; measure and record it.
* `wake_up`/`send_signal`/`sched_setscheduler`: lock target rq; if target is
  running on another CPU and `need_resched` (higher priority/preempt), send a
  **reschedule IPI**.  If target is idle, wake it.
* Preemption decisions: a timer tick on CPU C only updates C's current task
  and C's `need_resched`; never touch another CPU's current.  `sched_tick`
  uses per-CPU `rq->min_vruntime`, not the global min scanned over all tasks.
* Affinity: extend `cgroup_task_cpus_allowed` to a real `cpu_mask` (32 bits)
  with per-task lock; initially allow all CPUs; preserve `sched_setaffinity`
  API; never run a task on a disallowed CPU; migration via `migrate_disable`
  or stop-IPI.
* RT/FIFO/RR and weighted fair vruntime semantics must remain unchanged from
  the UP scheduler tests; SMP adds migration and locking, not new policy.
* `schedule()` flow (sleepable/voluntary): `preempt_disable`; lock `rq`;
  pick next; dequeue/requeue under lock; set `prev->on_cpu=0` after the actual
  switch (hook at switch tail, not before); `next->on_cpu=1`; release lock
  only in a way compatible with switching (Linux unlocks rq before switch via
  `finish_task_switch`, with RCU/task refs; design explicitly).  Do not hold
  a spinlock across `switch_to` unless the lock is released by the incoming
  task on the other stack (safer: release before switch and use a per-task
  `on_cpu` handshake + IPI if needed).
* Reaping: no `free_task` from a scheduler scan while `on_cpu`; exit task
  sets `TASK_ZOMBIE`/`TASK_DEAD`, switches away via a special `finish` path,
  and the next task or a reaper waits for `on_cpu==0` (handshake with
  `smp_mb`/IPI) before freeing.  `wait4` of a zombie must wait for this
  handshake even though it is already `TASK_ZOMBIE`; document that
  `TASK_ZOMBIE` is not sufficient.
* `kernel_task` fallback removed; per-CPU idle task handles hlt loop.  With
  preemption off, idle loop still does `sti; hlt; schedule()`, but on each
  CPU; local tick wakes local idle.

### 6.4 Kernel preemption model

Implement in two explicit configs; do not jump straight to arbitrary kernel
preemption:

**P4a — voluntary preemption (`CONFIG_PREEMPT_VOLUNTARY`).**  Keep IF=0
rules initially, but add explicit `cond_resched()` / `might_sleep()` points
to long loops and before sleeping.  Actually, if IF stays off, `cond_resched`
is cooperative and no new races; this is the lowest-risk first step and lets
locks/preempt-count instrumentation mature.  It is not "kernel preemption"
yet, but it is the test harness for lock coverage and long-latency paths.
Use it to measure and add reschedule points in page cache, VFS loops, fork
copy, process_vm, and syscall loops.

**P4b — timer-driven kernel preemption (`CONFIG_PREEMPT`).**  Rules:

* Hard IRQ handlers never call `schedule()`.  They do minimal device work
  (under their locks), set `need_resched` when appropriate, EOI, and return.
  `irq_exit()`/IRQ-return path checks `need_resched` and preempts only if
  returning to user OR (returning to kernel with `preempt_count==0` and no
  `irq_nesting`).  This removes the current LAPIC early-EOI workaround and
  makes PIC/HPET/IOAPIC safe too.
* `preempt_count` bits: `PREEMPT_DISABLE`, `HARDIRQ`, `SOFTIRQ` (if added),
  `SPINLOCK` nesting.  `spin_lock` increments; IRQ entry increments hardirq
  count and disables preemption; `irq_exit` decrements and may reschedule.
  `preempt_schedule_irq()` must preserve `EFLAGS`/frame and not run in a
  context that holds locks or has IRQs disabled unexpectedly.
* `timer_isr` split: `arch_timer_interrupt(vector)` increments local tick,
  EOI, and on the designated timekeeper CPU advances global time/wakes
  global timers; `sched_tick()` only examines local current/rq and sets
  `need_resched`.  `wake_up` is lock-protected; waking a task on another CPU
  sends resched IPI; waking local tasks sets local need_resched.  Move
  `net_timer_tick`/`posix_timer_tick`/`perf_timer_tick`/`pcspk_tick` into
  timekeeper/timer work with their subsystem locks; none may sleep in IRQ.
* Every kernel path must be auditable: no sleeping/blocking under spinlock or
  in IRQ; all `copy_to_user`/`copy_from_user` page faults may sleep?  Page
  faults on user memory can allocate, evict, do I/O; they are sleepable in
  task context.  They must not be called under a spinlock or from IRQ; this
  is already mostly true, but `syscall.c` copies under no locks today; once
  locks cover shared state, ensure copies happen after unlocking.  Pagefault
  handling itself needs `mmap_lock`/PTE lock and must not hold a spinlock
  across I/O.
* Rules for known atomic contexts: exception entry, IRQ handlers, scheduler
  runqueue lock, buddy/slab spinlocks, timer wheel, printk lock.  Add
  `might_sleep()` at kernel entry of blocking APIs and in `schedule()` when
  `in_atomic()` (with explicit `schedule()` allowed only from sleepable
  paths); audit all call sites found by a static grep (`sleep_on`, `msleep`,
  `block` I/O, `fs_*`, `copy_*` under locks).
* Long non-preemptible regions: page-fault critical sections, `mmap_lock`
  writers, allocator slow paths, exec/exit teardown, early boot, panic.
  Keep them short or explicitly document; `preempt_disable` sections must be
  bounded and not contain calls that sleep.
* `preempt_count` must be nonzero around all per-CPU accesses, or use
  `this_cpu` with preemption disabled; after `spin_unlock` on last lock,
  check `need_resched` and reschedule at safe point.
* Initial target: preempt only between syscalls/tasks and at explicit safe
  points, with a `CONFIG_PREEMPT_NONE` build default until tests pass.
  Kernel preemption must be independently selectable from SMP (`UP+PREEMPT`
  tested before `SMP+PREEMPT`).

### 6.5 Memory and TLB under SMP

* **Lock layers:** `mm->mmap_lock` (sleepable rwsem/mutex) protects VMA list
  topology and mm lifetime; per-mm page-table spinlock protects PTE
  installation/removal; a global/pageset page-table allocation lock for
  `mmu_map_user` slow path; `pagecache_lock` (spinlock) protects hash/LRU;
  page refcounts atomic; per-buddy lock; per-slab cache lock; per-CPU kmap
  slots/preempt disable or kmap lock.
* **TLB shootdown:** track `cpumask_t mm_cpumask` for each mm (bits set on
  context switch / page-table use, cleared on mm teardown/switch away;
  simplify initially: always include all online CPUs).  For any unmap/
  mprotect/COW/PTE update on an mm, record a generation and IPI all CPUs in
  `mm_cpumask` except self; each target reloads CR3/invlpg range and
  acknowledges.  Kernel shared page-table changes shootdown all CPUs.
  Disable preemption/IRQs while manipulating `mm_cpumask`/shootdown state.
  Do not free page-table pages until all targets ack.  For performance, batch
  by range/generation and skip CPUs not running the mm; start with simple
  all-CPU shootdown for correctness.
* **Fault protocol:** mmap_lock read + PTE lock; check PTE under lock;
  allocate/prepare page outside or under controlled ref; install only if
  still empty; handle COW with atomic page ref counts and break-COW exactly
  once; pagecache lookup/install under pagecache lock; never copy_from_user
  while holding spinlock; on allocation failure unwind cleanly.  `mmu_map_user`
  currently allocates PD/PT pages implicitly — split allocation from PTE
  installation and lock the shared root/page tables.
* **Kernel mappings:** `kernel_pt_lock` around `map_page/unmap_page` and
  vmalloc/stack guard; shootdown all CPUs.  LAPIC/IOAPIC/HPET MMIO mapped
  once; per-CPU LAPIC base can be a per-CPU virtual mapping or the same
  direct-map address (APIC physical <4GiB); avoid per-CPU `ioremap` vmalloc
  if vmalloc is not yet SMP-safe.
* **AP boot page tables:** use a dedicated static low-memory `ap_boot_pgdir`
  (PAE root + low PD/PTs) that identity-maps the trampoline page and mirrors
  the kernel higher-half mappings, so the live kernel page table does not
  need a temporary identity mapping.  After AP reaches higher-half C code it
  loads `kernel_pgdir_phys()`.  Build both PAE and non-PAE variants if APs
  run on PAE; SMP requires APIC (Pentium+) but non-PAE is still possible;
  implement PAE first if needed, explicitly test non-PAE UP/uniprocessor or
  gate.
* **A20/CR4/EFER:** AP trampoline must reproduce BSP's paging mode, CR4 bits
  (PAE/PGE/PSE/SMEP/SMAP/OSFXSR), EFER.NXE, CR0 (PE/PG/WP/NE/MP), GDT/stack
  and segment setup.  Confirm A20 is enabled for APs; set it in trampoline if
  needed.  CPUID feature parity must be verified (same CPU model under QEMU).
* **Hugepages/swap:** hugepage block refcounts and swap slot maps need locks;
  block I/O from reclaim is sleepable and must not run under page-table/
  pagecache spinlocks.  `mm/highmem.c` allocation and kmap need preempt-safe
  per-CPU handling.  `mminit`/buddy lock ordering must be fixed before SMP.

### 6.6 SMP boot sequence (P5/P6)

Proposed sequence, split into arch/ia32 modules:

1. BSP boot as today → `arch_early_init()` sets GDT/TSS/IDT for CPU0, maps
   the boot direct map, detects CPU features/PAE, reserves low trampoline
   page and per-CPU areas.
2. Early ACPI RSDP/MADT discovery (before general driver init).  Build a
   CPU table `{cpu_index, apic_id, enabled}` from MADT local APIC entries
   (flag bit 0 enabled), record BSP's LAPIC ID; reject/limit >NR_CPUS with a
   clear log; detect x2APIC-only and fall back to UP with a warning.
3. Map local APIC/IOAPIC MMIO (fixed direct-map or ioremap at this stage);
   initialise BSP LAPIC; verify APIC IDs and version; mask legacy PIC;
   configure IOAPIC redirection entries to BSP for boot.
4. Initialise per-CPU `cpu_local[]`, per-CPU GDT/TSS/stacks, CPU0 `current`
   and idle; init scheduler ready for secondary idle tasks.
5. Copy/execute AP trampoline (P6): reserve low page(s) in E820/buddy,
   write startup parameters (`ap_boot_pgdir` physical, entry virtual,
   per-CPU stack top, GDT base/selector, apic_id-to-index), memory barrier,
   send INIT IPI + delay (10 ms) + SIPI twice with vector; wait for per-AP
   `started` (timeout e.g. 1s); log failures; do not start next until ready
   or timeout.  On AP: 16-bit real mode → enable A20/temp GDT → protected
   32-bit → load CR4/EFER/CR3 (ap_boot_pgdir) → CR0.PG → far jump higher-half
   → per-CPU GDT/TSS/IDT → C `arch_ap_entry(cpu)`; set started; enter idle/
   scheduler park.
6. Each AP initialises its LAPIC, programs its local LAPIC timer vector
   (calibrated against HPET or invariant TSC) with interrupts disabled until
   ready; installs per-CPU IDT; enables LAPIC; enters parked idle loop.
7. Once all APs are parked: BSP continues device/VFS/init setup; before the
   first user task, release APs to scheduler (or keep APs parked until a
   separate gate).  Device IRQs can stay BSP-routed until per-device locking
   and IRQ affinity exist; per-CPU LAPIC timer works independently.
8. IPI vectors: TLB shootdown (all), reschedule (single target), stop/park
   (all), call-function (later).  Use fixed vectors above 0x80, high priority
   in TPR as needed; handler sets flags/ack; shutdown/panic sends NMI or
   INIT?  Prefer NMI for panic stop with timeout; stop IPI for orderly
   halt.
9. `nosmp`/`maxcpus=1` skip MADT AP startup entirely; `-smp 1` must be
   indistinguishable from UP.  ACPI-less/non-APIC systems never send SIPI.

AP startup itself must not depend on the full VFS/allocators being SMP-safe:
use static/early allocations for trampoline, page tables, stacks and GDT/TSS.
Only after APs are parked in idle, and after P7 locking gates, should they
run arbitrary user/kernel code.

### 6.7 Preemption + SMP interactions (summary)

* A task may be preempted while holding a sleepable mutex; the owner must be
  preemptible and a waiter blocks on the mutex wait queue.  A spinlock,
  however, disables preemption (and IRQs if irqsave); never sleep inside.
* Kernel preemption of a task in a page fault/VFS copy/blocking path must be
  allowed only after all locks on that path are preemption-safe; any
  `preempt_disable` region must be short and cannot call `might_sleep`.
* Remote wakeup/resched: waking a higher-priority task on another CPU must
  IPI it; the target's `need_resched` bit is per-CPU.  Waking a local task
  sets local `need_resched` and the next preemption point acts.
* Priority inheritance/futex: PI boosts update a remote task's effective
  priority/policy; under SMP, target task's rq lock is required and a
  reschedule IPI must be sent.  Existing global `pi_states`/wait lists need
  locks.  Add a dedicated test after scheduler locks.
* Signals/stop/ptrace: remote pending signals and stops need target task lock
  + IPI (or wait until next user return); `waitpid`/`ptrace` state changes
  cannot be observed half-updated.
* CPU affinity/RT: `sched_setaffinity`, CFS migration, idle balancing later;
  initial SMP can pin user tasks round-robin on fork and keep kernel threads
  on BSP until per-CPU locking is proven.  Never let a task migrate while
  holding a raw per-CPU pointer/lock; migrate only at schedule boundaries.

### 6.8 Locking plan and canonical order

Start with **coarse, obviously correct locks**, then narrow after stress
tests.  Suggested initial locks and order from outermost to innermost (never
take an earlier one while holding a later one):

| Level | Lock | Protects | Notes |
| --- | --- | --- | --- |
| 0 | (none) | per-CPU/GS fields, IRQ state | IRQ/preempt disabled where needed |
| 1 | `tasklist_lock` (rwlock/mutex or spin+irq for signal/wakeup?) | global task list, pid lookup, child/sibling topology, `next_pid` | `find_task_by_pid` used from IRQ/signal paths; make lookup lock safe in IRQ or use RCU/refcount; initial spin+irqsave for short operations; task lifetime ref |
| 2 | `sched_lock` / per-CPU `rq_lock` | runqueue, task state, `current` transitions, vruntime | task-state transitions under rq lock; waitqueue wake acquires task/rq lock briefly |
| 3 | `files_lock` / `open_file` lock | fd table lists, fd entries, `open_file` offset/refcount/flock, shared files | `fork`/`dup`/`close`; per-file lock for offsets; avoid holding across VFS I/O |
| 4 | `vfs_mount_lock` | mount table/namespace table/fs_drivers | mostly read; rwlock or mutex |
| 5 | per-mm `mmap_lock` (sleepable) | VMA topology, mm_users, exec/exit | then `page_table_lock`; never take mmap_lock in IRQ |
| 6 | per-mm `ptlock` | PTE/PMD install, COW, TLB generation | spinlock; no I/O/copy under it |
| 7 | `pagecache_lock` | `pc_hash`, LRU, pc_count/dirty | spinlock for lookup/metadata; writeback/reclaim via sleepable mutex and drop spin before I/O |
| 8 | `buddy_lock`, per-slab cache lock | free lists, page metadata/refcounts | short spin+irqsave; no sleep; atomic refcounts |
| 9 | `block_cache_lock`, device request lock | block cache LRU/data, IDE/AHCI/floppy request state | sleepable I/O outside spin; device IRQ handler owns completion |
| 10 | `event_lock`, per-object locks | epoll/eventfd/timerfd/futex/AIO/io_uring/keyring/inotify/POSIX MQ/net tables | per-object spin/mutex as appropriate; wake under lock or after state update |
| 11 | `printk_lock`, kmsg lock | log ring/console serialisation | leaf lock; never printk under IRQ-off lock if avoidable; panic special path |

This is a *starter* table; every new lock gets a unique class ID and an
entry in `docs/locking.md` before use.  Specific notes:

* **Sleepable vs spin:** locks taken on paths that can block (VFS open/read,
  pagecache miss, swap, block I/O, exec) must be mutexes; IRQ/timer/futex/
  signal/wake paths need spin+irqsave locks.  Do not use a mutex in IRQ or
  under a spinlock.  If a read path must drop a mutex to do I/O, revalidate
  object/refcount after reacquiring (or pin refs).
* **Lock order for page fault:** `mmap_lock` → `ptlock` → `pagecache_lock` →
  `buddy_lock`; allocate/evict outside `ptlock` where possible, hold a ref on
  the pagecache entry; TLB shootdown after dropping `ptlock` (or use
  generation and synchronous IPI, but never call IPI while holding a lock
  another CPU may need to ack).  Verify with lockdep-lite.
* **Task lookup/lifetime:** `find_task_by_pid()` is called from IRQ handlers
  (signal/wakeup); use a spinlock/short rwlock and task refcount; never
  dereference a task pointer without a ref or tasklist/rq lock.  Replace
  global scans where practical; initial coarse lock is acceptable but must be
  IRQ-safe.
* **`irq_save` users** (buddy/resource/kmsg/highmem/etc): these become
  `spin_lock_irqsave` around the shared state; the IRQ-off window must not
  include copying user data/console/I/O.
* **Locking the scheduler and waitqueues** is the first conversion; a lock
  inversion there causes immediate deadlock/hangs on boot.  Add lockdep and
  stress before enabling preemption.

### 6.9 Transitional coarse lock ("BKL") policy

The kernel has no locks at all.  Converting every subsystem to fine locks
before booting any AP is a huge patch; alternatively a coarse lock can let
user tasks run on APs earlier.  We should not confuse the two:

* **Do not use a single global spinlock** for kernel entry: syscalls/page
  faults/block I/O sleep; a spinlock cannot be held across sleep.
* **Do not use a BKL as the final design.** It serialises all kernel work,
  hurts latency, and creates false safety: user-mode accesses, page faults,
  IRQs and remote wakeups still need fine locks.
* **Allowed scaffold (only if needed, `CONFIG_SMP_BRINGUP_BKL=y`):** a
  sleepable owner-tracked BKL held on kernel entry from user, released and
  reacquired around every blocking point/schedule, with explicit hooks in
  `schedule()`/waitqueue paths; IRQ handlers may run under BKL (if they can
  sleep no; they must not), or use only core locks + defer work; it must not
  cover the scheduler/waitqueue/core locks (those are converted in P3
  regardless).  Every syscall page fault/exception and driver entry must
  acquire it or be proven lock-free.  Lockdep must assert BKL is outermost
  and held across no spinlock.  Remove before SMP becomes default; keep a
  "no BKL" stress gate.
* **Recommended route:** P3 converts core locks; P7a boots APs only into
  parked idle and runs a kernel-only SMP self-test; P7b enables user tasks on
  APs only after coarse locks/BKL gate is green; then convert remaining
  subsystems and remove BKL by P8.  If schedule pressure requires, allow BKL
  behind the flag; never silently rely on it for user-page/driver safety.

### 6.10 Confirmed defect fixes to schedule before/with P2-P3

These are concrete, prioritized repairs found by the audit; each should be a
small commit with a regression test (most are valid on the current UP kernel
too):

1. **Layout/highmem:** make `mm_layout` the single source of truth (direct
   map, vmalloc, fixmap/kmap, vmalloc_end = fixmap_start - 1), add static
   assertions, fix `page_alloc_flags` highmem zero/GFP handling, and use
   `kmap` for highmem zeroing.  Align `include/paging.h` constants.
2. **Page refs / pagecache:** make page-ref operations atomic and
   `page_ref_dec_or_free` actually decrement; make `pagecache_get_page`
   return a pinned reference (or add pin/unpin), make invalidation/truncate
   drop only cache references and wait/shootdown for mapped PTEs; add tests
   for refcount and mapped-page invalidate.
3. **Waiters/reaping:** replace stack waiters or integrate them with task
   reaping; ensure futex and block waiters are never freed while linked;
   make `find_task_by_pid` return a referenced task; add `on_cpu` exit
   handshake and task refs.  Do this before any SMP stress.
4. **fd/file lifetime:** refactor `files_put_task` to operate on an explicit
   `files_struct *`; lock fd table; remove fd before final `open_file_put`;
   add pinned lookups for blocking reads/writes/events; ensure event objects
   and AIO/io_uring rings hold refs.  Add close/dup2/blocking-read race tests.
5. **Timer/IRQ:** make all EOI ordering consistent (EOI after handler, no
   schedule inside handler; early LAPIC EOI workaround removed); split
   global timekeeping from per-CPU scheduler tick; fix ACPI SCI sequencing
   and IOAPIC GSI-base/ISO routing; store MADT CPU/APIC IDs.
6. **Waitqueue/signal:** embed a lock in wait queues, introduce
   `wait_event`-style condition helpers, ensure signal delivery wakes the
   queue actually waited on, and audit `current->pending` vs
   `signal_pending_deliverable()` uses (`pipe`, `char`, `locks`, `sys_idle`).
7. **Block/driver:** move block admission to a proper per-device lock/queue;
   split block LRU lock from writeback; give AHCI per-port lock/slot/bounce
   ownership and sleepable IRQ waits; lock IDE DMA buffer/PRDT and floppy;
   audit every `irq_save` region for sleeping calls.
8. **Futex:** key wait/PI state by mm (and shared backing object), pin waiter
   lifetime, lock PI state, define PI→rq lock order and remote reschedule.
9. **ACPI/legacy devices:** decide BSP ownership or locks for AML/EC/CMOS/
   RTC/PCI/console; ACPI AML currently has no `Acquire` locking and must not
   run concurrently on APs.
10. **IDs/namespaces:** atomic/locked ID allocation and lazy root init;
    refcount namespace objects or make them immutable; validate setns.

---

## 7. Staged roadmap, gates and rollback

Feature freeze is part of P0: no syscall/feature work until SMP+preempt is
done or the project deliberately pauses this track.

### P0 — Baseline and scaffolding (1 short step)

Deliverables: record baseline `make kernel`, clean image validation, complete
`make run` matrix (486/pentium3/max/isapc), existing test counts; add
`CONFIG_*` build flags (defaults preserve current behaviour), `ARCH`
selection point, optional QEMU `SMP`/`MACHINE` variables in `tools/run.sh`
without changing defaults; add a `docs/locking.md` stub and lockdep build
option; add a stress smoke test runnable on UP.  Baseline serial logs and
image SHA saved under `build/` (not committed).  Gate: clean tree, all
baseline tests pass, no behaviour change.

### P1 — `/arch/ia32` mechanical split

See [arch-ia32.md](arch-ia32.md).  No locking/preemption changes.  Gate:
same matrix/test results, `ARCH=ia32` build, no generic `#include` of
arch-private headers, `check_kernel_isa.sh` still passes, clean image validates.
Rollback: single revert of Makefile/include moves; keep header compatibility
shims during transition.

### P2 — Concurrency foundation (still UP, non-preemptible)

Add atomics/barriers, ticket spinlocks + irqsave, mutexes, waitqueue
primitives, refcounts, `preempt_count`, per-CPU accessor infrastructure for
CPU0, lock-class/lockdep-lite, `might_sleep`/`in_atomic` assertions, lock
order documentation, atomic selftest at boot, debug builds.  Convert the
simplest IRQ-shared state first (e.g. buddy/slab/kmsg/printk locks) while
keeping all caller IF=0; run tests and a `lockdep` run with no lock order
warnings.  No SMP/preempt yet.  Gate: UP matrix passes with lock assertions;
forced lockdep stress passes; one lock per relevant subsystem, no raw
`irq_save` on shared state left in converted files.

### P3 — Core lock coverage (UP, non-preemptible)

Order of conversion (each a separate commit with tests):

1. scheduler/tasklist/pid/`current`, waitqueues, timer tick/accounting,
   sleep/wake, `kill`/signals, task exit/reap handshake (can defer SMP
   handshake until P5 but make locks and `on_cpu` fields ready);
2. mm refs, VMA/mmap lock, page-table lock, pagecache, buddy/slab, highmem/
   kmap, swap; COW/fault protocol; page-table/TLB interface (shootdown hook
   no-op UP);
3. fd/files/open_file/locks, mount/VFS, pipe/eventfd/epoll/timerfd, block
   cache/device requests;
4. IPC (SysV/msg/sem/shm), AIO/io_uring, keyring/inotify/POSIX MQ,
   net tables, perf/BPF, ptrace/futex PI;
5. printk/kmsg/console and panic.

Gate: all tests/regressions pass on UP; lockdep clean; stress tests with
forced context switches/IRQ injection pass; no `sleep_on` under a spinlock
(the new waitqueue helpers enforce); a code review checklist confirms no
unprotected writes to shared state introduced since audit.  At end of P3, no
raw `irq_save` remains as the only protection for shared state.

### P4 — UP kernel preemption

P4a voluntary (`PREEMPT_VOLUNTARY`): add `cond_resched`/`might_sleep` points,
audit long loops, keep IF=0 initially; measure preemption latency; fix every
`might_sleep` warning.  P4b timer preemption (`PREEMPT`): enable IF in kernel
after locks, `irq_enter/exit`, EOI-first-correct flow, `need_resched`
deferred scheduler, remove the LAPIC early-EOI workaround for test; run
long syscall/preempt stress and lockdep; check preempt_count invariants.  Gate:
UP+PREEMPT passes full tests + stress with 100% boot success over N runs; no
lost wakeups/deadlocks; IRQ-off sections bounded; `PREEMPT_NONE` unaffected.
Rollback: config flag to `PREEMPT_NONE`.

### P5 — Per-CPU model (still one online CPU)

Implement per-CPU `pcpu[]`, per-CPU GDT/TSS/#DF stack, per-CPU GS (kernel
percpu) and IDT load on CPU0, `current` macro, per-CPU idle task, per-CPU
timer/tick accounting scaffolding, per-CPU runqueue structures (CPU0 only),
APIC ID mapping/CPU table from MADT, early discovery; keep only CPU0 online.
Gate: identical UP matrix and tests; no global `current`/TSS/GDT/TLS object
remains; all per-CPU fields updated under preempt/IRQ rules.

### P6 — AP bringup in parked idle

Implement trampoline, `ap_boot_pgdir`, INIT/SIPI, AP per-CPU init, IPI
vectors, TLB shootdown plumbing (can start with no-op/test), AP idle tasks,
`nosmp`/`maxcpus`, QEMU `-smp 2`/4 boot tests.  APs park in idle, no user
tasks/device IRQs routed to them yet; BSP runs init.  Test AP startup,
per-CPU ticks, IPI ping, TLB shootdown self-test, stop/park, panic stop.
Gate: 1000 boots `-smp 2/4` no hang; AP count correct; `-smp 1` identical to
UP; AP failure timeout handled; watchdog/IPI test passes.

### P7 — Concurrent kernel execution on APs

7a: APs execute a kernel self-test/stress (no user) under locks; 7b: enable
scheduler migration/user tasks on APs with coarse bring-up lock if needed;
enable per-CPU timers and reschedule IPIs; page faults/TLB shootdown active;
device IRQs remain BSP-routed initially.  Gate: SMP stress suite with 2/4
CPUs (fork/exec/exit, mmap/COW, IPC, futex, signals, timers, file I/O, net,
AIO/io_uring), lockdep clean, no data corruption, boot reliability; inspect
that every syscall/exception path is either fine-locked or under the explicit
bring-up lock.  7c: start moving device IRQ affinity/round-robin only after
drivers are locked.

### P8 — Finish fine-grained SMP + SMP preemption

Remove BKL/coarse fallback; per-CPU runqueues and load balancing, migration,
affinity, RT/CFS SMP; enable `CONFIG_PREEMPT` with SMP; RT priority/IPI
preemption tests; long-duration soak; document remaining intentional
non-preemptible sections.  Gate: full matrix (UP no-preempt, UP preempt,
SMP=2/4 no-preempt, SMP=2/4 preempt; 486/isapc UP fallback), stress, lockdep,
panic/watchdog, image validation.

### Rollback and bisection

Every phase is a series of commits behind build flags; default config must
stay at the last green mode (`SMP=n`, `PREEMPT_NONE`).  Keep a `nosmp`,
`maxcpus=N`, `preempt=off`/build config and `panic_on_warn`; preserve serial
logs; never merge a phase that only passes intermittently.  A failed AP
bringup must not leave the machine spinning: timeout, log, mark CPU offline,
continue UP (unless `panic_on_smp_failure` test flag is set).

---

## 8. Verification plan

### 8.1 Build/runtime matrix (must stay green through all phases)

| Config | QEMU | Purpose |
| --- | --- | --- |
| `ARCH=ia32`, SMP=n, PREEMPT=n | 486, pentium3, max, isapc | baseline compatibility; 486 no PAE/APIC |
| SMP=n, PREEMPT=voluntary/full | max/pentium3 | UP preemption first (P4) |
| SMP=1 | max | proves per-CPU refactor equivalent to UP |
| SMP=2, 4 | max/qemu32 with APIC | AP boot, TLB/IPI, concurrency, preemption |
| `nosmp`, `maxcpus=1` | any | fallback/bisection |
| `CONFIG_DEBUG_LOCKS` | SMP=2/4 | lockdep, might_sleep, preempt assertions |
| 486/isapc + SMP build | 486/isapc | must remain UP/fallback, no SIPI/APIC crash |

Add `SMP=<n>` / `MACHINE=`/`QEMU_EXTRA` support to `tools/run.sh` (do not
break defaults) and a `tools/run_matrix.sh` extension; use serial console
headless runs and `tools/validate_image.sh` for each build.

### 8.2 Functional/stress tests to add

* **UP smoke after every phase**: existing `ipc_test`, `aio_test`,
  `event_test`, `mem_uring_test`, `proc_test`, `sync_test`, `clone_test`,
  `admin_test`, `ipcns_test`, plus `/bin` shell commands, `proot`/userland
  boot, `poweroff`, swap/block/net tests already in tree.
* **Lock primitive selftest**: atomic/cxchg/ticket lock under N CPUs/threads
  with contention; lockdep order/IRQ-state assertions; preempt_count checks.
* **Parallel syscall storm**: N processes/threads per CPU doing
  fork/exec/wait, mmap/munmap/mprotect/fork-COW, pipe/socket, read/write on
  tmpfs/ext2/block, futex wait/wake/PI, timers/signals, SysV IPC, eventfd/
  epoll/AIO/io_uring, keyring/inotify; run seconds-to-minutes; detect hangs,
  crashes, corruption, wrong results, leak.
* **Same-mm concurrent fault/COW**: two threads touching the same page;
  shared file mmap write/truncate/msync; mremap/munmap/exec/exit while the
  other CPU faults; verify page counts and data.
* **Task lifetime**: one CPU exits/execs while another waits/reaps/ptrace/
  process_vm/signal; repeated thousands; no UAF/panic.
* **Wakeup/race**: pipes/eventfd/futex/timers with many waiters and
  simultaneous wakers on different CPUs; lost-wakeup watchdog (timeout should
  never expire spuriously); `SIGSTOP`/`SIGCONT`/kill races.
* **TLB**: unmap/mprotect/COW/exec on shared mm while another CPU reads/
  writes; stale-TLB check; shootdown count/IPI ack; kernel stack guard/vmalloc
  map/unmap under SMP.
* **Timer/timekeeping**: per-CPU tick counters; sleep/nanosleep/posix timers
  accuracy under load; CPU time accounting; no double-advance of jiffies;
  invariant TSC vs HPET calibration.
* **Preemption**: long-running syscalls (large read/write, process_vm,
  fork copy), RT task preempts kernel CFS task; preempt_count audit; IRQ-off
  latency measurement; `might_sleep` BUG with forced atomic test; no lock
  held across schedule; `cond_resched` progress.
* **SMP boot/APIC/IPI**: AP count/IDs, AP parked/online state, INIT-SIPI
  timeout, `nosmp`, `-smp 4`, AP local timer ticks, IPI ping/stop/TLB,
  panic stops all CPUs, reboot/poweroff from non-BSP task.
* **Drivers/IRQ**: network (RTL8139) receive/transmit under CPU stress; IDE/
  AHCI/floppy block I/O concurrently; keyboard/serial; IRQ affinity if
  enabled; no sleep in hardirq; request ownership.
* **Soak/watchdog**: QEMU multiple boots, long headless runs with an
  external watchdog; serial log scan for `[BUG]`, lockdep, timeout, `panic`,
  corrupted counts; deterministic boot count.

### 8.3 Debug/instrumentation

Add `CONFIG_DEBUG_SPINLOCK` (magic/owner/IRQ state), lockdep-lite (class
order, per-CPU held lock chain, `in_irq` mismatch), `CONFIG_DEBUG_ATOMIC_SLEEP`
(might_sleep with preempt/IRQ), preempt-count underflow checks, task
`on_cpu`/state sanity, mm/TLB generation counters, per-CPU tick stats in
`/proc` or a debugfs file, QEMU `-d int,cpu_reset` for AP triple faults, GDB
stub (`GDB=1`) support with per-CPU `info threads`-like symbol location via
current CPU id.  A `panic()` must stop other CPUs (NMI/IPI) before printing.

---

## 9. Risk register / "do not do" list

| Risk | Why | Mitigation |
| --- | --- | --- |
| Boot deadlock from early lock ordering | scheduler/wait/timer locks interact at boot, IRQs | Convert scheduler/wait/timer first, lockdep, UP with forced preempt before APs; keep `nosmp`/`PREEMPT_NONE` |
| Lost wakeups | current sleep/wake relies on IF=0 and unlocked lists | Redesign waitqueue protocol before SMP; wake/resched IPI; timeout watchdog tests |
| TLB stale/double use/free | local-only invalidation, shared kernel PD, COW races | mm cpumask, synchronous shootdown, shootdown before free, fault/PTE locks; test COW/exec/exit |
| Use-after-free of tasks/mm/open_file | non-atomic refcounts, zombies freed while running | `refcount_t`, `on_cpu` exit handshake, task refs for lookups, lock task/mm/files |
| Allocator corruption | `irq_save` only protects local IRQs | buddy/slab spin+irqsave locks, atomic page refs, stress + poison/counters |
| Deadlock from sleeping under lock | VFS/pagecache/block allocate/sleep; existing code has internal schedule | Explicit sleepable vs atomic lock categories; `might_sleep`; never hold spinlock across I/O/copy; review every lock site |
| Lock inversion | No order today; many call chains | lockdep-lite + canonical order table; acquire/release patterns; stress |
| AP triple fault / no boot | trampoline/paging/GDT/A20/CR4 mismatch | Dedicated low `ap_boot_pgdir`, mirror BSP enable sequence, serial early output, timeout and offline fallback, `-smp 1` first |
| Preempting in IRQ/atomic | current timer calls scheduler; locks/IRQ state | EOI/timer split, irq_exit preemption, preempt_count, `in_atomic` checks; don't enable tick preempt until locks covered |
| Device corruption | drivers assume single CPU/one request; IRQ targets BSP | Keep IRQs BSP-routed initially; per-device locks + request ownership; extend to AP IRQs only after |
| Timing/timekeeping double count | per-CPU local timers each call global tick work | Designated timekeeper CPU/per-CPU ticks + atomic jiffies; invariant TSC/HPET calibration; tests |
| Regression in supported UP/486 | arch split and IF changes touch boot | Keep flags off, full matrix every phase, 486/isapc fallback gate |
| Heisenbugs / false confidence | SMP races rare; boot tests pass | Stress + lockdep + long soak + multiple CPUs; no feature defaults until green |

**Do not do:** bulk enable `sti`/preempt without lock coverage; use
`irq_save()` as the only lock; call `schedule()` from IRQ; hold a spinlock
across `copy_*`, block I/O, page fault, `printk` or `schedule`; free a task
whose `on_cpu` may be set; share GDT/TSS/IDT state across CPUs; rely on
global `current`/`kernel_task`; use local `invlpg` for shared/threaded mm;
assume one global tick; route APs device IRQs before driver locking; declare
SMP done while a build needs BKL or `-smp 1`.

---

## 10. Open decisions and recommended defaults

1. **Order: arch split first vs locks first?** Recommend P1 arch split first:
   concurrency changes touch the same arch files heavily, and the split is
   mechanical/testable with zero behavioural change.  Do not mix it with
   locking/preemption commits.
2. **Maximum CPUs / APIC:** start `NR_CPUS=8`, xAPIC flat model, PAE and
   non-PAE UP; SMP requires APIC, support `-smp 2/4` in QEMU.  Reject x2APIC
   boot with clear log (or support later); ignore disabled MADT CPU entries.
3. **Preemption model:** implement `PREEMPT_NONE`, `PREEMPT_VOLUNTARY`,
   `PREEMPT` selectable; test UP preempt before SMP preempt.  Target full
   tick preemption with preempt_count, but allow voluntary-only as first
   release if full tick preempt is not yet stable.
4. **BKL:** recommended not to rely on it; allow only behind
   `CONFIG_SMP_BRINGUP_BKL` for P7, with explicit rules and removal gate.
5. **Lock granularity:** start coarse (per-subsystem mutex + spin for
   IRQ-shared), then narrow; avoid premature per-CPU caches/lock-free
   structures.  Accept a temporary global scheduler lock only for the first
   SMP correctness milestone, then per-CPU runqueues.
6. **Timekeeping:** a designated timekeeper CPU (BSP initially) advances
   global time/wakeup timers; every CPU's local LAPIC timer drives local
   scheduler ticks/preemption.  Use HPET/invariant TSC for calibration; no
   per-CPU TSC scaling until invariant TSC is verified.
7. **IRQ routing initially:** all device IRQs stay on BSP; APs only run local
   timer/IPI and user/kernel tasks.  Move IRQs to APs only after device locks
   and affinity tests; never begin with AP device IRQs.
8. **Scope for first SMP milestone:** correct boot + parked APs + self-test +
   user tasks with core locks (possibly BKL scaffold); load balancing,
   hotplug, CPU power management, x2APIC, and NUMA are later/not now.
9. **Architecture API style:** compile-time `arch_*` APIs with one ia32
   implementation; no runtime function table until a second arch exists.
   Keep header names/aliases during P1 migration to avoid churn; enforce the
   boundary after.

---

## Appendix A — Audit evidence quick reference

| Area | Evidence |
| --- | --- |
| Boot/higher-half entry / boot page tables | `kernel/boot.s` (`_start`, `_start_higher`, identity map removal), `boot/stage1.S`, `boot/stage2.*` |
| Init order / late ACPI-APIC | `kernel/kernel.c:306-450`, `474-544` |
| Single GDT/TSS/#DF TSS/IDT | `kernel/cpu.c:18-175` |
| Single LAPIC object / BSP only | `kernel/lapic.c:14-134`; `kernel/irq.c:77-145` routes all IOAPIC vectors to `lapic_get_id()` |
| MADT CPU entries only logged | `driver/acpi/tables.c:219-330` |
| Timer ISR does global work + schedule | `kernel/timer.c:66-128`; LAPIC entry EOI-before-handler `173-203`; IRQ EOI-after-handler `kernel/irq.c:294-300` |
| IRQ/syscall entry frames | `kernel/isr.s` (IRQ stubs, `isr128`); `kernel/trap.c` |
| Context switch / CR3/TLS/FPU/debug | `kernel/context.s` (`switch_to`, `first_entry_trampoline`); `kernel/sched.c:994-1080` |
| Global scheduler state / list scans / fallback | `kernel/sched.c:29-40, 800-975` |
| Wait queues reliant on IF=0 | `kernel/sched.c:674-731` |
| Task exit/reap/lifetime | `kernel/process.c:58-235`; `kernel/sched.c:528-556, 979-991`; refs `process.c:323/405/422/443/457/596/606/685/712/729/1584` |
| Shared-mm init / local TLB | `kernel/paging.c:466-472, 550-563, 559-696`; `kernel/boot.s` |
| Stack guard mutates shared kernel PT | `kernel/sched.c:470-477`, `kernel/sched.c:533-541` |
| Buddy/slab/pagecache/kmap globals | `mm/buddy.c:27-45`, `mm/slab.c:47-48`, `mm/pagecache.c:32-39`, `mm/highmem.c` |
| Block layer globals/schedule | `driver/block/cache.c:31`, `driver/block/block.c:81-198`, `driver/block/ide.c` polling loops |
| VFS/mount/file refs | `fs/vfs.c:49-52, 313-405, 928-1033` |
| SysV IPC tables | `kernel/sysvipc.c:32-48` etc. |
| AIO/event/io_uring/keyring/inotify | `kernel/aio.c:36-43`, `event.c` (epoll list), `io_uring.c`, `keyctl.c:67`, `inotify.c:38-48` |
| Layout overlap / highmem | `mm/mminit.c:59-63`, `include/paging.h:25-26`, `mm/buddy.c:588-620,889-893` |
| Page ref/pagecache bugs | `mm/buddy.c:759-762`, `mm/pagecache.c:124-136,230-269,430-449` |
| FD/event lifetime | `fs/vfs.c:1270-1288,1391-1397`, `sched.c:331-338` |
| Waiters/reaping | `sched.c:656-667,683-731,979-991`, `futex.c:151-177`, `block.c:126-148` |
| ACPI SCI/IOAPIC/MADT | `kernel.c:421-427`, `driver/acpi/acpi.c:566-568`, `tables.c:219-330`, `ioapic.c:144-183` |
| Block/AHCI/IDE/cache | `ahci.c:36-43,166-167,482-513`, `ide.c:21,27`, `cache.c:61-93,176-210`, `block.c:126-198` |
| Build/test constraints | `Makefile` kernel sources/flags/linker; `tools/run.sh` (no `-smp`), `tools/validate_image.sh`, `tools/check_kernel_isa.sh` |

## Appendix B — Checklist before flipping SMP/PREEMPT defaults

- [ ] All P0/P1 findings in §4 have a landed fix or a reviewed, documented
      exception.
- [ ] `current`/TSS/GDT/TLS/LAPIC/IOAPIC/IDT/timer state per-CPU; no global
      writes from another CPU except via IPI/handshake.
- [ ] `spinlock_t`/`mutex_t`/waitqueue/refcount APIs used everywhere
      required; lockdep clean; no raw `irq_save` for shared state.
- [ ] No `schedule()` from hard IRQ; EOI ordering correct for every source;
      `need_resched` deferred preemption and `preempt_count` asserts green.
- [ ] Task exit/reap/final-switch handshake implemented; no free while
      `on_cpu`; refcounts atomic; fork/exec/exit serialized.
- [ ] TLB shootdown active; PTE/fault/COW/pagecache locks; kernel PD lock;
      stack guard/vmalloc synchronized.
- [ ] AP trampoline/acpi MADT table/per-CPU init/IPI/timekeeper tested;
      `-smp 1`, `-smp 2/4`, `nosmp`, UP 486/isapc all boot.
- [ ] No user tasks on APs until every syscall/exception path is covered;
      IRQs on BSP until drivers locked; BKL (if used) explicit and removable.
- [ ] Full regression + stress matrix passes repeatedly; image validation
      passes; docs/arch boundary enforced; rollback flags exist.

QED: the safe path is **arch split → primitives → locking → preemption on UP →
per-CPU → AP bringup in idle → concurrent SMP → remove scaffold → full SMP
preemption**.  Enabling `-smp` or kernel `sti` before these gates is the
dangerous shortcut this plan exists to prevent.
