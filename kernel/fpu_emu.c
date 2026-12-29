/* ============================================================================
 * x87 math emulation for CPUs without an x87 FPU
 *
 * This is a port of the Linux 0.11 kernel/math emulator by Linus Torvalds
 * (1991), including math_emulate.c, add.c, mul.c, div.c, compare.c,
 * convert.c, get_put.c and ea.c.  It uses the same temporary-real format and
 * the same limited instruction set as the original.  Scepter adaptations:
 *
 *   - the 108-byte x87 emulation state lives in task->fpu_state;
 *   - user memory is accessed through the process page tables with fault-in/
 *     COW handling, not the old get_fs/put_fs segment helpers;
 *   - unsupported instructions return SIGILL/SIGFPE instead of using the old
 *     non-local math_abort stack manipulation.
 *
 * The original is a deliberately small emulator: it covers the x87 loads,
 * stores, integer/BCD conversions, add/sub/mul/div, comparisons and control
 * word operations emitted by a 486-era compiler.  Transcendentals such as
 * FSQRT/FSIN are not implemented.
 * ============================================================================ */

#include "kernel/fpu_emu.h"
#include "uaccess.h"
#include "kernel/sched.h"
#include "kernel/signal.h"
#include "mm/vma.h"
#include "mm/pagefault.h"
#include "paging.h"
#include "lib/string.h"
#include <stddef.h>
#include <stdint.h>

#define I387 (*(x87_emu_state_t *)current->fpu_state)
#define ST(x) (*__st((x)))
#define PST(x) ((const temp_real *)__st((x)))

#define bswapw(x) ((uint16_t)(((uint16_t)(x) >> 8) | ((uint16_t)(x) << 8)))

/* -------------------------------------------------------------------------
 * Temporary real format (same layout as Linux 0.11).
 * ------------------------------------------------------------------------- */

typedef struct {
    int32_t a, b;
    int16_t exponent;
} temp_real;

typedef struct {
    uint16_t m0, m1, m2, m3, exponent;
} temp_real_unaligned;

typedef struct {
    int32_t a, b;
} long_real;

typedef long short_real;

typedef struct {
    int32_t a, b;
    int16_t sign;
} temp_int;

#define real_to_real(a,b) do { \
    uint32_t __lo, __hi; \
    uint16_t __ex; \
    memcpy(&__lo, (const void *)(a), 4); \
    memcpy(&__hi, (const char *)(a) + 4, 4); \
    memcpy(&__ex, (const char *)(a) + 8, 2); \
    memcpy((void *)(b), &__lo, 4); \
    memcpy((char *)(b) + 4, &__hi, 4); \
    memcpy((char *)(b) + 8, &__ex, 2); \
} while (0)

#define ROUNDING ((I387.cwd >> 10) & 3)
#define PRECISION ((I387.cwd >> 8) & 3)

#define BITS24 0
#define BITS53 2
#define BITS64 3

#define ROUND_NEAREST 0
#define ROUND_DOWN 1
#define ROUND_UP 2
#define ROUND_0 3

#define CONSTZ   (temp_real_unaligned) {0x0000,0x0000,0x0000,0x0000,0x0000}
#define CONST1   (temp_real_unaligned) {0x0000,0x0000,0x0000,0x8000,0x3FFF}
#define CONSTPI  (temp_real_unaligned) {0xC235,0x2168,0xDAA2,0xC90F,0x4000}
#define CONSTLN2 (temp_real_unaligned) {0x79AC,0xD1CF,0x17F7,0xB172,0x3FFE}
#define CONSTLG2 (temp_real_unaligned) {0xF799,0xFBCF,0x9A84,0x9A20,0x3FFD}
#define CONSTL2E (temp_real_unaligned) {0xF0BC,0x5C17,0x3B29,0xB8AA,0x3FFF}
#define CONSTL2T (temp_real_unaligned) {0x8AFE,0xCD1B,0x784B,0xD49A,0x4000}

#define set_IE() (I387.swd |= 1)
#define set_DE() (I387.swd |= 2)
#define set_ZE() (I387.swd |= 4)
#define set_OE() (I387.swd |= 8)
#define set_UE() (I387.swd |= 16)
#define set_PE() (I387.swd |= 32)

#define set_C0() (I387.swd |= 0x0100)
#define set_C1() (I387.swd |= 0x0200)
#define set_C2() (I387.swd |= 0x0400)
#define set_C3() (I387.swd |= 0x4000)

/* -------------------------------------------------------------------------
 * Exception frame and user-memory helpers.
 * ------------------------------------------------------------------------- */

struct info {
    uint32_t ___eax, ___ebx, ___ecx, ___edx;
    uint32_t ___esi, ___edi, ___ebp, ___esp;
    uint32_t ___eip, ___eflags;
    uint16_t ___cs, ___ds, ___es, ___fs, ___gs, ___ss;
    int abort_signal;
};

#define EAX (info->___eax)
#define EBX (info->___ebx)
#define ECX (info->___ecx)
#define EDX (info->___edx)
#define ESI (info->___esi)
#define EDI (info->___edi)
#define EBP (info->___ebp)
#define ESP (info->___esp)
#define EIP (info->___eip)
#define EFLAGS (info->___eflags)
#define CS (info->___cs)
#define DS (info->___ds)
#define ES (info->___es)
#define FS (info->___fs)

static struct info *emu_info;

static void emu_abort(int sig)
{
    if (emu_info && !emu_info->abort_signal)
        emu_info->abort_signal = sig;
}

static int emu_ensure(uint32_t addr, uint32_t size, int write)
{
    if (size == 0)
        return 0;
    if (addr >= KERNEL_VMA || size > KERNEL_VMA - addr)
        return -1;
    for (uint32_t page = addr & ~0xFFFu; page < addr + size; page += PAGE_SIZE) {
        vma_t *vma = vma_find(current, page);
        if (!vma || !(vma->vm_flags & (write ? VM_WRITE : VM_READ)))
            return -1;
        if (write) {
            if (mm_prepare_user_write(page) < 0)
                return -1;
        } else {
            if (mm_fault_in_page(page) < 0)
                return -1;
        }
    }
    return 0;
}

