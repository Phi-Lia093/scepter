/* ============================================================================
 * Page Table Management Utilities
 *
 * Runtime-selectable i386 paging:
 *   - PAE with 64-bit entries on CPUs that advertise PAE (boot loader flag)
 *   - classic two-level 32-bit paging as the 486 fallback
 *
 * Every task has both layouts in its embedded mmu_state.  User mappings are
 * walked through the software page-table pointers for fast lookup/update;
 * kernel mappings use the shared boot page directory (and, in PAE, the
 * shared kernel page directory).
 * ============================================================================ */

#include "paging.h"
#include "abi.h"
#include "kernel/sched.h"
#include "mm/buddy.h"
#include "mm/highmem.h"
#include "mm/vma.h"
#include "lib/printk.h"
#include "lib/string.h"
#include <stdint.h>
#include <stddef.h>

uint32_t paging_use_pae;

/* ============================================================================
 * Low-level helpers
 * ============================================================================ */

static inline void invlpg(uintptr_t virt)
{
    __asm__ volatile("invlpg (%0)" :: "r"(virt) : "memory");
}

static inline uint64_t *kernel_pd64(void)
{
    return (uint64_t *)boot_page_directory;
}

static inline uint32_t *kernel_pd32(void)
{
    return (uint32_t *)boot_page_directory;
}

static uint64_t *kernel_pte64(uintptr_t virt)
{
    uint32_t pdi, pti;
    uint64_t pde;
    uint64_t *pt;
    uint32_t pt_phys;

    if (virt < KERNEL_VMA)
        return NULL;
    pdi = (uint32_t)((virt - KERNEL_VMA) >> 21);
    if (pdi >= 512)
        return NULL;
    pde = kernel_pd64()[pdi];
    if (!(pde & 1) || (pde & 0x80u))    /* absent or unexpected 2 MiB page */
        return NULL;
    pt_phys = (uint32_t)(pde & 0xFFFFF000ULL);
    pt = (uint64_t *)PHYS_TO_VIRT(pt_phys);
    pti = (uint32_t)((virt >> 12) & 0x1FF);
    return &pt[pti];
}

static uint32_t *kernel_pte32(uintptr_t virt)
{
    uint32_t pdi, pti;
    uint32_t pde;
    uint32_t *pt;

    pdi = (uint32_t)(virt >> 22);
    pti = (uint32_t)((virt >> 12) & 0x3FF);
    pde = kernel_pd32()[pdi];
    if (!(pde & 1))
        return NULL;
    pt = (uint32_t *)PHYS_TO_VIRT(pde & 0xFFFFF000u);
    return &pt[pti];
}

/* ============================================================================
 * Kernel mapping (direct map, vmalloc, fixmap/kmap window)
 * ============================================================================ */

