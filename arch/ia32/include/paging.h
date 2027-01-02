#ifndef ARCH_PAGING_H
#define ARCH_PAGING_H

#include <stdint.h>

/* Forward declaration (kernel/sched.h) */
struct task_struct;

/* =========================================================================
 * Paging / address-space API - i386 interface.
 *
 * Runtime-selectable paging: PAE (3-level, 64-bit entries) on CPUs that
 * advertise PAE, and classic two-level 32-bit paging on 486-class CPUs.
 * Kernel code chooses the path through paging_use_pae; the task mmu_state
 * contains storage for both layouts.
 * ========================================================================= */

/* Page size: 4 KB */
#define PAGE_SIZE  4096

/* Kernel address-space layout (higher-half, 3 GiB user / 1 GiB kernel). */
#define KERNEL_VMA              0xC0000000U  /* Kernel virtual base */
#define KERNEL_DIRECT_MAP_LIMIT 0x38000000U  /* 896 MB direct-map ceiling */
#define KERNEL_VMALLOC_BASE     0xF8000000U  /* vmalloc region start */
#define KERNEL_VMALLOC_END      0xFFBFFFFFU  /* vmalloc region end (128 MB) */
#define KERNEL_FIXMAP_BASE      0xFFC00000U  /* Fixed mappings / kmap pool */

/* Helper macros for the directly-mapped lowmem range. */
#define PHYS_TO_VIRT(phys)  ((void*)((uint32_t)(phys) + KERNEL_VMA))
#define VIRT_TO_PHYS(virt)  ((uint32_t)(virt) - KERNEL_VMA)

/* Set by the boot loader after CPUID PAE detection. */
extern uint32_t paging_use_pae;

/* Software representation of PAE PTE bit 63 (no-execute). */
#define PTE_NX_FLAG 0x80000000U

/* Enable CR4.PSE/PGE and EFER.NXE when the CPU/PAE combination supports them,
 * then convert the direct map to huge/global pages and mark kernel mappings
 * global.  Call after mm_init's final unmap pass. */
void paging_enable_features(void);
void paging_finalize_kernel_mappings(uintptr_t direct_map_size);

/* True when NX is enabled for PAE user pages. */
int paging_nx_enabled(void);

/* Swap PTE encoding: a non-present user PTE with bit 0 clear.  Bits 1-2
 * (00 after the present bit is tested) are the software swap type, and the
 * remaining bits hold the swap slot index.  The value is only ever tested
 * through these helpers, so the layout is private to Scepter. */
#define PTE_SWAP_TYPE_NONE 0u
#define PTE_SWAP_TYPE_SWAP 1u
#define PTE_SWAP_ENTRY(slot) ((uint32_t)(slot) << 4)
#define PTE_SWAP_SLOT(pte)   ((uint32_t)((pte) >> 4))
#define PTE_SWAP_IS_ENTRY(pte) (((pte) & 1u) == 0 && ((pte) & 0xEu) == 0x4u)

/* Install a swap entry in a user PTE (replaces the present mapping). */
int mmu_user_set_swap(struct task_struct *task, uintptr_t vaddr, uint32_t slot);
/* Install a swap entry at kernel (direct map) level?  No: only user pages
 * are evictable.  Read back the swap slot of a non-present user PTE. */
int mmu_user_get_swap(struct task_struct *task, uintptr_t vaddr, uint32_t *slot);

/* Find one mapped supervisor kernel page (4 KiB) whose PTE is writable and
 * return its virtual address.  Used by the CR0.WP boot test to synthesize a
 * read-only alias without disturbing real code. */
uintptr_t paging_find_writable_kernel_page(void);

/* Clear/set the RW bit of a 4 KiB kernel PTE (splits a huge page first).
 * Returns 0 on success, -1 if no 4 KiB PTE exists at the address. */
int paging_set_kernel_page_writable(uintptr_t vaddr, int writable);