static uint32_t emu_get8(uint32_t addr)
{
    uint8_t v = 0;
    if (!emu_info || emu_info->abort_signal)
        return 0;
    if (emu_ensure(addr, 1, 0) < 0) {
        emu_abort(SIGSEGV);
        return 0;
    }
    memcpy(&v, (const void *)addr, 1);
    return v;
}

static uint32_t emu_get16(uint32_t addr)
{
    uint16_t v = 0;
    if (!emu_info || emu_info->abort_signal)
        return 0;
    if (emu_ensure(addr, 2, 0) < 0) {
        emu_abort(SIGSEGV);
        return 0;
    }
    memcpy(&v, (const void *)addr, 2);
    return v;
}

static uint32_t emu_get32(uint32_t addr)
{
    uint32_t v = 0;
    if (!emu_info || emu_info->abort_signal)
        return 0;
    if (emu_ensure(addr, 4, 0) < 0) {
        emu_abort(SIGSEGV);
        return 0;
    }
    memcpy(&v, (const void *)addr, 4);
    return v;
}

static void emu_put8(uint32_t addr, uint8_t v)
{
    if (!emu_info || emu_info->abort_signal)
        return;
    if (emu_ensure(addr, 1, 1) < 0) {
        emu_abort(SIGSEGV);
        return;
    }
    memcpy((void *)addr, &v, 1);
}

static void emu_put16(uint32_t addr, uint16_t v)
{
    if (!emu_info || emu_info->abort_signal)
        return;
    if (emu_ensure(addr, 2, 1) < 0) {
        emu_abort(SIGSEGV);
        return;
    }
    memcpy((void *)addr, &v, 2);
}

static void emu_put32(uint32_t addr, uint32_t v)
{
    if (!emu_info || emu_info->abort_signal)
        return;
    if (emu_ensure(addr, 4, 1) < 0) {
        emu_abort(SIGSEGV);
        return;
    }
    memcpy((void *)addr, &v, 4);
}

static void emu_verify_write(uint32_t addr, uint32_t size)
{
    if (!emu_info || emu_info->abort_signal)
        return;
    if (emu_ensure(addr, size, 1) < 0)
        emu_abort(SIGSEGV);
}

#define get_fs_byte(p) ((uint8_t)emu_get8((uint32_t)(p)))
#define get_fs_word(p) ((uint16_t)emu_get16((uint32_t)(p)))
#define get_fs_long(p) ((uint32_t)emu_get32((uint32_t)(p)))
#define put_fs_byte(v,p) emu_put8((uint32_t)(p), (uint8_t)(v))
#define put_fs_word(v,p) emu_put16((uint32_t)(p), (uint16_t)(v))
#define put_fs_long(v,p) emu_put32((uint32_t)(p), (uint32_t)(v))
#define verify_area(p,s) emu_verify_write((uint32_t)(p), (uint32_t)(s))

/* -------------------------------------------------------------------------
 * Temporary-real arithmetic.
 * ------------------------------------------------------------------------- */

#define NEGINT(a) \
    __asm__("notl %0 ; notl %1 ; addl $1,%0 ; adcl $0,%1" \
            : "=r" ((a)->a), "=r" ((a)->b) \
            : "0" ((a)->a), "1" ((a)->b))

static void signify(temp_real *a)
{
    a->exponent += 2;
    __asm__("shrdl $2,%1,%0 ; shrl $2,%1"
            : "=r" (a->a), "=r" (a->b)
            : "0" (a->a), "1" (a->b));
    if (a->exponent < 0)
        NEGINT(a);
    a->exponent &= 0x7fff;
}

static void unsignify(temp_real *a)
{
    if (!(a->a || a->b)) {
        a->exponent = 0;
        return;
    }
    a->exponent &= 0x7fff;
    if (a->b < 0) {
        NEGINT(a);
        a->exponent |= 0x8000;
    }
    while (a->b >= 0) {
        a->exponent--;
        __asm__("addl %0,%0 ; adcl %1,%1"
                : "=r" (a->a), "=r" (a->b)
                : "0" (a->a), "1" (a->b));
    }
}

static void fadd(const temp_real *src1, const temp_real *src2, temp_real *result)
{
    temp_real a, b;
    int x1, x2, shift;

    x1 = src1->exponent & 0x7fff;
    x2 = src2->exponent & 0x7fff;
    if (x1 > x2) {
        a = *src1;
        b = *src2;
        shift = x1 - x2;
    } else {
        a = *src2;
        b = *src1;
        shift = x2 - x1;
    }
    if (shift >= 64) {
        *result = a;
        return;
    }
    if (shift >= 32) {
        b.a = b.b;
        b.b = 0;
        shift -= 32;
    }
    __asm__("shrdl %4,%1,%0 ; shrl %4,%1"
            : "=r" (b.a), "=r" (b.b)
            : "0" (b.a), "1" (b.b), "c" ((char)shift));
    signify(&a);
    signify(&b);
    __asm__("addl %4,%0 ; adcl %5,%1"
            : "=r" (a.a), "=r" (a.b)
            : "0" (a.a), "1" (a.b), "g" (b.a), "g" (b.b));
    unsignify(&a);
    *result = a;
}

static void shift128(int *c)
{
    __asm__("movl (%0),%%eax ; addl %%eax,(%0)\n\t"
            "movl 4(%0),%%eax ; adcl %%eax,4(%0)\n\t"
            "movl 8(%0),%%eax ; adcl %%eax,8(%0)\n\t"
            "movl 12(%0),%%eax ; adcl %%eax,12(%0)"
            :: "r" ((long)c) : "ax");
}

