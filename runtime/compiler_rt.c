/*
 * Minimal compiler runtime helpers for Scepter and musl userland.
 *
 * Clang lowers 64-bit integer division and C complex multiplication to these
 * symbols on i386.  The division core and the complex-multiplication logic are
 * adapted from LLVM compiler-rt (llvmorg-23.1.7):
 *   compiler-rt/lib/builtins/udivmoddi4.c
 *   compiler-rt/lib/builtins/muldc3.c
 *   compiler-rt/lib/builtins/mulsc3.c
 *   compiler-rt/lib/builtins/mulxc3.c
 *
 * The complex-division helpers are a scaled Smith algorithm rather than the
 * compiler-rt NaN/Inf special-case version.  They keep the denominator from
 * overflowing for ordinary finite values and are self-contained.
 *
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
 *
 * This file is deliberately not part of the kernel: it is compiled into the
 * Scepter libc and into the musl sysroot runtime instead.  The complex
 * helpers use the target's floating-point instructions.
 */

#include <limits.h>
#include <stdint.h>

typedef int32_t  si_int;
typedef uint32_t su_int;
typedef int64_t  di_int;
typedef uint64_t du_int;

typedef union {
    du_int all;
    struct {
        su_int low;
        su_int high;
    } s;
} udwords;

#define clzsi __builtin_clz
#define ctzsi __builtin_ctz

/*
 * Unsigned 64-bit division and remainder.  This is the compiler-rt
 * PowerPC-book algorithm: it operates on 32-bit limbs and never asks the
 * compiler for another 64-bit division.
 */
du_int __udivmoddi4(du_int a, du_int b, du_int *rem)
{
    const unsigned n_uword_bits = sizeof(su_int) * CHAR_BIT;
    const unsigned n_udword_bits = sizeof(du_int) * CHAR_BIT;
    udwords n, d, q, r;
    unsigned sr;

    n.all = a;
    d.all = b;

    if (n.s.high == 0) {
        if (d.s.high == 0) {
            if (rem)
                *rem = n.s.low % d.s.low;
            return n.s.low / d.s.low;
        }
        if (rem)
            *rem = n.s.low;
        return 0;
    }

    if (d.s.low == 0) {
        if (d.s.high == 0) {
            if (rem)
                *rem = n.s.high % d.s.low;
            return n.s.high / d.s.low;
        }
        if (n.s.low == 0) {
            if (rem) {
                r.s.high = n.s.high % d.s.high;
                r.s.low = 0;
                *rem = r.all;
            }
            return n.s.high / d.s.high;
        }
        if ((d.s.high & (d.s.high - 1)) == 0) {
            if (rem) {
                r.s.low = n.s.low;
                r.s.high = n.s.high & (d.s.high - 1);
                *rem = r.all;
            }
            return n.s.high >> ctzsi(d.s.high);
        }

        sr = clzsi(d.s.high) - clzsi(n.s.high);
        if (sr > n_uword_bits - 2) {
            if (rem)
                *rem = n.all;
            return 0;
        }
        ++sr;
        q.s.low = 0;
        q.s.high = n.s.low << (n_uword_bits - sr);
        r.s.high = n.s.high >> sr;
        r.s.low = (n.s.high << (n_uword_bits - sr)) |
                  (n.s.low >> sr);
    } else {
        if (d.s.high == 0) {
            if ((d.s.low & (d.s.low - 1)) == 0) {
                if (rem)
                    *rem = n.s.low & (d.s.low - 1);
                if (d.s.low == 1)
                    return n.all;
                sr = ctzsi(d.s.low);
                q.s.high = n.s.high >> sr;
                q.s.low = (n.s.high << (n_uword_bits - sr)) |
                          (n.s.low >> sr);
                return q.all;
            }

            sr = 1 + n_uword_bits + clzsi(d.s.low) - clzsi(n.s.high);
            if (sr == n_uword_bits) {
                q.s.low = 0;
                q.s.high = n.s.low;
                r.s.high = 0;
                r.s.low = n.s.high;
            } else if (sr < n_uword_bits) {
                q.s.low = 0;
                q.s.high = n.s.low << (n_uword_bits - sr);
                r.s.high = n.s.high >> sr;
                r.s.low = (n.s.high << (n_uword_bits - sr)) |
                          (n.s.low >> sr);
            } else {
                q.s.low = n.s.low << (n_udword_bits - sr);
                q.s.high = (n.s.high << (n_udword_bits - sr)) |
                           (n.s.low >> (sr - n_uword_bits));
                r.s.high = 0;
                r.s.low = n.s.high >> (sr - n_uword_bits);
            }
        } else {
            sr = clzsi(d.s.high) - clzsi(n.s.high);
            if (sr > n_uword_bits - 1) {
                if (rem)
                    *rem = n.all;
                return 0;
            }
            ++sr;
            q.s.low = 0;
            if (sr == n_uword_bits) {
                q.s.high = n.s.low;
                r.s.high = 0;
                r.s.low = n.s.high;
            } else {
                q.s.high = n.s.low << (n_uword_bits - sr);
                r.s.high = n.s.high >> sr;
                r.s.low = (n.s.high << (n_uword_bits - sr)) |
                          (n.s.low >> sr);
            }
        }
    }

    su_int carry = 0;
    for (; sr > 0; --sr) {
        r.s.high = (r.s.high << 1) | (r.s.low >> (n_uword_bits - 1));
        r.s.low = (r.s.low << 1) | (q.s.high >> (n_uword_bits - 1));
        q.s.high = (q.s.high << 1) | (q.s.low >> (n_uword_bits - 1));
        q.s.low = (q.s.low << 1) | carry;

        const di_int s =
            (di_int)(d.all - r.all - 1) >> (n_udword_bits - 1);
        carry = s & 1;
        r.all -= d.all & s;
    }
    q.all = (q.all << 1) | carry;
    if (rem)
        *rem = r.all;
    return q.all;
}

