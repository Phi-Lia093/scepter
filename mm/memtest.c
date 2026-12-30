/* ============================================================================
 * Buddy / highmem allocator self-test
 *
 * Enabled only when the boot command line contains "mmtest".  It deliberately
 * exercises splitting, coalescing, every supported order, DMA restrictions,
 * highmem kmap mappings, copy-on-write reference counts and a randomized
 * mixed workload.  The test returns the allocator to its starting free-page
 * counts before reporting success.
 * ============================================================================ */

#include "mm/buddy.h"
#include "mm/highmem.h"
#include "mm/mm.h"
#include "paging.h"
#include "lib/printk.h"
#include <stdint.h>
#include <stddef.h>

#define TEST_ACTIVE 128
#define TEST_ITERATIONS 8000

typedef struct {
    uint64_t start;
    uint32_t pages;
    int order;
    int used;
} test_alloc_t;

static uint32_t rng_state = 0x13579BDFu;

static uint32_t rng_next(void)
{
    uint32_t x = rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    rng_state = x;
    return x;
}

static int ranges_overlap(uint64_t a_start, uint32_t a_pages,
                          uint64_t b_start, uint32_t b_pages)
{
    uint64_t a_end = (uint64_t)a_start + ((uint64_t)a_pages << PAGE_SHIFT);
    uint64_t b_end = (uint64_t)b_start + ((uint64_t)b_pages << PAGE_SHIFT);
    return (uint64_t)a_start < b_end && (uint64_t)b_start < a_end;
}

static int check_alloc(uint64_t phys, int order)
{
    if (!phys)
        return 0;
    if (phys & (PAGE_SIZE - 1))
        return 0;
    if (!page_is_managed(phys))
        return 0;
    if ((int)page_order_of(phys) != order)
        return 0;
    if (page_ref_count(phys) != 1)
        return 0;
    return 1;
}

static int test_single_orders(uint32_t baseline)
{
    for (int order = 0; order <= MAX_ORDER; order++) {
        size_t size = (size_t)PAGE_SIZE << order;
        uint64_t phys = (uint64_t)page_alloc_flags(size, MEM_PHY);
        if (!check_alloc(phys, order)) {
            printk("[MMTEST] order %d allocation/check failed\n", order);
            if (phys)
                page_free_phys(phys);
            return 0;
        }
        page_free_phys(phys);
        if (buddy_free_pages() != baseline) {
            printk("[MMTEST] order %d free did not restore free count\n", order);
            return 0;
        }
    }
    return 1;
}

static int test_refcount(uint32_t baseline)
{
    uint64_t phys = (uint64_t)page_alloc_flags(PAGE_SIZE, MEM_PHY);
    if (!phys)
        return 0;

    page_ref_inc(phys);
    if (page_ref_count(phys) != 2) {
        printk("[MMTEST] refcount increment failed\n");
        page_free_phys(phys);
        return 0;
    }
    page_free_phys(phys);       /* drops 2 -> 1, frame stays allocated */
    if (page_ref_count(phys) != 1 || page_order_of(phys) != 0) {
        printk("[MMTEST] refcount decrement removed live frame\n");
        return 0;
    }
    page_free_phys(phys);       /* drops 1 -> 0 */
    if (buddy_free_pages() != baseline) {
        printk("[MMTEST] refcount test did not restore free count\n");
        return 0;
    }
    return 1;
}

static int test_dma(uint32_t baseline)
{
    void *dma;

    if (buddy_dma_pages() == 0)
        return 1;
    dma = page_alloc_dma(PAGE_SIZE);
    if (!dma) {
        printk("[MMTEST] DMA allocation failed\n");
        return 0;
    }
    if (VIRT_TO_PHYS((uintptr_t)dma) >= ISA_DMA_LIMIT) {
        printk("[MMTEST] DMA allocation above 16 MiB\n");
        page_free(dma);
        return 0;
    }
    page_free(dma);
    if (buddy_free_pages() != baseline) {
        printk("[MMTEST] DMA test did not restore free count\n");
        return 0;
    }
    return 1;
}

static uint32_t pattern_for(uint32_t i)
{
    return 0xA5A50000u ^ (i * 0x01010101u);
}