static void mul64(const temp_real *a, const temp_real *b, int *c)
{
    __asm__("movl (%0),%%eax\n\t"
            "mull (%1)\n\t"
            "movl %%eax,(%2)\n\t"
            "movl %%edx,4(%2)\n\t"
            "movl 4(%0),%%eax\n\t"
            "mull 4(%1)\n\t"
            "movl %%eax,8(%2)\n\t"
            "movl %%edx,12(%2)\n\t"
            "movl (%0),%%eax\n\t"
            "mull 4(%1)\n\t"
            "addl %%eax,4(%2)\n\t"
            "adcl %%edx,8(%2)\n\t"
            "adcl $0,12(%2)\n\t"
            "movl 4(%0),%%eax\n\t"
            "mull (%1)\n\t"
            "addl %%eax,4(%2)\n\t"
            "adcl %%edx,8(%2)\n\t"
            "adcl $0,12(%2)"
            :: "b" ((long)a), "c" ((long)b), "D" ((long)c)
            : "ax", "dx");
}

static void fmul(const temp_real *src1, const temp_real *src2,
                 temp_real *result)
{
    int i, sign;
    int tmp[4] = {0, 0, 0, 0};

    sign = (src1->exponent ^ src2->exponent) & 0x8000;
    i = (src1->exponent & 0x7fff) + (src2->exponent & 0x7fff) - 16383 + 1;
    if (i < 0) {
        result->exponent = sign;
        result->a = result->b = 0;
        return;
    }
    if (i > 0x7fff) {
        set_OE();
        return;
    }
    mul64(src1, src2, tmp);
    if (tmp[0] || tmp[1] || tmp[2] || tmp[3])
        while (i && tmp[3] >= 0) {
            i--;
            shift128(tmp);
        }
    else
        i = 0;
    result->exponent = i | sign;
    result->a = tmp[2];
    result->b = tmp[3];
}

static void shift_left128(int *c)
{
    __asm__ __volatile__("movl (%0),%%eax ; addl %%eax,(%0)\n\t"
                         "movl 4(%0),%%eax ; adcl %%eax,4(%0)\n\t"
                         "movl 8(%0),%%eax ; adcl %%eax,8(%0)\n\t"
                         "movl 12(%0),%%eax ; adcl %%eax,12(%0)"
                         :: "r" ((long)c) : "ax");
}

static void shift_right128(int *c)
{
    __asm__("shrl $1,12(%0) ; rcrl $1,8(%0) ; rcrl $1,4(%0) ; rcrl $1,(%0)"
            :: "r" ((long)c));
}

static int try_sub(int *a, int *b)
{
    char ok;

    __asm__ __volatile__("movl (%1),%%eax ; subl %%eax,(%2)\n\t"
                         "movl 4(%1),%%eax ; sbbl %%eax,4(%2)\n\t"
                         "movl 8(%1),%%eax ; sbbl %%eax,8(%2)\n\t"
                         "movl 12(%1),%%eax ; sbbl %%eax,12(%2)\n\t"
                         "setae %%al"
                         : "=a" (ok) : "c" ((long)a), "d" ((long)b));
    return ok;
}

static void div64(int *a, int *b, int *c)
{
    int tmp[4];
    int i;
    unsigned int mask = 0;

    c += 4;
    for (i = 0; i < 64; i++) {
        if (!(mask >>= 1)) {
            c--;
            mask = 0x80000000u;
        }
        tmp[0] = a[0]; tmp[1] = a[1];
        tmp[2] = a[2]; tmp[3] = a[3];
        if (try_sub(b, tmp)) {
            *c |= mask;
            a[0] = tmp[0]; a[1] = tmp[1];
            a[2] = tmp[2]; a[3] = tmp[3];
        }
        shift_right128(b);
    }
}

static void fdiv(const temp_real *src1, const temp_real *src2,
                 temp_real *result)
{
    int i, sign;
    int a[4], b[4], tmp[4] = {0, 0, 0, 0};

    sign = (src1->exponent ^ src2->exponent) & 0x8000;
    if (!(src2->a || src2->b)) {
        set_ZE();
        return;
    }
    i = (src1->exponent & 0x7fff) - (src2->exponent & 0x7fff) + 16383;
    if (i < 0) {
        set_UE();
        result->exponent = sign;
        result->a = result->b = 0;
        return;
    }
    a[0] = a[1] = 0;
    a[2] = src1->a;
    a[3] = src1->b;
    b[0] = b[1] = 0;
    b[2] = src2->a;
    b[3] = src2->b;
    while (b[3] >= 0) {
        i++;
        shift_left128(b);
    }
    div64(a, b, tmp);
    if (tmp[0] || tmp[1] || tmp[2] || tmp[3]) {
        while (i && tmp[3] >= 0) {
            i--;
            shift_left128(tmp);
        }
        if (tmp[3] >= 0)
            set_DE();
    } else
        i = 0;
    if (i > 0x7fff) {
        set_OE();
        return;
    }
    if (tmp[0] || tmp[1])
        set_PE();
    result->exponent = i | sign;
    result->a = tmp[2];
    result->b = tmp[3];
}

static void clear_Cx(void)
{
    I387.swd &= ~0x4500u;
}

static void normalize(temp_real *a)
{
    int i = a->exponent & 0x7fff;
    int sign = a->exponent & 0x8000;

    if (!(a->a || a->b)) {
        a->exponent = 0;
        return;
    }
    while (i && a->b >= 0) {
        i--;
        __asm__("addl %0,%0 ; adcl %1,%1"
                : "=r" (a->a), "=r" (a->b)
                : "0" (a->a), "1" (a->b));
    }
    a->exponent = i | sign;
}

static void ftst(const temp_real *a)
{
    temp_real b;

    clear_Cx();
    b = *a;
    normalize(&b);
    if (b.a || b.b || b.exponent) {
        if (b.exponent < 0)
            set_C0();
    } else
        set_C3();
}

static void fcom(const temp_real *src1, const temp_real *src2)
{
    temp_real a;

    a = *src1;
    a.exponent ^= 0x8000;
    fadd(&a, src2, &a);
    ftst(&a);
}

static void fucom(const temp_real *src1, const temp_real *src2)
{
    fcom(src1, src2);
}

/* -------------------------------------------------------------------------
 * Real/integer conversions (Linux 0.11 convert.c).
 * ------------------------------------------------------------------------- */