static du_int udiv_abs(di_int a)
{
    return a < 0 ? (du_int)(-(a + 1)) + 1 : (du_int)a;
}

di_int __divmoddi4(di_int a, di_int b, di_int *rem)
{
    du_int r = 0;
    du_int q = __udivmoddi4(udiv_abs(a), udiv_abs(b), &r);
    int neg = (a < 0) ^ (b < 0);

    if (rem)
        *rem = a < 0 ? (di_int)(0 - r) : (di_int)r;
    return neg ? (di_int)(0 - q) : (di_int)q;
}

du_int __udivdi3(du_int a, du_int b)
{
    return __udivmoddi4(a, b, 0);
}

du_int __umoddi3(du_int a, du_int b)
{
    du_int r = 0;
    (void)__udivmoddi4(a, b, &r);
    return r;
}

di_int __divdi3(di_int a, di_int b)
{
    return __divmoddi4(a, b, 0);
}

di_int __moddi3(di_int a, di_int b)
{
    di_int r = 0;
    (void)__divmoddi4(a, b, &r);
    return r;
}

/*
 * 64-bit shift and multiply helpers.  Clang emits calls to these on i386
 * for variable-count 64-bit shifts and 64x64 multiplies (BusyBox and other
 * C code exercise them); implement them with 32-bit limbs.
 */
du_int __ashldi3(du_int a, int b)
{
    if (b <= 0) return a;
    if (b >= 64) return 0;
    udwords x; x.all = a;
    if (b >= 32) return ((du_int)x.s.low) << (b - 32);
    return ((du_int)((x.s.high << b) | (x.s.low >> (32 - b))) << 32) |
           ((du_int)x.s.low << b);
}

du_int __lshrdi3(du_int a, int b)
{
    if (b <= 0) return a;
    if (b >= 64) return 0;
    udwords x; x.all = a;
    if (b >= 32) return (du_int)(x.s.high >> (b - 32));
    return ((du_int)(x.s.high >> b) << 32) |
           (du_int)((x.s.low >> b) | (x.s.high << (32 - b)));
}

di_int __ashrdi3(di_int a, int b)
{
    if (b <= 0) return a;
    if (b >= 64) return a < 0 ? -1 : 0;
    udwords x; x.all = (du_int)a;
    if (b >= 32) {
        uint32_t hi = (uint32_t)((int32_t)x.s.high >> (b - 32));
        return (di_int)(((du_int)hi << 32) | hi);
    }
    uint32_t hi = (uint32_t)((int32_t)x.s.high >> b);
    uint32_t lo = (x.s.low >> b) | (x.s.high << (32 - b));
    return (di_int)(((du_int)hi << 32) | lo);
}

du_int __muldi3(du_int a, du_int b)
{
    udwords x, y; x.all = a; y.all = b;
    du_int lo = (du_int)x.s.low * y.s.low;
    uint32_t hi = x.s.high * y.s.low + x.s.low * y.s.high +
                  (uint32_t)(lo >> 32);
    return (lo & 0xFFFFFFFFu) | ((du_int)hi << 32);
}

