#include "mm/buddy.h"
#include "mm/mm.h"
#include "lib/printk.h"
#include "lib/string.h"
#include <stdint.h>
#include <stddef.h>

/* =========================================================================
 * Simple Bitmap-Based Page Allocator
 * 
 * Instead of complex buddy allocation, uses a simple bitmap where each bit
 * represents one page (0=free, 1=allocated). Simple, fast, and bulletproof.
 * ========================================================================= */


/* Maximum pages we can track (1GB / 4KB = 256K pages = 32KB bitmap) */
#define MAX_PAGES 262144

/* Page allocator state */
typedef struct {
    uintptr_t base_phys;      /* Starting physical address */
    uint32_t total_pages;     /* Total pages available */
    uint32_t free_pages;      /* Currently free pages */
    uint32_t bitmap[MAX_PAGES / 32];  /* Bitmap: 32 pages per uint32_t */
} page_allocator_t;

static page_allocator_t allocator;

/* Per-frame reference count (0 = free or permanently reserved, 1 = owned by
 * one mapping/allocation).  Copy-on-write forks raise the count for pages
 * shared between address spaces; page_free() only returns a frame to the
 * bitmap when the last reference is dropped. */
static uint16_t page_refs[MAX_PAGES];

/* =========================================================================
 * Bitmap Helper Functions
 * ========================================================================= */

/* Convert physical address to virtual address */
static inline void *phys_to_virt(uintptr_t phys)
{
    return PHYS_TO_VIRT(phys);
}

/* Convert virtual address to physical address */
static inline uintptr_t virt_to_phys(void *virt)
{
    return VIRT_TO_PHYS(virt);
}

/* Set a bit in the bitmap (mark page as allocated) */
static inline void bitmap_set(uint32_t page_idx)
{
    uint32_t word_idx = page_idx / 32;
    uint32_t bit_idx = page_idx % 32;
    allocator.bitmap[word_idx] |= (1U << bit_idx);
}

/* Clear a bit in the bitmap (mark page as free) */
static inline void bitmap_clear(uint32_t page_idx)
{
    uint32_t word_idx = page_idx / 32;
    uint32_t bit_idx = page_idx % 32;
    allocator.bitmap[word_idx] &= ~(1U << bit_idx);
}

/* Test if a bit is set in the bitmap */
static inline int bitmap_test(uint32_t page_idx)
{
    uint32_t word_idx = page_idx / 32;
    uint32_t bit_idx = page_idx % 32;
    return (allocator.bitmap[word_idx] & (1U << bit_idx)) != 0;
}

/* Find N consecutive free pages in bitmap, searching only page indices
 * below *limit* (a DMA-zoned allocation passes the 16 MiB boundary). */
static int find_free_pages(uint32_t count, uint32_t limit)
{
    uint32_t consecutive = 0;
    uint32_t start_idx = 0;

    if (limit > allocator.total_pages)
        limit = allocator.total_pages;

    for (uint32_t i = 0; i < limit; i++) {
        if (!bitmap_test(i)) {
            /* Free page */
            if (consecutive == 0) {
                start_idx = i;
            }
            consecutive++;

            if (consecutive == count) {
                return (int)start_idx;
            }
        } else {
            /* Allocated page, reset counter */
            consecutive = 0;
        }
    }

    return -1;  /* Not enough consecutive pages */
}

/* =========================================================================
 * Public API - Initialization
 * ========================================================================= */

void buddy_init(uintptr_t base_phys, uint32_t total_kb)
{
    allocator.base_phys = base_phys;
    memset(page_refs, 0, sizeof(page_refs));
    
    /* Calculate total pages (convert KB to pages) */
    uint32_t total_bytes = total_kb * 1024;
    allocator.total_pages = total_bytes >> PAGE_SHIFT;
    
    /* Cap at maximum trackable pages */
    if (allocator.total_pages > MAX_PAGES) {
        printk("[ALLOCATOR] Requested %u pages, capping to %u\n",
               allocator.total_pages, MAX_PAGES);
        allocator.total_pages = MAX_PAGES;
    }
    
    /* Initialize all pages as free (bitmap = 0) */
    for (uint32_t i = 0; i < (MAX_PAGES / 32); i++) {
        allocator.bitmap[i] = 0;
    }
    
    allocator.free_pages = allocator.total_pages;
    
    printk("[ALLOCATOR] Initialized: %u pages (%u MB) from phys 0x%08lx\n",
           allocator.total_pages, 
           (allocator.total_pages * PAGE_SIZE) / (1024 * 1024),
           base_phys);
}

void buddy_reserve_range(uintptr_t start_phys, uintptr_t end_phys)
{
    uintptr_t a = (start_phys + PAGE_SIZE - 1) & ~(uintptr_t)(PAGE_SIZE - 1);
    uintptr_t managed_end = allocator.base_phys +
                            (uintptr_t)allocator.total_pages * PAGE_SIZE;

    if (a < allocator.base_phys)
        a = allocator.base_phys;
    if (end_phys > managed_end)
        end_phys = managed_end;

    while (a < end_phys) {
        uint32_t idx = (uint32_t)((a - allocator.base_phys) >> PAGE_SHIFT);
        if (!bitmap_test(idx)) {
            bitmap_set(idx);
            allocator.free_pages--;
            page_refs[idx] = 0;     /* reserved: never freed through page_free */
        }
        a += PAGE_SIZE;
    }
}