static void short_to_temp(const short_real *a, temp_real *b)
{
    if (!(*a & 0x7fffffff)) {
        b->a = b->b = 0;
        b->exponent = *a ? (int16_t)0x8000 : 0;
        return;
    }
    b->exponent = ((*a >> 23) & 0xff) - 127 + 16383;
    if (*a < 0)
        b->exponent |= 0x8000;
    b->b = (*a << 8) | 0x80000000;
    b->a = 0;
}

static void long_to_temp(const long_real *a, temp_real *b)
{
    if (!a->a && !(a->b & 0x7fffffff)) {
        b->a = b->b = 0;
        b->exponent = a->b ? (int16_t)0x8000 : 0;
        return;
    }
    b->exponent = ((a->b >> 20) & 0x7ff) - 1023 + 16383;
    if (a->b < 0)
        b->exponent |= 0x8000;
    b->b = 0x80000000 | (a->b << 11) | (((uint32_t)a->a) >> 21);
    b->a = a->a << 11;
}

static void temp_to_short(const temp_real *a, short_real *b)
{
    if (!(a->exponent & 0x7fff)) {
        *b = (a->exponent) ? 0x80000000 : 0;
        return;
    }
    *b = ((((long)a->exponent) - 16383 + 127) << 23) & 0x7f800000;
    if (a->exponent < 0)
        *b |= 0x80000000;
    *b |= (a->b >> 8) & 0x007fffff;
    switch (ROUNDING) {
        case ROUND_NEAREST:
            if ((a->b & 0xff) > 0x80)
                ++*b;
            break;
        case ROUND_DOWN:
            if ((a->exponent & 0x8000) && (a->b & 0xff))
                ++*b;
            break;
        case ROUND_UP:
            if (!(a->exponent & 0x8000) && (a->b & 0xff))
                ++*b;
            break;
    }
}

static void temp_to_long(const temp_real *a, long_real *b)
{
    if (!(a->exponent & 0x7fff)) {
        b->a = 0;
        b->b = (a->exponent) ? 0x80000000 : 0;
        return;
    }
    b->b = (((0x7fff & (long)a->exponent) - 16383 + 1023) << 20) & 0x7ff00000;
    if (a->exponent < 0)
        b->b |= 0x80000000;
    b->b |= (a->b >> 11) & 0x000fffff;
    b->a = a->b << 21;
    b->a |= (a->a >> 11) & 0x001fffff;
    switch (ROUNDING) {
        case ROUND_NEAREST:
            if ((a->a & 0x7ff) > 0x400)
                __asm__("addl $1,%0 ; adcl $0,%1"
                        : "=r" (b->a), "=r" (b->b)
                        : "0" (b->a), "1" (b->b));
            break;
        case ROUND_DOWN:
            if ((a->exponent & 0x8000) && (a->b & 0xff))
                __asm__("addl $1,%0 ; adcl $0,%1"
                        : "=r" (b->a), "=r" (b->b)
                        : "0" (b->a), "1" (b->b));
            break;
        case ROUND_UP:
            if (!(a->exponent & 0x8000) && (a->b & 0xff))
                __asm__("addl $1,%0 ; adcl $0,%1"
                        : "=r" (b->a), "=r" (b->b)
                        : "0" (b->a), "1" (b->b));
            break;
    }
}

static void real_to_int(const temp_real *a, temp_int *b)
{
    int shift = 16383 + 63 - (a->exponent & 0x7fff);
    uint32_t underflow;

    b->a = b->b = underflow = 0;
    b->sign = (a->exponent < 0);
    if (shift < 0) {
        set_OE();
        return;
    }
    if (shift < 32) {
        b->b = a->b; b->a = a->a;
    } else if (shift < 64) {
        b->a = a->b; underflow = a->a;
        shift -= 32;
    } else if (shift < 96) {
        underflow = a->b;
        shift -= 64;
    } else
        return;
    __asm__("shrdl %2,%1,%0"
            : "=r" (underflow), "=r" (b->a)
            : "c" ((char)shift), "0" (underflow), "1" (b->a));
    __asm__("shrdl %2,%1,%0"
            : "=r" (b->a), "=r" (b->b)
            : "c" ((char)shift), "0" (b->a), "1" (b->b));
    __asm__("shrl %1,%0"
            : "=r" (b->b)
            : "c" ((char)shift), "0" (b->b));
    switch (ROUNDING) {
        case ROUND_NEAREST:
            __asm__("addl %4,%5 ; adcl $0,%0 ; adcl $0,%1"
                    : "=r" (b->a), "=r" (b->b)
                    : "0" (b->a), "1" (b->b),
                      "r" (0x7fffffff + (b->a & 1)), "m" (*&underflow));
            break;
        case ROUND_UP:
            if (!b->sign && underflow)
                __asm__("addl $1,%0 ; adcl $0,%1"
                        : "=r" (b->a), "=r" (b->b)
                        : "0" (b->a), "1" (b->b));
            break;
        case ROUND_DOWN:
            if (b->sign && underflow)
                __asm__("addl $1,%0 ; adcl $0,%1"
                        : "=r" (b->a), "=r" (b->b)
                        : "0" (b->a), "1" (b->b));
            break;
    }
}

static void int_to_real(const temp_int *a, temp_real *b)
{
    b->a = a->a;
    b->b = a->b;
    if (b->a || b->b)
        b->exponent = 16383 + 63 + (a->sign ? 0x8000 : 0);
    else {
        b->exponent = 0;
        return;
    }
    while (b->b >= 0) {
        b->exponent--;
        __asm__("addl %0,%0 ; adcl %1,%1"
                : "=r" (b->a), "=r" (b->b)
                : "0" (b->a), "1" (b->b));
    }
}

/* -------------------------------------------------------------------------
 * Effective address and user operand access (Linux 0.11 ea.c/get_put.c).
 * ------------------------------------------------------------------------- */

