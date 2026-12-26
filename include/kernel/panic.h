#ifndef PANIC_H
#define PANIC_H

#include <stdint.h>

/* =========================================================================
 * Kernel panic, assertions and stack traces
 *
 * The exception entry point (panic_isr, with its i386 register dump) is
 * implemented in kernel/trap.c.  panic()/panicf() print a message, a stack
 * trace, then halt the machine with interrupts disabled.
 * ========================================================================= */

/* General kernel panic – prints message + stack trace, halts. */
void panic(const char *msg) __attribute__((noreturn));

/* Panic with a printf-style message and source location. */
void panicf(const char *file, int line, const char *fmt, ...)
    __attribute__((noreturn));

/* Walk the EBP chain and print return addresses (needs frame pointers). */
void dump_stack(void);

/* Assertions.  The kernel is built with -fno-omit-frame-pointer, so a
 * failed assertion produces both the source location and a stack trace. */
#define KASSERT(cond, msg)                                                   \
    do {                                                                     \
        if (!(cond))                                                         \
            panicf(__FILE__, __LINE__, "assertion failed: %s", (msg));     \
    } while (0)

#define PANIC(format, ...)                                                   \
    panicf(__FILE__, __LINE__, format, ##__VA_ARGS__)

#endif /* PANIC_H */
