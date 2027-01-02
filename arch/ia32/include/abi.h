#ifndef ARCH_ABI_H
#define ARCH_ABI_H

#include <stdint.h>

/* =========================================================================
 * CPU register trap frame + user-space memory layout – i386 ABI.
 *
 * The exact layout of these structures is fixed by the i386
 * syscall/interrupt ABI.  The rest of the kernel (fork, syscall handling,
 * exec) touches them through these declarations.
 * ========================================================================= */

/* =========================================================================
 * CPU Register State (for fork context preservation)
 *
 * Layout matches what the i386 syscall stubs push (see kernel/isr.s).
 * ========================================================================= */

typedef struct registers {
    /* Pushed by pusha */
    uint32_t edi, esi, ebp, esp_dummy, ebx, edx, ecx, eax;

    /* Segment selectors */
    uint32_t gs, fs, es, ds;

    /* Saved CR3 */
    uint32_t cr3;

    /* IRET frame (pushed by CPU) */
    uint32_t eip, cs, eflags, user_esp, ss;
} registers_t;

/* =========================================================================
 * Trap-frame accessors used by GENERIC kernel code.
 *
 * Generic code (fork, signal delivery, syscall return) must only touch the
 * register frame through these macros; on i386 the layout is
 * eax/eip/user_esp/eflags/cs/ss.
 * ========================================================================= */

#define REGS_RET(r)      ((r)->eax)       /* syscall return value slot  */
#define REGS_IP(r)       ((r)->eip)       /* user instruction pointer   */
#define REGS_USER_SP(r)  ((r)->user_esp)  /* user stack pointer         */
#define REGS_FLAGS(r)    ((r)->eflags)    /* flags register             */
#define REGS_CS(r)       ((r)->cs)        /* user code segment          */
#define REGS_SS(r)       ((r)->ss)        /* user stack segment         */

/* =========================================================================
 * Per-process MMU state (mmu_state_t)
 *
 * Embedded in mm_struct_t.  Generic kernel code must NEVER touch these
 * fields directly; it uses the mmu_* API declared in paging.h.
 * ========================================================================= */

typedef struct mmu_state {
    /* Non-PAE page directory (embedded, aligned to 4KB).  Unused on a PAE
     * CPU, but kept so the same task layout works in both paging modes. */
    uint32_t pgdir[1024] __attribute__((aligned(4096)));

    /* PAE page-directory pointer table (32-byte aligned for CR3). */
    uint64_t pdpt[4] __attribute__((aligned(32)));

    /* PAE per-task user page directories (0-2; entry 3 shares the kernel
     * page directory). */
    uint64_t *pae_pd[3];

    /* Kernel-virtual pointers to the task's user page tables.  Non-PAE uses
     * entries 0-767 (one per 4 MiB); PAE uses 0-1535 (one per 2 MiB). */
    uint32_t *page_tables[1536];
} mmu_state_t;

/* =========================================================================
 * User Space Memory Layout
 * ========================================================================= */

#define USER_TEXT_START  0x08000000U  /* Default ET_DYN/static user text base */
#define USER_INTERP_START 0xB0000000U /* ELF interpreter (ET_DYN) load base */
#define USER_HEAP_START  0x08100000U  /* Heap starts 1MB after code */
#define USER_STACK_TOP   0xC0000000U  /* Stack grows down from kernel base */
#define USER_STACK_SIZE  0x00100000U  /* 1MB stack */

/*
 * Kernel stack size per task.
 *
 * 32 KB (8 pages) plus a guard page.  The ext2 write path (syscall ->
 * fs_write -> ext2 -> ext2_bmap_alloc -> bitmap helpers) keeps 4 KB scratch
 * buffers on the stack under a deep call chain; with frame pointers and the
 * stack protector enabled, 16 KB was not enough on a fresh filesystem.
 */
#define KERNEL_STACK_SIZE 32768
#define KERNEL_STACK_PAGES (KERNEL_STACK_SIZE / 4096)

#endif /* ARCH_ABI_H */
