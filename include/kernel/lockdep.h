#ifndef KERNEL_LOCKDEP_H
#define KERNEL_LOCKDEP_H

#include <stdint.h>

/* Canonical lock classes (outer -> inner).  Keep in sync with docs/locking.md.
 * P2 only registers the locks converted in P2; P3 adds the remaining classes
 * and must preserve this ordering. */
#define LOCK_CLASS_CHILDREN    6
#define LOCK_CLASS_SIGNAL      112
#define LOCK_CLASS_PIDNS       113
#define LOCK_CLASS_WAIT        115
#define LOCK_CLASS_MUTEX       116
#define LOCK_CLASS_SCHED       118
#define LOCK_CLASS_SLAB        75
#define LOCK_CLASS_DMA         76
#define LOCK_CLASS_BUDDY       80
#define LOCK_CLASS_HIGHMEM     90
#define LOCK_CLASS_RESOURCE    100
#define LOCK_CLASS_PRINTK      119
#define LOCK_CLASS_KMSG        120

#define LOCKDEP_MAX_HELD 16

struct spinlock;

#if CONFIG_DEBUG_LOCKS
void lockdep_init(void);
void lockdep_acquire(struct spinlock *lock, int irq_disabled);
void lockdep_release(struct spinlock *lock);
uint32_t lockdep_errors(void);
void lockdep_reset_errors(void);
void lockdep_selftest(void);
#else
static inline void lockdep_init(void) { }
static inline void lockdep_acquire(struct spinlock *lock, int irq_disabled)
{
    (void)lock; (void)irq_disabled;
}
static inline void lockdep_release(struct spinlock *lock) { (void)lock; }
static inline uint32_t lockdep_errors(void) { return 0; }
static inline void lockdep_reset_errors(void) { }
void lockdep_selftest(void);
#endif

#endif /* KERNEL_LOCKDEP_H */
