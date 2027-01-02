# Timer and Clock Support

This chapter was split out of [drivers.md](drivers.md) like the CPU chapter.
It covers the PIT, scheduler tick sources, HPET, TSC, timekeeping/RTC, and the
current timer audit against the timing enhancement suggestions.

Last updated: 2026-12-29.

## 1. Current implementation

### 1.1 PIT

`arch/ia32/time/timer.c` programs PIT channel 0 in **mode 2 (rate generator)** at the
scheduler frequency (100 Hz). Mode 2's decrementing counter is readable with
a latch command, which `timer_read_count()` uses:

```text
outb(0x43, 0x00)              ; latch channel 0
low = inb(0x40); high = inb(0x40)
return (high << 8) | low
```

The code uses a latch (not two unsynchronized reads), so a rollover between
the low and high bytes cannot corrupt the value. The PIT input clock is
1,193,182 Hz and the counter counts down by 1 per input clock in mode 2.
The counter wraps every ~54.9 ms at divisor 11931 (100 Hz), so any
`timer_read_count()`-based busy-wait must account for wrap by accumulating
`(uint16_t)(prev - cur)` differences; `clock_busy_wait_ns()` and the TSC
calibration loop do this. The counter is kept running when the scheduler tick
comes from LAPIC/HPET (only the IRQ route is masked), so it remains usable for
short busy-waits.

`dev/pit0` (char device 1) returns the low byte of the tick counter on read.

### 1.2 Scheduler tick source

Selected after interrupts and the clocksource are initialized, in priority
order **LAPIC timer > HPET timer 1 > PIT**:

- **LAPIC timer** (APIC mode): calibrated against the monotonic clocksource
  (HPET when present, otherwise TSC/PIT) with a 10 ms busy-wait; programmed in
  periodic mode on vector **0x70**. The vector is deliberately outside the
  PIC/IO-APIC range 0x20-0x2f (IRQ0/PIC remains 0x20), so the LAPIC tick can
  never collide with a PIC/IO-APIC line even if the PIT interrupt were
  unmasked. The LAPIC timer handler sends its own EOI. The PIT IRQ route is
  masked after selection (the PIT counter stays running).
- **HPET timer 1** (when LAPIC is unavailable): one-shot timer routed to
  IRQ8/GSI8. The IRQ8 handler rearms the comparator. It tracks the next
  deadline; if the handler ran late by one or more periods, it counts the
  missed ticks, advances the deadline by whole periods (no phase drift), and
  the IRQ wrapper replays the missed `timer_isr()` calls for accounting and
  wake-ups. A cumulative missed-tick counter is kept
  (`hpet_sched_missed_ticks()`). HPET timer 0 is unused (timer 1 is the
  scheduler source); legacy replacement mode is not enabled, keeping the PIT
  output alive.
- **PIT**: the original IRQ0 100 Hz tick remains as the final fallback.

Logs report the selected scheduler source and rate, e.g.
`[TICK] scheduler source: LAPIC timer @100 Hz (vector 0x70, calibrated rate)`
or `[TICK] scheduler source: HPET timer 1 (IRQ8) @100 Hz (one-shot, missed-tick
catch-up)`, or `PIT @100 Hz`.

Note: LAPIC calibration against the monotonic clocksource still uses a 10 ms
busy-wait; on HPET/TSC it no longer depends on PIT accuracy. The calibrated
period is stored (`timer_hz` is the requested rate; the LAPIC initial count is
derived from the measured count). There is no suspend/resume implementation,
so no resume recalibration path exists; this is noted as future work.

### 1.3 HPET

`arch/ia32/time/clock.c` maps the ACPI HPET table's MMIO, reads the 64-bit main
counter, and enables the main counter. HPET is the preferred **clocksource**.
The counter is read low-then-high (HPET latches the upper half when the lower
half is read), giving an atomic 64-bit snapshot; the implementation assumes a
64-bit main counter (typical for PC HPET; a 32-bit-only counter would wrap in
~7 minutes at 10 MHz and is not specially handled).

Timer 1 is used for the scheduler tick (one-shot, IRQ8/GSI8). Timer 0 and
legacy replacement mode are not used.

### 1.4 TSC

TSC is calibrated against the PIT counter at boot (sampling with a wrap-safe
accumulator). `CPUID.80000007:EDX[8]` (invariant TSC) is checked: if it is
absent, TSC is demoted to the PIT tick clocksource even when no HPET exists,
and the demotion is logged. TSC is single-CPU only (SMP is unsupported, so
cross-CPU TSC synchronization is not an issue). RDTSCP is not used (not needed
on the UP 486/Pentium-class targets). TSC is also used by AHCI boot-time
waits.

### 1.5 Timekeeping, RTC and syscalls

- `CLOCK_MONOTONIC` is nanoseconds since boot from HPET, calibrated TSC, or
  PIT tick count. `CLOCK_REALTIME` is the RTC boot timestamp plus the same
  monotonic clock, plus the RAM offset set by `settimeofday()`. Setting the
  wall clock therefore never moves the monotonic clock backwards.
- `clock_getres()` now reports the active resolution: 10 ms for the PIT tick
  clocksource, and 1 ns (hardware counter granularity) for HPET/TSC;
  `CLOCK_PROCESS_CPUTIME_ID` reports the scheduler-tick resolution.