static int test_highmem(uint32_t total_baseline)
{
    uint32_t high_before = buddy_free_highmem_pages();
    uint64_t pages[32];
    uint32_t n;
    void *maps[8];

    if (high_before == 0)
        return 1;
    n = high_before > 32 ? 32 : high_before;

    for (uint32_t i = 0; i < n; i++) {
        pages[i] = page_alloc_user_page();
        if (!pages[i] || !page_is_highmem(pages[i]) ||
            !check_alloc(pages[i], 0)) {
            printk("[MMTEST] highmem allocation %u failed "
                   "(phys=0x%08x%08x)\n", i,
                   (uint32_t)(pages[i] >> 32), (uint32_t)pages[i]);
            return 0;
        }
    }

    for (uint32_t i = 0; i < n; i++) {
        void *m = kmap_page(pages[i]);
        if (!m) {
            printk("[MMTEST] kmap fill %u failed\n", i);
            return 0;
        }
        ((uint32_t *)m)[0] = pattern_for(i);
        ((uint32_t *)m)[(PAGE_SIZE / sizeof(uint32_t)) - 1] = ~pattern_for(i);
        kunmap_page(m);
    }

    /* Map several highmem pages at once to exercise nested kmap slots. */
    uint32_t k = n < 8 ? n : 8;
    for (uint32_t i = 0; i < k; i++) {
        maps[i] = kmap_page(pages[i]);
        if (!maps[i]) {
            printk("[MMTEST] nested kmap %u failed\n", i);
            return 0;
        }
    }
    for (uint32_t i = 0; i < k; i++) {
        uint32_t *m = (uint32_t *)maps[i];
        if (m[0] != pattern_for(i) ||
            m[(PAGE_SIZE / sizeof(uint32_t)) - 1] != ~pattern_for(i)) {
            printk("[MMTEST] nested kmap pattern %u mismatch\n", i);
            return 0;
        }
    }
    for (int i = (int)k - 1; i >= 0; i--)
        kunmap_page(maps[i]);

    for (uint32_t i = 0; i < n; i++) {
        uint32_t *m = (uint32_t *)kmap_page(pages[i]);
        if (!m) {
            printk("[MMTEST] kmap verify %u failed\n", i);
            return 0;
        }
        if (m[0] != pattern_for(i) ||
            m[(PAGE_SIZE / sizeof(uint32_t)) - 1] != ~pattern_for(i)) {
            printk("[MMTEST] highmem pattern %u mismatch\n", i);
            kunmap_page(m);
            return 0;
        }
        kunmap_page(m);
    }

    for (uint32_t i = 0; i < n; i++)
        page_free_phys(pages[i]);

    if (buddy_free_highmem_pages() != high_before ||
        buddy_free_pages() != total_baseline) {
        printk("[MMTEST] highmem test did not restore free counts\n");
        return 0;
    }
    return 1;
}

static int test_highmem_above_4g(uint32_t total_baseline)
{
    uint64_t pages[8];
    uint32_t high_before;
    uint32_t n = 8;

    if (!paging_use_pae || mem_managed_end <= 0x100000000ULL)
        return 1;
    high_before = buddy_free_highmem_pages();

    for (uint32_t i = 0; i < n; i++) {
        pages[i] = page_alloc_user_page_above(0x100000000ULL);
        if (!pages[i] || pages[i] < 0x100000000ULL ||
            !page_is_highmem(pages[i]) || !check_alloc(pages[i], 0)) {
            printk("[MMTEST] above-4G allocation %u failed "
                   "(phys=0x%08x%08x)\n", i,
                   (uint32_t)(pages[i] >> 32), (uint32_t)pages[i]);
            return 0;
        }
    }
    for (uint32_t i = 0; i < n; i++) {
        uint32_t *m = (uint32_t *)kmap_page(pages[i]);
        if (!m) {
            printk("[MMTEST] above-4G kmap %u failed\n", i);
            return 0;
        }
        m[0] = pattern_for(i + 0x40);
        m[(PAGE_SIZE / sizeof(uint32_t)) - 1] = ~pattern_for(i + 0x40);
        kunmap_page(m);
    }
    for (uint32_t i = 0; i < n; i++) {
        uint32_t *m = (uint32_t *)kmap_page(pages[i]);
        if (!m) {
            printk("[MMTEST] above-4G verify kmap %u failed\n", i);
            return 0;
        }
        if (m[0] != pattern_for(i + 0x40) ||
            m[(PAGE_SIZE / sizeof(uint32_t)) - 1] !=
                ~pattern_for(i + 0x40)) {
            printk("[MMTEST] above-4G pattern %u mismatch\n", i);
            kunmap_page(m);
            return 0;
        }
        kunmap_page(m);
    }
    for (uint32_t i = 0; i < n; i++)
        page_free_phys(pages[i]);

    if (buddy_free_highmem_pages() != high_before ||
        buddy_free_pages() != total_baseline) {
        printk("[MMTEST] above-4G test did not restore free counts\n");
        return 0;
    }
    return 1;
}

