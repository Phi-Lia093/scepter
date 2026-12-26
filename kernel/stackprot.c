/* Stack protector runtime for the kernel.
 *
 * The kernel is compiled with -fstack-protector-strong and
 * -mstack-protector-guard=global, so the canary lives in this global rather
 * than in a TLS block (the kernel does not set up a per-CPU segment for GS).
 */
#include <stdint.h>
#include "kernel/panic.h"

uintptr_t __stack_chk_guard = 0x5CEB7E51u;

void __stack_chk_fail(void)
{
    panic("stack smashing detected");
}
