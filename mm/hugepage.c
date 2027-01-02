/* ============================================================================
 * Hugepage backing store
 *
 * Blocks are physically contiguous buddy allocations registered in a small
 * table.  Each mapped 4 KiB subpage adds a mapping reference; the block is
 * returned to the buddy allocator when the last subpage mapping is gone.
 * ============================================================================ */
#include "mm/hugepage.h"
#include "mm/buddy.h"
#include "mm/slab.h"
#include "mm/highmem.h"
#include "paging.h"
#include "lib/list.h"
#include "lib/string.h"

#define HUGEPAGE_MAX_BLOCKS 64

typedef struct hugepage_block {
    list_head_t node;
    uint64_t base;
    uint32_t order;
    uint32_t size;
    uint32_t mapped;
} hugepage_block_t;

static list_head_t huge_blocks;
static int huge_ready;
static uint32_t huge_count;

static void huge_init(void)
{
    if (huge_ready)
        return;
    INIT_LIST_HEAD(&huge_blocks);
    huge_ready = 1;
    huge_count = 0;
}

uint32_t hugepage_order(void)
{
    return paging_use_pae ? 9 : 10;      /* 2 MiB / 4 MiB */
}

uint32_t hugepage_size(void)
{
    return 1u << (hugepage_order() + 12);
}

static hugepage_block_t *huge_find(uint64_t phys)
{
    if (!huge_ready)
        return NULL;
    list_head_t *pos;
    list_for_each(pos, &huge_blocks) {
        hugepage_block_t *b = list_entry(pos, hugepage_block_t, node);
        if (phys >= b->base && phys < b->base + b->size)
            return b;
    }
    return NULL;
}

uint64_t hugepage_alloc_block(void)
{
    huge_init();
    if (huge_count >= HUGEPAGE_MAX_BLOCKS)
        return 0;
    uint32_t order = hugepage_order();
    uint32_t size = 1u << (order + 12);
    uint64_t phys = page_alloc_gfp(order, ALLOC_HIGH);
    if (!phys)
        return 0;
    hugepage_block_t *b = (hugepage_block_t *)kalloc(sizeof(*b));
    if (!b) {
        page_free_phys(phys);
        return 0;
    }
    memset(b, 0, sizeof(*b));
    b->base = phys;
    b->order = order;
    b->size = size;
    list_add_tail(&b->node, &huge_blocks);
    huge_count++;
    return phys;
}

void hugepage_discard_block(uint64_t phys_base)
{
    huge_init();
    list_head_t *pos, *tmp;
    list_for_each_safe(pos, tmp, &huge_blocks) {
        hugepage_block_t *b = list_entry(pos, hugepage_block_t, node);
        if (b->base != phys_base)
            continue;
        list_del(&b->node);
        if (huge_count) huge_count--;
        page_free_phys(b->base);
        kfree(b);
        return;
    }
}

void hugepage_add_ref_phys(uint64_t phys)
{
    hugepage_block_t *b = huge_find(phys);
    if (b)
        b->mapped++;
}

int hugepage_release_phys(uint64_t phys)
{
    hugepage_block_t *b = huge_find(phys);
    if (!b)
        return 0;
    if (b->mapped)
        b->mapped--;
    if (b->mapped == 0) {
        list_del(&b->node);
        if (huge_count) huge_count--;
        page_free_phys(b->base);
        kfree(b);
    }
    return 1;
}

int hugepage_is_phys(uint64_t phys)
{
    return huge_find(phys) != NULL;
}

uint32_t hugepage_total_pages(void)
{
    huge_init();
    return huge_count * (hugepage_size() / 4096);
}

uint32_t hugepage_block_count(void)
{
    huge_init();
    return huge_count;
}
