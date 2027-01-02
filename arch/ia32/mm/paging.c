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
#include "cpu.h"
#include "msr.h"
#include "kernel/sched.h"
#include "mm/buddy.h"
#include "mm/highmem.h"
#include "mm/vma.h"
#include "mm/pagecache.h"
#include "mm/hugepage.h"
#include "fs/fs.h"
#include "lib/printk.h"
#include "lib/string.h"
#include <stdint.h>
#include <stddef.h>

uint32_t paging_use_pae;
static int nx_enabled;

static uint64_t *kernel_pte64(uintptr_t virt);
static uint32_t *kernel_pte32(uintptr_t virt);

int paging_nx_enabled(void)
{
    return nx_enabled;
}

/* ============================================================================
 * Low-level helpers
 * ============================================================================ */

static inline void invlpg(uintptr_t virt)
{
    __asm__ volatile("invlpg (%0)" :: "r"(virt) : "memory");
}

static inline uint32_t pge_flag(void)
{
    return cpu_has_feature(CPU_FEAT_PGE) ? 0x100u : 0u;
}

static inline uint64_t pte64_phys_flags(uint64_t phys, uint32_t flags)
{
    uint64_t v = (phys & ~0xFFFULL) | (uint64_t)(flags & 0xFFFu);
    if (nx_enabled && (flags & PTE_NX_FLAG))
        v |= (1ULL << 63);
    return v;
}

static inline uint32_t user_flags32_from_pte64(uint64_t pte)
{
    uint32_t f = (uint32_t)(pte & 0xFFFu);
    if (nx_enabled && (pte & (1ULL << 63)))
        f |= PTE_NX_FLAG;
    return f;
}

/* Split a kernel 2/4 MiB direct-map page into 4 KiB PTEs on demand.  This is
 * needed for kernel-stack guard pages, which are unmapped/remapped through
 * the same direct-map helpers. */
static int split_kernel_huge(uintptr_t virt_addr)
{
    if (virt_addr < KERNEL_VMA)
        return 0;

    if (paging_use_pae) {
        uint64_t *pd = (uint64_t *)boot_page_directory;
        uint32_t pdi = (uint32_t)((virt_addr - KERNEL_VMA) >> 21);
        uint64_t *pt;
        uint32_t pt_phys;

        if (pdi >= 512 || !(pd[pdi] & 0x80u))
            return 0;
        pt_phys = (uint32_t)(uintptr_t)page_alloc_flags(PAGE_SIZE, MEM_PHY);
        if (!pt_phys)
            return -1;
        pt = (uint64_t *)PHYS_TO_VIRT(pt_phys);
        uint64_t base = pd[pdi] & 0x000FFFFFFFE00000ULL;
        for (uint32_t i = 0; i < 512; i++)
            pt[i] = pte64_phys_flags(base + (uint64_t)i * PAGE_SIZE,
                                     0x3u | pge_flag());
        pd[pdi] = (uint64_t)pt_phys | 0x3ULL | (uint64_t)pge_flag();
        invlpg(KERNEL_VMA + ((uintptr_t)pdi << 21));
        invlpg(virt_addr);
        return 0;
    }

    {
        uint32_t *pd = (uint32_t *)boot_page_directory;
        uint32_t pdi = (uint32_t)(virt_addr >> 22);
        uint32_t *pt;
        uint32_t pt_phys;
        uint32_t base;

        if (!(pd[pdi] & 0x80u))
            return 0;
        pt_phys = (uint32_t)(uintptr_t)page_alloc_flags(PAGE_SIZE, MEM_PHY);
        if (!pt_phys)
            return -1;
        pt = (uint32_t *)PHYS_TO_VIRT(pt_phys);
        base = pd[pdi] & 0xFFC00000u;
        for (uint32_t i = 0; i < 1024; i++)
            pt[i] = (base + i * PAGE_SIZE) | 0x3u | pge_flag();
        pd[pdi] = pt_phys | 0x3u | pge_flag();
        invlpg((uintptr_t)pdi << 22);
        invlpg(virt_addr);
        return 0;
    }
}

