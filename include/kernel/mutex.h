#ifndef KERNEL_MUTEX_H
#define KERNEL_MUTEX_H

#include "lib/list.h"
#include "kernel/spinlock.h"

/* Sleepable mutex (P2 primitive).  Blocks on an internal wait list; never
 * use in IRQ/atomic context.  P3 converts blocking subsystems to this API. */
struct task_struct;

typedef struct mutex {
    spinlock_t lock;
    struct task_struct *owner;
    list_head_t waiters;
} mutex_t;

void mutex_init(mutex_t *m, const char *name);
void mutex_lock(mutex_t *m);
int mutex_trylock(mutex_t *m);
void mutex_unlock(mutex_t *m);
int mutex_is_locked(mutex_t *m);

#endif /* KERNEL_MUTEX_H */
