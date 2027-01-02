#ifndef ARCH_IA32_PERCPU_H
#define ARCH_IA32_PERCPU_H

#include <stdint.h>

struct pcpu;

/* P2: CPU0 only; P5 replaces the implementation with per-CPU GS/APIC data. */
void arch_percpu_init_bsp(void);
struct pcpu *arch_this_cpu(void);
uint32_t arch_cpu_id(void);

#endif /* ARCH_IA32_PERCPU_H */