void paging_enable_features(void)
{
    if (cpu_has_feature(CPU_FEAT_CR4)) {
        uint32_t cr4;
        __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
        if (cpu_has_feature(CPU_FEAT_PSE))
            cr4 |= (1u << 4);
        if (cpu_has_feature(CPU_FEAT_PGE))
            cr4 |= (1u << 7);
        if (g_cpu_info.leaf7_ebx & (1u << 7))   /* SMEP */
            cr4 |= (1u << 20);
        bool smep = (g_cpu_info.leaf7_ebx & CPU_FEAT_SMEP) != 0;
        bool smap = (g_cpu_info.leaf7_ebx & CPU_FEAT_SMAP) != 0;
        if (smep)
            cr4 |= (1u << 20);
        if (smap)
            cr4 |= (1u << 21);
        __asm__ volatile("mov %0, %%cr4" :: "r"(cr4) : "memory");
        cpu_note_cr4_security(smep, smap);
        if (smap)
            printk("[MM] SMAP enabled (AC=0 default); SMEP %s\n",
                   smep ? "enabled" : "absent");
        else if (smep)
            printk("[MM] SMEP enabled\n");
    }

    if (paging_use_pae && cpu_has_feature(CPU_FEAT_NX) &&
        cpu_has_feature(CPU_FEAT_MSR)) {
        uint64_t efer = rdmsr(0xC0000080u);
        efer |= (1ULL << 11);       /* EFER.NXE */
        wrmsr(0xC0000080u, efer);
        nx_enabled = 1;
    }
}

static void mark_kernel_global(void)
{
    if (!cpu_has_feature(CPU_FEAT_PGE))
        return;

    if (paging_use_pae) {
        uint64_t *pd = (uint64_t *)boot_page_directory;
        for (uint32_t pdi = 0; pdi < 512; pdi++) {
            uint64_t pde = pd[pdi];
            if (!(pde & 1))
                continue;
            if (pde & 0x80u) {
                pd[pdi] = pde | 0x100u;
                continue;
            }
            pd[pdi] = pde | 0x100u;
            uint64_t *pt = (uint64_t *)PHYS_TO_VIRT((uint32_t)(pde & 0xFFFFF000ULL));
            for (uint32_t pti = 0; pti < 512; pti++)
                if (pt[pti] & 1)
                    pt[pti] |= 0x100u;
        }
    } else {
        uint32_t *pd = (uint32_t *)boot_page_directory;
        for (uint32_t pdi = 768; pdi < 1024; pdi++) {
            uint32_t pde = pd[pdi];
            if (!(pde & 1))
                continue;
            if (pde & 0x80u) {
                pd[pdi] = pde | 0x100u;
                continue;
            }
            pd[pdi] = pde | 0x100u;
            uint32_t *pt = (uint32_t *)PHYS_TO_VIRT(pde & 0xFFFFF000u);
            for (uint32_t pti = 0; pti < 1024; pti++)
                if (pt[pti] & 1)
                    pt[pti] |= 0x100u;
        }
    }
}

void paging_finalize_kernel_mappings(uintptr_t direct_map_size)
{
    const uintptr_t start_phys = 0x1000000u; /* keep 0-16 MiB 4 KiB */
    uintptr_t end_phys = direct_map_size;

    if (!cpu_has_feature(CPU_FEAT_CR4) ||
        !cpu_has_feature(CPU_FEAT_PSE) || end_phys <= start_phys) {
        mark_kernel_global();
        if (cpu_has_feature(CPU_FEAT_PGE))
            flush_tlb();
        return;
    }

    if (paging_use_pae) {
        uint64_t *pd = (uint64_t *)boot_page_directory;
        uint32_t first_pdi = (uint32_t)(start_phys >> 21);
        uint32_t end_pdi = (uint32_t)(end_phys >> 21);
        for (uint32_t pdi = first_pdi; pdi < end_pdi && pdi < 512; pdi++) {
            uint64_t phys = (uint64_t)pdi * 0x200000ULL;
            pd[pdi] = phys | 0x83ULL | (uint64_t)pge_flag();
        }
        printk("[MM] PSE: 2 MiB direct-map pages (phys 16 MiB..%u MiB)\n",
               (uint32_t)((end_pdi << 21) >> 20));
    } else {
        uint32_t *pd = (uint32_t *)boot_page_directory;
        uint32_t first_pdi = (uint32_t)((KERNEL_VMA + start_phys) >> 22);
        uint32_t end_pdi = (uint32_t)((KERNEL_VMA + end_phys) >> 22);
        for (uint32_t pdi = first_pdi; pdi < end_pdi && pdi < 1024; pdi++) {
            uint32_t phys = (pdi - 768u) * 0x400000u;
            pd[pdi] = phys | 0x83u | pge_flag();
        }
        printk("[MM] PSE: 4 MiB direct-map pages (phys 16 MiB..%u MiB)\n",
               (uint32_t)((end_pdi - 768u) * 4u));
    }

    mark_kernel_global();
    if (cpu_has_feature(CPU_FEAT_PGE)) {
        flush_tlb();
        printk("[MM] PGE: global kernel mappings enabled%s\n",
               nx_enabled ? ", NX enabled" : "");
    } else if (nx_enabled) {
        printk("[MM] NX enabled\n");
    }
}

