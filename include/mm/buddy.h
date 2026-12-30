#ifndef BUDDY_H
#define BUDDY_H

#include <stdint.h>
#include <stddef.h>

/* =========================================================================
 * Real Buddy Allocator - Physical Memory Manager
 *
 * Power-of-two block allocator with split/coalesce, ISA DMA, lowmem and
 * highmem zones.  The allocator manages the whole physical range handed to
 * buddy_init(); pages above the direct-map ceiling are highmem and are not
 * dereferenceable until mapped with kmap_page().
 * ========================================================================= */

/* Page size: 4 KB */
#define PAGE_SIZE      4096
#define PAGE_SHIFT     12

/* Maximum order: 2^MAX_ORDER pages = 2^(MAX_ORDER + 12) bytes
 * MAX_ORDER = 10 -> max allocation = 1024 pages = 4 MB. */
#define MAX_ORDER      10

/* Largest physical span tracked by the allocator: the 36-bit PAE physical
 * address space is 64 GiB = 16,777,216 pages.  Metadata is allocated
 * dynamically at boot from lowmem, so it does not inflate the kernel image or
 * consume the ISA DMA zone below 16 MiB. */
#define BUDDY_MAX_PAGES  (1u << 24)

/* =========================================================================
 * Initialization
 * ========================================================================= */

/* Number of bytes required for the allocator metadata for [base, end).
 * The caller must place this metadata in directly-mapped lowmem and reserve
 * it in the buddy allocator before finalization. */
uint32_t buddy_metadata_size(uintptr_t base_phys, uint64_t managed_end);

/* Initialize the buddy allocator.
 * base_phys:      first managed physical page (page aligned)
 * managed_end:    exclusive end of managed physical memory (may reach 64 GiB)
 * lowmem_end:     exclusive end of the directly-mapped lowmem zone
 * metadata_phys:  page-aligned lowmem physical address for dynamic metadata
 *
 * All managed pages start unavailable until buddy_finalize().
 * Call buddy_reserve_range() for every hole/reserved range, then call
 * buddy_finalize() before the first allocation. */
void buddy_init(uintptr_t base_phys, uint64_t managed_end,
                uintptr_t lowmem_end, uintptr_t metadata_phys);

/* Mark [start_phys, end_phys) as permanently reserved.  Must be called
 * before buddy_finalize(). */
void buddy_reserve_range(uint64_t start_phys, uint64_t end_phys);

/* Build the free lists after reservations.  Must be called once before the
 * first allocation or free. */
void buddy_finalize(void);

/* Physical-page reference counts (used by copy-on-write mappings).  Physical
 * addresses are 64-bit so PAE can manage pages above 4 GiB. */
uint32_t page_ref_count(uint64_t phys_addr);
void     page_ref_inc(uint64_t phys_addr);
void     page_ref_dec_or_free(uint64_t phys_addr);

/* =========================================================================
 * Allocation Flags
 * ========================================================================= */

/* MEM_PHY: Allocate lowmem physical memory, return physical address.
 *          Use for page tables, DMA buffers, or MMIO that will be mapped. */
#define MEM_PHY  0x0001

/* MEM_MAP: Allocate pre-mapped lowmem pages, return virtual address
 *          (physical + KERNEL_VMA).  This is the default kernel allocation. */
#define MEM_MAP  0x0002

/* MEM_DMA: Restrict the allocation to the ISA DMA zone (physical memory
 *          below 16 MiB, reachable by the 8237 DMA controller). */
#define MEM_DMA  0x0004

/* ISA DMA controllers can only address the first 16 MiB of physical RAM. */
#define ISA_DMA_LIMIT 0x01000000U

/* gfp-style intent flags (B1).  ALLOC_DMA restricts to ISA DMA; ALLOC_LOW
 * restricts to the direct-mapped lowmem; ALLOC_HIGH allows the highmem zone
 * first with fallback to lowmem; ALLOC_ATOMIC forbids sleeping/reclaim. */
#define ALLOC_DMA    0x0001u
#define ALLOC_LOW    0x0002u
#define ALLOC_HIGH   0x0004u
#define ALLOC_ZERO   0x0008u
#define ALLOC_ATOMIC 0x0010u

