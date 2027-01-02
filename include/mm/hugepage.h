#ifndef MM_HUGEPAGE_H
#define MM_HUGEPAGE_H

#include <stdint.h>

/* Transparent hugepage-backing support for private anonymous mappings.
 *
 * MADV_HUGEPAGE marks a VMA; when a fault lands inside a VMA-aligned region
 * of one hugepage size, a physically contiguous buddy block is allocated
 * (2 MiB order-9 with PAE, 4 MiB order-10 without PAE), zeroed and mapped
 * through the ordinary 4 KiB page tables.  The block is tracked as one
 * hugepage object, so fork/COW/munmap/mprotect release its subpage mappings
 * as a unit and /proc/meminfo can report AnonHugePages. */
uint32_t hugepage_order(void);
uint32_t hugepage_size(void);
uint64_t hugepage_alloc_block(void);
void     hugepage_discard_block(uint64_t phys_base);
void     hugepage_add_ref_phys(uint64_t phys);
int      hugepage_release_phys(uint64_t phys);
int      hugepage_is_phys(uint64_t phys);
uint32_t hugepage_total_pages(void);
uint32_t hugepage_block_count(void);

#endif