uintptr_t paging_find_writable_kernel_page(void)
{
    /* Use a page in the direct map that is not the kernel stack guard and is
     * below the first 16 MiB (always 4 KiB PTEs, never a huge page). */
    for (uintptr_t va = KERNEL_VMA + 0x200000u; va < KERNEL_VMA + 0x1000000u;
         va += PAGE_SIZE) {
        if (paging_use_pae) {
            uint64_t *pte = kernel_pte64(va);
            if (pte && (*pte & 0x3) == 0x3)
                return va;
        } else {
            uint32_t *pte = kernel_pte32(va);
            if (pte && (*pte & 0x3u) == 0x3u)
                return va;
        }
    }
    return 0;
}

int paging_set_kernel_page_writable(uintptr_t vaddr, int writable)
{
    if (vaddr < KERNEL_VMA || split_kernel_huge(vaddr) < 0)
        return -1;
    if (paging_use_pae) {
        uint64_t *pte = kernel_pte64(vaddr);
        if (!pte || !(*pte & 1))
            return -1;
        if (writable)
            *pte |= 0x2ULL;
        else
            *pte &= ~0x2ULL;
    } else {
        uint32_t *pte = kernel_pte32(vaddr);
        if (!pte || !(*pte & 1))
            return -1;
        if (writable)
            *pte |= 0x2u;
        else
            *pte &= ~0x2u;
    }
    invlpg(vaddr);
    return 0;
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
    if (!(pde & 1) || (pde & 0x80u))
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
        if (split_kernel_huge(virt_addr) < 0)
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
            pd[pdi] = (uint64_t)pt_phys | 0x3ULL |
                      (uint64_t)pge_flag(); /* Present | Writable */
        } else if (pde & 0x80u) {
            printk("[PGTABLE] ERROR: unexpected 2 MiB PAE page\n");
            return -1;
        }
        pt = (uint64_t *)PHYS_TO_VIRT((uint32_t)(pd[pdi] & 0xFFFFF000ULL));
        pti = (uint32_t)((virt_addr >> 12) & 0x1FF);
        pt[pti] = pte64_phys_flags(phys_addr, flags | pge_flag());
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

        if (virt_addr >= KERNEL_VMA && split_kernel_huge(virt_addr) < 0)
            return -1;
        if (!(*pde & 1)) {
            void *pt_alloc = page_alloc_flags(PAGE_SIZE, MEM_PHY);
            if (!pt_alloc) {
                printk("[PGTABLE] ERROR: Cannot allocate page table\n");
                return -1;
            }
            uint32_t pde_flags = 0x3;
            if (flags & 0x4)
                pde_flags |= 0x4;
            if (virt_addr >= KERNEL_VMA)
                pde_flags |= pge_flag();
            *pde = (uint32_t)(uintptr_t)pt_alloc | pde_flags;
            pt = (uint32_t *)PHYS_TO_VIRT((uint32_t)(uintptr_t)pt_alloc);
            memset(pt, 0, PAGE_SIZE);
        }
        pt = (uint32_t *)PHYS_TO_VIRT(*pde & 0xFFFFF000u);
        pti = (uint32_t)((virt_addr >> 12) & 0x3FF);
        pt[pti] = ((uint32_t)phys_addr & ~0xFFFu) | (flags & 0xFFFu);
        if (virt_addr >= KERNEL_VMA)
            pt[pti] |= pge_flag();
        invlpg(virt_addr);
        return 0;
    }
}

