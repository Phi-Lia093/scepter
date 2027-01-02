/* ============================================================================
 * ISA IRQ / DMA channel resource tracking
 *
 * A small ownership table for the 16 legacy IRQ lines and 8 ISA DMA
 * channels.  It is deliberately table-based: the supported 486+ PC
 * platform has no hot-plug or dynamic reconfiguration of these lines.
 * ============================================================================ */

#include "kernel/resource.h"
#include "cpu.h"
#include "kernel/spinlock.h"
#include "kernel/lockdep.h"
#include "lib/printk.h"
#include <stddef.h>

#define ISA_IRQ_COUNT 16
#define ISA_DMA_COUNT 8

static const char *irq_owner[ISA_IRQ_COUNT];
static const char *dma_owner[ISA_DMA_COUNT];
static spinlock_t resource_lock = SPINLOCK_INITIALIZER("resource", LOCK_CLASS_RESOURCE);

void resource_init(void)
{
    for (int i = 0; i < ISA_IRQ_COUNT; i++)
        irq_owner[i] = NULL;
    for (int i = 0; i < ISA_DMA_COUNT; i++)
        dma_owner[i] = NULL;

    /* Channel 0 is the 8237 memory-refresh channel; channel 4 is the
     * cascade channel between the two DMA controllers. */
    dma_owner[0] = "isa-refresh";
    dma_owner[4] = "isa-cascade";
}

int resource_claim_irq(int irq, const char *name)
{
    if (irq < 0 || irq >= ISA_IRQ_COUNT)
        return -1;
    unsigned long flags = spin_lock_irqsave(&resource_lock);
    if (irq_owner[irq] && irq_owner[irq] != name) {
        printk("[RES] IRQ %d already claimed by %s (requested by %s)\n",
               irq, irq_owner[irq], name ? name : "?");
        spin_unlock_irqrestore(&resource_lock, flags);
        return -1;
    }
    irq_owner[irq] = name ? name : "unknown";
    spin_unlock_irqrestore(&resource_lock, flags);
    return 0;
}

void resource_release_irq(int irq)
{
    if (irq < 0 || irq >= ISA_IRQ_COUNT)
        return;
    unsigned long flags = spin_lock_irqsave(&resource_lock);
    irq_owner[irq] = NULL;
    spin_unlock_irqrestore(&resource_lock, flags);
}

const char *resource_irq_owner(int irq)
{
    if (irq < 0 || irq >= ISA_IRQ_COUNT)
        return NULL;
    unsigned long flags = spin_lock_irqsave(&resource_lock);
    const char *owner = irq_owner[irq];
    spin_unlock_irqrestore(&resource_lock, flags);
    return owner;
}

int resource_alloc_irq(const char *name)
{
    unsigned long flags = spin_lock_irqsave(&resource_lock);
    for (int irq = 0; irq < ISA_IRQ_COUNT; irq++) {
        if (!irq_owner[irq]) {
            irq_owner[irq] = name ? name : "unknown";
            spin_unlock_irqrestore(&resource_lock, flags);
            return irq;
        }
    }
    spin_unlock_irqrestore(&resource_lock, flags);
    return -1;
}

int resource_claim_dma(int channel, const char *name)
{
    if (channel < 0 || channel >= ISA_DMA_COUNT)
        return -1;
    unsigned long flags = spin_lock_irqsave(&resource_lock);
    if (dma_owner[channel] && dma_owner[channel] != name) {
        printk("[RES] DMA channel %d already claimed by %s (requested by %s)\n",
               channel, dma_owner[channel], name ? name : "?");
        spin_unlock_irqrestore(&resource_lock, flags);
        return -1;
    }
    dma_owner[channel] = name ? name : "unknown";
    spin_unlock_irqrestore(&resource_lock, flags);
    return 0;
}

void resource_release_dma(int channel)
{
    if (channel < 0 || channel >= ISA_DMA_COUNT)
        return;
    if (channel == 0 || channel == 4)
        return;     /* permanently reserved */
    unsigned long flags = spin_lock_irqsave(&resource_lock);
    dma_owner[channel] = NULL;
    spin_unlock_irqrestore(&resource_lock, flags);
}

const char *resource_dma_owner(int channel)
{
    if (channel < 0 || channel >= ISA_DMA_COUNT)
        return NULL;
    unsigned long flags = spin_lock_irqsave(&resource_lock);
    const char *owner = dma_owner[channel];
    spin_unlock_irqrestore(&resource_lock, flags);
    return owner;
}

int resource_alloc_dma(const char *name)
{
    unsigned long flags = spin_lock_irqsave(&resource_lock);
    for (int ch = 1; ch < ISA_DMA_COUNT; ch++) {
        if (ch == 4)
            continue;
        if (!dma_owner[ch]) {
            dma_owner[ch] = name ? name : "unknown";
            spin_unlock_irqrestore(&resource_lock, flags);
            return ch;
        }
    }
    spin_unlock_irqrestore(&resource_lock, flags);
    return -1;
}
