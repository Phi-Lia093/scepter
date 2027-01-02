#ifndef KERNEL_RSEQ_H
#define KERNEL_RSEQ_H

#include <stdint.h>
#include "abi.h"

struct task_struct;

int rseq_syscall(void *rseq, uint32_t len, int flags, uint32_t sig);
void rseq_on_preempt(struct task_struct *task);
void rseq_notify_resume(registers_t *regs);

#endif
