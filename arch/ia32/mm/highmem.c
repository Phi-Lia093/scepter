/* ============================================================================
 * Highmem temporary mappings (fixmap kmap window)
 * ============================================================================ */

#include "mm/highmem.h"
#include "mm/layout.h"
#include "mm/mm.h"
#include "paging.h"
#include "cpu.h"
#include "lib/printk.h"
#include <stdint.h>

static unsigned long kmap_saved_flags[KMAP_SLOTS];
static const void *kmap_callers[KMAP_SLOTS];
static uint64_t kmap_callphys[KMAP_SLOTS];
static int kmap_depth;

void highmem_init(void)
{
    /* Touch and release the first window page to force allocation of the
     * page table that covers the whole fixmap kmap area.  It remains empty
     * and is shared by all address spaces' kernel mappings. */
    if (map_page(NULL, KMAP_VIRT_BASE, 0, 0x3) < 0)
        printk("[HIGHMEM] failed to preallocate kmap page table\n");
    else
        unmap_page(KMAP_VIRT_BASE);
}

void *kmap_page(uint64_t phys)
{
    uint64_t page = phys & ~(uint64_t)(PAGE_SIZE - 1);
    uintptr_t off = (uintptr_t)(phys & (PAGE_SIZE - 1));
    unsigned long flags;
    uintptr_t virt;

    if (phys < (uint64_t)mem_direct_map_size)
        return PHYS_TO_VIRT((uint32_t)phys);

    flags = irq_save();
    if (kmap_depth >= KMAP_SLOTS) {
        printk("[HIGHMEM] kmap slots exhausted (depth %d)\n", kmap_depth);
        for (int i = 0; i < KMAP_SLOTS; i++)
            printk("[HIGHMEM] slot %d: caller %p phys %08x%08x\n", i,
                   kmap_callers[i], (uint32_t)(kmap_callphys[i] >> 32),
                   (uint32_t)kmap_callphys[i]);
        irq_restore(flags);
        return NULL;
    }
    virt = KMAP_VIRT_BASE + (uintptr_t)kmap_depth * PAGE_SIZE;
    if (map_page(NULL, virt, page, 0x3) < 0) {
        irq_restore(flags);
        printk("[HIGHMEM] kmap failed for phys 0x%08x%08x\n",
               (uint32_t)(phys >> 32), (uint32_t)phys);
        return NULL;
    }
    kmap_saved_flags[kmap_depth] = flags;
    kmap_callers[kmap_depth] = __builtin_return_address(0);
    kmap_callphys[kmap_depth] = page;
    kmap_depth++;
    return (void *)(virt + off);
}

void kunmap_page(void *virt)
{
    uintptr_t v = (uintptr_t)virt & ~(uintptr_t)(PAGE_SIZE - 1);
    int slot;
    unsigned long flags;

    if (v < KMAP_VIRT_BASE || v >= KMAP_VIRT_END)
        return;

    slot = (int)((v - KMAP_VIRT_BASE) >> 12);
    if (slot < 0 || slot >= kmap_depth || slot != kmap_depth - 1) {
        printk("[HIGHMEM] non-LIFO kunmap of 0x%08lx (depth %d)\n",
               (unsigned long)v, kmap_depth);
        return;
    }
    unmap_page(v);
    flags = kmap_saved_flags[slot];
    kmap_depth--;
    irq_restore(flags);
}
