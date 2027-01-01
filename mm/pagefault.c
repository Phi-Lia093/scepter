/* ============================================================================
 * Page Fault Handler - Demand Paging Implementation
 * ============================================================================ */

#include "mm/pagefault.h"
#include "kernel/cgroup.h"
#include "mm/swap.h"
#include "mm/vma.h"
#include "paging.h"
#include "mm/buddy.h"
#include "mm/highmem.h"
#include "mm/mm.h"
#include "kernel/sched.h"
#include "kernel/process.h"
#include "kernel/signal.h"
#include "kernel/panic.h"
#include "lib/printk.h"
#include "lib/string.h"

#define PAGE_SIZE 4096
#define PAGE_ALIGN_DOWN(addr) ((addr) & ~(PAGE_SIZE - 1))

/* ============================================================================
 * Helper Functions
 * ============================================================================ */

/**
 * Convert VMA flags to page table flags
 */
static uint32_t vma_flags_to_pte(uint32_t vm_flags)
{
    uint32_t pte_flags = 0x01; /* Present */
    
    if (vm_flags & VM_WRITE) {
        pte_flags |= 0x02; /* Read/Write */
    }
    
    /* User-accessible (always set for user VMAs) */
    pte_flags |= 0x04;

    /* PAE NX: non-executable VMAs use PTE bit 63. */
    if (!(vm_flags & VM_EXEC) && paging_nx_enabled())
        pte_flags |= PTE_NX_FLAG;
    
    return pte_flags;
}

/**
 * Check if access is valid for VMA
 */
static int check_access(vma_t *vma, uint32_t error_code)
{
    /* Check read access (always allowed if VMA is readable) */
    if (!(error_code & PF_WRITE)) {
        return (vma->vm_flags & VM_READ) ? 1 : 0;
    }
    
    /* Check write access */
    if (error_code & PF_WRITE) {
        return (vma->vm_flags & VM_WRITE) ? 1 : 0;
    }
    
    return 0;
}

/**
 * Allocate and map a page for the faulting address
 */
static int allocate_page(task_struct_t *task, uint32_t fault_addr, vma_t *vma)
{
    uint32_t vaddr = PAGE_ALIGN_DOWN(fault_addr);

    /* Device memory mapping (VM_IO, e.g. /dev/fb0): map the device's
     * physical page directly — no RAM allocation, no file read. */
    if (vma->vm_flags & VM_IO) {
        uint32_t file_off = vma->vm_file_off + (vaddr - vma->vm_start);
        uint32_t dev_phys = vma->vm_phys_base + file_off;
        uint32_t pte_flags = vma_flags_to_pte(vma->vm_flags);

        if (mmu_map_user(task, vaddr, dev_phys, pte_flags) < 0) {
            printk("[PAGEFAULT] Failed to map device page\n");
            return -1;
        }
        return 0;
    }

    /* cgroup memory controller charge. */
    if (cgroup_mem_charge(task) < 0)
        return -1;

    /* Allocate a user page, preferring highmem. */
    uint64_t page_phys = page_alloc_user_page();
    if (!page_phys) {
        cgroup_mem_uncharge(task);
        printk("[PAGEFAULT] Failed to allocate physical page\n");
        return -1;
    }

    /* File-backed mappings read into a low-memory scratch page first: the
     * filesystem may block, and a highmem kmap window must not be held with
     * interrupts disabled across blocking I/O. */
    if (vma->vm_type == VMA_MMAP && !(vma->vm_flags & VM_IO)) {
        void *scratch = page_alloc(PAGE_SIZE);
        if (!scratch) {
            page_free_phys(page_phys);
            cgroup_mem_uncharge(task);
            return -1;
        }
        memset(scratch, 0, PAGE_SIZE);
        {
            uint32_t file_off = vma->vm_file_off + (vaddr - vma->vm_start);
            if (vma->vm_file)
                fs_pread_file(vma->vm_file, scratch, PAGE_SIZE, file_off);
            else if (vma->vm_fd >= 0)
                fs_pread(vma->vm_fd, scratch, PAGE_SIZE, file_off);
        }
        void *map = kmap_page(page_phys);
        if (!map) {
            page_free(scratch);
            page_free_phys(page_phys);
            cgroup_mem_uncharge(task);
            return -1;
        }
        memcpy(map, scratch, PAGE_SIZE);
        kunmap_page(map);
        page_free(scratch);
    } else {
        void *map = kmap_page(page_phys);
        if (!map) {
            page_free_phys(page_phys);
            cgroup_mem_uncharge(task);
            return -1;
        }
        memset(map, 0, PAGE_SIZE);
        kunmap_page(map);
    }

    /* Convert VMA flags to PTE flags. */
    uint32_t pte_flags = vma_flags_to_pte(vma->vm_flags);

    if (mmu_map_user(task, vaddr, page_phys, pte_flags) < 0) {
        printk("[PAGEFAULT] Failed to map page\n");
        page_free_phys(page_phys);
        cgroup_mem_uncharge(task);
        return -1;
    }

    return 0;
}

