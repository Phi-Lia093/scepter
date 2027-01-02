#ifndef ARCH_TIMER_H
#define ARCH_TIMER_H

#include <stdint.h>
#include "kernel/sched.h"

/* =========================================================================
 * System timer - i386 API.
 *
 * The scheduler tick source is selected after interrupt/clock init with the
 * priority LAPIC timer > HPET timer > PIT.  The PIT counter is kept running
 * for timer_read_count() busy-waits even when its IRQ is replaced.
 * ========================================================================= */

/**
 * timer_init - Initialize the system timer at the given frequency.
 * @param hz  Frequency in Hz (100 = 10 ms ticks)
 */
void timer_init(uint32_t hz);

/**
 * timer_get_ticks - Returns the total tick count since boot.
 */
uint32_t timer_get_ticks(void);

/**
 * timer_get_hz - Periodic timer interrupt frequency (e.g. 100).
 */
uint32_t timer_get_hz(void);

/* Choose the scheduler tick source after interrupt/clock initialization:
 * LAPIC timer, then HPET timer, then the already-running PIT. */
void timer_select_sched_source(uint32_t hz);
const char *timer_source_name(void);

/* HPET scheduler-timer hooks (one-shot timer 1 on IRQ8/GSI8). */
int hpet_sched_timer_init(uint32_t hz);
/* Rearm the next comparator; returns how many additional ticks were skipped
 * because the previous handler ran late (0 when on schedule). */
uint32_t hpet_sched_timer_rearm(void);
void hpet_sched_timer_disable(void);

/* =========================================================================
 * Clocksource abstraction
 *
 * Monotonic nanoseconds from HPET when the ACPI table and hardware are
 * present, otherwise a TSC calibrated against the periodic timer, otherwise
 * the PIT tick count.  CLOCK_REALTIME is the boot RTC value plus monotonic.
 * ========================================================================= */

#define KERNEL_CLOCK_REALTIME           0
#define KERNEL_CLOCK_MONOTONIC          1
#define KERNEL_CLOCK_PROCESS_CPUTIME_ID 2
#define KERNEL_CLOCK_THREAD_CPUTIME_ID 3

/* Detect/calibrate the clocksource.  Call after the timer interrupt and ACPI
 * are initialized. */
void clock_init(void);

/* Name of the selected clocksource: "HPET", "TSC" or "PIT". */
const char *clock_source_name(void);

/* Resolution of the active clocksource: 10 ms for PIT tick counts, else the
 * hardware counter's sub-microsecond granularity reported as 1 ns. */
uint32_t clock_resolution_ns(void);

/* Monotonic nanoseconds since boot; realtime is RTC boot time + monotonic. */
uint64_t clock_monotonic_ns(void);
uint64_t clock_realtime_ns(void);
/* Set CLOCK_REALTIME to an absolute 64-bit nanosecond value (stepped clock
 * set or NTP offset application). */
void clock_set_realtime_ns(uint64_t target_ns);

/* Realtime seconds since the Unix epoch (same source as time()/gettimeofday). */
uint32_t clock_realtime_sec(void);

/* Fill *ns for CLOCK_REALTIME / CLOCK_MONOTONIC / CLOCK_PROCESS_CPUTIME_ID.
 * Returns 0 on success, -EINVAL for an unsupported clock. */
int clock_get_ns(int clockid, uint64_t *ns);

/* Busy-wait for at least the given number of nanoseconds. */
void clock_busy_wait_ns(uint64_t ns);

/**
 * timer_read_count - Read the free-running timer counter.
 * @return Current counter value (implementation-defined units).  Used by
 *         drivers for short busy-waits while interrupts are disabled.
 */
uint16_t timer_read_count(void);

/* Wait queue woken on every timer tick; used by nanosleep() etc. */
extern wait_queue_head_t timer_wq;

#endif /* ARCH_TIMER_H */