static int test_random(uint32_t baseline)
{
    test_alloc_t active[TEST_ACTIVE] = { {0} };
    uint32_t allocs = 0, frees = 0;

    for (int iter = 0; iter < TEST_ITERATIONS; iter++) {
        uint32_t r = rng_next();
        int active_count = 0;

        for (int i = 0; i < TEST_ACTIVE; i++)
            active_count += active[i].used;

        if ((r % 100u) < 55u && active_count < TEST_ACTIVE) {
            int order;
            uint32_t pick = r >> 8;
            uint32_t pages;
            uint64_t phys;
            int slot = -1;

            if ((r & 7u) < 4u)
                order = 0;
            else if ((r & 7u) < 6u)
                order = 1;
            else if ((r & 7u) == 6u)
                order = 2;
            else
                order = (int)(pick % (MAX_ORDER + 1));

            for (int i = 0; i < TEST_ACTIVE; i++) {
                if (!active[i].used) {
                    slot = i;
                    break;
                }
            }
            if (slot < 0)
                continue;
            pages = 1u << order;
            phys = (uint64_t)page_alloc_flags((size_t)pages << PAGE_SHIFT,
                                                MEM_PHY);
            if (!phys)
                continue;

            for (int i = 0; i < TEST_ACTIVE; i++) {
                if (active[i].used &&
                    ranges_overlap(phys, pages, active[i].start,
                                   active[i].pages)) {
                    printk("[MMTEST] overlap at iter %d order %d\n",
                           iter, order);
                    page_free_phys(phys);
                    return 0;
                }
            }
            if (!check_alloc(phys, order)) {
                printk("[MMTEST] random check failed at iter %d order %d\n",
                       iter, order);
                page_free_phys(phys);
                return 0;
            }
            active[slot].start = phys;
            active[slot].pages = pages;
            active[slot].order = order;
            active[slot].used = 1;
            allocs++;
        } else if (active_count > 0) {
            int target = (int)(r % (uint32_t)active_count);
            int seen = 0;

            for (int i = 0; i < TEST_ACTIVE; i++) {
                if (!active[i].used)
                    continue;
                if (seen++ == target) {
                    page_free_phys(active[i].start);
                    active[i].used = 0;
                    frees++;
                    break;
                }
            }
        }
    }

    for (int i = 0; i < TEST_ACTIVE; i++) {
        if (active[i].used) {
            page_free_phys(active[i].start);
            active[i].used = 0;
        }
    }
    if (buddy_free_pages() != baseline) {
        printk("[MMTEST] random stress leaked pages\n");
        return 0;
    }

    /* After full free, a maximum-order allocation must be possible again:
     * this proves the free lists actually coalesced rather than merely
     * accounting every page as an order-0 block. */
    {
        uint64_t phys = (uint64_t)page_alloc_flags(
            (size_t)PAGE_SIZE << MAX_ORDER, MEM_PHY);
        if (!check_alloc(phys, MAX_ORDER)) {
            printk("[MMTEST] max-order allocation failed after coalescing\n");
            if (phys)
                page_free_phys(phys);
            return 0;
        }
        page_free_phys(phys);
        if (buddy_free_pages() != baseline) {
            printk("[MMTEST] post-coalesce free count mismatch\n");
            return 0;
        }
    }

    printk("[MMTEST] random workload: %u allocations, %u frees\n",
           allocs, frees);
    return 1;
}

int buddy_selftest(void)
{
    uint32_t baseline = buddy_free_pages();
    uint32_t meta64 = buddy_metadata_size(0x01000000u, 0x1000000000ULL);

    printk("\n[MMTEST] buddy/highmem self-test starting (free=%u high=%u)\n",
           baseline, buddy_free_highmem_pages());
    if (meta64 == 0 || meta64 > 128u * 1024u * 1024u) {
        printk("[MMTEST] FAIL: 64 GiB metadata calculation is %u bytes\n",
               meta64);
        return -1;
    }
    printk("[MMTEST] 64 GiB physical-span metadata: %u KB\n", meta64 / 1024);

    if (!test_single_orders(baseline) ||
        !test_refcount(baseline) ||
        !test_dma(baseline) ||
        !test_highmem(baseline) ||
        !test_highmem_above_4g(baseline) ||
        !test_random(baseline)) {
        printk("[MMTEST] FAIL (free=%u high=%u)\n",
               buddy_free_pages(), buddy_free_highmem_pages());
        return -1;
    }

    printk("[MMTEST] PASS (free=%u high=%u)\n",
           buddy_free_pages(), buddy_free_highmem_pages());
    return 0;
}
