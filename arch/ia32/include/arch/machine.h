#ifndef ARCH_IA32_MACHINE_H
#define ARCH_IA32_MACHINE_H

#include <stdint.h>

/* Low-level platform mechanisms used by generic kernel/driver code. */
void arch_halt(void);
uint32_t arch_read_fp(void);
uint64_t arch_read_tsc(void);
void arch_load_cr3(uint32_t phys);
void arch_load_debugregs(uint32_t dr0, uint32_t dr1, uint32_t dr2,
                         uint32_t dr3, uint32_t dr6, uint32_t dr7);
void arch_machine_poweroff(void);
void arch_machine_restart(void);
void arch_machine_triple_fault(void) __attribute__((noreturn));
void arch_smp_mb(void);
void arch_compiler_barrier(void);

#endif /* ARCH_IA32_MACHINE_H */
