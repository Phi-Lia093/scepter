#ifndef PAGEFAULT_H
#define PAGEFAULT_H

#include <stdint.h>

/* =========================================================================
 * Page Fault Handler
 * ========================================================================= */

/* Page fault error code bits */
#define PF_PRESENT   0x01  /* 0 = not present, 1 = protection violation */
#define PF_WRITE     0x02  /* 0 = read, 1 = write */
#define PF_USER      0x04  /* 0 = kernel, 1 = user */
#define PF_RESERVED  0x08  /* 1 = reserved bit set in page table */
#define PF_INSTR     0x10  /* 1 = instruction fetch */

/**
 * Page fault handler - called from ISR 14
 * @param error_code Page fault error code
 * @param fault_addr Faulting address (from CR2)
 */
void page_fault_handler(uint32_t error_code, uint32_t fault_addr);

/**
 * Initialize page fault handler
 */
void pagefault_init(void);

/**
 * Prepare the current task's page containing *addr* for a kernel write
 * (copy_to_user / signal frame setup).  Faults in a not-present page and
 * breaks a private copy-on-write mapping when needed, exactly like a user
 * write fault would.  Returns 0 on success, -1 if the address is not
 * writable user memory.
 */
int mm_prepare_user_write(uint32_t addr);

/* Fault in the page containing addr without changing its permissions.
 * Used by mlock()/mlockall(MCL_CURRENT) to make pages resident. */
int mm_fault_in_page(uint32_t addr);

/* Resolve (and if necessary fault in / COW-break) a user page belonging to
 * an arbitrary task.  Used by process_vm_readv/writev and ptrace-like
 * cross-process access.  Returns 0 and stores the physical page in *phys. */
struct task_struct;
int mm_task_user_page(struct task_struct *task, uint32_t addr, int write,
                      uint64_t *phys);

#endif /* PAGEFAULT_H */