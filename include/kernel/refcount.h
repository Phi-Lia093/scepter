#ifndef KERNEL_REFCOUNT_H
#define KERNEL_REFCOUNT_H

#include "arch/atomic.h"

typedef struct refcount {
    atomic_t refs;
} refcount_t;

#define REFCOUNT_INIT(n) { .refs = ATOMIC_INIT(n) }

static inline void refcount_set(refcount_t *r, int32_t n)
{
    atomic_set(&r->refs, n);
}

static inline int32_t refcount_read(const refcount_t *r)
{
    return atomic_read(&r->refs);
}

static inline void refcount_inc(refcount_t *r)
{
    atomic_inc(&r->refs);
}

/* Returns true when the count reaches zero (caller must release). */
static inline int refcount_dec_and_test(refcount_t *r)
{
    return atomic_dec_and_test(&r->refs);
}

static inline int refcount_inc_not_zero(refcount_t *r)
{
    int32_t old;
    for (;;) {
        old = atomic_read(&r->refs);
        if (old == 0)
            return 0;
        if (atomic_cmpxchg(&r->refs, old, old + 1) == old)
            return 1;
    }
}

/* Saturating check helper: returns 1 if increment was valid. */
static inline int refcount_add_not_zero(int32_t n, refcount_t *r)
{
    if (n == 0)
        return refcount_read(r) != 0;
    if (n < 0 || atomic_read(&r->refs) <= 0)
        return 0;
    atomic_add(n, &r->refs);
    return 1;
}

#endif /* KERNEL_REFCOUNT_H */
