#ifndef MM_DMA_H
#define MM_DMA_H

#include <stddef.h>
#include <stdint.h>

/* =========================================================================
 * ISA DMA bounce-buffer pool (physical memory below 16 MiB)
 * ========================================================================= */

/* Carve the pool out of the buddy allocator's MEM_DMA zone.  Called once
 * during memory initialisation. */
void dma_pool_init(void);

/* Allocate/free physically contiguous bytes from the bounce pool.  The
 * returned pointer is a direct-mapped kernel virtual address; use
 * dma_bounce_phys() for the ISA DMA address. */
void *dma_bounce_alloc(size_t size);
void dma_bounce_free(void *ptr);
uint32_t dma_bounce_phys(const void *ptr);

uint32_t dma_bounce_total_pages(void);
uint32_t dma_bounce_free_pages(void);

#endif /* MM_DMA_H */