static uint32_t *emu_reg(struct info *info, int r)
{
    switch (r & 7) {
        case 0: return (uint32_t *)&info->___eax;
        case 1: return (uint32_t *)&info->___ecx;
        case 2: return (uint32_t *)&info->___edx;
        case 3: return (uint32_t *)&info->___ebx;
        case 4: return (uint32_t *)&info->___esp;
        case 5: return (uint32_t *)&info->___ebp;
        case 6: return (uint32_t *)&info->___esi;
        default: return (uint32_t *)&info->___edi;
    }
}

static uint32_t emu_sib(struct info *info, int mod)
{
    uint8_t ss, index, base;
    uint32_t offset = 0;

    base = (uint8_t)get_fs_byte((uint32_t)EIP);
    EIP++;
    ss = base >> 6;
    index = (base >> 3) & 7;
    base &= 7;
    if (index != 4)
        offset = *emu_reg(info, index);
    offset <<= ss;
    if (mod || base != 5)
        offset += *emu_reg(info, base);
    if (mod == 1) {
        offset += (int32_t)(int8_t)get_fs_byte((uint32_t)EIP);
        EIP++;
    } else if (mod == 2 || base == 5) {
        offset += get_fs_long((uint32_t)EIP);
        EIP += 4;
    }
    I387.foo = offset;
    I387.fos = 0x17;
    return offset;
}

static uint32_t ea(struct info *info, uint16_t code)
{
    uint8_t mod = (uint8_t)((code >> 6) & 3);
    uint8_t rm = (uint8_t)(code & 7);
    int32_t offset = 0;

    if (rm == 4 && mod != 3)
        return emu_sib(info, mod);
    if (rm == 5 && !mod) {
        offset = (int32_t)get_fs_long((uint32_t)EIP);
        EIP += 4;
        I387.foo = (uint32_t)offset;
        I387.fos = 0x17;
        return (uint32_t)offset;
    }
    switch (mod) {
        case 0: offset = 0; break;
        case 1:
            offset = (int32_t)(int8_t)get_fs_byte((uint32_t)EIP);
            EIP++;
            break;
        case 2:
            offset = (int32_t)get_fs_long((uint32_t)EIP);
            EIP += 4;
            break;
        default:
            emu_abort(SIGILL);
            return 0;
    }
    I387.foo = (uint32_t)offset;
    I387.fos = 0x17;
    return (uint32_t)(offset + (int32_t)*emu_reg(info, rm));
}

static void get_short_real(temp_real *tmp, struct info *info, uint16_t code)
{
    short_real sr = (short_real)get_fs_long(ea(info, code));
    short_to_temp(&sr, tmp);
}

static void get_long_real(temp_real *tmp, struct info *info, uint16_t code)
{
    long_real lr;
    uint32_t addr = ea(info, code);
    lr.a = (int32_t)get_fs_long(addr);
    lr.b = (int32_t)get_fs_long(addr + 4);
    long_to_temp(&lr, tmp);
}

static void get_temp_real(temp_real *tmp, struct info *info, uint16_t code)
{
    uint32_t addr = ea(info, code);
    tmp->a = (int32_t)get_fs_long(addr);
    tmp->b = (int32_t)get_fs_long(addr + 4);
    tmp->exponent = (int16_t)get_fs_word(addr + 8);
}

static void get_short_int(temp_real *tmp, struct info *info, uint16_t code)
{
    temp_int ti;
    ti.a = (int16_t)get_fs_word(ea(info, code));
    ti.b = 0;
    ti.sign = (ti.a < 0) ? 1 : 0;
    if (ti.sign)
        ti.a = -ti.a;
    int_to_real(&ti, tmp);
}

static void get_long_int(temp_real *tmp, struct info *info, uint16_t code)
{
    temp_int ti;
    ti.a = (int32_t)get_fs_long(ea(info, code));
    ti.b = 0;
    ti.sign = (ti.a < 0) ? 1 : 0;
    if (ti.sign)
        ti.a = -ti.a;
    int_to_real(&ti, tmp);
}

static void get_longlong_int(temp_real *tmp, struct info *info, uint16_t code)
{
    temp_int ti;
    uint32_t addr = ea(info, code);
    ti.a = (int32_t)get_fs_long(addr);
    ti.b = (int32_t)get_fs_long(addr + 4);
    ti.sign = (ti.b < 0) ? 1 : 0;
    if (ti.sign) {
        __asm__("notl %0 ; notl %1\n\t"
                "addl $1,%0 ; adcl $0,%1"
                : "=r" (ti.a), "=r" (ti.b)
                : "0" (ti.a), "1" (ti.b));
    }
    int_to_real(&ti, tmp);
}

#define MUL10(low,high) \
    __asm__("addl %0,%0 ; adcl %1,%1\n\t" \
            "movl %0,%%ecx ; movl %1,%%ebx\n\t" \
            "addl %0,%0 ; adcl %1,%1\n\t" \
            "addl %0,%0 ; adcl %1,%1\n\t" \
            "addl %%ecx,%0 ; adcl %%ebx,%1" \
            : "=a" (low), "=d" (high) \
            : "0" (low), "1" (high) : "cx", "bx")

#define ADD64(val,low,high) \
    __asm__("addl %4,%0 ; adcl $0,%1" \
            : "=r" (low), "=r" (high) \
            : "0" (low), "1" (high), "r" ((uint32_t)(val)))

static void get_BCD(temp_real *tmp, struct info *info, uint16_t code)
{
    int k;
    uint32_t addr = ea(info, code);
    temp_int i;
    uint8_t c;

    addr += 9;
    i.sign = (0x80 & get_fs_byte(addr--)) ? 1 : 0;
    i.a = i.b = 0;
    for (k = 0; k < 9; k++) {
        c = (uint8_t)get_fs_byte(addr--);
        MUL10(i.a, i.b);
        ADD64((c >> 4), i.a, i.b);
        MUL10(i.a, i.b);
        ADD64((c & 0xf), i.a, i.b);
    }
    int_to_real(&i, tmp);
}

static void put_short_real(const temp_real *tmp, struct info *info,
                           uint16_t code)
{
    short_real sr;
    uint32_t addr = ea(info, code);
    verify_area(addr, 4);
    temp_to_short(tmp, &sr);
    put_fs_long((uint32_t)sr, addr);
}

