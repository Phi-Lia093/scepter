#ifndef MM_H
#define MM_H

#include <stdint.h>
#include "paging.h"

/* =========================================================================
 * Memory layout constants and phys<->virt helpers now live in
 * paging.h.
 * ========================================================================= */

/* Global memory information (set by mm_init) */
extern uint64_t mem_total_kb;          /* Total usable RAM detected (64-bit KB) */
extern uintptr_t mem_first_free_phys;   /* First free physical page after kernel */
extern uintptr_t mem_direct_map_size;   /* Bytes covered by the direct map */
extern uint64_t mem_managed_end;        /* Exclusive end of managed physical RAM */

/**
 * Initialize memory management subsystem
 * - Detects usable RAM and manages the full physical range below 4 GiB
 * - Direct-maps lowmem up to 896 MiB; higher pages are highmem
 * - Initializes the real buddy allocator, slab, vmalloc and DMA zones
 */
void mm_init(void);

#endif /* MM_H */
