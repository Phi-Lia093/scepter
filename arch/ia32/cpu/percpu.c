#include "arch/percpu.h"
#include "kernel/percpu.h"
#include "lib/string.h"

/* P2: static per-CPU array, CPU0 active.  P5 will select via GS/LAPIC and
 * give each online CPU its own slot. */
struct pcpu cpu_local[CONFIG_NR_CPUS];

void arch_percpu_init_bsp(void)
{
    memset(&cpu_local[0], 0, sizeof(cpu_local[0]));
    cpu_local[0].cpu_id = 0;
    cpu_local[0].apic_id = 0;
}

uint32_t arch_cpu_id(void)
{
    return 0;
}

struct pcpu *arch_this_cpu(void)
{
    return &cpu_local[arch_cpu_id()];
}