int map_page(void *pgdir, uintptr_t virt_addr, uint64_t phys_addr,
             uint32_t flags)
{
    virt_addr &= ~(uintptr_t)0xFFF;
    phys_addr &= ~0xFFFULL;

    if (paging_use_pae) {
        uint32_t pdi, pti;
        uint64_t *pd;
        uint64_t pde;
        uint64_t *pt;
        uint32_t pt_phys;

        if (virt_addr < KERNEL_VMA)
            return -1;
        if (pgdir && pgdir != boot_page_directory)
            return -1;

        pdi = (uint32_t)((virt_addr - KERNEL_VMA) >> 21);
        if (pdi >= 512)
            return -1;
        pd = kernel_pd64();
        pde = pd[pdi];
        if (!(pde & 1)) {
            void *pt_alloc = page_alloc_flags(PAGE_SIZE, MEM_PHY);
            if (!pt_alloc) {
                printk("[PGTABLE] ERROR: cannot allocate PAE page table\n");
                return -1;
            }
            pt_phys = (uint32_t)(uintptr_t)pt_alloc;
            pt = (uint64_t *)PHYS_TO_VIRT(pt_phys);
            memset(pt, 0, PAGE_SIZE);
            pd[pdi] = (uint64_t)pt_phys | 0x3ULL; /* Present | Writable */
        } else if (pde & 0x80u) {
            printk("[PGTABLE] ERROR: unexpected 2 MiB PAE page\n");
            return -1;
        }
        pt = (uint64_t *)PHYS_TO_VIRT((uint32_t)(pd[pdi] & 0xFFFFF000ULL));
        pti = (uint32_t)((virt_addr >> 12) & 0x1FF);
        pt[pti] = ((uint64_t)phys_addr & ~0xFFFULL) | (uint64_t)(flags & 0xFFFu);
        invlpg(virt_addr);
        return 0;
    }

    {
        if (phys_addr > 0xFFFFFFFFULL)
            return -1;
        uint32_t *pgdir32 = pgdir ? (uint32_t *)pgdir : kernel_pd32();
        uint32_t pdi = (uint32_t)virt_addr >> 22;
        uint32_t *pde = &pgdir32[pdi];
        uint32_t *pt;
        uint32_t pti;

        if (!(*pde & 1)) {
            void *pt_alloc = page_alloc_flags(PAGE_SIZE, MEM_PHY);
            if (!pt_alloc) {
                printk("[PGTABLE] ERROR: Cannot allocate page table\n");
                return -1;
            }
            uint32_t pde_flags = 0x3;
            if (flags & 0x4)
                pde_flags |= 0x4;
            *pde = (uint32_t)(uintptr_t)pt_alloc | pde_flags;
            pt = (uint32_t *)PHYS_TO_VIRT((uint32_t)(uintptr_t)pt_alloc);
            memset(pt, 0, PAGE_SIZE);
        }
        pt = (uint32_t *)PHYS_TO_VIRT(*pde & 0xFFFFF000u);
        pti = (uint32_t)((virt_addr >> 12) & 0x3FF);
        pt[pti] = (uint32_t)phys_addr | flags;
        invlpg(virt_addr);
        return 0;
    }
}

void unmap_page(uintptr_t virt_addr)
{
    virt_addr &= ~(uintptr_t)0xFFF;

    if (paging_use_pae) {
        uint64_t *pte = kernel_pte64(virt_addr);
        if (pte && (*pte & 1)) {
            *pte = 0;
            invlpg(virt_addr);
        }
        return;
    }

    {
        uint32_t *pte = kernel_pte32(virt_addr);
        if (pte && (*pte & 1)) {
            *pte = 0;
            invlpg(virt_addr);
        }
    }
}

void unmap_range(uintptr_t virt_start, uintptr_t virt_end)
{
    if (virt_start & 0xFFF) {
        uintptr_t aligned = (virt_start + 0xFFF) & ~(uintptr_t)0xFFF;
        if (aligned < virt_start)
            return;
        virt_start = aligned;
    }
    virt_end = (virt_end + 0xFFF) & ~(uintptr_t)0xFFF;

    if (virt_end == 0 || virt_end <= virt_start)
        return;

    for (uintptr_t addr = virt_start; addr < virt_end && addr >= virt_start;
         addr += PAGE_SIZE)
        unmap_page(addr);
}

void flush_tlb(void)
{
    uint32_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    __asm__ volatile("mov %0, %%cr3" :: "r"(cr3) : "memory");
}

uint32_t count_mapped_pages(uintptr_t virt_start, uintptr_t virt_end)
{
    uint32_t mapped = 0;

    virt_start &= ~(uintptr_t)0xFFF;
    virt_end = (virt_end + 0xFFF) & ~(uintptr_t)0xFFF;

    if (paging_use_pae) {
        for (uintptr_t addr = virt_start;
             addr < virt_end && addr >= virt_start; addr += PAGE_SIZE) {
            uint64_t *pte = kernel_pte64(addr);
            if (pte && (*pte & 1))
                mapped++;
        }
    } else {
        for (uintptr_t addr = virt_start;
             addr < virt_end && addr >= virt_start; addr += PAGE_SIZE) {
            uint32_t *pte = kernel_pte32(addr);
            if (pte && (*pte & 1))
                mapped++;
        }
    }
    return mapped;
}

