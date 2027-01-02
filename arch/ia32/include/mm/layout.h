#ifndef MM_LAYOUT_H
#define MM_LAYOUT_H

#include <stdint.h>
#include <stddef.h>

/* =========================================================================
 * Single memory layout descriptor.
 *
 * One place defines the virtual address split and physical caps; everything
 * else (direct map, vmalloc, fixmap, kmap window, DMA zone, metadata
 * placement) derives from this struct or the named constants below.
 * The compile-time values are the architectural defaults; mm_layout_init()
 * recomputes the runtime plan from the paging mode and detected RAM.
 * ========================================================================= */

/* Architectural / policy constants (single definitions). */
#define MM_PAGE_SIZE            4096u
#define MM_KERNEL_VMA           0xC0000000u  /* 3 GiB user / 1 GiB kernel */
#define MM_USER_TEXT_DEFAULT    0x08000000u
#define MM_ISA_DMA_LIMIT        (16u << 20)  /* ISA DMA 24-bit address cap */
#define MM_NONPAE_PHYS_LIMIT    0x100000000ULL /* 4 GiB: 32-bit PTEs */
#define MM_PAE_PHYS_LIMIT       0x1000000000ULL /* 64 GiB: PAE max */
#define MM_MAX_ORDER            10u           /* 2^10 pages = 4 MiB block */
#define MM_FIXMAP_SLOTS         16u
#define MM_DMA_BOUNCE_BYTES     (16u * MM_PAGE_SIZE)
/* Compile-time worst-case vmalloc window: the kernel half less the direct map
 * window and the small fixmap window reserved at the top. */
#define MM_VMALLOC_MAX_BYTES (0x100000000ULL - MM_KERNEL_VMA - 0x38000000ULL - \
                              (MM_FIXMAP_SLOTS * MM_PAGE_SIZE))

typedef struct mm_layout {
    uintptr_t kernel_virt_base;   /* 0xC0000000 */
    uintptr_t user_virt_limit;    /* == kernel_virt_base */
    uintptr_t user_stack_top;     /* == user_virt_limit */
    uintptr_t user_text_default;  /* 0x08000000 */
    uintptr_t direct_map_base;    /* physical base of direct map (0) */
    uintptr_t direct_map_limit;   /* window available before vmalloc */
    uintptr_t vmalloc_start;
    uintptr_t vmalloc_end;
    uintptr_t fixmap_start;
    uintptr_t fixmap_end;
    unsigned  fixmap_slots;
    unsigned  max_order;
    uintptr_t dma_limit;
    unsigned  dma_bounce_pages;
    unsigned  dma_bounce_bytes;
    uint64_t  max_phys_pae;
    uint64_t  max_phys_nonpae;
    uint64_t  managed_end;        /* filled from E820 in mm_init() */
} mm_layout_t;

extern mm_layout_t mm_layout;

/* Compute the layout from the active paging mode.  Called at the start of
 * mm_init(); pure (no allocations), so it can be used by early boot. */
void mm_layout_init(void);

/* Compile-time invariants (the defaults must remain consistent). */
_Static_assert(MM_FIXMAP_SLOTS * MM_PAGE_SIZE <= (MM_PAGE_SIZE * 1024u),
               "kmap window must fit in one page table");
_Static_assert((1u << MM_MAX_ORDER) * MM_PAGE_SIZE <= 0x40000000u,
               "max buddy block must fit the 1 GiB kernel half");
_Static_assert(MM_DMA_BOUNCE_BYTES % MM_PAGE_SIZE == 0,
               "DMA bounce size must be page aligned");

#endif /* MM_LAYOUT_H */