int mm_fault_in_page(uint32_t addr)
{
    task_struct_t *task = current;
    uint32_t vaddr = PAGE_ALIGN_DOWN(addr);
    vma_t *vma;

    if (!task || vaddr >= KERNEL_VMA)
        return -1;
    vma = vma_find(task, addr);
    if (!vma)
        return -1;
    if (mmu_user_present(task, vaddr))
        return 0;
    return allocate_page(task, addr, vma);
}

/* ============================================================================
 * Page Fault Handler
 * ============================================================================ */

/**
 * kill_current - Terminate the current task because of a user-space fault.
 * Never returns.  This is how a userland bug (bad pointer, stack overflow,
 * write to read-only, ...) is contained: the process dies with a SIGSEGV
 * rather than panicking the whole kernel.
 */
static void kill_current(uint32_t fault_addr, uint32_t error_code)
{
    task_struct_t *task = current;
    printk("[SIG] pid %d (%s): SIGSEGV at 0x%08x (error=0x%x)\n",
           task ? task->pid : 0, task ? task->name : "?", fault_addr, error_code);
    do_exit(128 + SIGSEGV);
}

/* Break a copy-on-write mapping on a write fault.
 * Returns 1 if the fault was handled, 0 if it is a genuine protection
 * violation that should terminate the task. */
static int cow_handle_fault(task_struct_t *task, uint32_t fault_addr)
{
    uint32_t vaddr = PAGE_ALIGN_DOWN(fault_addr);
    uint64_t old_phys;
    uint32_t pte_flags, refs;
    vma_t *vma;

    if (!mmu_user_lookup(task, vaddr, &old_phys, &pte_flags))
        return 0;
    if (pte_flags & 0x2)                    /* already writable */
        return 0;

    vma = vma_find(task, fault_addr);
    if (!vma || !(vma->vm_flags & VM_WRITE) ||
        (vma->vm_flags & VM_IO) || vma->vm_shared)
        return 0;

    refs = page_ref_count(old_phys);
    if (refs == 0)
        return 0;
    if (refs == 1) {
        /* Last reference: no copy needed, just re-enable writes. */
        if (mmu_user_update(task, vaddr, old_phys, pte_flags | 0x2u) < 0)
            return 0;
        return 1;
    }

    {
        uint64_t new_phys = page_alloc_user_page();
        void *old_map, *new_map;

        if (!new_phys)
            return 0;
        old_map = kmap_page(old_phys);
        new_map = kmap_page(new_phys);
        if (!old_map || !new_map) {
            if (old_map) kunmap_page(old_map);
            if (new_map) kunmap_page(new_map);
            page_free_phys(new_phys);
            return 0;
        }
        memcpy(new_map, old_map, PAGE_SIZE);
        kunmap_page(new_map);
        kunmap_page(old_map);
        if (mmu_user_update(task, vaddr, new_phys,
                            (pte_flags & ~0x2u) | 0x2u) < 0) {
            page_free_phys(new_phys);
            return 0;
        }
        /* Drop this mapping's reference to the old frame; the other
         * address spaces keep it alive. */
        page_free_phys(old_phys);
    }
    return 1;
}