/* ============================================================================
 * Per-process MMU state
 * ============================================================================ */

static inline int user_index_ok(uintptr_t vaddr)
{
    return vaddr < KERNEL_VMA;
}

static uint64_t *user_pte64(struct task_struct *task, uintptr_t vaddr)
{
    mmu_state_t *mmu = &task->mm.mmu;
    uint32_t pdpt_idx = (uint32_t)(vaddr >> 30);
    uint32_t pd_idx = (uint32_t)((vaddr >> 21) & 0x1FF);
    uint32_t pti = (uint32_t)((vaddr >> 12) & 0x1FF);
    uint32_t tidx;

    if (pdpt_idx >= 3)
        return NULL;
    if (!mmu->pae_pd[pdpt_idx])
        return NULL;
    tidx = pdpt_idx * 512u + pd_idx;
    if (!mmu->page_tables[tidx])
        return NULL;
    return &((uint64_t *)mmu->page_tables[tidx])[pti];
}

static uint32_t *user_pte32(struct task_struct *task, uintptr_t vaddr)
{
    mmu_state_t *mmu = &task->mm.mmu;
    uint32_t pdi = (uint32_t)(vaddr >> 22);
    uint32_t pti = (uint32_t)((vaddr >> 12) & 0x3FF);

    if (pdi >= 768)
        return NULL;
    if (!mmu->page_tables[pdi])
        return NULL;
    return &mmu->page_tables[pdi][pti];
}

void mmu_init(struct task_struct *task)
{
    memset(&task->mm.mmu, 0, sizeof(task->mm.mmu));

    if (paging_use_pae) {
        /* Entry 3 is the shared kernel page directory.  User PDPT entries
         * are installed lazily by mmu_map_user(). */
        task->mm.mmu.pdpt[3] =
            (uint64_t)VIRT_TO_PHYS((uintptr_t)boot_page_directory) | 0x3ULL;
    } else {
        memcpy(&task->mm.mmu.pgdir[768], &boot_page_directory[768],
               256 * sizeof(uint32_t));
    }
}

int mmu_map_user(struct task_struct *task, uintptr_t vaddr, uint64_t phys,
                 uint32_t flags)
{
    if (!task || !user_index_ok(vaddr) || (vaddr & 0xFFF) ||
        (phys & 0xFFF))
        return -1;

    if (paging_use_pae) {
        mmu_state_t *mmu = &task->mm.mmu;
        uint32_t pdpt_idx = (uint32_t)(vaddr >> 30);
        uint32_t pd_idx = (uint32_t)((vaddr >> 21) & 0x1FF);
        uint32_t pti = (uint32_t)((vaddr >> 12) & 0x1FF);
        uint32_t tidx;

        if (pdpt_idx >= 3)
            return -1;
        if (!mmu->pae_pd[pdpt_idx]) {
            uint64_t *pd = (uint64_t *)page_alloc(PAGE_SIZE);
            if (!pd) {
                printk("[MM] mmu_map_user: cannot allocate PAE PD\n");
                return -1;
            }
            memset(pd, 0, PAGE_SIZE);
            mmu->pae_pd[pdpt_idx] = pd;
            mmu->pdpt[pdpt_idx] =
                (uint64_t)VIRT_TO_PHYS((uintptr_t)pd) | 0x7ULL;
        }
        tidx = pdpt_idx * 512u + pd_idx;
        if (!mmu->page_tables[tidx]) {
            uint64_t *pt = (uint64_t *)page_alloc(PAGE_SIZE);
            if (!pt) {
                printk("[MM] mmu_map_user: cannot allocate PAE PT\n");
                return -1;
            }
            memset(pt, 0, PAGE_SIZE);
            mmu->page_tables[tidx] = (uint32_t *)pt;
            mmu->pae_pd[pdpt_idx][pd_idx] =
                (uint64_t)VIRT_TO_PHYS((uintptr_t)pt) | 0x7ULL;
        }
        ((uint64_t *)mmu->page_tables[tidx])[pti] =
            ((uint64_t)phys & ~0xFFFULL) | (uint64_t)(flags & 0xFFFu);
        invlpg(vaddr);
        return 0;
    }

    {
        mmu_state_t *mmu = &task->mm.mmu;
        uint32_t pdi = (uint32_t)(vaddr >> 22);
        uint32_t pti = (uint32_t)((vaddr >> 12) & 0x3FF);

        if (phys > 0xFFFFFFFFULL)
            return -1;
        if (pdi >= 768)
            return -1;
        if (!mmu->page_tables[pdi]) {
            uint32_t *pt = (uint32_t *)page_alloc(PAGE_SIZE);
            if (!pt) {
                printk("[MM] mmu_map_user: cannot allocate page table\n");
                return -1;
            }
            memset(pt, 0, PAGE_SIZE);
            mmu->page_tables[pdi] = pt;
            mmu->pgdir[pdi] =
                VIRT_TO_PHYS((uintptr_t)pt) | 0x7u; /* P|RW|U */
        }
        mmu->page_tables[pdi][pti] = ((uint32_t)phys & ~0xFFFu) |
                                      (flags & 0xFFFu);
        invlpg(vaddr);
        return 0;
    }
}

