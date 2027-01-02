#include "kernel/preempt.h"
#include "lib/printk.h"

void irq_enter(void)
{
    this_cpu()->irq_nesting++;
}

void irq_exit(void)
{
    if (this_cpu()->irq_nesting)
        this_cpu()->irq_nesting--;
}

void __might_sleep(const char *file, int line)
{
    if (!in_atomic())
        return;
    /* In debug-lock builds this is a bug: a sleeping operation was reached
     * from IRQ context or while a spinlock/preempt-disable is held.  Avoid
     * calling schedule()/taking sleeping locks from the report path. */
    printk("[ATOMIC] might_sleep at %s:%d (preempt_count=%d irq_nesting=%u)\n",
           file, line, preempt_count(), (unsigned)this_cpu()->irq_nesting);
}
