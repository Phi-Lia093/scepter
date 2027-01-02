#ifndef KERNEL_WAIT_H
#define KERNEL_WAIT_H

#include <stdint.h>
#include "lib/list.h"
#include "kernel/spinlock.h"

/* New lock-backed waitqueue primitives (P2).  The legacy sleep_on/wake_up
 * API in sched.h remains for the existing callers until P3 converts them;
 * new code and selftests use these explicit prepare/add/wake helpers. */
struct task_struct;

typedef struct waitq_entry {
    list_head_t node;
    struct task_struct *task;
    uint32_t flags;
    int active;
} waitq_entry_t;

typedef struct waitq {
    spinlock_t lock;
    list_head_t entries;
} waitq_t;

void waitq_init(waitq_t *wq, const char *name, uint32_t cls);
void waitq_add(waitq_t *wq, waitq_entry_t *e, struct task_struct *task);
void waitq_remove(waitq_t *wq, waitq_entry_t *e);
int waitq_wake_all(waitq_t *wq);
int waitq_wake_one(waitq_t *wq);

#endif /* KERNEL_WAIT_H */
