/*
 * Minimal 64-bit integer division helpers for the kernel.
 *
 * Clang lowers 64-bit integer division to these symbols on i386.  The
 * algorithm is the same compiler-rt udivmoddi4 core used by the userland
 * runtime (runtime/compiler_rt.c); the floating-point complex helpers from
 * that file are deliberately not included because the kernel must run on a
 * no-FPU 486SX.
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