uint32_t page_ref_count(uintptr_t phys_addr)
{
    if (phys_addr < allocator.base_phys)
        return 0;
    uint32_t idx = (uint32_t)((phys_addr - allocator.base_phys) >> PAGE_SHIFT);
    if (idx >= allocator.total_pages)
        return 0;
    return page_refs[idx];
}

void page_ref_inc(uintptr_t phys_addr)
{
    uint32_t idx;
    if (phys_addr < allocator.base_phys)
        return;
    idx = (uint32_t)((phys_addr - allocator.base_phys) >> PAGE_SHIFT);
    if (idx >= allocator.total_pages)
        return;
    if (page_refs[idx] != 0 && page_refs[idx] != 0xFFFF)
        page_refs[idx]++;
}

/* =========================================================================
 * Public API - Allocation with Flags
 * ========================================================================= */

void *page_alloc_flags(size_t size, uint32_t flags)
{
    if (size == 0) {
        return NULL;
    }
    
    /* Calculate number of pages needed (round up) */
    uint32_t pages_needed = (size + PAGE_SIZE - 1) >> PAGE_SHIFT;
    
    if (pages_needed > allocator.free_pages) {
        return NULL;  /* Not enough free pages */
    }
    
    /* DMA allocations must fit below the 16 MiB ISA DMA limit. */
    uint32_t limit = allocator.total_pages;
    if (flags & MEM_DMA) {
        uintptr_t base = allocator.base_phys;
        uint32_t dma_pages = 0;
        if (base < ISA_DMA_LIMIT)
            dma_pages = (uint32_t)((ISA_DMA_LIMIT - base) >> PAGE_SHIFT);
        if (dma_pages < limit)
            limit = dma_pages;
        if (pages_needed > limit)
            return NULL;
    }

    /* Find consecutive free pages */
    int start_idx = find_free_pages(pages_needed, limit);
    if (start_idx < 0) {
        return NULL;  /* No consecutive block large enough */
    }
    
    /* Mark pages as allocated */
    for (uint32_t i = 0; i < pages_needed; i++) {
        bitmap_set(start_idx + i);
        page_refs[start_idx + i] = 1;
    }
    
    allocator.free_pages -= pages_needed;
    
    /* Calculate physical address */
    uintptr_t phys = allocator.base_phys + (start_idx << PAGE_SHIFT);
    
    /* Return based on flags */
    if (flags & MEM_PHY) {
        /* Return physical address (caller will map it later) */
        return (void*)phys;
    } else {
        /* MEM_MAP: Return virtual address (must be in mapped region) */
        /* Note: All pages in buddy allocator are pre-mapped by mm_init */
        return phys_to_virt(phys);
    }
}

void *page_alloc_dma(size_t size)
{
    return page_alloc_flags(size, MEM_MAP | MEM_DMA);
}

/* =========================================================================
 * Public API - Deallocation
 * ========================================================================= */

void page_free(void *addr)
{
    if (!addr) {
        return;
    }
    
    uintptr_t phys;
    
    /* Handle both virtual addresses (>= KERNEL_VMA) and physical addresses */
    if ((uintptr_t)addr >= KERNEL_VMA) {
        /* Virtual address - convert to physical */
        phys = virt_to_phys(addr);
    } else {
        /* Physical address - use directly */
        phys = (uintptr_t)addr;
    }
    
    /* Validate address is within our range */
    if (phys < allocator.base_phys) {
        printk("[ALLOCATOR] ERROR: Free 0x%08lx below base 0x%08lx\n",
               (unsigned long)phys, (unsigned long)allocator.base_phys);
        return;
    }
    
    uint32_t offset = phys - allocator.base_phys;
    uint32_t page_idx = offset >> PAGE_SHIFT;
    
    if (page_idx >= allocator.total_pages) {
        printk("[ALLOCATOR] ERROR: Free 0x%08lx beyond range (page %u >= %u)\n",
               (unsigned long)phys, page_idx, allocator.total_pages);
        return;
    }
    
    /* Check if page was actually allocated */
    if (!bitmap_test(page_idx)) {
        printk("[ALLOCATOR] WARNING: Double free of page %u (phys 0x%08lx)\n",
               page_idx, (unsigned long)phys);
        return;
    }
    
    /* Reference-counted release: shared (copy-on-write) frames survive
     * until their last user drops them. */
    if (page_refs[page_idx] == 0) {
        printk("[ALLOCATOR] WARNING: Free of reserved page %u (phys 0x%08lx)\n",
               page_idx, (unsigned long)phys);
        return;
    }
    if (page_refs[page_idx] > 1) {
        page_refs[page_idx]--;
        return;
    }
    page_refs[page_idx] = 0;

    /* Free the page - we can only free one page at a time since we don't
     * track allocation sizes. This is fine for our use case. */
    bitmap_clear(page_idx);
    allocator.free_pages++;
}

/* =========================================================================
 * Public API - Statistics
 * ========================================================================= */

uint32_t buddy_total_pages(void)
{
    return allocator.total_pages;
}

uint32_t buddy_free_pages(void)
{
    return allocator.free_pages;
}

uint32_t buddy_used_pages(void)
{
    return allocator.total_pages - allocator.free_pages;
}