static void put_long_real(const temp_real *tmp, struct info *info,
                          uint16_t code)
{
    long_real lr;
    uint32_t addr = ea(info, code);
    verify_area(addr, 8);
    temp_to_long(tmp, &lr);
    put_fs_long((uint32_t)lr.a, addr);
    put_fs_long((uint32_t)lr.b, addr + 4);
}

static void put_temp_real(const temp_real *tmp, struct info *info,
                          uint16_t code)
{
    uint32_t addr = ea(info, code);
    verify_area(addr, 10);
    put_fs_long((uint32_t)tmp->a, addr);
    put_fs_long((uint32_t)tmp->b, addr + 4);
    put_fs_word((uint16_t)tmp->exponent, addr + 8);
}

static void put_short_int(const temp_real *tmp, struct info *info,
                          uint16_t code)
{
    temp_int ti;
    uint32_t addr = ea(info, code);
    real_to_int(tmp, &ti);
    verify_area(addr, 2);
    if (ti.sign)
        ti.a = -ti.a;
    put_fs_word((uint16_t)ti.a, addr);
}

static void put_long_int(const temp_real *tmp, struct info *info,
                         uint16_t code)
{
    temp_int ti;
    uint32_t addr = ea(info, code);
    real_to_int(tmp, &ti);
    verify_area(addr, 4);
    if (ti.sign)
        ti.a = -ti.a;
    put_fs_long((uint32_t)ti.a, addr);
}

static void put_longlong_int(const temp_real *tmp, struct info *info,
                             uint16_t code)
{
    temp_int ti;
    uint32_t addr = ea(info, code);
    real_to_int(tmp, &ti);
    verify_area(addr, 8);
    if (ti.sign) {
        __asm__("notl %0 ; notl %1\n\t"
                "addl $1,%0 ; adcl $0,%1"
                : "=r" (ti.a), "=r" (ti.b)
                : "0" (ti.a), "1" (ti.b));
    }
    put_fs_long((uint32_t)ti.a, addr);
    put_fs_long((uint32_t)ti.b, addr + 4);
}

#define DIV10(low,high,rem) \
    __asm__("divl %6 ; xchgl %1,%2 ; divl %6" \
            : "=d" (rem), "=a" (low), "=b" (high) \
            : "0" (0), "1" (high), "2" (low), "c" (10))

static void put_BCD(const temp_real *tmp, struct info *info, uint16_t code)
{
    int k, rem;
    uint32_t addr = ea(info, code);
    temp_int i;
    uint8_t c;

    verify_area(addr, 10);
    real_to_int(tmp, &i);
    if (i.sign)
        put_fs_byte(0x80, addr + 9);
    else
        put_fs_byte(0, addr + 9);
    for (k = 0; k < 9; k++) {
        DIV10(i.a, i.b, rem);
        c = (uint8_t)rem;
        DIV10(i.a, i.b, rem);
        c += (uint8_t)(rem << 4);
        put_fs_byte(c, addr++);
    }
}

/* -------------------------------------------------------------------------
 * x87 stack/control and instruction decode (Linux 0.11 math_emulate.c).
 * ------------------------------------------------------------------------- */

static temp_real_unaligned *__st(int i)
{
    i += I387.swd >> 11;
    i &= 7;
    return (temp_real_unaligned *)(i * 10 + (char *)I387.st_space);
}

static void fpop(void)
{
    uint32_t tmp;

    tmp = I387.swd & 0xffffc7ffu;
    I387.swd += 0x00000800u;
    I387.swd &= 0x00003800u;
    I387.swd |= tmp;
}

static void fpush(void)
{
    uint32_t tmp;

    tmp = I387.swd & 0xffffc7ffu;
    I387.swd += 0x00003800u;
    I387.swd &= 0x00003800u;
    I387.swd |= tmp;
}

static void fxchg(temp_real_unaligned *a, temp_real_unaligned *b)
{
    temp_real_unaligned c = *a;
    *a = *b;
    *b = c;
}

#define RETURN_ABORT(sig) do { emu_abort((sig)); return; } while (0)

