#ifndef KERNEL_PREEMPT_H
#define KERNEL_PREEMPT_H

#include "kernel/percpu.h"
#include "arch/atomic.h"

/* Preemption / atomic-context tracking.  P2 keeps CONFIG_PREEMPT=none and
 * syscalls run with IF=0; preempt_count is tracked now, and P4 will make
 * timer-driven preemption conditional on this count. */
static inline int preempt_count(void)
{
    return (int)this_cpu()->preempt_count;
}

static inline void preempt_disable(void)
{
    this_cpu()->preempt_count++;
    arch_barrier();
}

static inline void preempt_enable(void)
{
    arch_barrier();
    if (this_cpu()->preempt_count)
        this_cpu()->preempt_count--;
}

static inline int in_interrupt(void)
{
    return this_cpu()->irq_nesting != 0;
}

static inline int in_atomic(void)
{
    return preempt_count() != 0 || in_interrupt();
}

void irq_enter(void);
void irq_exit(void);
void __might_sleep(const char *file, int line);

#if CONFIG_DEBUG_LOCKS
#define might_sleep() __might_sleep(__FILE__, __LINE__)
#else
#define might_sleep() do { } while (0)
#endif

#endif /* KERNEL_PREEMPT_H */
