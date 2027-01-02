/* ============================================================================
 * Per-task x87 / FXSR state
 *
 * The kernel itself is compiled without x87/MMX/SSE.  User tasks get an eager
 * save/restore across every context switch: FNSAVE/FRSTOR on 486-class CPUs
 * without FXSR, FXSAVE/FXRSTOR once FXSR is available.  A 486SX (or other
 * no-FPU CPU) keeps CR0.EM set and never executes any x87 state instruction.
 * ============================================================================ */

#include "kernel/fpu.h"
#include "kernel/fpu_emu.h"
#include "kernel/sched.h"
#include "cpu.h"
#include "lib/printk.h"
#include "lib/string.h"

#define CR0_MP (1u << 1)
#define CR0_EM (1u << 2)
#define CR0_TS (1u << 3)

#define CR4_OSFXSR      (1u << 9)
#define CR4_OSXMMEXCPT  (1u << 10)

static uint8_t fpu_template[512] __attribute__((aligned(16)));
static bool fpu_ready;

static inline uint32_t read_cr0(void)
{
    uint32_t v;
    __asm__ volatile("mov %%cr0, %0" : "=r"(v));
    return v;
}

static inline void write_cr0(uint32_t v)
{
    __asm__ volatile("mov %0, %%cr0" : : "r"(v) : "memory");
}

static inline uint32_t read_cr4(void)
{
    uint32_t v;
    __asm__ volatile("mov %%cr4, %0" : "=r"(v));
    return v;
}

static inline void write_cr4(uint32_t v)
{
    __asm__ volatile("mov %0, %%cr4" : : "r"(v) : "memory");
}

static inline void fpu_fninit(void)
{
    __asm__ volatile("fninit");
}

static inline void fpu_fnsave(void *buf)
{
    __asm__ volatile("fnsave (%0)" : : "r"(buf) : "memory");
}

static inline void fpu_frstor(void *buf)
{
    __asm__ volatile("frstor (%0)" : : "r"(buf) : "memory");
}

static inline void fpu_fxsave(void *buf)
{
    __asm__ volatile("fxsave (%0)" : : "r"(buf) : "memory");
}

static inline void fpu_fxrstor(void *buf)
{
    __asm__ volatile("fxrstor (%0)" : : "r"(buf) : "memory");
}

void fpu_init(void)
{
    fpu_ready = false;

    if (!cpu_has_feature(CPU_FEAT_FPU)) {
        /* Leave CR0.EM set by cpu_detect.  User x87 instructions #NM and are
         * handled by the Linux 0.11-derived software emulator. */
        printk("[FPU] no x87 present; x87 math emulation enabled\n");
        return;
    }

    uint32_t cr0 = read_cr0();
    cr0 = (cr0 | CR0_MP) & ~(CR0_EM | CR0_TS);
    write_cr0(cr0);

    if (cpu_has_feature(CPU_FEAT_CR4) && cpu_has_feature(CPU_FEAT_FXSR)) {
        uint32_t cr4 = read_cr4();
        cr4 |= CR4_OSFXSR;
        if (cpu_has_feature(CPU_FEAT_SSE))
            cr4 |= CR4_OSXMMEXCPT;
        write_cr4(cr4);
    }

    fpu_fninit();
    if (cpu_has_feature(CPU_FEAT_FXSR)) {
        fpu_fxsave(fpu_template);
        /* FNINIT does not reset MXCSR.  A fresh task must start with the
         * architecturally defined default (round-to-nearest, all exceptions
         * masked) rather than whatever state the boot firmware left behind.
         * The MXCSR field is at offset 24 in the FXSAVE image. */
        if (cpu_has_feature(CPU_FEAT_SSE)) {
            volatile uint32_t *mxcsr =
                (volatile uint32_t *)(fpu_template + 24);
            *mxcsr = 0x1F80u;
        }
    } else {
        fpu_fnsave(fpu_template);
    }

    fpu_ready = true;
    if (cpu_has_feature(CPU_FEAT_FXSR)) {
        if (cpu_has_feature(CPU_FEAT_SSE2))
            printk("[FPU] FXSAVE/FXRSTOR: x87+MMX+SSE+SSE2 context state, "
                   "OSFXSR+OSXMMEXCPT enabled\n");
        else if (cpu_has_feature(CPU_FEAT_SSE))
            printk("[FPU] FXSAVE/FXRSTOR: x87+MMX+SSE context state, "
                   "OSFXSR+OSXMMEXCPT enabled\n");
        else
            printk("[FPU] FXSAVE/FXRSTOR: x87/MMX context state enabled\n");
    } else {
        printk("[FPU] FNSAVE/FRSTOR: x87/MMX context state enabled\n");
    }
}

void fpu_init_task(struct task_struct *task)
{
    if (!task)
        return;
    if (!fpu_ready) {
        fpu_emu_init_task(task);
        return;
    }
    memcpy(task->fpu_state, fpu_template, sizeof(task->fpu_state));
}

/* FXSAVE/FXRSTOR requires a 16-byte-aligned memory operand.  task_struct is
 * allocated from the general kernel allocator, which does not guarantee that
 * alignment for every allocation size; bounce through an aligned static area
 * instead of using task->fpu_state directly as the instruction operand. */
static uint8_t fpu_tmp_area[512] __attribute__((aligned(16)));

void fpu_save_task(struct task_struct *task)
{
    if (!task || !fpu_ready)
        return;
    if (cpu_has_feature(CPU_FEAT_FXSR)) {
        fpu_fxsave(fpu_tmp_area);
        memcpy(task->fpu_state, fpu_tmp_area, sizeof(task->fpu_state));
    } else {
        fpu_fnsave(fpu_tmp_area);
        memcpy(task->fpu_state, fpu_tmp_area, sizeof(task->fpu_state));
    }
}

void fpu_restore_task(struct task_struct *task)
{
    if (!task || !fpu_ready)
        return;
    memcpy(fpu_tmp_area, task->fpu_state, sizeof(task->fpu_state));
    if (cpu_has_feature(CPU_FEAT_FXSR))
        fpu_fxrstor(fpu_tmp_area);
    else
        fpu_frstor(fpu_tmp_area);
}
