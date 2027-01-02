#ifndef KERNEL_PERCPU_H
#define KERNEL_PERCPU_H

#include <stdint.h>
#include "arch/percpu.h"

/* Per-CPU data.  P2 provides the CPU0 instance and fields needed by
 * preemption/lock debugging; P5 moves current/idle/runqueues/TSS/APIC here. */
struct task_struct;
struct pcpu {
    uint32_t cpu_id;
    uint32_t apic_id;
    uint32_t preempt_count;
    uint32_t irq_nesting;
    uint32_t need_resched;
    uint64_t ticks;
    struct task_struct *current;
    struct task_struct *idle;
};

extern struct pcpu cpu_local[];

static inline struct pcpu *this_cpu(void)
{
    return arch_this_cpu();
}

#endif /* KERNEL_PERCPU_H */
