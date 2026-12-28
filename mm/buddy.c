#include "mm/buddy.h"
#include "mm/mm.h"
#include "lib/printk.h"
#include "lib/string.h"
#include "cpu.h"
#include <stdint.h>
#include <stddef.h>

/* =========================================================================
 * Real Buddy Allocator
 *
 * Blocks are aligned relative to the managed base (which is page aligned).
 * An order-N block contains 2^N pages and its index is the page index
 * relative to that base divided by 2^N.  Splitting and coalescing use the
 * classic buddy XOR relation.  Free blocks are tracked in one bitmap per
 * order.  Three zones (DMA, lowmem, highmem) are protected from coalescing
 * across their boundaries so a high-order allocation never straddles a zone.
 *
 * page_meta[] encodes the block order at the first page of every allocated
 * block (order + 1) and a reserved bit (0x80) for holes.  Interior pages
 * and free pages have page_meta == 0.
 * ========================================================================= */

#define BUDDY_RESERVED 0x80u
#define BUDDY_ORDER_MASK 0x0Fu

static uintptr_t buddy_base_phys;
static uint64_t  buddy_end_phys;
static uintptr_t buddy_lowmem_end;
static uint32_t  buddy_page_count;
static uint32_t  buddy_dma_pages_count;
static uint32_t  buddy_low_pages_count;
static uint32_t  buddy_free_page_count;
static uint32_t  buddy_reserved_page_count;
static uint32_t  buddy_free_dma_count;
static uint32_t  buddy_free_low_count;
static uint32_t  buddy_free_high_count;
static int       buddy_ready;

/* Allocated at boot from directly-mapped lowmem (see mminit.c). */
static uint8_t *page_meta;
static uint16_t *page_refs;
static uint32_t page_meta_bytes;
static uint32_t page_refs_bytes;
static uint32_t free_storage_bytes;

/* Per-order free bitmaps packed into one array.  For N pages the sum of
 * block counts over all orders is less than 2*N bits. */
static uint8_t *free_bit_storage;
static uint8_t *free_bits[MAX_ORDER + 1];
static uint32_t order_blocks[MAX_ORDER + 1];
static uint32_t order_bit_bytes[MAX_ORDER + 1];

static inline int free_test(int order, uint32_t idx)
{
    return (free_bits[order][idx >> 3] & (uint8_t)(1u << (idx & 7))) != 0;
}

static inline void free_set(int order, uint32_t idx)
{
    free_bits[order][idx >> 3] |= (uint8_t)(1u << (idx & 7));
}

static inline void free_clear(int order, uint32_t idx)
{
    free_bits[order][idx >> 3] &= (uint8_t)~(1u << (idx & 7));
}

/* Zone 0 = ISA DMA, zone 1 = lowmem above DMA, zone 2 = highmem. */
static inline int zone_of_rel(uint32_t rel)
{
    if (rel < buddy_dma_pages_count)
        return 0;
    if (rel < buddy_low_pages_count)
        return 1;
    return 2;
}

static void zone_bounds(int zone, uint32_t *start, uint32_t *end)
{
    if (zone == 0) {
        *start = 0;
        *end = buddy_dma_pages_count;
    } else if (zone == 1) {
        *start = buddy_dma_pages_count;
        *end = buddy_low_pages_count;
    } else {
        *start = buddy_low_pages_count;
        *end = buddy_page_count;
    }
    if (*end > buddy_page_count)
        *end = buddy_page_count;
    if (*start > *end)
        *start = *end;
}

static void account_alloc(uint32_t rel, int order)
{
    uint32_t pages = 1u << order;
    int zone = zone_of_rel(rel);

    if (buddy_free_page_count >= pages)
        buddy_free_page_count -= pages;
    if (zone == 0) {
        if (buddy_free_dma_count >= pages)
            buddy_free_dma_count -= pages;
    } else if (zone == 1) {
        if (buddy_free_low_count >= pages)
            buddy_free_low_count -= pages;
    } else {
        if (buddy_free_high_count >= pages)
            buddy_free_high_count -= pages;
    }
}

static void account_free(uint32_t rel, int order)
{
    uint32_t pages = 1u << order;
    int zone = zone_of_rel(rel);

    buddy_free_page_count += pages;
    if (zone == 0)
        buddy_free_dma_count += pages;
    else if (zone == 1)
        buddy_free_low_count += pages;
    else
        buddy_free_high_count += pages;
}

