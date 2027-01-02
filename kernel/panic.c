#include "kernel/panic.h"
#include "cpu.h"
#include "lib/printk.h"
#include "paging.h"
#include "arch/machine.h"
#include <stdint.h>
#include <stdarg.h>

/* =========================================================================
 * panic / assertion diagnostics
 *
 * The exception entry point (panic_isr + register dump) is implemented in
 * kernel/trap.c.  The kernel is compiled with -fno-omit-frame-pointer, so
 * the EBP chain is a reliable return-address stack for dump_stack().
 * ========================================================================= */

void dump_stack(void)
{
    uint32_t *ebp;
    int depth;

    ebp = (uint32_t *)(uintptr_t)arch_read_fp();
    printk("Stack trace:\n");

    for (depth = 0; depth < 16; depth++) {
        uint32_t *next;

        if ((uintptr_t)ebp < KERNEL_VMA || ((uintptr_t)ebp & 3u) ||
            (uintptr_t)ebp > 0xFFFFFFF0u)
            break;
        next = (uint32_t *)ebp[0];
        printk("  #%02d  0x%08x\n", depth, ebp[1]);
        if ((uintptr_t)next <= (uintptr_t)ebp)
            break;
        ebp = next;
    }
}

static void __attribute__((noreturn)) panic_halt(void)
{
    cli();
    for (;;)
        arch_halt();
}

void panic(const char *msg)
{
    printk("\nKERNEL PANIC: %s\n", msg);
    dump_stack();
    panic_halt();
    __builtin_unreachable();
}

void panicf(const char *file, int line, const char *fmt, ...)
{
    va_list ap;

    printk("\nKERNEL PANIC at %s:%d\n", file, line);
    printk("  ");
    va_start(ap, fmt);
    vprintk(fmt, ap);
    va_end(ap);
    printk("\n");
    dump_stack();
    panic_halt();
    __builtin_unreachable();
}