/* mmtest helper: verify that a huge direct-map page can split into 4 KiB
 * PTEs (used by the kernel-stack guard page path).  Returns 1 if skipped,
 * 0 on success, -1 on failure. */
int paging_selftest_split(void);

/* Boot page tables (defined in kernel/boot.s).  boot_page_directory is the
 * non-PAE page directory or the PAE kernel page directory. */
extern uint32_t boot_page_directory[];
extern uint32_t boot_page_tables[];
extern uint64_t boot_pae_pdpt[4];

/**
 * kernel_pgdir_phys - Physical address (CR3 value) of the boot/kernel page
 * table in the active paging mode.
 */
uint32_t kernel_pgdir_phys(void);

/* =========================================================================
 * Page Mapping Operations
 * ========================================================================= */

/**
 * Map a physical page to a kernel virtual page (PAE or non-PAE).
 * @param pgdir Reserved; pass NULL for kernel mappings.
 * @return 0 on success, -1 on error
 */
int map_page(void *pgdir, uintptr_t virt_addr, uint64_t phys_addr,
             uint32_t flags);

/** Invalidate (unmap) a single kernel virtual page. */
void unmap_page(uintptr_t virt_addr);

/** Invalidate (unmap) a range of virtual pages. */
void unmap_range(uintptr_t virt_start, uintptr_t virt_end);

/** Flush the entire TLB. */
void flush_tlb(void);

/** Count mapped pages in a virtual address range. */
uint32_t count_mapped_pages(uintptr_t virt_start, uintptr_t virt_end);

/* =========================================================================
 * Per-process address space (mmu_state) API
 *
 * Every task embeds an mmu_state_t (mm_struct_t.mmu).  The kernel
 * (sched/process/spawn/pagefault/vma/syscall) manipulates a task's user
 * mappings through these functions.
 * ========================================================================= */

/** Initialize the task's MMU state (zero user half, map kernel half). */
void mmu_init(struct task_struct *task);

/** Free all physical pages mapped in [start, end) of the task's user space. */
void mmu_free_user_pages(struct task_struct *task, uintptr_t start,
                         uintptr_t end);

/** Free all user page tables and clear the user half of the page directory. */
void mmu_free_user_tables(struct task_struct *task);
void mmu_free_pgd(struct task_struct *task);

/**
 * Duplicate the parent's user address space into the child.
 * @return 0 on success, -1 on out-of-memory
 */
int mmu_copy_user(struct task_struct *parent, struct task_struct *child);

/** Map one user page in the task's address space. */
int mmu_map_user(struct task_struct *task, uintptr_t vaddr, uint64_t phys,
                 uint32_t flags);

/**
 * Look up a user PTE.
 * @return 1 if present (phys/flags set), 0 if not present, -1 on bad args.
 */
int mmu_user_lookup(struct task_struct *task, uintptr_t vaddr,
                    uint64_t *phys_out, uint32_t *flags_out);

/** Update an already-present user PTE (physical address and flags). */
int mmu_user_update(struct task_struct *task, uintptr_t vaddr,
                    uint64_t phys, uint32_t flags);

/** Physical address (CR3 value) of the task's page directory. */
uint32_t mmu_get_pgd_phys(struct task_struct *task);

/** Is the user page at vaddr present in the task's page tables? */
int mmu_user_present(struct task_struct *task, uintptr_t vaddr);

/** Set/clear write permission on one already-present user page (mprotect). */
void mmu_set_user_writable(struct task_struct *task, uintptr_t vaddr,
                           int writable);

/* Set/clear execute permission on one already-present user page (mprotect).
 * No-op when NX is unavailable. */
void mmu_set_user_executable(struct task_struct *task, uintptr_t vaddr,
                             int executable);

/** Clear (unmap) user PTEs in [start, end) and invalidate the TLB. */
void mmu_unmap_user_range(struct task_struct *task, uintptr_t start,
                          uintptr_t end);

#endif /* ARCH_PAGING_H */