/* Remove one order-`order` free block and split it down to `need`.
 * The lower child is returned; upper children are inserted into the free
 * bitmaps. */
static uint32_t take_and_split(int order, uint32_t idx, int need)
{
    uint32_t cur = idx;

    free_clear(order, idx);
    for (int k = order - 1; k >= need; k--) {
        uint32_t right = (cur << 1) | 1u;
        if (right < order_blocks[k])
            free_set(k, right);
        cur <<= 1;
    }
    return cur;
}

/* Search orders need..MAX_ORDER for a free block wholly inside
 * [start_rel, end_rel). */
static int find_and_take(int need, uint32_t start_rel, uint32_t end_rel,
                         uint32_t *idx_out)
{
    if (end_rel > buddy_page_count)
        end_rel = buddy_page_count;
    if (start_rel >= end_rel)
        return -1;

    for (int o = need; o <= MAX_ORDER; o++) {
        uint32_t size = 1u << o;
        uint32_t first, last;

        if (end_rel - start_rel < size)
            continue;
        first = (start_rel + size - 1u) >> o;
        last = end_rel >> o;
        if (last > order_blocks[o])
            last = order_blocks[o];
        for (uint32_t i = first; i < last; i++) {
            if (!free_test(o, i))
                continue;
            *idx_out = take_and_split(o, i, need);
            return 0;
        }
    }
    return -1;
}

/* Allocate a block of exactly `order` pages from one zone. */
static int alloc_from_zone(int order, int zone, uint32_t *rel_out)
{
    uint32_t start, end, idx;

    zone_bounds(zone, &start, &end);
    if (find_and_take(order, start, end, &idx) < 0)
        return -1;
    *rel_out = idx << order;
    return 0;
}

static uintptr_t alloc_pages_order(int order, int dma_only)
{
    uint32_t rel;

    if (!buddy_ready)
        return 0;
    if (dma_only) {
        if (alloc_from_zone(order, 0, &rel) < 0)
            return 0;
    } else {
        if (alloc_from_zone(order, 1, &rel) < 0 &&
            alloc_from_zone(order, 0, &rel) < 0)
            return 0;
    }

    page_meta[rel] = (uint8_t)(order + 1);
    for (uint32_t i = 0; i < (1u << order); i++)
        page_refs[rel + i] = 1;
    account_alloc(rel, order);
    return buddy_base_phys + ((uintptr_t)rel << PAGE_SHIFT);
}

/* Insert a block into its order free list and coalesce as far as possible. */
static void add_free_block(int order, uint32_t idx)
{
    if (order > MAX_ORDER || idx >= order_blocks[order])
        return;

    free_set(order, idx);
    while (order < MAX_ORDER) {
        uint32_t buddy = idx ^ 1u;
        uint32_t rel = idx << order;
        uint32_t buddy_rel = buddy << order;

        if (buddy >= order_blocks[order] || !free_test(order, buddy))
            break;
        if (zone_of_rel(rel) != zone_of_rel(buddy_rel))
            break;

        free_clear(order, idx);
        free_clear(order, buddy);
        idx >>= 1;
        order++;
        free_set(order, idx);
    }
}

static void free_block_at(uint32_t rel, int order)
{
    uint8_t meta = page_meta[rel];

    if (order == 0 && (meta & BUDDY_ORDER_MASK) == 0) {
        printk("[BUDDY] free of non-block-start page rel %u\n", rel);
        return;
    }
    if (order == 0 && page_refs[rel] > 1) {
        page_refs[rel]--;
        return;
    }
    if (order == 0 && page_refs[rel] == 0) {
        printk("[BUDDY] free of page with zero refcount rel %u\n", rel);
        return;
    }

    page_meta[rel] = 0;
    for (uint32_t i = 0; i < (1u << order); i++)
        page_refs[rel + i] = 0;

    account_free(rel, order);
    add_free_block(order, rel >> order);
}

/* =========================================================================
 * Initialization / reservations
 * ========================================================================= */

static uint32_t buddy_pages_for_range(uintptr_t base, uint64_t end)
{
    if (base & (PAGE_SIZE - 1))
        base = (base + PAGE_SIZE - 1) & ~(uintptr_t)(PAGE_SIZE - 1);
    if (end & (PAGE_SIZE - 1))
        end &= ~(uint64_t)(PAGE_SIZE - 1);
    if (end <= base)
        return 0;
    uint64_t pages = (end - base) >> PAGE_SHIFT;
    if (pages > BUDDY_MAX_PAGES)
        pages = BUDDY_MAX_PAGES;
    return (uint32_t)pages;
}

