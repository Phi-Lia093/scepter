#ifndef KERNEL_SPINLOCK_H
#define KERNEL_SPINLOCK_H

#include <stdint.h>
#include "arch/atomic.h"
#include "arch/machine.h"
#include "cpu.h"
#include "kernel/percpu.h"
#include "kernel/preempt.h"
#include "kernel/lockdep.h"
#include "lib/printk.h"

/* Ticket spinlock.  Fair on contention, simple, 32-bit atomic operations.
 * spin_lock disables preemption; irqsave variants also disable local IRQs.
 * Never sleep while holding a spinlock. */
#define SPINLOCK_MAGIC 0x51C0FFEEu
#define SPINLOCK_NO_CPU 0xFFFFFFFFu

typedef struct spinlock {
    atomic_t next;
    atomic_t owner;
    uint32_t magic;
    uint32_t class_id;
    const char *name;
    uint32_t owner_cpu;
} spinlock_t;

#define SPINLOCK_INITIALIZER(nm, cls) \
    { .next = ATOMIC_INIT(0), .owner = ATOMIC_INIT(0), \
      .magic = SPINLOCK_MAGIC, .class_id = (cls), .name = (nm), \
      .owner_cpu = SPINLOCK_NO_CPU }

static inline void spin_lock_init(spinlock_t *l, const char *name, uint32_t cls)
{
    atomic_set(&l->next, 0);
    atomic_set(&l->owner, 0);
    l->magic = SPINLOCK_MAGIC;
    l->class_id = cls;
    l->name = name;
    l->owner_cpu = SPINLOCK_NO_CPU;
}

static inline void __raw_spin_lock(spinlock_t *l)
{
#if CONFIG_DEBUG_LOCKS
    if (l->magic != SPINLOCK_MAGIC) {
        printk("[LOCK] spin_lock on uninitialized lock %p\n", (void *)l);
    }
#endif
    uint32_t ticket = (uint32_t)atomic_fetch_add(&l->next, 1);
    while ((uint32_t)atomic_read(&l->owner) != ticket)
        arch_cpu_relax();
    arch_barrier();
#if CONFIG_DEBUG_LOCKS
    l->owner_cpu = arch_cpu_id();
#endif
}

static inline void __raw_spin_unlock(spinlock_t *l)
{
    arch_barrier();
#if CONFIG_DEBUG_LOCKS
    l->owner_cpu = SPINLOCK_NO_CPU;
#endif
    uint32_t cur = (uint32_t)atomic_read(&l->owner);
    atomic_set(&l->owner, (int32_t)(cur + 1));
}

static inline void spin_lock(spinlock_t *l)
{
    preempt_disable();
    lockdep_acquire(l, 0);
    __raw_spin_lock(l);
}

static inline void spin_unlock(spinlock_t *l)
{
    __raw_spin_unlock(l);
    lockdep_release(l);
    preempt_enable();
}

static inline unsigned long spin_lock_irqsave(spinlock_t *l)
{
    unsigned long flags = irq_save();
    preempt_disable();
    lockdep_acquire(l, 1);
    __raw_spin_lock(l);
    return flags;
}

static inline void spin_unlock_irqrestore(spinlock_t *l, unsigned long flags)
{
    __raw_spin_unlock(l);
    lockdep_release(l);
    preempt_enable();
    irq_restore(flags);
}

static inline int spin_trylock(spinlock_t *l)
{
    preempt_disable();
    uint32_t next = (uint32_t)atomic_read(&l->next);
    if (next != (uint32_t)atomic_read(&l->owner)) {
        preempt_enable();
        return 0;
    }
    if ((uint32_t)atomic_cmpxchg(&l->next, (int32_t)next, (int32_t)(next + 1)) != next) {
        preempt_enable();
        return 0;
    }
    arch_barrier();
#if CONFIG_DEBUG_LOCKS
    l->owner_cpu = arch_cpu_id();
#endif
    lockdep_acquire(l, 0);
    return 1;
}

#endif /* KERNEL_SPINLOCK_H */
