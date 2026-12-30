/* tests/mmstress.c - kmod page-allocator stress test
 * Allocates a mix of order-0 pages and higher-order blocks through the
 * exported buddy API, checks accounting, then frees them all. */
#include <kmod/kmod.h>

extern void *page_alloc_flags(unsigned long size, unsigned int flags);
extern void page_free(void *addr);
extern unsigned int buddy_free_pages(void);

#define SLOTS 32

int kmod_init(void)
{
    void *slots[SLOTS];
    unsigned int before = buddy_free_pages();
    unsigned int sizes[SLOTS];
    int allocated = 0;

    for (int i = 0; i < SLOTS; i++) {
        unsigned int order = (unsigned int)(i % 5);
        sizes[i] = 4096u << order;
        slots[i] = page_alloc_flags(sizes[i], 0x0002u /* MEM_MAP */);
        if (!slots[i]) {
            printk("[mmstress] allocation %d failed (order %u)\n", i, order);
            break;
        }
        allocated++;
    }
    for (int i = 0; i < allocated; i++)
        page_free(slots[i]);

    if (allocated < SLOTS) {
        printk("[mmstress] FAIL allocated %d/%d\n", allocated, SLOTS);
        return -1;
    }
    if (buddy_free_pages() != before) {
        printk("[mmstress] FAIL free %u != %u\n", buddy_free_pages(), before);
        return -1;
    }
    printk("[mmstress] PASS (%d blocks, free %u)\n", allocated, before);
    return 0;
}

void kmod_exit(void)
{
    printk("[mmstress] unloaded\n");
}