static void do_emu(struct info *info)
{
    uint16_t code;
    temp_real tmp;
    uint32_t address;

    if (I387.cwd & I387.swd & 0x3f)
        I387.swd |= 0x8000;
    else
        I387.swd &= 0x7fff;

    if ((CS & 3) != 3) {
        emu_abort(SIGILL);
        return;
    }
    code = bswapw((uint16_t)get_fs_word((uint32_t)EIP));
    code &= 0x7ff;
    I387.fip = EIP;
    I387.fcs = ((uint32_t)code << 16) | CS;
    EIP += 2;

    switch (code) {
        case 0x1d0: /* fnop */
            return;
        case 0x1d1: case 0x1d2: case 0x1d3:
        case 0x1d4: case 0x1d5: case 0x1d6: case 0x1d7:
            RETURN_ABORT(SIGILL);
        case 0x1e0:
            ST(0).exponent ^= 0x8000;
            return;
        case 0x1e1:
            ST(0).exponent &= 0x7fff;
            return;
        case 0x1e2: case 0x1e3:
            RETURN_ABORT(SIGILL);
        case 0x1e4:
            ftst(PST(0));
            return;
        case 0x1e5: /* fxam not implemented */
            RETURN_ABORT(SIGILL);
        case 0x1e6: case 0x1e7:
            RETURN_ABORT(SIGILL);
        case 0x1e8:
            fpush();
            ST(0) = CONST1;
            return;
        case 0x1e9:
            fpush();
            ST(0) = CONSTL2T;
            return;
        case 0x1ea:
            fpush();
            ST(0) = CONSTL2E;
            return;
        case 0x1eb:
            fpush();
            ST(0) = CONSTPI;
            return;
        case 0x1ec:
            fpush();
            ST(0) = CONSTLG2;
            return;
        case 0x1ed:
            fpush();
            ST(0) = CONSTLN2;
            return;
        case 0x1ee:
            fpush();
            ST(0) = CONSTZ;
            return;
        case 0x1ef:
            RETURN_ABORT(SIGILL);
        case 0x1f0: case 0x1f1: case 0x1f2: case 0x1f3:
        case 0x1f4: case 0x1f5: case 0x1f6: case 0x1f7:
        case 0x1f8: case 0x1f9: case 0x1fa: case 0x1fb:
        case 0x1fc: case 0x1fd: case 0x1fe: case 0x1ff:
            RETURN_ABORT(SIGILL);
        case 0x2e9:
            fucom(PST(1), PST(0));
            fpop();
            fpop();
            return;
        case 0x3d0: case 0x3d1:
            return;
        case 0x3e2:
            I387.swd &= 0x7f00;
            return;
        case 0x3e3:
            I387.cwd = 0x037f;
            I387.swd = 0x0000;
            I387.twd = 0x0000;
            return;
        case 0x3e4:
            return;
        case 0x6d9:
            fcom(PST(1), PST(0));
            fpop();
            fpop();
            return;
        case 0x7e0:
            *(int16_t *)&EAX = (int16_t)I387.swd;
            return;
    }

    switch (code >> 3) {
        case 0x18:
            fadd(PST(0), PST(code & 7), &tmp);
            real_to_real(&tmp, &ST(0));
            return;
        case 0x19:
            fmul(PST(0), PST(code & 7), &tmp);
            real_to_real(&tmp, &ST(0));
            return;
        case 0x1a: /* FCOM ST(0),ST(i) */
            fcom(PST(0), PST(code & 7));
            return;
        case 0x1b: /* FCOMP ST(0),ST(i) */
            fcom(PST(0), PST(code & 7));
            fpop();
            return;
        case 0x1c:
            real_to_real(&ST(code & 7), &tmp);
            tmp.exponent ^= 0x8000;
            fadd(PST(0), &tmp, &tmp);
            real_to_real(&tmp, &ST(0));
            return;
        case 0x1d:
            ST(0).exponent ^= 0x8000;
            fadd(PST(0), PST(code & 7), &tmp);
            real_to_real(&tmp, &ST(0));
            return;
        case 0x1e:
            fdiv(PST(0), PST(code & 7), &tmp);
            real_to_real(&tmp, &ST(0));
            return;
        case 0x1f:
            fdiv(PST(code & 7), PST(0), &tmp);
            real_to_real(&tmp, &ST(0));
            return;
        case 0x38:
            fpush();
            ST(0) = ST((code & 7) + 1);
            return;
        case 0x39:
            fxchg(&ST(0), &ST(code & 7));
            return;
        case 0x3b:
            ST(code & 7) = ST(0);
            fpop();
            return;
        case 0x98:
            fadd(PST(0), PST(code & 7), &tmp);
            real_to_real(&tmp, &ST(code & 7));
            return;
        case 0x99:
            fmul(PST(0), PST(code & 7), &tmp);
            real_to_real(&tmp, &ST(code & 7));
            return;
        case 0x9a:
            fcom(PST(code & 7), PST(0));
            return;
        case 0x9b:
            fcom(PST(code & 7), PST(0));
            fpop();
            return;
        case 0x9c:
            ST(code & 7).exponent ^= 0x8000;
            fadd(PST(0), PST(code & 7), &tmp);
            real_to_real(&tmp, &ST(code & 7));
            return;
        case 0x9d:
            real_to_real(&ST(0), &tmp);
            tmp.exponent ^= 0x8000;
            fadd(PST(code & 7), &tmp, &tmp);
            real_to_real(&tmp, &ST(code & 7));
            return;
        case 0x9e:
            fdiv(PST(0), PST(code & 7), &tmp);
            real_to_real(&tmp, &ST(code & 7));
            return;
        case 0x9f:
            fdiv(PST(code & 7), PST(0), &tmp);
            real_to_real(&tmp, &ST(code & 7));
            return;
        case 0xb8:
            RETURN_ABORT(SIGILL);
        case 0xb9:
            fxchg(&ST(0), &ST(code & 7));
            return;
        case 0xba:
            ST(code & 7) = ST(0);
            return;
        case 0xbb:
            ST(code & 7) = ST(0);
            fpop();
            return;
        case 0xbc:
            fucom(PST(code & 7), PST(0));
            return;
        case 0xbd:
            fucom(PST(code & 7), PST(0));
            fpop();
            return;
        case 0xd8:
            fadd(PST(code & 7), PST(0), &tmp);
            real_to_real(&tmp, &ST(code & 7));
            fpop();
            return;
        case 0xd9:
            fmul(PST(code & 7), PST(0), &tmp);
            real_to_real(&tmp, &ST(code & 7));
            fpop();
            return;
        case 0xda:
            fcom(PST(code & 7), PST(0));
            fpop();
            return;
        case 0xdc:
            ST(code & 7).exponent ^= 0x8000;
            fadd(PST(0), PST(code & 7), &tmp);
            real_to_real(&tmp, &ST(code & 7));
            fpop();
            return;
        case 0xdd:
            real_to_real(&ST(0), &tmp);
            tmp.exponent ^= 0x8000;
            fadd(PST(code & 7), &tmp, &tmp);
            real_to_real(&tmp, &ST(code & 7));
            fpop();
            return;
        case 0xde:
            fdiv(PST(0), PST(code & 7), &tmp);
            real_to_real(&tmp, &ST(code & 7));
            fpop();
            return;
        case 0xdf:
            fdiv(PST(code & 7), PST(0), &tmp);
            real_to_real(&tmp, &ST(code & 7));
            fpop();
            return;
        case 0xf8:
            RETURN_ABORT(SIGILL);
        case 0xf9:
            fxchg(&ST(0), &ST(code & 7));
            return;
        case 0xfa:
        case 0xfb:
            ST(code & 7) = ST(0);
            fpop();
            return;
    }

    switch ((code >> 3) & 0xe7) {
        case 0x22:
            put_short_real(PST(0), info, code);
            return;
        case 0x23:
            put_short_real(PST(0), info, code);
            fpop();
            return;
        case 0x24:
            address = ea(info, code);
            for (code = 0; code < 7; code++) {
                ((uint32_t *)&I387)[code] = get_fs_long(address + code * 4);
            }
            return;
        case 0x25:
            address = ea(info, code);
            *(uint16_t *)&I387.cwd = (uint16_t)get_fs_word(address);
            return;
        case 0x26:
            address = ea(info, code);
            verify_area(address, 28);
            for (code = 0; code < 7; code++) {
                put_fs_long(((uint32_t *)&I387)[code], address + code * 4);
            }
            return;
        case 0x27:
            address = ea(info, code);
            verify_area(address, 2);
            put_fs_word((uint16_t)I387.cwd, address);
            return;
        case 0x62:
            put_long_int(PST(0), info, code);
            return;
        case 0x63:
            put_long_int(PST(0), info, code);
            fpop();
            return;
        case 0x65:
            fpush();
            get_temp_real(&tmp, info, code);
            real_to_real(&tmp, &ST(0));
            return;
        case 0x67:
            put_temp_real(PST(0), info, code);
            fpop();
            return;
        case 0xa2:
            put_long_real(PST(0), info, code);
            return;
        case 0xa3:
            put_long_real(PST(0), info, code);
            fpop();
            return;
        case 0xa4:
            address = ea(info, code);
            for (code = 0; code < 27; code++) {
                ((uint32_t *)&I387)[code] = get_fs_long(address + code * 4);
            }
            return;
        case 0xa6:
            address = ea(info, code);
            verify_area(address, 108);
            for (code = 0; code < 27; code++) {
                put_fs_long(((uint32_t *)&I387)[code],
                            address + code * 4);
            }
            I387.cwd = 0x037f;
            I387.swd = 0x0000;
            I387.twd = 0x0000;
            return;
        case 0xa7:
            address = ea(info, code);
            verify_area(address, 2);
            put_fs_word((uint16_t)I387.swd, address);
            return;
        case 0xe2:
            put_short_int(PST(0), info, code);
            return;
        case 0xe3:
            put_short_int(PST(0), info, code);
            fpop();
            return;
        case 0xe4:
            fpush();
            get_BCD(&tmp, info, code);
            real_to_real(&tmp, &ST(0));
            return;
        case 0xe5:
            fpush();
            get_longlong_int(&tmp, info, code);
            real_to_real(&tmp, &ST(0));
            return;
        case 0xe6:
            put_BCD(PST(0), info, code);
            fpop();
            return;
        case 0xe7:
            put_longlong_int(PST(0), info, code);
            fpop();
            return;
    }

    switch (code >> 9) {
        case 0:
            get_short_real(&tmp, info, code);
            break;
        case 1:
            get_long_int(&tmp, info, code);
            break;
        case 2:
            get_long_real(&tmp, info, code);
            break;
        case 4:
            get_short_int(&tmp, info, code);
            break;
    }
    switch ((code >> 3) & 0x27) {
        case 0:
            fadd(&tmp, PST(0), &tmp);
            real_to_real(&tmp, &ST(0));
            return;
        case 1:
            fmul(&tmp, PST(0), &tmp);
            real_to_real(&tmp, &ST(0));
            return;
        case 2:
            fcom(&tmp, PST(0));
            return;
        case 3:
            fcom(&tmp, PST(0));
            fpop();
            return;
        case 4:
            tmp.exponent ^= 0x8000;
            fadd(&tmp, PST(0), &tmp);
            real_to_real(&tmp, &ST(0));
            return;
        case 5:
            ST(0).exponent ^= 0x8000;
            fadd(&tmp, PST(0), &tmp);
            real_to_real(&tmp, &ST(0));
            return;
        case 6:
            fdiv(PST(0), &tmp, &tmp);
            real_to_real(&tmp, &ST(0));
            return;
        case 7:
            fdiv(&tmp, PST(0), &tmp);
            real_to_real(&tmp, &ST(0));
            return;
    }
    if ((code & 0x138) == 0x100) {
        fpush();
        real_to_real(&tmp, &ST(0));
        return;
    }
    RETURN_ABORT(SIGFPE);
}

