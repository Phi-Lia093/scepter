/* tests/mmtest.c - kmod port of the old in-kernel buddy self-test.
 * Uses only exported buddy symbols through KALLSYMS:
 *   orders, refcount, ISA DMA, highmem kmap nesting and (PAE only)
 *   allocations above 4 GiB.  Returns non-zero to fail the insmod. */
#include <kmod/kmod.h>

extern unsigned int buddy_free_pages(void);
extern unsigned int buddy_dma_pages(void);
extern unsigned int buddy_highmem_pages(void);
extern unsigned int page_alloc_gfp(unsigned int order, unsigned int flags);
extern void page_free_phys(unsigned long long phys);
extern unsigned long long page_alloc_user_page(void);
extern unsigned int page_ref_count(unsigned long long phys);
extern void page_ref_inc(unsigned long long phys);
extern void page_ref_dec_or_free(unsigned long long phys);
extern unsigned int page_order_of(unsigned long long phys);
extern void *kmap_page(unsigned long long phys);
extern void kunmap_page(void *addr);

#define PAGE 4096u
#define MAXORD 8u

static int fail(const char *what, int n)
{
    printk("[mmtest-kmod] FAIL: %s (%d)\n", what, n);
    return -1;
}

int kmod_init(void)
{
    unsigned int before = buddy_free_pages();
    unsigned int i, baseline;

    /* Order 0..MAX_ORDER allocate/check/free. */
    for (i = 0; i <= MAXORD; i++) {
        baseline = buddy_free_pages();
        unsigned long long p = page_alloc_gfp(i, 0x0002u /* ALLOC_LOW */);
        if (!p)
            return fail("alloc order", (int)i);
        if (page_order_of(p) != i)
            return fail("order mismatch", (int)i);
        if (buddy_free_pages() != baseline - (1u << i))
            return fail("free count after alloc", (int)i);
        page_free_phys(p);
        if (buddy_free_pages() != baseline)
            return fail("free count not restored", (int)i);
    }

    /* Refcounting: share a page, release one reference, then the last. */
    {
        baseline = buddy_free_pages();
        unsigned long long p = page_alloc_user_page();
        if (!p)
            return fail("user page", 0);
        page_ref_inc(p);
        if (page_ref_count(p) != 2)
            return fail("refcount inc", 0);
        page_ref_dec_or_free(p);
        if (page_ref_count(p) != 1 || buddy_free_pages() != baseline - 1)
            return fail("refcount dec", 0);
        page_ref_dec_or_free(p);
        if (buddy_free_pages() != baseline)
            return fail("refcount final free", 0);
    }

    /* ISA DMA zone: allocation must be below 16 MiB. */
    if (buddy_dma_pages() > 0) {
        unsigned long long p = page_alloc_gfp(0, 0x0001u /* ALLOC_DMA */);
        if (!p)
            return fail("DMA alloc", 0);
        if (p + PAGE - 1 > 0x01000000ULL)
            return fail("DMA above 16 MiB", 0);
        page_free_phys(p);
    }

    /* Highmem: allocate a highmem page if present and kmap-nest 4 slots. */
    if (buddy_highmem_pages() > 0) {
        unsigned long long p = page_alloc_user_page();
        if (!p)
            return fail("highmem alloc", 0);
        void *maps[4];
        int j;
        for (j = 0; j < 4; j++) {
            maps[j] = kmap_page(p);
            if (!maps[j])
                return fail("kmap", j);
        }
        for (j = 3; j >= 0; j--)
            kunmap_page(maps[j]);
        page_free_phys(p);
    }

    /* Above-4-GiB page when PAE memory reaches there. */
    {
        unsigned long long p = page_alloc_user_page();
        if (p && p >= 0x100000000ULL) {
            void *m = kmap_page(p);
            if (!m)
                return fail("above4G kmap", 0);
            *(volatile unsigned int *)m = 0xA5A5A5A5u;
            if (*(volatile unsigned int *)m != 0xA5A5A5A5u)
                return fail("above4G pattern", 0);
            kunmap_page(m);
        }
        if (p)
            page_free_phys(p);
    }

    if (buddy_free_pages() != before)
        return fail("final free count", 0);
    printk("[mmtest-kmod] PASS (free=%u)\n", before);
    return 0;
}

void kmod_exit(void)
{
    printk("[mmtest-kmod] unloaded\n");
}
