#include "mm/buddy.h"
#include "mm/mm.h"
#include "lib/printk.h"
#include "lib/string.h"
#include "cpu.h"
#include "kernel/spinlock.h"
#include "kernel/lockdep.h"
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

static spinlock_t buddy_lock = SPINLOCK_INITIALIZER("buddy", LOCK_CLASS_BUDDY);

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
static uint8_t *page_owner;      /* packed owner tags (1 byte per page) */
static uint32_t page_meta_bytes;
static uint32_t page_refs_bytes;
static uint32_t free_storage_bytes;
static uint32_t page_owner_bytes;

/* Allocation-site tracking (B2): small fixed table of return-address sites
 * with count and total bytes.  Compiled in always (lightweight). */
#define BUDDY_SITES 8
typedef struct { const void *site; uint32_t allocs; uint64_t bytes; } buddy_site_t;
static buddy_site_t buddy_sites[BUDDY_SITES];
static uint32_t buddy_site_count;

static void buddy_site_record(size_t size)
{
    const void *pc = __builtin_return_address(0);
    for (uint32_t i = 0; i < buddy_site_count; i++) {
        if (buddy_sites[i].site == pc) {
            buddy_sites[i].allocs++;
            buddy_sites[i].bytes += size;
            return;
        }
    }
    if (buddy_site_count < BUDDY_SITES) {
        buddy_sites[buddy_site_count].site = pc;
        buddy_sites[buddy_site_count].allocs = 1;
        buddy_sites[buddy_site_count].bytes = size;
        buddy_site_count++;
    }
}

/* Shrinker list (B3): memory reclaim callbacks. */
#define MAX_SHRINKERS 8
static mm_shrinker_fn mm_shrinkers[MAX_SHRINKERS];
static uint32_t mm_shrinker_count;

void mm_register_shrinker(mm_shrinker_fn fn)
{
    if (fn && mm_shrinker_count < MAX_SHRINKERS)
        mm_shrinkers[mm_shrinker_count++] = fn;
}

uint32_t mm_shrink(uint32_t need_pages)
{
    uint32_t total = 0;
    for (uint32_t i = 0; i < mm_shrinker_count; i++) {
        if (mm_shrinkers[i])
            total += mm_shrinkers[i](need_pages);
    }
    return total;
}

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
    for (uint32_t i = 0; i < (1u << order); i++) {
        page_refs[rel + i] = 1;
        page_owner[rel + i] = PAGE_OWNER_KERNEL;
    }
    account_alloc(rel, order);
    buddy_site_record((size_t)1u << (order + PAGE_SHIFT));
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
    /* Double-free detection: if this block is already recorded free at the
     * owner order, or its order bitmap says free, leave metadata intact. */
    {
        int z = zone_of_rel(rel);
        uint32_t idx = rel >> order;
        if (idx < order_blocks[order] && free_test(order, idx)) {
            printk("[BUDDY] double free detected: rel %u order %d\n", rel, order);
            return;
        }
        (void)z;
    }

    page_meta[rel] = 0;
    for (uint32_t i = 0; i < (1u << order); i++) {
        page_refs[rel + i] = 0;
        page_owner[rel + i] = PAGE_OWNER_NONE;
    }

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

static uint32_t buddy_owner_offset(uint32_t pages, uint32_t bitmap_off,
                                   uint32_t bitmap_bytes)
{
    return (bitmap_off + bitmap_bytes + 7u) & ~7u;
}

uint32_t buddy_metadata_size(uintptr_t base_phys, uint64_t managed_end)
{
    uint32_t pages = buddy_pages_for_range(base_phys, managed_end);
    uint32_t refs_off, refs_bytes, bitmap_off, bitmap_bytes;

    buddy_layout(pages, &refs_off, &refs_bytes, &bitmap_off, &bitmap_bytes);
    return buddy_owner_offset(pages, bitmap_off, bitmap_bytes) + pages;
}