/*
 * Kernel-side equivalent of a user write fault for one page.  syscalls copy
 * into user buffers through copy_to_user() while the kernel is running, so
 * the hardware never raises a user write fault for those addresses.  Fault in
 * a missing page or break a private COW mapping before the copy; otherwise a
 * forked child would get EFAULT when a syscall writes into a buffer that is
 * still shared read-only after fork.
 */
int mm_prepare_user_write(uint32_t addr)
{
    task_struct_t *task = current;
    uint32_t vaddr = PAGE_ALIGN_DOWN(addr);
    uint32_t pte_flags;
    vma_t *vma;

    if (!task || vaddr >= KERNEL_VMA)
        return -1;

    vma = vma_find(task, addr);
    if (!vma)
        return -1;
    if (!(vma->vm_flags & VM_WRITE))
        return -1;

    if (!mmu_user_lookup(task, vaddr, NULL, &pte_flags))
        return allocate_page(task, addr, vma);

    if (!(pte_flags & 0x2)) {
        /* Read-only PTE.  Only a private writable VMA may be COW-broken. */
        if ((vma->vm_flags & VM_IO) || vma->vm_shared)
            return -1;
        if (!cow_handle_fault(task, addr))
            return -1;
    }
    return 0;
}

void page_fault_handler(uint32_t error_code, uint32_t fault_addr)
{
    task_struct_t *task = current;
    
    /* Check if this is a kernel fault */
    if (!(error_code & PF_USER)) {
        printk("[PAGEFAULT] KERNEL fault at 0x%08x (error=0x%x)\n",
               fault_addr, error_code);
        panic("Kernel page fault");
        return;
    }
    
    /* Find VMA containing fault address */
    vma_t *vma = vma_find(task, fault_addr);
    
    if (!vma) {
        printk("[PAGEFAULT] No VMA found for address 0x%08x\n", fault_addr);
        vma_dump(task);
        kill_current(fault_addr, error_code);
        return;
    }
    
    /* Check if this is a stack growth fault */
    if ((vma->vm_flags & VM_GROWSDOWN) && fault_addr < vma->vm_start) {
        /* Expand stack VMA downward to include fault address */
        uint32_t new_start = PAGE_ALIGN_DOWN(fault_addr);
        
        /* Check stack growth limit (8MB) */
        if (vma->vm_end - new_start > 8 * 1024 * 1024) {
            printk("[PAGEFAULT] Stack overflow - exceeds 8MB limit\n");
            kill_current(fault_addr, error_code);
            return;
        }
        
        vma->vm_start = new_start;
    }
    
    /* Check if access is valid for this VMA */
    if (!check_access(vma, error_code)) {
        printk("[PAGEFAULT] Invalid access: VMA flags=0x%x, error=0x%x\n",
               vma->vm_flags, error_code);
        vma_dump(task);
        kill_current(fault_addr, error_code);
        return;
    }
    
    /* If page is not present, fault a swap entry back in or allocate it */
    if (!(error_code & PF_PRESENT)) {
        if (swap_fault_in(fault_addr))
            return;
        if (allocate_page(task, fault_addr, vma) < 0) {
            printk("[PAGEFAULT] Out of memory\n");
            kill_current(fault_addr, error_code);
            return;
        }
    } else {
        /* Protection violation */
        if ((error_code & PF_WRITE) && (error_code & PF_USER) &&
            cow_handle_fault(task, fault_addr))
            return;
        printk("[PAGEFAULT] Protection violation\n");
        kill_current(fault_addr, error_code);
        return;
    }
}

/* ============================================================================
 * Initialization
 * ============================================================================ */

void pagefault_init(void)
{
    printk("[PAGEFAULT] Page fault handler initialized\n");
}
