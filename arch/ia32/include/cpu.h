#ifndef ARCH_CPU_H
#define ARCH_CPU_H

#include <stdint.h>
#include <stdbool.h>
#include "abi.h"

/* Forward declaration (kernel/sched.h) */
struct task_struct;

/* =========================================================================
 * Runtime CPU detection
 *
 * The kernel is compiled for the i386 instruction set so that an actual 386
 * can reach the detection code and be rejected cleanly.  Everything above the
 * 386 baseline is selected through these feature bits at run time.
 * ========================================================================= */

typedef enum {
    CPU_TIER_386 = 0,
    CPU_TIER_486,
    CPU_TIER_586,
    CPU_TIER_686,       /* Pentium Pro and all later families */
} cpu_tier_t;

#define CPU_FEAT_FPU     (1u << 0)
#define CPU_FEAT_TSC     (1u << 1)
#define CPU_FEAT_MSR     (1u << 2)
#define CPU_FEAT_PAE     (1u << 3)
#define CPU_FEAT_APIC    (1u << 4)
#define CPU_FEAT_CMOV    (1u << 5)
#define CPU_FEAT_PSE     (1u << 6)
#define CPU_FEAT_PGE     (1u << 7)
#define CPU_FEAT_MMX     (1u << 8)
#define CPU_FEAT_FXSR    (1u << 9)
#define CPU_FEAT_SSE     (1u << 10)
#define CPU_FEAT_SSE2    (1u << 11)
#define CPU_FEAT_CR4     (1u << 12)  /* CR4 exists: Pentium and later */
#define CPU_FEAT_INVLPG  (1u << 13)  /* INVLPG exists: 486 and later */
#define CPU_FEAT_SEP     (1u << 14)  /* SYSENTER/SYSEXIT */
#define CPU_FEAT_MTRR    (1u << 15)
#define CPU_FEAT_CLFLUSH (1u << 16)
#define CPU_FEAT_MONITOR (1u << 17)  /* MONITOR/MWAIT */
#define CPU_FEAT_SSE3    (1u << 18)
#define CPU_FEAT_SSSE3   (1u << 19)
#define CPU_FEAT_SSE4_1  (1u << 20)
#define CPU_FEAT_SSE4_2  (1u << 21)
#define CPU_FEAT_POPCNT  (1u << 22)
#define CPU_FEAT_XSAVE   (1u << 23)
#define CPU_FEAT_OSXSAVE (1u << 24)
#define CPU_FEAT_AVX     (1u << 25)
#define CPU_FEAT_AVX2    (1u << 26)
#define CPU_FEAT_CMPXCHG16B (1u << 27)
#define CPU_FEAT_LAHF_SAHF  (1u << 28)
#define CPU_FEAT_NX      (1u << 29)
#define CPU_FEAT_LM      (1u << 30)  /* long mode */
#define CPU_FEAT_SYSCALL (1u << 31)  /* SYSCALL/SYSRET */

/* Leaf 7 EBX bits used by the kernel (stored in g_cpu_info.leaf7_ebx). */
#define CPU_FEAT_SMEP    (1u << 7)
#define CPU_FEAT_SMAP    (1u << 20)

typedef struct {
    cpu_tier_t tier;
    uint32_t family;
    uint32_t model;
    uint32_t stepping;
    uint32_t features;
    uint32_t max_basic_leaf;
    uint32_t max_ext_leaf;
    uint32_t cpuid1_ecx;
    uint32_t cpuid1_edx;
    uint32_t cpuid_ext1_ecx;
    uint32_t cpuid_ext1_edx;
    uint32_t leaf7_ebx;
    uint32_t xsave_lo;
    uint32_t xsave_hi;
    uint32_t cr0_boot;
    bool     has_cpuid;
    bool     detected;
    bool     fpu_cpuid;
    bool     fpu_probed;
    bool     fpu_probe_ok;
    /* CR4.SMEP/SMAP were actually enabled (not merely advertised). */
    bool     smep_enabled;
    bool     smap_enabled;
    char     vendor[13];
} cpu_info_t;

extern cpu_info_t g_cpu_info;

/* Kernel exception-fixup window used only by the x87 presence probe.  When
 * active, a #NM/#UD in kernel mode resumes at cpu_probe_fixup_eip instead of
 * panicking. */
extern volatile int cpu_probe_fixup_active;
extern uint32_t cpu_probe_fixup_eip;

/*
 * Detect the CPU tier and optional features.  Returns false for a 386 (or
 * anything older), which the boot path must treat as fatal.  A CPUID-less
 * 486 is accepted and reported as tier 486.
 */
bool cpu_detect(void);

/* Boot-test override: ignore the detected hardware x87 and route user x87
 * through the software emulator (set with fpu=emu). */
void cpu_force_fpu_emulation(void);