static uint32_t buddy_bitmap_bytes(uint32_t pages)
{
    uint64_t bits = 0;
    for (int o = 0; o <= MAX_ORDER; o++)
        bits += pages >> o;
    return (uint32_t)((bits + 7) >> 3);
}

static void buddy_layout(uint32_t pages, uint32_t *refs_off,
                         uint32_t *refs_bytes, uint32_t *bitmap_off,
                         uint32_t *bitmap_bytes)
{
    *refs_off = (pages + 3u) & ~3u;
    *refs_bytes = pages * (uint32_t)sizeof(uint16_t);
    *bitmap_off = (*refs_off + *refs_bytes + 7u) & ~7u;
    *bitmap_bytes = buddy_bitmap_bytes(pages);
}

uint32_t buddy_metadata_size(uintptr_t base_phys, uint64_t managed_end)
{
    uint32_t pages = buddy_pages_for_range(base_phys, managed_end);
    uint32_t refs_off, refs_bytes, bitmap_off, bitmap_bytes;

    buddy_layout(pages, &refs_off, &refs_bytes, &bitmap_off, &bitmap_bytes);
    return bitmap_off + bitmap_bytes;
}

void buddy_init(uintptr_t base_phys, uint64_t managed_end,
                uintptr_t lowmem_end, uintptr_t metadata_phys)
{
    unsigned long flags = irq_save();

    if (base_phys & (PAGE_SIZE - 1))
        base_phys = (base_phys + PAGE_SIZE - 1) & ~(uintptr_t)(PAGE_SIZE - 1);
    if (managed_end & (PAGE_SIZE - 1))
        managed_end &= ~(uint64_t)(PAGE_SIZE - 1);

    buddy_base_phys = base_phys;
    buddy_end_phys = managed_end;
    if (managed_end <= base_phys) {
        buddy_page_count = 0;
        buddy_end_phys = base_phys;
    } else {
        uint64_t pages = (managed_end - base_phys) >> PAGE_SHIFT;
        if (pages > BUDDY_MAX_PAGES) {
            pages = BUDDY_MAX_PAGES;
            buddy_end_phys = (uint64_t)base_phys +
                             ((uint64_t)pages << PAGE_SHIFT);
            printk("[BUDDY] range capped at %u pages (%u MiB span)\n",
                   BUDDY_MAX_PAGES,
                   (uint32_t)((buddy_end_phys - base_phys) >> 20));
        }
        buddy_page_count = (uint32_t)pages;
    }

    if (lowmem_end < base_phys)
        lowmem_end = base_phys;
    if ((uint64_t)lowmem_end > buddy_end_phys)
        lowmem_end = (uintptr_t)buddy_end_phys;
    buddy_lowmem_end = lowmem_end;

    buddy_dma_pages_count = 0;
    buddy_low_pages_count = 0;
    if (lowmem_end > base_phys) {
        uint64_t low_pages = ((uint64_t)lowmem_end - base_phys) >> PAGE_SHIFT;
        uint64_t dma_end = ISA_DMA_LIMIT;

        buddy_low_pages_count = (uint32_t)low_pages;
        /* ISA DMA reaches only physical addresses below 16 MiB.  When the
         * kernel starts above 16 MiB there is no DMA zone at all. */
        if (dma_end > lowmem_end)
            dma_end = lowmem_end;
        if (dma_end < base_phys)
            dma_end = base_phys;
        if (dma_end > base_phys)
            buddy_dma_pages_count = (uint32_t)
                ((dma_end - base_phys) >> PAGE_SHIFT);
    }
    if (buddy_low_pages_count > buddy_page_count)
        buddy_low_pages_count = buddy_page_count;
    if (buddy_dma_pages_count > buddy_low_pages_count)
        buddy_dma_pages_count = buddy_low_pages_count;

    {
        uint32_t refs_off, refs_bytes, bitmap_off, bitmap_bytes;
        uint64_t total;

        buddy_layout(buddy_page_count, &refs_off, &refs_bytes,
                     &bitmap_off, &bitmap_bytes);
        total = (uint64_t)bitmap_off + bitmap_bytes;
        if (!metadata_phys || (metadata_phys & (PAGE_SIZE - 1)) ||
            metadata_phys < base_phys ||
            (uint64_t)metadata_phys + total > (uint64_t)buddy_lowmem_end) {
            printk("[BUDDY] invalid metadata area phys=0x%08lx bytes=%u\n",
                   (unsigned long)metadata_phys, (uint32_t)total);
            buddy_page_count = 0;
            irq_restore(flags);
            return;
        }
        page_meta = (uint8_t *)PHYS_TO_VIRT(metadata_phys);
        page_refs = (uint16_t *)((uint8_t *)page_meta + refs_off);
        free_bit_storage = (uint8_t *)page_meta + bitmap_off;
        page_meta_bytes = buddy_page_count;
        page_refs_bytes = refs_bytes;
        free_storage_bytes = bitmap_bytes;
        memset(page_meta, 0, page_meta_bytes);
        memset(page_refs, 0, page_refs_bytes);
        memset(free_bit_storage, 0, free_storage_bytes);
    }

    buddy_free_page_count = 0;
    buddy_reserved_page_count = 0;
    buddy_free_dma_count = 0;
    buddy_free_low_count = 0;
    buddy_free_high_count = 0;
    buddy_ready = 0;

    irq_restore(flags);

    printk("[BUDDY] init base=0x%08lx endpoint=0x%08x%08x lowmem_end=0x%08lx pages=%u\n",
           (unsigned long)base_phys,
           (uint32_t)(buddy_end_phys >> 32),
           (uint32_t)(buddy_end_phys & 0xFFFFFFFFu),
           (unsigned long)lowmem_end, buddy_page_count);
}

