#ifndef ARCH_TIMER_H
#define ARCH_TIMER_H

#include <stdint.h>
#include "kernel/sched.h"

/* =========================================================================
 * System timer – i386 API.
 *
 * The i386 PIT provides the periodic scheduling clock (IRQ0),
 * a global tick counter, and the wait queue woken on every tick
 * (used by nanosleep(), select()/poll() timeouts, ...).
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
 * timer_read_count - Read the free-running timer counter.
 * @return Current counter value (implementation-defined units).  Used by
 *         drivers for short busy-waits while interrupts are disabled.
 */
uint16_t timer_read_count(void);

/* Wait queue woken on every timer tick; used by nanosleep() etc. */
extern wait_queue_head_t timer_wq;

#endif /* ARCH_TIMER_H */
