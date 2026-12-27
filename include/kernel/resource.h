#ifndef KERNEL_RESOURCE_H
#define KERNEL_RESOURCE_H

#include <stdint.h>

/* =========================================================================
 * ISA IRQ / DMA channel resource tracking
 *
 * The 16 legacy ISA IRQ lines and 8 ISA DMA channels are global resources.
 * Drivers claim them by name; allocation helpers hand out a free line for
 * devices that do not have a fixed legacy assignment.  PCI INTx lines are
 * routed through the same IRQ table once assigned.
 * ========================================================================= */

void resource_init(void);

/* Claim/release an ISA IRQ line (0-15).  claim returns 0 on success, -1 if
 * the line is already owned.  Re-claiming by the same owner is accepted. */
int resource_claim_irq(int irq, const char *name);
void resource_release_irq(int irq);
const char *resource_irq_owner(int irq);

/* Allocate the lowest free ISA IRQ line and claim it.  Returns -1 if none. */
int resource_alloc_irq(const char *name);

/* ISA DMA channel (0-7) claims.  Channels 0 and 4 are reserved (memory
 * refresh and cascade) and are never returned by resource_alloc_dma(). */
int resource_claim_dma(int channel, const char *name);
void resource_release_dma(int channel);
const char *resource_dma_owner(int channel);
int resource_alloc_dma(const char *name);

#endif /* KERNEL_RESOURCE_H */