/*
 * C complex multiplication helpers.  These use _Complex in the return type so
 * they follow the same i386 SysV ABI as Clang's generated calls.  The body is
 * the scalarized complex multiply used by compiler-rt, including its handling
 * of NaN/Inf combinations.
 */
#define CRT_INFINITY_F __builtin_huge_valf()
#define CRT_INFINITY_D __builtin_huge_val()
#define CRT_INFINITY_L __builtin_huge_vall()

#define DEFINE_MULC3(NAME, T, ISINF, ISNAN, COPYSIGN, INF)                  \
    T _Complex NAME(T a, T b, T c, T d)                                   \
    {                                                                      \
        T ac = a * c;                                                      \
        T bd = b * d;                                                      \
        T ad = a * d;                                                      \
        T bc = b * c;                                                      \
        T _Complex z;                                                      \
                                                                           \
        __real__(z) = ac - bd;                                             \
        __imag__(z) = ad + bc;                                             \
        if (ISNAN(__real__(z)) && ISNAN(__imag__(z))) {                    \
            int recalc = 0;                                                \
            if (ISINF(a) || ISINF(b)) {                                    \
                a = COPYSIGN(ISINF(a) ? 1 : 0, a);                         \
                b = COPYSIGN(ISINF(b) ? 1 : 0, b);                         \
                if (ISNAN(c))                                              \
                    c = COPYSIGN(0, c);                                    \
                if (ISNAN(d))                                              \
                    d = COPYSIGN(0, d);                                    \
                recalc = 1;                                                \
            }                                                              \
            if (ISINF(c) || ISINF(d)) {                                    \
                c = COPYSIGN(ISINF(c) ? 1 : 0, c);                         \
                d = COPYSIGN(ISINF(d) ? 1 : 0, d);                         \
                if (ISNAN(a))                                              \
                    a = COPYSIGN(0, a);                                    \
                if (ISNAN(b))                                              \
                    b = COPYSIGN(0, b);                                    \
                recalc = 1;                                                \
            }                                                              \
            if (!recalc && (ISINF(ac) || ISINF(bd) ||                       \
                            ISINF(ad) || ISINF(bc))) {                     \
                if (ISNAN(a))                                              \
                    a = COPYSIGN(0, a);                                    \
                if (ISNAN(b))                                              \
                    b = COPYSIGN(0, b);                                    \
                if (ISNAN(c))                                              \
                    c = COPYSIGN(0, c);                                    \
                if (ISNAN(d))                                              \
                    d = COPYSIGN(0, d);                                    \
                recalc = 1;                                                \
            }                                                              \
            if (recalc) {                                                  \
                __real__(z) = INF * (a * c - b * d);                       \
                __imag__(z) = INF * (a * d + b * c);                       \
            }                                                              \
        }                                                                  \
        return z;                                                          \
    }

DEFINE_MULC3(__mulsc3, float, __builtin_isinf, __builtin_isnan,
             __builtin_copysignf, CRT_INFINITY_F)
DEFINE_MULC3(__muldc3, double, __builtin_isinf, __builtin_isnan,
             __builtin_copysign, CRT_INFINITY_D)
DEFINE_MULC3(__mulxc3, long double, __builtin_isinf, __builtin_isnan,
             __builtin_copysignl, CRT_INFINITY_L)

#undef DEFINE_MULC3

#define DEFINE_DIVC3(NAME, T, FABS)                                         \
    T _Complex NAME(T a, T b, T c, T d)                                   \
    {                                                                      \
        T _Complex z;                                                      \
        T r, den;                                                          \
                                                                           \
        if (FABS(c) >= FABS(d)) {                                          \
            r = d / c;                                                     \
            den = c + d * r;                                               \
            __real__(z) = (a + b * r) / den;                               \
            __imag__(z) = (b - a * r) / den;                               \
        } else {                                                           \
            r = c / d;                                                     \
            den = d + c * r;                                               \
            __real__(z) = (a * r + b) / den;                               \
            __imag__(z) = (b * r - a) / den;                               \
        }                                                                  \
        return z;                                                          \
    }

DEFINE_DIVC3(__divsc3, float, __builtin_fabsf)
DEFINE_DIVC3(__divdc3, double, __builtin_fabs)
DEFINE_DIVC3(__divxc3, long double, __builtin_fabsl)

#undef DEFINE_DIVC3