void unmap_page(uintptr_t virt_addr)
{
    virt_addr &= ~(uintptr_t)0xFFF;

    if (virt_addr >= KERNEL_VMA && split_kernel_huge(virt_addr) < 0)
        return;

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
        uint64_t *pd = kernel_pd64();
        for (uintptr_t addr = virt_start;
             addr < virt_end && addr >= virt_start; addr += PAGE_SIZE) {
            if (addr >= KERNEL_VMA) {
                uint32_t pdi = (uint32_t)((addr - KERNEL_VMA) >> 21);
                if (pdi < 512 && (pd[pdi] & 0x81ULL) == 0x81ULL) {
                    mapped++;
                    continue;
                }
            }
            uint64_t *pte = kernel_pte64(addr);
            if (pte && (*pte & 1))
                mapped++;
        }
    } else {
        uint32_t *pd = kernel_pd32();
        for (uintptr_t addr = virt_start;
             addr < virt_end && addr >= virt_start; addr += PAGE_SIZE) {
            uint32_t pdi = (uint32_t)(addr >> 22);
            if (pdi < 1024 && (pd[pdi] & 0x81u) == 0x81u) {
                mapped++;
                continue;
            }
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
    mmu_state_t *mmu = &task->mm->mmu;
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
    mmu_state_t *mmu = &task->mm->mmu;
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
    memset(&task->mm->mmu, 0, sizeof(task->mm->mmu));

    if (paging_use_pae) {
        /* Entry 3 is the shared kernel page directory.  User PDPT entries
         * are installed lazily by mmu_map_user(). */
        task->mm->mmu.pdpt[3] =
            (uint64_t)VIRT_TO_PHYS((uintptr_t)boot_page_directory) | 0x3ULL;
    } else {
        memcpy(&task->mm->mmu.pgdir[768], &boot_page_directory[768],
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
        mmu_state_t *mmu = &task->mm->mmu;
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
            pte64_phys_flags(phys, flags);
        invlpg(vaddr);
        hugepage_add_ref_phys(phys);
        return 0;
    }

    {
        mmu_state_t *mmu = &task->mm->mmu;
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
        hugepage_add_ref_phys(phys);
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
            *phys_out = *pte & 0x0000FFFFFFFFF000ULL;
        if (flags_out)
            *flags_out = user_flags32_from_pte64(*pte);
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

int mmu_user_set_swap(struct task_struct *task, uintptr_t vaddr, uint32_t slot)
{
    uint64_t entry = PTE_SWAP_ENTRY(slot) | 0x4u; /* type=SWAP in bits 2-3 */

    if (!task || !user_index_ok(vaddr))
        return -1;
    if (paging_use_pae) {
        uint64_t *pte = user_pte64(task, vaddr);
        if (!pte)
            return -1;
        *pte = entry;
    } else {
        uint32_t *pte = user_pte32(task, vaddr);
        if (!pte)
            return -1;
        *pte = (uint32_t)entry;
    }
    invlpg(vaddr);
    return 0;
}

int mmu_user_get_swap(struct task_struct *task, uintptr_t vaddr, uint32_t *slot)
{
    uint64_t v;

    if (!task || !user_index_ok(vaddr) || !slot)
        return 0;
    if (paging_use_pae) {
        uint64_t *pte = user_pte64(task, vaddr);
        if (!pte)
            return 0;
        v = *pte;
    } else {
        uint32_t *pte = user_pte32(task, vaddr);
        if (!pte)
            return 0;
        v = *pte;
    }
    if (!PTE_SWAP_IS_ENTRY((uint32_t)v))
        return 0;
    *slot = PTE_SWAP_SLOT(v);
    return 1;
}

int mmu_user_update(struct task_struct *task, uintptr_t vaddr,
                    uint64_t phys, uint32_t flags)
{
    if (!task || !user_index_ok(vaddr))
        return -1;

    {
        uint64_t old_phys = 0;
        int had = mmu_user_lookup(task, vaddr, &old_phys, NULL);
        if (had && old_phys != phys && hugepage_is_phys(old_phys))
            (void)hugepage_release_phys(old_phys);
        if (phys && (!had || old_phys != phys) && hugepage_is_phys(phys))
            hugepage_add_ref_phys(phys);
    }

    if (paging_use_pae) {
        uint64_t *pte = user_pte64(task, vaddr);
        if (!pte)
            return -1;
        *pte = pte64_phys_flags(phys, flags);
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
        return VIRT_TO_PHYS((uintptr_t)&task->mm->mmu.pdpt[0]);
    return VIRT_TO_PHYS((uintptr_t)&task->mm->mmu.pgdir[0]);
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

void mmu_set_user_executable(struct task_struct *task, uintptr_t vaddr,
                             int executable)
{
    uint64_t phys;
    uint32_t flags;

    if (!nx_enabled)
        return;
    if (!mmu_user_lookup(task, vaddr, &phys, &flags))
        return;
    if (executable)
        flags &= ~PTE_NX_FLAG;
    else
        flags |= PTE_NX_FLAG;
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
        int was_huge = hugepage_is_phys(phys);
        (void)mmu_user_update(task, a, 0, 0);
        vma_t *mv = vma_find(task, (uint32_t)a);
        if (!(mv && mv->vm_shm_id) && !was_huge)
            page_free_phys(phys);
    }
}

void mmu_free_user_tables(struct task_struct *task)
{
    if (!task)
        return;

    if (paging_use_pae) {
        mmu_state_t *mmu = &task->mm->mmu;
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
        if (task->mm->mmu.page_tables[i]) {
            page_free(task->mm->mmu.page_tables[i]);
            task->mm->mmu.page_tables[i] = NULL;
            task->mm->mmu.pgdir[i] = 0;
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

        vma = vma_find(parent, vaddr);
        if (vma && (vma->vm_flags & VM_DONTCOPY))
            continue;
        if (!mmu_user_lookup(parent, vaddr, &phys, &flags)) {
            if (vma && vma->vm_shared && !(vma->vm_flags & VM_IO)) {
                /* Populate untouched shared pages so both address spaces
                 * share the same physical page after fork.  File-backed
                 * pages come from the unified cache; anonymous shared pages
                 * keep the eager zero/shared behaviour. */
                uint32_t pf = 0x01 | 0x04 | ((vma->vm_flags & VM_WRITE) ? 0x02 : 0);
                if (vma->vm_file) {
                    uint32_t off = (uint32_t)(vma->vm_file_off + (vaddr - vma->vm_start));
                    uint64_t np = pagecache_get_page(vma->vm_file, off);
                    if (!np) return -1;
                    if (vma->vm_flags & VM_WRITE)
                        pagecache_mark_dirty_phys(np);
                    if (mmu_map_user(parent, vaddr, np, pf) < 0)
                        return -1;
                    page_ref_inc(np);        /* parent mapping reference */
                    if (mmu_map_user(child, vaddr, np, pf) < 0)
                        return -1;
                    page_ref_inc(np);        /* child mapping reference */
                } else {
                    uint64_t np = page_alloc_user_page();
                    if (!np) return -1;
                    void *mp = kmap_page(np);
                    if (mp) { memset(mp, 0, PAGE_SIZE); kunmap_page(mp); }
                    if (mmu_map_user(parent, vaddr, np, pf) < 0) {
                        page_free_phys(np);
                        return -1;
                    }
                    if (mmu_map_user(child, vaddr, np, pf) < 0)
                        return -1;
                    page_ref_inc(np);
                }
            }
            continue;
        }

        if (vma && vma->vm_shm_id) {
            /* SysV shared-memory attachments share the segment's physical
             * pages across fork; they are not freed by either mm. */
            if (mmu_map_user(child, vaddr, phys, flags) < 0)
                return -1;
            continue;
        }
        if (vma && vma->vm_shared && !(vma->vm_flags & VM_IO)) {
            /* MAP_SHARED mappings (anonymous or file-backed) share present
             * pages across fork; page references keep the physical page alive
             * until both mappings are gone. */
            if (mmu_map_user(child, vaddr, phys, flags) < 0)
                return -1;
            page_ref_inc(phys);
            continue;
        }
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
