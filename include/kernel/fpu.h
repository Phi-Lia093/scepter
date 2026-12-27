#ifndef KERNEL_FPU_H
#define KERNEL_FPU_H

struct task_struct;

/* Initialize the FPU context machinery after CPU detection.  On a system
 * without x87 this installs a no-op policy; user x87 instructions will fault
 * through CR0.EM instead of being emulated. */
void fpu_init(void);

/* Reset a task's saved state to the initial x87/FXSR template. */
void fpu_init_task(struct task_struct *task);

/* Save/restore a task's x87 (and SSE when FXSR exists) state.  All calls are
 * no-ops on a CPU without an FPU. */
void fpu_save_task(struct task_struct *task);
void fpu_restore_task(struct task_struct *task);

#endif /* KERNEL_FPU_H */