void buddy_init(uintptr_t base_phys, uint64_t managed_end,
                uintptr_t lowmem_end, uintptr_t metadata_phys)
{
    unsigned long flags = spin_lock_irqsave(&buddy_lock);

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
        total = (uint64_t)buddy_owner_offset(buddy_page_count, bitmap_off, bitmap_bytes)
                + buddy_page_count;
        if (!metadata_phys || (metadata_phys & (PAGE_SIZE - 1)) ||
            metadata_phys < base_phys ||
            (uint64_t)metadata_phys + total > (uint64_t)buddy_lowmem_end) {
            printk("[BUDDY] invalid metadata area phys=0x%08lx bytes=%u\n",
                   (unsigned long)metadata_phys, (uint32_t)total);
            buddy_page_count = 0;
            spin_unlock_irqrestore(&buddy_lock, flags);
            return;
        }
        page_meta = (uint8_t *)PHYS_TO_VIRT(metadata_phys);
        page_refs = (uint16_t *)((uint8_t *)page_meta + refs_off);
        free_bit_storage = (uint8_t *)page_meta + bitmap_off;
        page_owner = (uint8_t *)page_meta +
                     buddy_owner_offset(buddy_page_count, bitmap_off, bitmap_bytes);
        page_meta_bytes = buddy_page_count;
        page_refs_bytes = refs_bytes;
        free_storage_bytes = bitmap_bytes;
        page_owner_bytes = buddy_page_count;
        memset(page_meta, 0, page_meta_bytes);
        memset(page_refs, 0, page_refs_bytes);
        memset(free_bit_storage, 0, free_storage_bytes);
        memset(page_owner, PAGE_OWNER_NONE, page_owner_bytes);
    }

    buddy_free_page_count = 0;
    buddy_reserved_page_count = 0;
    buddy_free_dma_count = 0;
    buddy_free_low_count = 0;
    buddy_free_high_count = 0;
    buddy_ready = 0;

    spin_unlock_irqrestore(&buddy_lock, flags);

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

    flags = spin_lock_irqsave(&buddy_lock);
    if (buddy_ready) {
        printk("[BUDDY] reserve after finalize ignored\n");
        spin_unlock_irqrestore(&buddy_lock, flags);
        return;
    }

    start = (start_phys + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    end = end_phys & ~(uint64_t)(PAGE_SIZE - 1);
    for (uint64_t a = start; a < end; a += PAGE_SIZE) {
        uint32_t rel = (uint32_t)((a - buddy_base_phys) >> PAGE_SHIFT);
        if (rel < buddy_page_count)
            page_meta[rel] |= BUDDY_RESERVED;
    }
    spin_unlock_irqrestore(&buddy_lock, flags);
}