void buddy_reserve_range(uint64_t start_phys, uint64_t end_phys)
{
    unsigned long flags;
    uint64_t start, end;

    if (!buddy_page_count)
        return;
    if (start_phys < buddy_base_phys)
        start_phys = buddy_base_phys;
    if (end_phys > buddy_end_phys)
        end_phys = buddy_end_phys;
    if (end_phys <= start_phys)
        return;

    flags = irq_save();
    if (buddy_ready) {
        printk("[BUDDY] reserve after finalize ignored\n");
        irq_restore(flags);
        return;
    }

    start = (start_phys + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    end = end_phys & ~(uint64_t)(PAGE_SIZE - 1);
    for (uint64_t a = start; a < end; a += PAGE_SIZE) {
        uint32_t rel = (uint32_t)((a - buddy_base_phys) >> PAGE_SHIFT);
        if (rel < buddy_page_count)
            page_meta[rel] |= BUDDY_RESERVED;
    }
    irq_restore(flags);
}

void buddy_finalize(void)
{
    uint32_t total_bits = 0;
    uint32_t offset = 0;

    unsigned long flags = irq_save();
    if (buddy_ready || !buddy_page_count) {
        irq_restore(flags);
        return;
    }

    memset(free_bit_storage, 0, free_storage_bytes);
    for (int o = 0; o <= MAX_ORDER; o++) {
        order_blocks[o] = buddy_page_count >> o;
        order_bit_bytes[o] = (order_blocks[o] + 7u) >> 3;
        total_bits += order_blocks[o];
    }
    if ((uint64_t)total_bits > (uint64_t)free_storage_bytes * 8u) {
        printk("[BUDDY] fatal: bitmap metadata too small (%u bits)\n",
               total_bits);
        irq_restore(flags);
        return;
    }
    for (int o = 0; o <= MAX_ORDER; o++) {
        free_bits[o] = free_bit_storage + offset;
        offset += order_bit_bytes[o];
    }

    buddy_free_page_count = 0;
    buddy_free_dma_count = 0;
    buddy_free_low_count = 0;
    buddy_free_high_count = 0;
    for (uint32_t rel = 0; rel < buddy_page_count; rel++) {
        int zone;
        if (page_meta[rel] & BUDDY_RESERVED)
            continue;
        free_set(0, rel);
        buddy_free_page_count++;
        zone = zone_of_rel(rel);
        if (zone == 0)
            buddy_free_dma_count++;
        else if (zone == 1)
            buddy_free_low_count++;
        else
            buddy_free_high_count++;
    }
    buddy_reserved_page_count = buddy_page_count - buddy_free_page_count;

    for (int o = 0; o < MAX_ORDER; o++) {
        uint32_t pairs = order_blocks[o] >> 1;
        for (uint32_t j = 0; j < pairs; j++) {
            uint32_t i = j << 1;
            if (!free_test(o, i) || !free_test(o, i + 1))
                continue;
            if (zone_of_rel(i << o) != zone_of_rel((i + 1) << o))
                continue;
            free_clear(o, i);
            free_clear(o, i + 1);
            free_set(o + 1, j);
        }
    }

    buddy_ready = 1;
    irq_restore(flags);

    printk("[BUDDY] ready: %u pages, %u free "
           "(dma %u/%u, low %u/%u, high %u/%u)\n",
           buddy_page_count, buddy_free_page_count,
           buddy_free_dma_count, buddy_dma_pages_count,
           buddy_free_low_count, buddy_low_pages_count, buddy_free_high_count,
           buddy_page_count - buddy_low_pages_count);
}

/* =========================================================================
 * Allocation
 * ========================================================================= */

void *page_alloc_flags(size_t size, uint32_t flags)
{
    unsigned long irq = irq_save();
    uint64_t need_pages;
    int order = 0;
    uintptr_t phys;

    if (size == 0 || !buddy_ready) {
        irq_restore(irq);
        return NULL;
    }
    need_pages = ((uint64_t)size + PAGE_SIZE - 1) >> PAGE_SHIFT;
    while ((1u << order) < need_pages)
        order++;
    if (order > MAX_ORDER || need_pages > (1u << MAX_ORDER)) {
        irq_restore(irq);
        return NULL;
    }

    phys = alloc_pages_order(order, (flags & MEM_DMA) != 0);
    irq_restore(irq);
    if (!phys)
        return NULL;
    if (flags & MEM_PHY)
        return (void *)phys;
    return PHYS_TO_VIRT(phys);
}

uint64_t page_alloc_user_page(void)
{
    unsigned long irq = irq_save();
    uint32_t rel;
    uint64_t phys = 0;

    if (!buddy_ready) {
        irq_restore(irq);
        return 0;
    }
    if (alloc_from_zone(0, 2, &rel) < 0 &&
        alloc_from_zone(0, 1, &rel) < 0 &&
        alloc_from_zone(0, 0, &rel) < 0) {
        irq_restore(irq);
        return 0;
    }
    page_meta[rel] = 1;
    page_refs[rel] = 1;
    account_alloc(rel, 0);
    phys = (uint64_t)buddy_base_phys + ((uint64_t)rel << PAGE_SHIFT);
    irq_restore(irq);
    return phys;
}

uint64_t page_alloc_user_page_above(uint64_t min_phys)
{
    unsigned long irq = irq_save();
    uint32_t start = 0;
    uint32_t idx;
    uint64_t phys;

    if (!buddy_ready) {
        irq_restore(irq);
        return 0;
    }
    if (min_phys > (uint64_t)buddy_base_phys) {
        uint64_t pages = (min_phys - (uint64_t)buddy_base_phys +
                          PAGE_SIZE - 1) >> PAGE_SHIFT;
        if (pages >= buddy_page_count) {
            irq_restore(irq);
            return 0;
        }
        start = (uint32_t)pages;
    }
    if (start < buddy_low_pages_count)
        start = buddy_low_pages_count;
    if (find_and_take(0, start, buddy_page_count, &idx) < 0) {
        irq_restore(irq);
        return 0;
    }

    page_meta[idx] = 1;
    page_refs[idx] = 1;
    account_alloc(idx, 0);
    phys = (uint64_t)buddy_base_phys + ((uint64_t)idx << PAGE_SHIFT);
    irq_restore(irq);
    return phys;
}

void *page_alloc_dma(size_t size)
{
    return page_alloc_flags(size, MEM_MAP | MEM_DMA);
}

/* =========================================================================
 * Deallocation
 * ========================================================================= */

void page_free_phys(uint64_t phys_addr)
{
    unsigned long irq;
    uint32_t rel;

    if (phys_addr & (PAGE_SIZE - 1))
        return;

    irq = irq_save();
    if (!buddy_ready || phys_addr < (uint64_t)buddy_base_phys ||
        phys_addr >= buddy_end_phys) {
        irq_restore(irq);
        return;
    }
    rel = (uint32_t)((phys_addr - (uint64_t)buddy_base_phys) >> PAGE_SHIFT);
    if (rel >= buddy_page_count) {
        irq_restore(irq);
        return;
    }

    uint8_t meta = page_meta[rel];
    if (meta & BUDDY_RESERVED) {
        printk("[BUDDY] free of reserved page rel %u\n", rel);
        irq_restore(irq);
        return;
    }
    if ((meta & BUDDY_ORDER_MASK) == 0) {
        printk("[BUDDY] free of non-block-start page rel %u\n", rel);
        irq_restore(irq);
        return;
    }
    {
        int order = (int)(meta & BUDDY_ORDER_MASK) - 1;
        if (order < 0 || order > MAX_ORDER ||
            (rel & ((1u << order) - 1u)) != 0 ||
            order_blocks[order] <= (rel >> order)) {
            printk("[BUDDY] corrupt block metadata at rel %u\n", rel);
            irq_restore(irq);
            return;
        }
        free_block_at(rel, order);
    }
    irq_restore(irq);
}

void page_free(void *addr)
{
    uintptr_t a = (uintptr_t)addr;
    uintptr_t direct_end = (uintptr_t)KERNEL_VMA +
                           (uintptr_t)mem_direct_map_size;

    if (!addr)
        return;
    if (a >= (uintptr_t)KERNEL_VMA && a < direct_end) {
        page_free_phys(a - (uintptr_t)KERNEL_VMA);
        return;
    }
    if (a < (uintptr_t)KERNEL_VMA) {
        page_free_phys(a);
        return;
    }
    printk("[BUDDY] page_free of highmem/unknown address 0x%08lx; "
           "use page_free_phys\n", (unsigned long)a);
}

void page_ref_dec_or_free(uint64_t phys_addr)
{
    page_free_phys(phys_addr);
}

/* =========================================================================
 * Reference counts and predicates
 * ========================================================================= */

uint32_t page_ref_count(uint64_t phys_addr)
{
    uint32_t rel;

    if (phys_addr < (uint64_t)buddy_base_phys ||
        phys_addr >= buddy_end_phys)
        return 0;
    rel = (uint32_t)((phys_addr - (uint64_t)buddy_base_phys) >> PAGE_SHIFT);
    if (rel >= buddy_page_count)
        return 0;
    return page_refs[rel];
}

void page_ref_inc(uint64_t phys_addr)
{
    unsigned long irq;
    uint32_t rel;

    if (phys_addr < (uint64_t)buddy_base_phys ||
        phys_addr >= buddy_end_phys)
        return;
    rel = (uint32_t)((phys_addr - (uint64_t)buddy_base_phys) >> PAGE_SHIFT);
    if (rel >= buddy_page_count)
        return;
    irq = irq_save();
    if (page_refs[rel] != 0 && page_refs[rel] != 0xFFFF)
        page_refs[rel]++;
    irq_restore(irq);
}

int page_is_managed(uint64_t phys_addr)
{
    return phys_addr >= (uint64_t)buddy_base_phys &&
           phys_addr < buddy_end_phys;
}

int page_is_highmem(uint64_t phys_addr)
{
    return page_is_managed(phys_addr) &&
           phys_addr >= (uint64_t)buddy_lowmem_end;
}

uint32_t page_order_of(uint64_t phys_addr)
{
    uint32_t rel;
    uint8_t meta;

    if (!page_is_managed(phys_addr))
        return 0xFFFFFFFFu;
    rel = (uint32_t)((phys_addr - (uint64_t)buddy_base_phys) >> PAGE_SHIFT);
    if (rel >= buddy_page_count)
        return 0xFFFFFFFFu;
    meta = page_meta[rel];
    if ((meta & BUDDY_ORDER_MASK) == 0)
        return 0xFFFFFFFFu;
    return (uint32_t)(meta & BUDDY_ORDER_MASK) - 1;
}

/* =========================================================================
 * Statistics
 * ========================================================================= */

uint32_t buddy_total_pages(void)
{
    return buddy_page_count - buddy_reserved_page_count;
}

uint32_t buddy_free_pages(void)
{
    return buddy_free_page_count;
}

uint32_t buddy_used_pages(void)
{
    return buddy_total_pages() - buddy_free_page_count;
}

uint32_t buddy_dma_pages(void)
{
    return buddy_dma_pages_count;
}

uint32_t buddy_lowmem_pages(void)
{
    return buddy_low_pages_count;
}

uint32_t buddy_highmem_pages(void)
{
    return buddy_page_count - buddy_low_pages_count;
}

uint32_t buddy_free_dma_pages(void)
{
    return buddy_free_dma_count;
}

uint32_t buddy_free_lowmem_pages(void)
{
    return buddy_free_low_count;
}

uint32_t buddy_free_highmem_pages(void)
{
    return buddy_free_high_count;
}
