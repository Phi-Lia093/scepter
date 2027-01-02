#include "kernel/wait.h"
#include "kernel/sched.h"
#include "kernel/lockdep.h"

void waitq_init(waitq_t *wq, const char *name, uint32_t cls)
{
    spin_lock_init(&wq->lock, name, cls);
    INIT_LIST_HEAD(&wq->entries);
}

void waitq_add(waitq_t *wq, waitq_entry_t *e, struct task_struct *task)
{
    unsigned long flags = spin_lock_irqsave(&wq->lock);
    e->task = task;
    e->flags = 0;
    e->active = 1;
    INIT_LIST_HEAD(&e->node);
    list_add_tail(&e->node, &wq->entries);
    spin_unlock_irqrestore(&wq->lock, flags);
}

void waitq_remove(waitq_t *wq, waitq_entry_t *e)
{
    unsigned long flags = spin_lock_irqsave(&wq->lock);
    if (e->active) {
        list_del(&e->node);
        e->active = 0;
    }
    spin_unlock_irqrestore(&wq->lock, flags);
}

static int waitq_wake(waitq_t *wq, int all)
{
    unsigned long flags = spin_lock_irqsave(&wq->lock);
    int n = 0;
    list_head_t *pos, *tmp;
    list_for_each_safe(pos, tmp, &wq->entries) {
        waitq_entry_t *e = list_entry(pos, waitq_entry_t, node);
        if (e->task && e->task->state == TASK_BLOCKED)
            e->task->state = TASK_READY;
        e->active = 0;
        list_del(&e->node);
        n++;
        if (!all)
            break;
    }
    spin_unlock_irqrestore(&wq->lock, flags);
    return n;
}

int waitq_wake_all(waitq_t *wq)
{
    return waitq_wake(wq, 1);
}

int waitq_wake_one(waitq_t *wq)
{
    return waitq_wake(wq, 0);
}