/* -------------------------------------------------------------------------
 * Public entry points.
 * ------------------------------------------------------------------------- */

void fpu_emu_init_task(struct task_struct *task)
{
    x87_emu_state_t *s;

    if (!task)
        return;
    memset(task->fpu_state, 0, sizeof(x87_emu_state_t));
    s = (x87_emu_state_t *)task->fpu_state;
    s->cwd = 0x037f;
    s->swd = 0;
    s->twd = 0;
}

int fpu_emulate_user(registers_t *regs)
{
    struct info info;
    int sig;

    if (!regs || !current)
        return SIGSEGV;

    memset(&info, 0, sizeof(info));
    info.___eax = regs->eax;
    info.___ebx = regs->ebx;
    info.___ecx = regs->ecx;
    info.___edx = regs->edx;
    info.___esi = regs->esi;
    info.___edi = regs->edi;
    info.___ebp = regs->ebp;
    info.___esp = regs->user_esp;
    info.___eip = regs->eip;
    info.___eflags = regs->eflags;
    info.___cs = (uint16_t)regs->cs;
    info.___ds = (uint16_t)regs->ds;
    info.___es = (uint16_t)regs->es;
    info.___fs = (uint16_t)regs->fs;
    info.___gs = (uint16_t)regs->gs;
    info.___ss = (uint16_t)regs->ss;

    emu_info = &info;
    /* The emulator reads/writes user operands directly with the process CR3
     * active; AC must be set while SMAP is enabled, and must be cleared
     * before returning to the fault handler. */
    user_access_begin();
    do_emu(&info);
    user_access_end();
    sig = info.abort_signal;
    emu_info = NULL;
    if (sig)
        return sig;

    regs->eax = info.___eax;
    regs->ebx = info.___ebx;
    regs->ecx = info.___ecx;
    regs->edx = info.___edx;
    regs->esi = info.___esi;
    regs->edi = info.___edi;
    regs->ebp = info.___ebp;
    regs->eip = info.___eip;
    regs->eflags = info.___eflags;
    return 0;
}