/* Called by paging setup after CR4.SMAP/SMEP are actually programmed. */
void cpu_note_cr4_security(bool smep, bool smap);

/* Boot-test helper: trigger an intentional #UD through the probe fixup. */
bool cpu_test_probe_fixup(void);

/* Assembly probes with exception-fixup resume labels. */
bool cpu_fpu_probe_asm(void);
bool cpu_test_probe_fixup_asm(void);

/* Write-protect/SMAP boot tests.  Returns true when the fault was caught. */
bool cpu_test_wp_write_fault(void);
bool cpu_test_smap_user_access(uint32_t user_addr);
bool cpu_test_smep_user_exec(uint32_t user_code);
bool cpu_test_wp_write_fault_asm_page(uintptr_t page);
bool cpu_test_smap_user_access_asm(uint32_t user_page);
bool cpu_test_smep_user_exec_asm(uint32_t user_code);

static inline bool cpu_has_feature(uint32_t feature)
{
    return (g_cpu_info.features & feature) != 0;
}

static inline cpu_tier_t cpu_tier(void)
{
    return g_cpu_info.tier;
}

/* =========================================================================
 * CPU control + context switching – i386 interface.
 * ========================================================================= */

/* Disable / enable hardware interrupts */
static inline void cli(void)
{
    __asm__ volatile ("cli");
}

static inline void sti(void)
{
    __asm__ volatile ("sti");
}

/* Save the interrupt flag and disable interrupts.  Unlike cli()/sti(),
 * this restores the *previous* IF state, so calling it while interrupts
 * are already off does NOT enable them early. */
static inline unsigned long irq_save(void)
{
    unsigned long flags;
    __asm__ volatile ("pushfl; popl %0; cli" : "=g"(flags) : : "memory");
    return flags;
}

/* Restore the interrupt flag saved by irq_save(). */
static inline void irq_restore(unsigned long flags)
{
    __asm__ volatile ("pushl %0; popfl" : : "g"(flags) : "memory");
}

/* Halt the CPU until the next interrupt */
static inline void hlt(void)
{
    __asm__ volatile ("hlt");
}

static inline void magic_break(void)
{
    __asm__ volatile ("xchgw %bx, %bx");
}

/* Cache maintenance helpers.  WBINVD is available on every accepted CPU;
 * CLFLUSH is used when CPUID advertises it.  x86 DMA is cache-coherent, so
 * the current kernel only exposes these for explicit future DMA/mode-switch
 * call sites; see docs/cpu.md. */
void cpu_wbinvd(void);
void cpu_cache_flush_range(void *addr, uint32_t len);

/* =========================================================================
 * CPU / MMU bootstrap
 * ========================================================================= */

/**
 * cpu_init - Initialize the CPU (GDT + TSS + IDT + exception gates).
 * Called once very early in kernel_main(), before anything else.
 */
void cpu_init(void);

/**
 * set_kernel_stack - Set the ring-0 stack pointer used for
 * user -> kernel privilege transitions (TSS.esp0 on i386).
 * @param esp0  Top of the kernel stack
 */
void set_kernel_stack(uintptr_t esp0);
void io_bitmap_load(struct task_struct *task);

/* =========================================================================
 * Context switching (implemented in kernel/context.s)
 * ========================================================================= */

/**
 * Low-level context switch.
 * @param old_esp Pointer to save old ESP
 * @param new_esp New ESP to load
 * @param new_cr3 New CR3 (page directory physical address)
 */
void switch_to(uintptr_t *old_esp, uintptr_t new_esp, uintptr_t new_cr3);

/**
 * enter_userspace - Switch from kernel mode to user mode.  Never returns.
 * @param cr3      User page directory physical address
 * @param entry    User entry point
 * @param user_esp Initial user stack pointer
 */
void enter_userspace(uintptr_t cr3, uintptr_t entry, uintptr_t user_esp);

/**
 * Trampoline executed (via ret from switch_to) when a task is scheduled
 * for the FIRST time.  The kernel stack already carries a ring-3 IRET
 * frame; this stub loads user segments and IRETs to user mode.
 */
void first_entry_trampoline(void);

/**
 * setup_first_stack - Build the initial kernel stack frame for a task
 * being scheduled for the first time: the switch_to() popa/popfl frame +
 * the return address + the ring-3 IRET frame (so first_entry_trampoline
 * can IRET into user mode).
 *
 * @param task       Task whose kernel_esp is set; must already point at
 *                   the top of the task's kernel stack
 * @param user_entry User entry point (fresh start only; ignored for fork)
 * @param user_esp   Initial user stack pointer (fresh start only)
 * @param regs       Parent's trap frame to clone (fork), or NULL for a
 *                   fresh start
 */
void setup_first_stack(struct task_struct *task, uintptr_t user_entry,
                            uintptr_t user_esp, const registers_t *regs);

#endif /* ARCH_CPU_H */