int mmu_user_lookup(struct task_struct *task, uintptr_t vaddr,
                    uint64_t *phys_out, uint32_t *flags_out)
{
    if (!task || !user_index_ok(vaddr))
        return 0;

    if (paging_use_pae) {
        uint64_t *pte = user_pte64(task, vaddr);
        if (!pte || !(*pte & 1))
            return 0;
        if (phys_out)
            *phys_out = *pte & ~0xFFFULL;
        if (flags_out)
            *flags_out = (uint32_t)(*pte & 0xFFFu);
        return 1;
    }

    {
        uint32_t *pte = user_pte32(task, vaddr);
        if (!pte || !(*pte & 1))
            return 0;
        if (phys_out)
            *phys_out = (uint64_t)(*pte & ~0xFFFu);
        if (flags_out)
            *flags_out = *pte & 0xFFFu;
        return 1;
    }
}

int mmu_user_update(struct task_struct *task, uintptr_t vaddr,
                    uint64_t phys, uint32_t flags)
{
    if (!task || !user_index_ok(vaddr))
        return -1;

    if (paging_use_pae) {
        uint64_t *pte = user_pte64(task, vaddr);
        if (!pte)
            return -1;
        *pte = ((uint64_t)phys & ~0xFFFULL) | (uint64_t)(flags & 0xFFFu);
        invlpg(vaddr);
        return 0;
    }

    {
        uint32_t *pte = user_pte32(task, vaddr);
        if (!pte || phys > 0xFFFFFFFFULL)
            return -1;
        *pte = ((uint32_t)phys & ~0xFFFu) | (flags & 0xFFFu);
        invlpg(vaddr);
        return 0;
    }
}

uint32_t mmu_get_pgd_phys(struct task_struct *task)
{
    if (!task)
        return 0;
    if (paging_use_pae)
        return VIRT_TO_PHYS((uintptr_t)&task->mm.mmu.pdpt[0]);
    return VIRT_TO_PHYS((uintptr_t)&task->mm.mmu.pgdir[0]);
}

int mmu_user_present(struct task_struct *task, uintptr_t vaddr)
{
    return mmu_user_lookup(task, vaddr, NULL, NULL);
}

void mmu_set_user_writable(struct task_struct *task, uintptr_t vaddr,
                           int writable)
{
    uint64_t phys;
    uint32_t flags;

    if (!mmu_user_lookup(task, vaddr, &phys, &flags))
        return;

    if (writable) {
        /* A COW-shared frame stays read-only until the write fault. */
        if (page_ref_count(phys) > 1)
            flags &= ~0x2u;
        else
            flags |= 0x2u;
    } else {
        flags &= ~0x2u;
    }
    (void)mmu_user_update(task, vaddr, phys, flags);
}