- `nanosleep` and `clock_nanosleep` block on absolute monotonic deadlines and
  are woken by the scheduler tick; they do not busy-poll. `setitimer` supports
  `ITIMER_REAL`/`VIRTUAL`/`PROF`. POSIX timers and `timerfd` support
  one-shot/interval and absolute deadlines; POSIX timers implement
  SIGEV_NONE/SIGEV_SIGNAL/SIGEV_THREAD_ID (plain SIGEV_THREAD is a userspace
  helper-thread emulation and the kernel returns EINVAL as Linux does).
  `adjtimex`/`clock_adjtime`/`clock_adjtime64` implement the Linux timex
  query/status/frequency/offset/maxerror/esterror/timecon/TAI/tick interface
  with frequency slewing and offset stepping.  Time64 clock, timer, timerfd,
  signal-wait, select/poll, futex and sched_rr variants are implemented;
  `utimensat_time64` and tmpfs/statx carry 64-bit seconds and nanoseconds.
  On-disk ext2/minix/FAT timestamps retain the Linux 2.6.32 formats.
- RTC (`driver/char/rtc.c`): CMOS is read only at init. The driver waits for
  the update-in-progress (UIP) bit to clear before reading the time/date
  registers, so a read during an update cannot return mixed fields. There is
  no periodic RTC interrupt and no resynchronization after boot; the leap-year
  calculation assumes the 2000-2099 range and there is no century register
  (`0x32`) handling yet. `settimeofday()` adjusts a RAM offset rather than
  writing CMOS.

### 1.6 Idle and interrupt priority

The idle loop executes `sti; hlt` (so the CPU sleeps between interrupts), but
the periodic tick is **not** suppressed when idle: there is no tickless idle
or C-state/power management yet. Interrupt ordering is the controller's:
PIC priority is fixed (IRQ0 > IRQ8); under the LAPIC/IOAPIC path priority is
the APIC task/vector priority. The scheduler tick uses vector 0x70 with the
same handler as other interrupts; there is no explicit starvation guard
beyond the interrupt controller's arbitration.

## 2. Audit against the timer suggestions

| # | Suggestion | Status | Notes |
| ---: | --- | --- | --- |
| 12 | LAPIC calibration via 10 ms busy-wait; vector collision | **Partial** | Calibration now uses the monotonic clocksource (HPET > TSC > PIT). LAPIC tick vector moved to **0x70**, distinct from PIC/IOAPIC 0x20-0x2f. No resume recalibration (no suspend support). |
| 13 | HPET one-shot missed ticks; IRQ8 sharing; timer 0 unused | **Partial** | Missed-tick counting and catch-up replay added; timer 1 remains one-shot; IRQ8/GSI8 is not shared with an RTC IRQ handler (the RTC driver has no IRQ handler — it is polled at init), so no sharing conflict. Timer 0 remains unused and is documented. |
| 14 | TSC stability checks | **Partial** | `constant_tsc` (CPUID.80000007:EDX[8]) is checked and non-invariant TSC is demoted to PIT, logged. Single-CPU only; RDTSCP not needed/used. |
| 15 | PIT latch and mode 2; wrap-aware busy-wait | **Done** | `timer_read_count()` latches (0x00 command) and reads low/high; PIT channel 0 is in mode 2 (rate generator); calibration/busy-wait accumulators handle the ~54.9 ms counter wrap. |
| 16 | Monotonicity, 32-bit HPET wrap, clock_getres | **Partial** | `settimeofday` only changes realtime; monotonic comes from the monotonically increasing hardware counter. `clock_getres` now reports the real resolution. 64-bit HPET assumed; a 32-bit-only HPET is not rejected/handled. |
| 17 | RTC RAM offset drift, century, UIP | **Partial** | UIP is waited on. No periodic RTC interrupt/resync (no suspend); no century register (Y2100). |
| 18 | Sleep APIs | **Done** | `nanosleep`/`clock_nanosleep` block; `clock_getres` reports resolution; POSIX timers and `timerfd` support one-shot/interval/absolute deadlines; SIGEV_THREAD_ID and timex frequency/status/adjtime UAPI are implemented (plain SIGEV_THREAD is userspace-emulated as on Linux). |
| 19 | Tickless idle | **Missing** | Idle uses `sti; hlt`, but the periodic tick continues; no tickless/C-state support. |
| 20 | Timer interrupt priority | **Documented** | PIC fixed priority; APIC vector priority; tick uses vector 0x70; controller arbitrates, no explicit starvation guard. |
| 21 | Log calibrated rate and runtime tick counter | **Partial** | Logs source and requested/calibrated rate; tick counter readable via `/dev/pit0` low byte and `timer_get_ticks()`. |

## 3. Verification

- `486`: scheduler source HPET timer 1 (IRQ8, one-shot, missed-tick catch-up);
  `pentium3` and `max`: LAPIC timer vector 0x70; `isapc` 486: PIT — all boot
  to the timer test script, with `sleep`/`/proc/uptime` advancing.
- `clock_getres(CLOCK_MONOTONIC)` reported 10 ms on the PIT (`isapc`) run.
- The earlier scheduler matrix (LAPIC/HPET/PIT) and 8 GiB `mmtest` remain
  passing on this codebase.

## 4. Remaining limits

No tickless idle or power management; no suspend/resume recalibration; no
RTC periodic IRQ/century register; 32-bit-only HPET wrap not handled
(64-bit HPET assumed); LAPIC calibration still uses a 10 ms busy-wait but
against the monotonic source; timer IRQ starvation depends on the interrupt
controller's priority; plain SIGEV_THREAD is a userspace emulation as on
Linux.
