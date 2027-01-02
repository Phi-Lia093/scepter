#ifndef ARCH_IA32_ATOMIC_H
#define ARCH_IA32_ATOMIC_H

#include <stdint.h>

/* 32-bit atomic operations and memory barriers for i386 (486+).
 * lock-prefixed ALU operations and xchg/cmpxchg are available on 486+. */

typedef struct { volatile int32_t v; } atomic_t;
#define ATOMIC_INIT(n) { (n) }

static inline int32_t atomic_read(const atomic_t *a)
{
    return a->v;
}

static inline void atomic_set(atomic_t *a, int32_t v)
{
    a->v = v;
}

static inline void atomic_add(int32_t i, atomic_t *a)
{
    __asm__ volatile("lock; addl %1, %0" : "+m"(a->v) : "ir"(i) : "memory", "cc");
}

static inline void atomic_sub(int32_t i, atomic_t *a)
{
    __asm__ volatile("lock; subl %1, %0" : "+m"(a->v) : "ir"(i) : "memory", "cc");
}

static inline void atomic_inc(atomic_t *a)
{
    __asm__ volatile("lock; incl %0" : "+m"(a->v) : : "memory", "cc");
}

static inline void atomic_dec(atomic_t *a)
{
    __asm__ volatile("lock; decl %0" : "+m"(a->v) : : "memory", "cc");
}

static inline int32_t atomic_fetch_add(atomic_t *a, int32_t i)
{
    int32_t old = i;   /* xadd adds the register value into memory */
    __asm__ volatile("lock; xaddl %0, %1" : "+r"(old), "+m"(a->v) : : "memory", "cc");
    return old;
}

static inline int32_t atomic_fetch_sub(atomic_t *a, int32_t i)
{
    return atomic_fetch_add(a, -i);
}

static inline int32_t atomic_cmpxchg(atomic_t *a, int32_t old, int32_t newv)
{
    int32_t prev;
    __asm__ volatile("lock; cmpxchgl %2, %1"
                     : "=a"(prev), "+m"(a->v)
                     : "r"(newv), "0"(old)
                     : "memory", "cc");
    return prev;
}

static inline int32_t atomic_xchg(atomic_t *a, int32_t newv)
{
    int32_t old = newv;
    __asm__ volatile("xchgl %0, %1" : "+r"(old), "+m"(a->v) : : "memory");
    return old;
}

static inline int atomic_dec_and_test(atomic_t *a)
{
    return atomic_fetch_add(a, -1) == 1;
}

static inline int atomic_inc_and_test(atomic_t *a)
{
    return atomic_fetch_add(a, 1) == -1;
}

static inline void arch_barrier(void)
{
    __asm__ volatile("" ::: "memory");
}

/* Full memory barrier: x86 TSO plus a locked instruction for ordering
 * against all CPUs (486-safe; no MFENCE requirement). */
static inline void smp_mb(void)
{
    __asm__ volatile("lock; addl $0, (%%esp)" ::: "memory");
}

static inline void smp_rmb(void)
{
    __asm__ volatile("" ::: "memory");
}

static inline void smp_wmb(void)
{
    __asm__ volatile("" ::: "memory");
}

static inline void arch_cpu_relax(void)
{
    __asm__ volatile("rep; nop");
}

#define barrier() arch_barrier()

#endif /* ARCH_IA32_ATOMIC_H */