void buddy_finalize(void)
{
    uint32_t total_bits = 0;
    uint32_t offset = 0;

    unsigned long flags = spin_lock_irqsave(&buddy_lock);
    if (buddy_ready || !buddy_page_count) {
        spin_unlock_irqrestore(&buddy_lock, flags);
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
        spin_unlock_irqrestore(&buddy_lock, flags);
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
    spin_unlock_irqrestore(&buddy_lock, flags);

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
    unsigned long irq = spin_lock_irqsave(&buddy_lock);
    uint64_t need_pages;
    int order = 0;
    uintptr_t phys;

    if (size == 0 || !buddy_ready) {
        spin_unlock_irqrestore(&buddy_lock, irq);
        return NULL;
    }
    need_pages = ((uint64_t)size + PAGE_SIZE - 1) >> PAGE_SHIFT;
    while ((1u << order) < need_pages)
        order++;
    if (order > MAX_ORDER || need_pages > (1u << MAX_ORDER)) {
        spin_unlock_irqrestore(&buddy_lock, irq);
        return NULL;
    }

    phys = alloc_pages_order(order, (flags & MEM_DMA) != 0);
    if (!phys) {
        spin_unlock_irqrestore(&buddy_lock, irq);
        buddy_compact();
        irq = spin_lock_irqsave(&buddy_lock);
        phys = alloc_pages_order(order, (flags & MEM_DMA) != 0);
    }
    spin_unlock_irqrestore(&buddy_lock, irq);
    if (!phys)
        return NULL;
    if (flags & MEM_PHY)
        return (void *)phys;
    return PHYS_TO_VIRT(phys);
}

uint64_t page_alloc_user_page(void)
{
    unsigned long irq = spin_lock_irqsave(&buddy_lock);
    uint32_t rel;
    uint64_t phys = 0;

    if (!buddy_ready) {
        spin_unlock_irqrestore(&buddy_lock, irq);
        return 0;
    }
    if (alloc_from_zone(0, 2, &rel) < 0 &&
        alloc_from_zone(0, 1, &rel) < 0 &&
        alloc_from_zone(0, 0, &rel) < 0) {
        spin_unlock_irqrestore(&buddy_lock, irq);
        return 0;
    }
    page_meta[rel] = 1;
    page_refs[rel] = 1;
    page_owner[rel] = PAGE_OWNER_USER;
    account_alloc(rel, 0);
    buddy_site_record(PAGE_SIZE);
    phys = (uint64_t)buddy_base_phys + ((uint64_t)rel << PAGE_SHIFT);
    spin_unlock_irqrestore(&buddy_lock, irq);
    return phys;
}

uint64_t page_alloc_user_page_above(uint64_t min_phys)
{
    unsigned long irq = spin_lock_irqsave(&buddy_lock);
    uint32_t start = 0;
    uint32_t idx;
    uint64_t phys;

    if (!buddy_ready) {
        spin_unlock_irqrestore(&buddy_lock, irq);
        return 0;
    }
    if (min_phys > (uint64_t)buddy_base_phys) {
        uint64_t pages = (min_phys - (uint64_t)buddy_base_phys +
                          PAGE_SIZE - 1) >> PAGE_SHIFT;
        if (pages >= buddy_page_count) {
            spin_unlock_irqrestore(&buddy_lock, irq);
            return 0;
        }
        start = (uint32_t)pages;
    }
    if (start < buddy_low_pages_count)
        start = buddy_low_pages_count;
    if (find_and_take(0, start, buddy_page_count, &idx) < 0) {
        spin_unlock_irqrestore(&buddy_lock, irq);
        return 0;
    }

    page_meta[idx] = 1;
    page_refs[idx] = 1;
    page_owner[idx] = PAGE_OWNER_USER;
    account_alloc(idx, 0);
    buddy_site_record(PAGE_SIZE);
    phys = (uint64_t)buddy_base_phys + ((uint64_t)idx << PAGE_SHIFT);
    spin_unlock_irqrestore(&buddy_lock, irq);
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

    irq = spin_lock_irqsave(&buddy_lock);
    if (!buddy_ready || phys_addr < (uint64_t)buddy_base_phys ||
        phys_addr >= buddy_end_phys) {
        spin_unlock_irqrestore(&buddy_lock, irq);
        return;
    }
    rel = (uint32_t)((phys_addr - (uint64_t)buddy_base_phys) >> PAGE_SHIFT);
    if (rel >= buddy_page_count) {
        spin_unlock_irqrestore(&buddy_lock, irq);
        return;
    }

    uint8_t meta = page_meta[rel];
    if (meta & BUDDY_RESERVED) {
        printk("[BUDDY] free of reserved page rel %u\n", rel);
        spin_unlock_irqrestore(&buddy_lock, irq);
        return;
    }
    if ((meta & BUDDY_ORDER_MASK) == 0) {
        printk("[BUDDY] free of non-block-start page rel %u\n", rel);
        spin_unlock_irqrestore(&buddy_lock, irq);
        return;
    }
    {
        int order = (int)(meta & BUDDY_ORDER_MASK) - 1;
        if (order < 0 || order > MAX_ORDER ||
            (rel & ((1u << order) - 1u)) != 0 ||
            order_blocks[order] <= (rel >> order)) {
            printk("[BUDDY] corrupt block metadata at rel %u\n", rel);
            spin_unlock_irqrestore(&buddy_lock, irq);
            return;
        }
        free_block_at(rel, order);
    }
    spin_unlock_irqrestore(&buddy_lock, irq);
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
    irq = spin_lock_irqsave(&buddy_lock);
    if (page_refs[rel] == 0xFFFF) {
        printk("[BUDDY] refcount overflow at rel %u\n", rel);
    } else if (page_refs[rel] == 0) {
        printk("[BUDDY] refcount inc on zero-ref page rel %u\n", rel);
    } else {
        page_refs[rel]++;
    }
    spin_unlock_irqrestore(&buddy_lock, irq);
}

void page_set_owner(uint64_t phys_addr, uint8_t owner)
{
    if (phys_addr < (uint64_t)buddy_base_phys ||
        phys_addr >= buddy_end_phys)
        return;
    uint32_t rel = (uint32_t)((phys_addr - (uint64_t)buddy_base_phys) >> PAGE_SHIFT);
    if (rel < buddy_page_count)
        page_owner[rel] = owner;
}

uint8_t page_get_owner(uint64_t phys_addr)
{
    if (phys_addr < (uint64_t)buddy_base_phys ||
        phys_addr >= buddy_end_phys)
        return PAGE_OWNER_NONE;
    uint32_t rel = (uint32_t)((phys_addr - (uint64_t)buddy_base_phys) >> PAGE_SHIFT);
    if (rel >= buddy_page_count)
        return PAGE_OWNER_NONE;
    return page_owner[rel];
}

uint32_t buddy_zone_free(int zone)
{
    if (zone == 0) return buddy_free_dma_count;
    if (zone == 1) return buddy_free_low_count;
    return buddy_free_high_count;
}

uint32_t buddy_zone_total(int zone)
{
    if (zone == 0) return buddy_dma_pages_count;
    if (zone == 1) return buddy_low_pages_count;
    return buddy_page_count - buddy_low_pages_count;
}

uint32_t buddy_zone_watermark(int zone)
{
    (void)zone;
    return 32;      /* low watermark: 32 pages (128 KiB) per zone */
}

/* gfp-style allocation with zone fallback (B1):
 *   ALLOC_DMA -> DMA zone only
 *   ALLOC_LOW -> lowmem/DMA (never highmem)
 *   ALLOC_HIGH -> highmem first, then lowmem, then DMA
 *   default -> lowmem then DMA
 * ALLOC_ZERO zeroes the block; ALLOC_ATOMIC just skips reclaim (this
 * allocator never sleeps anyway).  Returns physical address (0 fail). */
uint64_t page_alloc_gfp(uint32_t order, uint32_t gfp_flags)
{
    unsigned long irq;
    uint32_t rel;
    uint64_t phys;

    if (!buddy_ready || order > MAX_ORDER)
        return 0;
    irq = spin_lock_irqsave(&buddy_lock);
    if (gfp_flags & ALLOC_DMA) {
        if (alloc_from_zone((int)order, 0, &rel) < 0) {
            spin_unlock_irqrestore(&buddy_lock, irq);
            return 0;
        }
    } else if (gfp_flags & ALLOC_HIGH) {
        if (alloc_from_zone((int)order, 2, &rel) < 0 &&
            alloc_from_zone((int)order, 1, &rel) < 0 &&
            alloc_from_zone((int)order, 0, &rel) < 0) {
            spin_unlock_irqrestore(&buddy_lock, irq);
            return 0;
        }
    } else {
        if (alloc_from_zone((int)order, 1, &rel) < 0 &&
            alloc_from_zone((int)order, 0, &rel) < 0) {
            spin_unlock_irqrestore(&buddy_lock, irq);
            return 0;
        }
    }
    page_meta[rel] = (uint8_t)(order + 1);
    for (uint32_t i = 0; i < (1u << order); i++) {
        page_refs[rel + i] = 1;
        page_owner[rel + i] = (gfp_flags & ALLOC_HIGH) ? PAGE_OWNER_USER
                                                       : PAGE_OWNER_KERNEL;
    }
    account_alloc(rel, order);
    buddy_site_record((size_t)1u << (order + PAGE_SHIFT));
    phys = (uint64_t)buddy_base_phys + ((uint64_t)rel << PAGE_SHIFT);
    spin_unlock_irqrestore(&buddy_lock, irq);
    if (gfp_flags & ALLOC_ZERO) {
        uint8_t *v = (uint8_t *)PHYS_TO_VIRT((uint32_t)phys);
        for (uint32_t i = 0; i < ((1u << order) << PAGE_SHIFT); i++)
            v[i] = 0;
    }
    return phys;
}

void buddy_dump_alloc_sites(void)
{
    for (uint32_t i = 0; i < buddy_site_count; i++)
        printk("[BUDDY] site %p: %u allocs, %u KiB\n",
               buddy_sites[i].site, buddy_sites[i].allocs,
               (uint32_t)(buddy_sites[i].bytes / 1024u));
}

/* Lightweight compaction: attempt to reclaim a page via registered shrinkers
 * and retry; returns pages reclaimed (0 if none). */
uint32_t buddy_compact(void)
{
    uint32_t n = mm_shrink(1);
    if (n == 0) {
        /* try swapping one anonymous page out if swap is active */
        extern int swap_is_active(void);
        extern int swap_reclaim_one_page(void);
        if (swap_is_active() && swap_reclaim_one_page())
            n = 1;
    }
    return n;
}
/* Release a previously reserved physical range back to the allocator
 * (e.g. the initramfs image after it has been unpacked). */
void buddy_reserved_to_free(uint64_t start_phys, uint64_t end_phys)
{
    unsigned long flags;
    uint64_t start, end;

    if (!buddy_ready)
        return;
    if (start_phys < buddy_base_phys) start_phys = buddy_base_phys;
    if (end_phys > buddy_end_phys) end_phys = buddy_end_phys;
    start = (start_phys + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    end = end_phys & ~(uint64_t)(PAGE_SIZE - 1);
    if (end <= start)
        return;
    flags = spin_lock_irqsave(&buddy_lock);
    for (uint64_t a = start; a < end; a += PAGE_SIZE) {
        uint32_t rel = (uint32_t)((a - buddy_base_phys) >> PAGE_SHIFT);
        if (rel >= buddy_page_count)
            continue;
        if (!(page_meta[rel] & BUDDY_RESERVED))
            continue;
        page_meta[rel] &= (uint8_t)~BUDDY_RESERVED;
        page_refs[rel] = 0;
        page_owner[rel] = PAGE_OWNER_NONE;
        account_free(rel, 0);
        add_free_block(0, rel);
    }
    spin_unlock_irqrestore(&buddy_lock, flags);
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
