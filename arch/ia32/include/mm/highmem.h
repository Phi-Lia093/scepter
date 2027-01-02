#ifndef MM_HIGHMEM_H
#define MM_HIGHMEM_H

#include <stdint.h>
#include <stddef.h>
#include "mm/layout.h"

/* =========================================================================
 * Highmem temporary mappings
 *
 * Physical pages above the direct-map ceiling are not reachable through
 * PHYS_TO_VIRT().  kmap_page() maps one page into the fixmap window and
 * returns a kernel virtual address; kunmap_page() releases it.  Lowmem
 * physical addresses are returned through the direct map directly and need
 * no temporary slot.
 *
 * The window mapping is protected by disabling interrupts while it is held,
 * so a context switch cannot overwrite a live slot.  Mappings must therefore
 * be released promptly and in LIFO order.
 * ========================================================================= */

#define KMAP_SLOTS MM_FIXMAP_SLOTS
#define KMAP_VIRT_BASE KERNEL_FIXMAP_BASE
#define KMAP_VIRT_END  (KMAP_VIRT_BASE + KMAP_SLOTS * PAGE_SIZE)

/* Pre-create the fixmap page table so later kmap() calls cannot need a
 * blocking allocation.  Called during mm_init() before any task exists. */
void highmem_init(void);

/* Map the physical page containing phys.  The returned pointer includes the
 * page offset.  Returns NULL if no kmap slot/page table is available. */
void *kmap_page(uint64_t phys);

/* Release a mapping returned by kmap_page().  Passing a direct-map address
 * is a no-op. */
void kunmap_page(void *virt);

#endif /* MM_HIGHMEM_H */
