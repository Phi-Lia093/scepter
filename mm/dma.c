/* ============================================================================
 * ISA DMA bounce-buffer pool
 *
 * A fixed pool of physically contiguous pages below the 16 MiB ISA DMA limit.
 * ISA DMA drivers (floppy, SB16, ...) copy transfers through these bounce
 * buffers because they cannot address ordinary high RAM.  The pool is carved
 * out of the buddy allocator's MEM_DMA zone at boot, so it is available before
 * any ISA DMA driver initialises.
 *
 * Allocations are page-granular (4 KiB units); ISA DMA transfers larger than
 * one page can request a contiguous run.  This is intentionally a small fixed
 * pool, not a general-purpose allocator.
 * ============================================================================ */

#include "mm/dma.h"
#include "mm/layout.h"
#include "mm/buddy.h"
#include "mm/mm.h"
#include "mm/slab.h"
#include "lib/printk.h"
#include "lib/string.h"
#include "cpu.h"
#include "kernel/spinlock.h"
#include "kernel/lockdep.h"
#include <stddef.h>
#include <stdint.h>

#define DMA_BOUNCE_PAGES ((MM_DMA_BOUNCE_BYTES) / PAGE_SIZE)
#define DMA_BOUNCE_SIZE  (DMA_BOUNCE_PAGES * PAGE_SIZE)

static uint8_t *dma_pool;
static uint8_t  dma_slot_used[DMA_BOUNCE_PAGES];
static uint8_t  dma_slot_run[DMA_BOUNCE_PAGES]; /* run length at start slot */
static uint32_t dma_pool_phys;
static spinlock_t dma_lock = SPINLOCK_INITIALIZER("dma", LOCK_CLASS_DMA);

void dma_pool_init(void)
{
    if (dma_pool)
        return;
    dma_pool = (uint8_t *)page_alloc_flags(DMA_BOUNCE_SIZE,
                                           MEM_MAP | MEM_DMA);
    if (!dma_pool) {
        printk("[DMA] no bounce-buffer pool (DMA zone exhausted)\n");
        return;
    }
    memset(dma_pool, 0, DMA_BOUNCE_SIZE);
    memset(dma_slot_used, 0, sizeof(dma_slot_used));
    memset(dma_slot_run, 0, sizeof(dma_slot_run));
    dma_pool_phys = VIRT_TO_PHYS(dma_pool);
    printk("[DMA] bounce pool: %u KiB at phys 0x%08x-0x%08x\n",
           DMA_BOUNCE_SIZE / 1024, dma_pool_phys,
           dma_pool_phys + DMA_BOUNCE_SIZE - 1);
}

void *dma_bounce_alloc(size_t size)
{
    uint32_t need, i, j;

    if (!dma_pool || size == 0)
        return NULL;
    need = (uint32_t)((size + PAGE_SIZE - 1) >> PAGE_SHIFT);
    if (need > DMA_BOUNCE_PAGES)
        return NULL;

    unsigned long flags = spin_lock_irqsave(&dma_lock);
    for (i = 0; i + need <= DMA_BOUNCE_PAGES; i++) {
        for (j = 0; j < need; j++) {
            if (dma_slot_used[i + j])
                break;
        }
        if (j == need) {
            for (j = 0; j < need; j++) {
                dma_slot_used[i + j] = 1;
                dma_slot_run[i + j] = 0;
            }
            dma_slot_run[i] = (uint8_t)need;
            spin_unlock_irqrestore(&dma_lock, flags);
            void *p = dma_pool + i * PAGE_SIZE;
            memset(p, 0, size);
            return p;
        }
    }
    spin_unlock_irqrestore(&dma_lock, flags);
    return NULL;
}

void dma_bounce_free(void *ptr)
{
    uintptr_t off;
    uint32_t start, run = 0;

    if (!dma_pool || !ptr)
        return;
    if ((uint8_t *)ptr < dma_pool ||
        (uint8_t *)ptr >= dma_pool + DMA_BOUNCE_SIZE)
        return;
    off = (uintptr_t)((uint8_t *)ptr - dma_pool);
    if (off & (PAGE_SIZE - 1))
        return;
    start = (uint32_t)(off >> PAGE_SHIFT);

    unsigned long flags = spin_lock_irqsave(&dma_lock);
    if (dma_slot_used[start])
        run = dma_slot_run[start];
    if (run) {
        for (uint32_t i = start; i < start + run && i < DMA_BOUNCE_PAGES; i++) {
            dma_slot_used[i] = 0;
            dma_slot_run[i] = 0;
        }
    }
    spin_unlock_irqrestore(&dma_lock, flags);
}

uint32_t dma_bounce_phys(const void *ptr)
{
    if (!ptr)
        return 0;
    return VIRT_TO_PHYS((uintptr_t)ptr);
}

uint32_t dma_bounce_total_pages(void)
{
    return DMA_BOUNCE_PAGES;
}

uint32_t dma_bounce_free_pages(void)
{
    uint32_t n = 0;
    unsigned long flags = spin_lock_irqsave(&dma_lock);
    for (uint32_t i = 0; i < DMA_BOUNCE_PAGES; i++)
        if (!dma_slot_used[i])
            n++;
    spin_unlock_irqrestore(&dma_lock, flags);
    return n;
}
