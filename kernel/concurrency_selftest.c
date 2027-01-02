#include "kernel/sched.h"
#include "kernel/atomic.h"
#include "kernel/refcount.h"
#include "kernel/spinlock.h"
#include "kernel/mutex.h"
#include "kernel/wait.h"
#include "kernel/preempt.h"
#include "kernel/lockdep.h"
#include "lib/printk.h"
#include "lib/string.h"

static int conc_fail;

static void conc_check(const char *what, int ok)
{
    if (!ok) {
        conc_fail++;
        printk("[CONC] selftest FAIL: %s\n", what);
    }
}

void concurrency_selftest(void)
{
    conc_fail = 0;

    /* Atomics and refcounts. */
    atomic_t a = ATOMIC_INIT(0);
    conc_check("atomic init/read", atomic_read(&a) == 0);
    atomic_set(&a, 5);
    atomic_add(3, &a);
    conc_check("atomic set/add", atomic_read(&a) == 8);
    conc_check("atomic fetch_add", atomic_fetch_add(&a, 2) == 8 && atomic_read(&a) == 10);
    conc_check("atomic cmpxchg success", atomic_cmpxchg(&a, 10, 20) == 10 && atomic_read(&a) == 20);
    conc_check("atomic cmpxchg fail", atomic_cmpxchg(&a, 10, 30) == 20 && atomic_read(&a) == 20);
    conc_check("atomic xchg", atomic_xchg(&a, 7) == 20 && atomic_read(&a) == 7);
    atomic_set(&a, 2);
    conc_check("atomic dec_and_test", !atomic_dec_and_test(&a) && atomic_read(&a) == 1);
    conc_check("atomic dec_and_test zero", atomic_dec_and_test(&a) && atomic_read(&a) == 0);

    refcount_t rc = REFCOUNT_INIT(2);
    refcount_inc(&rc);
    conc_check("refcount inc/read", refcount_read(&rc) == 3);
    conc_check("refcount inc_not_zero", refcount_inc_not_zero(&rc) == 1 && refcount_read(&rc) == 4);
    conc_check("refcount dec", !refcount_dec_and_test(&rc) && refcount_read(&rc) == 3);
    refcount_set(&rc, 1);
    conc_check("refcount last dec", refcount_dec_and_test(&rc) && refcount_read(&rc) == 0);
    conc_check("refcount inc_not_zero dead", refcount_inc_not_zero(&rc) == 0);

    /* Ticket spinlock + preempt_count/atomic-context debug hooks. */
    spinlock_t sl;
    spin_lock_init(&sl, "selftest-spin", LOCK_CLASS_BUDDY);
    conc_check("preempt count starts zero", preempt_count() == 0 && !in_atomic());
    spin_lock(&sl);
    conc_check("spin_lock disables preempt", preempt_count() == 1 && in_atomic());
    spin_unlock(&sl);
    conc_check("spin_unlock restores preempt", preempt_count() == 0 && !in_atomic());
    unsigned long flags = spin_lock_irqsave(&sl);
    conc_check("irqsave lock state", preempt_count() == 1 && in_atomic());
    spin_unlock_irqrestore(&sl, flags);
    conc_check("irqrestore lock state", preempt_count() == 0 && !in_atomic());
    conc_check("spin_trylock free", spin_trylock(&sl) == 1);
    conc_check("spin_trylock held", spin_trylock(&sl) == 0);
    spin_unlock(&sl);
    conc_check("spin_trylock cleanup", preempt_count() == 0);

    /* Sleepable mutex (uncontended + trylock semantics). */
    mutex_t m;
    mutex_init(&m, "selftest-mutex");
    conc_check("mutex init unlocked", !mutex_is_locked(&m));
    mutex_lock(&m);
    conc_check("mutex locked by current", mutex_is_locked(&m));
    conc_check("mutex trylock held fails", mutex_trylock(&m) == 0);
    mutex_unlock(&m);
    conc_check("mutex unlocked", !mutex_is_locked(&m));
    conc_check("mutex trylock free succeeds", mutex_trylock(&m) == 1);
    mutex_unlock(&m);

    /* Lock-backed waitqueue primitives (no scheduling; dummy waiter). */
    waitq_t wq;
    waitq_init(&wq, "selftest-wait", LOCK_CLASS_WAIT);
    struct task_struct dummy;
    memset(&dummy, 0, sizeof(dummy));
    dummy.state = TASK_BLOCKED;
    waitq_entry_t e1, e2;
    memset(&e1, 0, sizeof(e1));
    memset(&e2, 0, sizeof(e2));
    waitq_add(&wq, &e1, &dummy);
    waitq_add(&wq, &e2, &dummy);
    conc_check("waitq add", e1.active && e2.active);
    conc_check("waitq wake all", waitq_wake_all(&wq) == 2 && dummy.state == TASK_READY &&
                                 !e1.active && !e2.active);
    conc_check("waitq empty", list_empty(&wq.entries));

    /* Lockdep self-test prints its own PASS/FAIL marker. */
    lockdep_selftest();

    if (conc_fail == 0)
        printk("[CONC] selftest PASS (atomics/refcount/spinlock/mutex/waitqueue)\n");
    else
        printk("[CONC] selftest FAIL (%d checks)\n", conc_fail);
}
