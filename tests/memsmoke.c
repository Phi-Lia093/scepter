/* tests/memsmoke.c - kmod memory smoke test
 * Loaded by userland (insmod); exercises the buddy allocator through the
 * kernel's exported symbols and checks free-page accounting. */
#include <kmod/kmod.h>

extern void *page_alloc_flags(unsigned long size, unsigned int flags);
extern void page_free(void *addr);
extern unsigned int buddy_free_pages(void);
extern unsigned int buddy_total_pages(void);

static int passed = 0;

int kmod_init(void)
{
    unsigned int before = buddy_free_pages();
    unsigned int total = buddy_total_pages();
    void *p = page_alloc_flags(4096, 0x0002); /* MEM_MAP */
    if (!p) {
        printk("[memsmoke] allocation failed\n");
        return -1;
    }
    if (buddy_free_pages() != before - 1) {
        printk("[memsmoke] free count mismatch after alloc\n");
        page_free(p);
        return -1;
    }
    page_free(p);
    if (buddy_free_pages() != before) {
        printk("[memsmoke] free count not restored\n");
        return -1;
    }
    passed = 1;
    printk("[memsmoke] PASS (total %u pages, free %u)\n", total, before);
    return 0;
}

void kmod_exit(void)
{
    printk("[memsmoke] unloaded (passed=%d)\n", passed);
}