void mmu_free_user_pages(struct task_struct *task, uintptr_t start,
                         uintptr_t end)
{
    uintptr_t a;
    uintptr_t e;

    if (!task)
        return;
    if (end > KERNEL_VMA)
        end = KERNEL_VMA;
    a = start & ~(uintptr_t)0xFFF;
    e = end;

    for (; a < e && a >= start; a += PAGE_SIZE) {
        uint64_t phys;
        if (!mmu_user_lookup(task, a, &phys, NULL))
            continue;
        (void)mmu_user_update(task, a, 0, 0);
        page_free_phys(phys);
    }
}

void mmu_free_user_tables(struct task_struct *task)
{
    if (!task)
        return;

    if (paging_use_pae) {
        mmu_state_t *mmu = &task->mm.mmu;
        for (uint32_t i = 0; i < 1536; i++) {
            if (mmu->page_tables[i]) {
                page_free(mmu->page_tables[i]);
                mmu->page_tables[i] = NULL;
            }
        }
        for (uint32_t i = 0; i < 3; i++) {
            if (mmu->pae_pd[i]) {
                page_free(mmu->pae_pd[i]);
                mmu->pae_pd[i] = NULL;
            }
            mmu->pdpt[i] = 0;
        }
        return;
    }

    for (uint32_t i = 0; i < 768; i++) {
        if (task->mm.mmu.page_tables[i]) {
            page_free(task->mm.mmu.page_tables[i]);
            task->mm.mmu.page_tables[i] = NULL;
            task->mm.mmu.pgdir[i] = 0;
        }
    }
}

void mmu_free_pgd(struct task_struct *task)
{
    (void)task;
}

int mmu_copy_user(struct task_struct *parent, struct task_struct *child)
{
    int parent_dirty = 0;

    if (!parent || !child)
        return -1;

    for (uintptr_t vaddr = 0; vaddr < USER_STACK_TOP; vaddr += PAGE_SIZE) {
        uint64_t phys;
        uint32_t flags;
        vma_t *vma;

        if (!mmu_user_lookup(parent, vaddr, &phys, &flags))
            continue;
        vma = vma_find(parent, vaddr);

        if (!vma || (vma->vm_flags & VM_IO) || vma->vm_shared) {
            uint64_t child_phys = page_alloc_user_page();
            void *old_map, *new_map;

            if (!child_phys)
                return -1;
            old_map = kmap_page(phys);
            new_map = kmap_page(child_phys);
            if (!old_map || !new_map) {
                if (old_map) kunmap_page(old_map);
                if (new_map) kunmap_page(new_map);
                page_free_phys(child_phys);
                return -1;
            }
            memcpy(new_map, old_map, PAGE_SIZE);
            kunmap_page(new_map);
            kunmap_page(old_map);
            if (mmu_map_user(child, vaddr, child_phys, flags) < 0) {
                page_free_phys(child_phys);
                return -1;
            }
            continue;
        }

        {
            uint32_t ro_flags = flags & ~0x2u;
            if (mmu_user_update(parent, vaddr, phys, ro_flags) < 0)
                return -1;
            if (mmu_map_user(child, vaddr, phys, ro_flags) < 0)
                return -1;
            page_ref_inc(phys);
            parent_dirty = 1;
        }
    }
    if (parent_dirty)
        flush_tlb();
    return 0;
}

void mmu_unmap_user_range(struct task_struct *task, uintptr_t start,
                          uintptr_t end)
{
    uintptr_t a = start & ~(uintptr_t)0xFFF;

    if (!task)
        return;
    if (end > KERNEL_VMA)
        end = KERNEL_VMA;
    for (; a < end && a >= start; a += PAGE_SIZE) {
        if (mmu_user_present(task, a))
            (void)mmu_user_update(task, a, 0, 0);
    }
}
