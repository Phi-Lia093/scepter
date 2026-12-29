#ifndef KERNEL_FPU_EMU_H
#define KERNEL_FPU_EMU_H

#include <stdint.h>
#include "abi.h"

struct task_struct;

/* The 108-byte x87 area used by the Linux 0.11 math emulation.  It lives in
 * task->fpu_state on CPUs without a hardware x87 (the 512-byte hardware save
 * area is unused there). */
typedef struct x87_emu_state {
    uint32_t cwd;
    uint32_t swd;
    uint32_t twd;
    uint32_t fip;
    uint32_t fcs;
    uint32_t foo;
    uint32_t fos;
    uint32_t st_space[20];      /* 8 x 10-byte stack registers */
} x87_emu_state_t;

void fpu_emu_init_task(struct task_struct *task);

/* Emulate one user x87 instruction after #NM.  The process CR3 must be
 * active.  Returns 0 on success (regs updated past the instruction), or a
 * signal number (SIGILL/SIGFPE/SIGSEGV) on failure. */
int fpu_emulate_user(registers_t *regs);

#endif /* KERNEL_FPU_EMU_H */
