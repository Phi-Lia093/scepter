#include "kernel/lockdep.h"
#include "kernel/spinlock.h"
#include "kernel/percpu.h"
#include "kernel/preempt.h"
#include "lib/printk.h"
#include "lib/string.h"

#if CONFIG_DEBUG_LOCKS

typedef struct lockdep_cpu {
    uint32_t depth;
    uint32_t classes[LOCKDEP_MAX_HELD];
    const char *names[LOCKDEP_MAX_HELD];
    uint32_t errors;
    int in_report;
    int suppress_report;
} lockdep_cpu_t;

static lockdep_cpu_t lockdep_state[CONFIG_NR_CPUS];

void lockdep_init(void)
{
    memset(lockdep_state, 0, sizeof(lockdep_state));
}

static lockdep_cpu_t *ld_this(void)
{
    return &lockdep_state[arch_cpu_id()];
}

static void ld_report(lockdep_cpu_t *st, const char *kind,
                      const char *name, uint32_t cls,
                      const char *prev, uint32_t pcls)
{
    st->errors++;
    if (st->in_report || st->suppress_report)
        return;
    st->in_report = 1;
    printk("[LOCKDEP] %s: %s (class %u) after %s (class %u) [depth %u]\n",
           kind, name ? name : "?", cls, prev ? prev : "-", pcls,
           (unsigned)st->depth);
    st->in_report = 0;
}

void lockdep_acquire(struct spinlock *lock, int irq_disabled)
{
    if (!lock)
        return;
    lockdep_cpu_t *st = ld_this();
    if (st->in_report)
        return;
    if (in_interrupt() && !irq_disabled) {
        ld_report(st, "spin_lock in IRQ without irqsave",
                  lock->name, lock->class_id, "-", 0);
    }
    if (st->depth >= LOCKDEP_MAX_HELD) {
        ld_report(st, "held-lock stack overflow",
                  lock->name, lock->class_id, "-", 0);
        return;
    }
    if (st->depth > 0 && lock->class_id != 0 &&
        st->classes[st->depth - 1] != 0 &&
        lock->class_id < st->classes[st->depth - 1]) {
        ld_report(st, "lock-order violation", lock->name, lock->class_id,
                  st->names[st->depth - 1], st->classes[st->depth - 1]);
    }
    st->classes[st->depth] = lock->class_id;
    st->names[st->depth] = lock->name;
    st->depth++;
}

void lockdep_release(struct spinlock *lock)
{
    if (!lock)
        return;
    lockdep_cpu_t *st = ld_this();
    if (st->in_report)
        return;
    if (st->depth == 0) {
        ld_report(st, "unlock with empty held-lock stack",
                  lock->name, lock->class_id, "-", 0);
        return;
    }
    uint32_t top = st->depth - 1;
    if (st->classes[top] != lock->class_id ||
        st->names[top] != lock->name) {
        ld_report(st, "lock release order/identity mismatch",
                  lock->name, lock->class_id, st->names[top],
                  st->classes[top]);
    }
    st->depth = top;
}

uint32_t lockdep_errors(void)
{
    uint32_t total = 0;
    for (int i = 0; i < CONFIG_NR_CPUS; i++)
        total += lockdep_state[i].errors;
    return total;
}

void lockdep_reset_errors(void)
{
    for (int i = 0; i < CONFIG_NR_CPUS; i++)
        lockdep_state[i].errors = 0;
}

void lockdep_selftest(void)
{
    lockdep_cpu_t *st = ld_this();
    uint32_t before = st->errors;
    spinlock_t hi, lo;
    spin_lock_init(&hi, "selftest-hi", 80);
    spin_lock_init(&lo, "selftest-lo", 10);
    st->suppress_report = 1;
    lockdep_acquire(&hi, 1);
    lockdep_acquire(&lo, 1);
    uint32_t detected = st->errors - before;
    lockdep_release(&lo);
    lockdep_release(&hi);
    st->suppress_report = 0;
    st->errors = before;
    printk("[LOCKDEP] order selftest %s (violations=%u)\n",
           detected == 1 ? "PASS" : "FAIL", detected);
}

#else /* !CONFIG_DEBUG_LOCKS */

void lockdep_selftest(void)
{
    printk("[LOCKDEP] disabled (CONFIG_DEBUG_LOCKS=0); selftest skipped\n");
}

#endif
