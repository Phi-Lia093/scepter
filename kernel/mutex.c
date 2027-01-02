#include "kernel/mutex.h"
#include "kernel/sched.h"
#include "kernel/preempt.h"
#include "kernel/lockdep.h"
#include "lib/printk.h"

typedef struct mutex_waiter {
    list_head_t node;
    struct task_struct *task;
    int woken;
} mutex_waiter_t;

void mutex_init(mutex_t *m, const char *name)
{
    spin_lock_init(&m->lock, name, LOCK_CLASS_MUTEX);
    m->owner = NULL;
    INIT_LIST_HEAD(&m->waiters);
}

void mutex_lock(mutex_t *m)
{
    might_sleep();
    for (;;) {
        unsigned long flags = spin_lock_irqsave(&m->lock);
        if (!m->owner) {
            m->owner = current;
            spin_unlock_irqrestore(&m->lock, flags);
            return;
        }
        mutex_waiter_t w;
        w.task = current;
        w.woken = 0;
        INIT_LIST_HEAD(&w.node);
        list_add_tail(&w.node, &m->waiters);
        current->state = TASK_BLOCKED;
        spin_unlock_irqrestore(&m->lock, flags);
        schedule();
        flags = spin_lock_irqsave(&m->lock);
        if (!w.woken) {
            list_del(&w.node);
        }
        spin_unlock_irqrestore(&m->lock, flags);
    }
}

int mutex_trylock(mutex_t *m)
{
    if (in_atomic()) {
        __might_sleep(__FILE__, __LINE__);
        return 0;
    }
    unsigned long flags = spin_lock_irqsave(&m->lock);
    if (m->owner) {
        spin_unlock_irqrestore(&m->lock, flags);
        return 0;
    }
    m->owner = current;
    spin_unlock_irqrestore(&m->lock, flags);
    return 1;
}

void mutex_unlock(mutex_t *m)
{
    unsigned long flags = spin_lock_irqsave(&m->lock);
    m->owner = NULL;
    if (!list_empty(&m->waiters)) {
        mutex_waiter_t *w = list_first_entry(&m->waiters, mutex_waiter_t, node);
        list_del(&w->node);
        w->woken = 1;
        if (w->task && w->task->state == TASK_BLOCKED)
            w->task->state = TASK_READY;
    }
    spin_unlock_irqrestore(&m->lock, flags);
}

int mutex_is_locked(mutex_t *m)
{
    unsigned long flags = spin_lock_irqsave(&m->lock);
    int locked = m->owner != NULL;
    spin_unlock_irqrestore(&m->lock, flags);
    return locked;
}