/* Page owner tags (B2): packed per-page byte in buddy metadata. */
#define PAGE_OWNER_NONE   0
#define PAGE_OWNER_KERNEL 1
#define PAGE_OWNER_USER   2
#define PAGE_OWNER_PGTABLE 3
#define PAGE_OWNER_DMA    4
#define PAGE_OWNER_SLAB   5

/* Per-zone watermark query (B3).  Returns the low watermark in pages for the
 * zone (0=DMA, 1=lowmem, 2=highmem). */
uint32_t buddy_zone_free(int zone);
uint32_t buddy_zone_total(int zone);
uint32_t buddy_zone_watermark(int zone);

/* Allocate with gfp-style flags; falls back highmem->lowmem (and lowmem->DMA
 * unless ALLOC_LOW/ALLOC_DMA is set).  Returns physical address. */
uint64_t page_alloc_gfp(uint32_t order, uint32_t gfp_flags);

/* Page owner tagging. */
void page_set_owner(uint64_t phys_addr, uint8_t owner);
uint8_t page_get_owner(uint64_t phys_addr);

/* =========================================================================
 * Allocation and Deallocation
 * ========================================================================= */

/* Allocate contiguous physical memory with flags.  Lowmem only.
 * size is rounded up to a power-of-two buddy block; the returned block must
 * be freed once with page_free()/kfree(), not page-by-page. */
void *page_alloc_flags(size_t size, uint32_t flags);

/* Allocate pre-mapped lowmem pages (convenience wrapper). */
static inline void *page_alloc(size_t size) {
    return page_alloc_flags(size, MEM_MAP);
}

/* Allocate physically contiguous, DMA-reachable (< 16 MiB) pages.  Returns
 * a direct-mapped virtual address. */
void *page_alloc_dma(size_t size);

/* Allocate one user page, preferring highmem.  Returns the physical address
 * (0 on failure).  Use kmap_page() for kernel access and page_free_phys()
 * to release it.  The page can be mapped into a user address space directly
 * through mmu_map_user(). */
uint64_t page_alloc_user_page(void);

/* Allocate one highmem page at or above min_phys.  Used by the memory
 * self-test to exercise PAE mappings above 4 GiB. */
uint64_t page_alloc_user_page_above(uint64_t min_phys);

/* Free a block previously returned by page_alloc()/page_alloc_flags().
 * addr may be a direct-map virtual address or a lowmem physical address.
 * Highmem physical addresses must use page_free_phys() instead. */
void page_free(void *addr);

/* Free one physical page/block.  This is the unambiguous physical-address
 * release path and must be used for highmem pages. */
void page_free_phys(uint64_t phys_addr);

/* =========================================================================
 * Physical-memory predicates and statistics
 * ========================================================================= */

int      page_is_managed(uint64_t phys_addr);
int      page_is_highmem(uint64_t phys_addr);
uint32_t page_order_of(uint64_t phys_addr);

/* Get total number of usable (non-reserved) pages tracked by the allocator. */
uint32_t buddy_total_pages(void);

/* Get current number of free pages. */
uint32_t buddy_free_pages(void);

/* Get current number of allocated pages (including reserved holes). */
uint32_t buddy_used_pages(void);

uint32_t buddy_dma_pages(void);
uint32_t buddy_lowmem_pages(void);
uint32_t buddy_highmem_pages(void);
uint32_t buddy_free_dma_pages(void);
uint32_t buddy_free_lowmem_pages(void);
uint32_t buddy_free_highmem_pages(void);

/* Internal allocator self-test used by the "mmtest" kernel command line. */
int buddy_selftest(void);

/* Release a reserved range (initramfs) back to the free pool. */
void buddy_reserved_to_free(uint64_t start_phys, uint64_t end_phys);

/* Debug/instrumentation: dump allocation-site counters (top sites). */
void buddy_dump_alloc_sites(void);

/* Try to satisfy an order allocation by compacting/reclaiming one page: this
 * is a lightweight compaction hook that reports how many pages were
 * reclaimed/migrated (0 if none). */
uint32_t buddy_compact(void);

/* Register a memory-reclaim shrinker callback; returns pages freed. */
typedef uint32_t (*mm_shrinker_fn)(uint32_t need_pages);
void mm_register_shrinker(mm_shrinker_fn fn);
uint32_t mm_shrink(uint32_t need_pages);

#endif /* BUDDY_H */
