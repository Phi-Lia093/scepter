#ifndef PANIC_H
#define PANIC_H

#include <stdint.h>

/* =========================================================================
 * Kernel panic
 *
 * The exception entry point (panic_isr, with its i386 register dump) is
 * implemented in kernel/trap.c.
 * ========================================================================= */

/* General kernel panic – prints message, disables interrupts, halts */
void panic(const char *msg);

#endif /* PANIC_H */
