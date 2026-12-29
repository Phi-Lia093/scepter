#ifndef KERNEL_FPU_H
#define KERNEL_FPU_H

struct task_struct;

/* Initialize the FPU context machinery after CPU detection.  On a system
 * without x87, user x87 instructions are handled by the Linux 0.11-derived
 * software math emulator instead of being executed by hardware. */
void fpu_init(void);

/* Reset a task's saved state to the initial x87/FXSR template (x87 control
 * word from FNINIT, MXCSR = 0x1F80 on SSE CPUs). */
void fpu_init_task(struct task_struct *task);

/* Save/restore a task's x87/MMX state, plus SSE/SSE2 XMM and MXCSR state
 * when the CPU has FXSR.  The mode is selected at boot from CPUID: FNSAVE/
 * FRSTOR on pre-FXSR x87 CPUs, FXSAVE/FXRSTOR on FXSR CPUs.  All calls are
 * no-ops on a CPU without an FPU. */
void fpu_save_task(struct task_struct *task);
void fpu_restore_task(struct task_struct *task);

#endif /* KERNEL_FPU_H */
