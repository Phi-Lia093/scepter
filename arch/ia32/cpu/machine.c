#include "arch/machine.h"
#include "io.h"

void arch_halt(void)
{
    __asm__ volatile("cli; hlt");
}

uint32_t arch_read_fp(void)
{
    uint32_t ebp;
    __asm__ volatile("mov %%ebp, %0" : "=r"(ebp));
    return ebp;
}

uint64_t arch_read_tsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

void arch_load_cr3(uint32_t phys)
{
    __asm__ volatile("mov %0, %%cr3" : : "r"(phys) : "memory");
}

void arch_load_debugregs(uint32_t dr0, uint32_t dr1, uint32_t dr2,
                         uint32_t dr3, uint32_t dr6, uint32_t dr7)
{
    __asm__ volatile("xorl %%eax, %%eax\n\tmovl %%eax, %%dr7" ::: "eax", "memory");
    __asm__ volatile("movl %0, %%dr0" :: "r"(dr0));
    __asm__ volatile("movl %0, %%dr1" :: "r"(dr1));
    __asm__ volatile("movl %0, %%dr2" :: "r"(dr2));
    __asm__ volatile("movl %0, %%dr3" :: "r"(dr3));
    __asm__ volatile("movl %0, %%dr6" :: "r"(dr6));
    __asm__ volatile("movl %0, %%dr7" :: "r"(dr7));
}

void arch_machine_poweroff(void)
{
    /* QEMU/ACPI PM1a control SLP_TYP=S5 on the PC machine. */
    outw(0x604, (uint16_t)0x2000);
}

void arch_machine_restart(void)
{
    /* Keyboard-controller reset line. */
    outb(0x64, 0xFE);
}

void arch_machine_triple_fault(void)
{
    struct __attribute__((packed)) { uint16_t limit; uint32_t base; } idtr = { 0, 0 };
    __asm__ volatile("lidt %0" :: "m"(idtr));
    __asm__ volatile("int $0x03");
    for (;;) arch_halt();
}

void arch_smp_mb(void)
{
    __asm__ volatile("lock; addl $0, (%%esp)" ::: "memory");
}

void arch_compiler_barrier(void)
{
    __asm__ volatile("" ::: "memory");
}
