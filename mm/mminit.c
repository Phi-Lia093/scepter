/* ============================================================================
 * Memory Management Initialization
 *
 * The buddy allocator manages the complete usable physical range reported by
 * E820 (up to the 64 GiB PAE physical-address limit; non-PAE CPUs stay below
 * 4 GiB).  Buddy metadata is allocated dynamically from lowmem.  Physical
 * pages up to the 896 MiB direct-map ceiling are lowmem; pages above it are
 * highmem and must be accessed through kmap_page().
 * ============================================================================ */

#include "mm/buddy.h"
#include "mm/layout.h"
#include "mm/slab.h"
#include "mm/mm.h"
#include "mm/vmalloc.h"
#include "mm/highmem.h"
#include "mm/dma.h"
#include "mem.h"
#include "paging.h"
#include "lib/printk.h"
#include "lib/string.h"
#include "bootinfo.h"

/* External: Linker-provided symbol for end of kernel image */
extern char kernel_end[];

/* Global memory information */
uint64_t mem_total_kb = 0;
uintptr_t mem_first_free_phys = 0;
uintptr_t mem_direct_map_size = 0;  /* Actual size of direct-mapped region */
uint64_t mem_managed_end = 0;

mm_layout_t mm_layout;

void mm_layout_init(void)
{
    uintptr_t fixmap_size = (uintptr_t)MM_FIXMAP_SLOTS * MM_PAGE_SIZE;
    uintptr_t align = PAGE_SIZE;
    uintptr_t vstart;

    mm_layout.kernel_virt_base = MM_KERNEL_VMA;
    mm_layout.user_virt_limit = MM_KERNEL_VMA;
    mm_layout.user_stack_top = MM_KERNEL_VMA;
    mm_layout.user_text_default = MM_USER_TEXT_DEFAULT;
    mm_layout.max_phys_pae = MM_PAE_PHYS_LIMIT;
    mm_layout.max_phys_nonpae = MM_NONPAE_PHYS_LIMIT;
    mm_layout.max_order = MM_MAX_ORDER;
    mm_layout.fixmap_slots = MM_FIXMAP_SLOTS;
    mm_layout.direct_map_base = 0;
    /* Direct-map window: the part of the kernel half (0xC0000000..top)
     * available for phys->virt, i.e. the first 896 MiB of the kernel half
     * (0xC0000000-0xF7FFFFFF); the remaining 128 MiB is reserved for kernel
     * dynamic mappings.  The live direct map is additionally clamped to
     * discovered RAM in mm_init().
     */
    mm_layout.direct_map_limit = 0x38000000u;
    mm_layout.fixmap_end = 0xFFFFFFFFu;
    mm_layout.fixmap_start = (uintptr_t)(0xFFFF0000u);
    vstart = mm_layout.kernel_virt_base + mm_layout.direct_map_limit;
    vstart = (vstart + align - 1) & ~(uintptr_t)(align - 1);
    mm_layout.vmalloc_start = vstart;
    mm_layout.vmalloc_end = mm_layout.fixmap_start - 1u;
    (void)fixmap_size;
    mm_layout.dma_limit = MM_ISA_DMA_LIMIT;
    mm_layout.dma_bounce_bytes = MM_DMA_BOUNCE_BYTES;
    mm_layout.dma_bounce_pages = MM_DMA_BOUNCE_BYTES / MM_PAGE_SIZE;
    mm_layout.managed_end = 0;
}

static int mm_cmdline_has(const char *needle)
{
    const char *s;
    size_t n = strlen(needle);

    if (!g_boot_info || g_boot_info->magic != BOOT_INFO_MAGIC || n == 0)
        return 0;
    s = g_boot_info->cmdline;
    while (*s) {
        if (strncmp(s, needle, n) == 0 &&
            (s[n] == '\0' || s[n] == ' ' || s[n] == '\t'))
            return 1;
        s++;
    }
    return 0;
}

static uint32_t mm_e820_sorted(boot_e820_entry_t *sorted)
{
    uint32_t n = 0;

    if (!g_boot_info || g_boot_info->magic != BOOT_INFO_MAGIC)
        return 0;

    for (uint32_t i = 0; i < g_boot_info->e820_count; i++) {
        if (g_boot_info->e820[i].length == 0)
            continue;
        sorted[n++] = g_boot_info->e820[i];
    }
    /* E820 is normally ordered, but do not rely on firmware. */
    for (uint32_t i = 1; i < n; i++) {
        boot_e820_entry_t key = sorted[i];
        uint32_t j = i;
        while (j > 0 && sorted[j - 1].base > key.base) {
            sorted[j] = sorted[j - 1];
            j--;
        }
        sorted[j] = key;
    }
    return n;
}

static void mm_reserve_e820_holes(void)
{
    boot_e820_entry_t sorted[BOOT_INFO_MAX_E820];
    uint32_t n = mm_e820_sorted(sorted);
    uint64_t cursor;

    if (n == 0)
        return;

    /* Reserve the complement of the usable E820 regions.  This also covers
     * unlisted PCI/MMIO holes, which matter once PAE manages RAM above a
     * hole more than 4 GiB (e.g. 3 GiB of low RAM plus RAM above 4 GiB). */
    cursor = mem_first_free_phys;
    for (uint32_t i = 0; i < n && cursor < mem_managed_end; i++) {
        uint64_t start = sorted[i].base;
        uint64_t end = sorted[i].base + sorted[i].length;

        if (end < start || end <= cursor)
            continue;
        if (start > cursor) {
            uint64_t gap_end = start < mem_managed_end ? start
                                                        : mem_managed_end;
            buddy_reserve_range(cursor, gap_end);
        }
        if (sorted[i].type != BOOT_E820_USABLE) {
            uint64_t r_start = start > cursor ? start : cursor;
            uint64_t r_end = end < mem_managed_end ? end : mem_managed_end;
            if (r_end > r_start)
                buddy_reserve_range(r_start, r_end);
        }
        if (end > cursor)
            cursor = end;
    }
    if (cursor < mem_managed_end)
        buddy_reserve_range(cursor, mem_managed_end);
}

/* Find `size` bytes of contiguous usable RAM in [min_phys, max_phys). */
static int mm_find_usable_range(uint64_t min_phys, uint32_t size,
                                uint64_t max_phys, uint64_t *out)
{
    boot_e820_entry_t sorted[BOOT_INFO_MAX_E820];
    uint32_t n = mm_e820_sorted(sorted);

    if (size == 0)
        return -1;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t start, end, candidate;

        if (sorted[i].type != BOOT_E820_USABLE)
            continue;
        start = sorted[i].base;
        end = sorted[i].base + sorted[i].length;
        if (end < start || end <= min_phys)
            continue;
        if (start < min_phys)
            start = min_phys;
        candidate = (start + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
        if (candidate >= end || (uint64_t)size > end - candidate)
            continue;
        if ((uint64_t)candidate + size > max_phys)
            continue;
        *out = candidate;
        return 0;
    }
    return -1;
}

void mm_init(void)
{
    uint64_t highmem_bytes;
    uintptr_t direct_map_end_virt;
    uint64_t initramfs_start = 0, initramfs_end = 0;
    int has_initramfs = 0;
    uint32_t metadata_bytes;
    uint64_t metadata_phys = 0;

    printk("\n[MM] Initializing memory management...\n");
    printk("[MM] Paging mode: %s\n",
           paging_use_pae ? "PAE (64-bit entries)"
                          : "legacy 2-level (32-bit entries)");
    mm_layout_init();
    paging_enable_features();

    mem_total_kb = mem_detect_kb();
    mem_managed_end = mem_detect_highest_end();
    if (mem_managed_end == 0) {
        printk("[MM] ERROR: no usable physical memory reported\n");
        for (;;) __asm__ volatile("cli; hlt");
    }

    /* Calculate first free physical page after the kernel image. */
    uintptr_t kernel_end_phys = (uintptr_t)kernel_end - KERNEL_VMA;
    mem_first_free_phys = (kernel_end_phys + 0xFFF) & ~0xFFFU;

    printk("[MM] Kernel image end: phys=0x%08lx  virt=0x%08lx\n",
           (unsigned long)kernel_end_phys, (unsigned long)(uintptr_t)kernel_end);
    printk("[MM] First free page:  phys=0x%08lx\n",
           (unsigned long)mem_first_free_phys);

    if (mem_first_free_phys < 0x100000) {
        printk("[MM] ERROR: Kernel ends below 1MB!\n");
        for (;;) __asm__ volatile("cli; hlt");
    }

    /* Non-PAE page tables cannot address physical pages above 4 GiB. */
    if (!paging_use_pae && mem_managed_end > mm_layout.max_phys_nonpae) {
        mem_managed_end = mm_layout.max_phys_nonpae;
        printk("[MM] Non-PAE CPU: physical RAM above 4 GiB is not usable\n");
    }

    /* PAE max physical address is 64 GiB.  Keep the allocator span within
     * the metadata's page-index capacity as well. */
    if (mem_managed_end > mm_layout.max_phys_pae) {
        printk("[MM] Physical RAM above the PAE limit is ignored\n");
        mem_managed_end = mm_layout.max_phys_pae;
    }
    {
        uint64_t max_end = (uint64_t)mem_first_free_phys +
                           ((uint64_t)BUDDY_MAX_PAGES << PAGE_SHIFT);
        if (mem_managed_end > max_end) {
            printk("[MM] Physical RAM above the %u-page allocator span is ignored\n",
                   BUDDY_MAX_PAGES);
            mem_managed_end = max_end;
        }
    }

    printk("[MM] Detected %u MB usable; managed end 0x%08x%08x\n",
           (uint32_t)(mem_total_kb / 1024),
           (uint32_t)(mem_managed_end >> 32),
           (uint32_t)(mem_managed_end & 0xFFFFFFFFu));

    if (mem_managed_end <= mem_first_free_phys) {
        printk("[MM] ERROR: managed memory ends before the kernel image\n");
        for (;;) __asm__ volatile("cli; hlt");
    }

    /* The direct map is bounded by the 896 MiB direct-map window and by the
     * actual managed physical end. */
    mm_layout.managed_end = mem_managed_end;
    if (mem_managed_end > mm_layout.direct_map_limit)
        mem_direct_map_size = mm_layout.direct_map_limit;
    else
        mem_direct_map_size = (uintptr_t)mem_managed_end;
    mem_direct_map_size &= ~(uintptr_t)0xFFF;

    if (mem_direct_map_size <= mem_first_free_phys) {
        printk("[MM] ERROR: not enough lowmem for the direct map\n");
        for (;;) __asm__ volatile("cli; hlt");
    }

    highmem_bytes = mem_managed_end - mem_direct_map_size;
    direct_map_end_virt = KERNEL_VMA + mem_direct_map_size;

    printk("\n[MM] Memory Layout (PAE/highmem-capable):\n");
    printk("[MM]   Direct-mapped:  0x%08lx-0x%08lx (%u MB)\n",
           (unsigned long)KERNEL_VMA, (unsigned long)(direct_map_end_virt - 1),
           mem_direct_map_size / (1024 * 1024));
    printk("[MM]   Lowmem phys:    0x00000000-0x%08lx\n",
           (unsigned long)(mem_direct_map_size - 1));
    if (highmem_bytes) {
        printk("[MM]   Highmem phys:   0x%08lx-0x%08x%08x (%u MB)\n",
               (unsigned long)mem_direct_map_size,
               (uint32_t)((mem_managed_end - 1) >> 32),
               (uint32_t)((mem_managed_end - 1) & 0xFFFFFFFFu),
               (uint32_t)(highmem_bytes / (1024 * 1024)));
    } else {
        printk("[MM]   Highmem:         none\n");
    }
    printk("[MM]   Kernel code:     0x%08lx-0x%08lx\n",
           (unsigned long)KERNEL_VMA, (unsigned long)((uintptr_t)kernel_end - 1));
    printk("[MM]   Vmalloc region:  0x%08lx-0x%08lx\n",
           (unsigned long)mm_layout.vmalloc_start,
           (unsigned long)mm_layout.vmalloc_end);
    printk("[MM]   Fixmap kmap:     0x%08lx-0x%08lx\n",
           (unsigned long)mm_layout.fixmap_start,
           (unsigned long)mm_layout.fixmap_end);

    /* The buddy metadata is allocated dynamically from lowmem.  Keep it above
     * the 16 MiB ISA DMA boundary when possible, and never over the handoff
     * initramfs image. */
    if (g_boot_info && g_boot_info->magic == BOOT_INFO_MAGIC &&
        g_boot_info->version >= 2 && g_boot_info->initramfs_size) {
        initramfs_start = g_boot_info->initramfs_addr;
        initramfs_end = initramfs_start + g_boot_info->initramfs_size;
        if (initramfs_end < initramfs_start)
            initramfs_end = initramfs_start;
        has_initramfs = 1;
    }

    metadata_bytes = buddy_metadata_size(mem_first_free_phys,
                                         mem_managed_end);
    if (metadata_bytes == 0) {
        printk("[MM] ERROR: allocator metadata size is zero\n");
        for (;;) __asm__ volatile("cli; hlt");
    }
    metadata_bytes = (metadata_bytes + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);

    {
        uint64_t meta_min = mem_first_free_phys;
        uint64_t meta_max = mem_direct_map_size;
        uint64_t meta_end;

        meta_end = has_initramfs ? initramfs_end : meta_min;
        if (meta_end > meta_max)
            meta_end = meta_max;
        if (meta_min < mm_layout.dma_limit)
            meta_min = mm_layout.dma_limit;
        if (meta_end > meta_min)
            meta_min = meta_end;
        if (mm_find_usable_range(meta_min, metadata_bytes, meta_max,
                                 &metadata_phys) < 0) {
            /* Small machines may not have a suitable range above 16 MiB. */
            uint64_t fallback = mem_first_free_phys;
            if (has_initramfs && initramfs_end > fallback)
                fallback = initramfs_end;
            if (mm_find_usable_range(fallback, metadata_bytes, meta_max,
                                     &metadata_phys) < 0) {
                printk("[MM] ERROR: no lowmem range for %u bytes of buddy metadata\n",
                       metadata_bytes);
                for (;;) __asm__ volatile("cli; hlt");
            }
        }
    }
    printk("[MM]   Buddy metadata: 0x%08lx-0x%08lx (%u KB)\n",
           (unsigned long)metadata_phys,
           (unsigned long)(metadata_phys + metadata_bytes - 1),
           metadata_bytes / 1024);

    buddy_init(mem_first_free_phys, mem_managed_end, mem_direct_map_size,
               (uintptr_t)metadata_phys);

    /* Reserve E820 holes, the metadata area and the initramfs range. */
    mm_reserve_e820_holes();
    buddy_reserve_range(metadata_phys, metadata_phys + metadata_bytes);

    if (has_initramfs) {
        if (initramfs_start >= mem_first_free_phys &&
            initramfs_start < mem_managed_end) {
            uint64_t end = initramfs_end;
            if (end > mem_managed_end)
                end = mem_managed_end;
            buddy_reserve_range(initramfs_start, end);
            printk("[MM] initramfs reserved: phys 0x%08lx-0x%08lx (%u bytes)\n",
                   (unsigned long)initramfs_start, (unsigned long)(end - 1),
                   g_boot_info->initramfs_size);
        }
    }

    buddy_finalize();

    printk("\n[MM] Buddy: %u usable pages, %u free "
           "(per-zone spans below include reserved holes)\n",
           buddy_total_pages(), buddy_free_pages());
    printk("[MM]   DMA:    %u/%u pages (%u MB)\n",
           buddy_free_dma_pages(), buddy_dma_pages(),
           (buddy_dma_pages() * PAGE_SIZE) / (1024 * 1024));
    printk("[MM]   Lowmem: %u/%u pages\n",
           buddy_free_lowmem_pages(), buddy_lowmem_pages());
    printk("[MM]   Highmem:%u/%u pages (%u MB)\n",
           buddy_free_highmem_pages(), buddy_highmem_pages(),
           (uint32_t)(((uint64_t)buddy_highmem_pages() * PAGE_SIZE) /
                      (1024 * 1024)));

    /* Keep only the direct map; vmalloc, ioremap and kmap page tables are
     * installed on demand from here on. */
    printk("\n[MM] Updating page tables:\n");
    printk("[MM]   Keeping mapped:   0x%08lx-0x%08lx (%u MB)\n",
           (unsigned long)KERNEL_VMA, (unsigned long)(direct_map_end_virt - 1),
           mem_direct_map_size / (1024 * 1024));

    if (direct_map_end_virt < 0xFFFFFFFF) {
        uintptr_t chunk_start = direct_map_end_virt;
        uintptr_t chunk_end;

        while (chunk_start < 0xFFFFF000) {
            chunk_end = chunk_start + 0x10000000;
            if (chunk_end > 0xFFFFF000 || chunk_end < chunk_start)
                chunk_end = 0xFFFFF000;
            unmap_range(chunk_start, chunk_end);
            chunk_start = chunk_end;
        }
        unmap_page(0xFFFFF000);
    }

    paging_finalize_kernel_mappings(mem_direct_map_size);
    if (mm_cmdline_has("mmtest")) {
        int split = paging_selftest_split();
        printk("[MMTEST] huge-page split: %s\n",
               split == 0 ? "PASS" : split > 0 ? "SKIP" : "FAIL");
    }

    uint32_t mapped = count_mapped_pages(KERNEL_VMA, 0xFFFFF000U);
    printk("[MM]   Verified mapped:  %u pages (%u MB)\n",
           mapped, (mapped * PAGE_SIZE) / (1024 * 1024));

    slab_init();
    vmalloc_init();
    highmem_init();
    dma_pool_init();

    if (mm_cmdline_has("mmtest"))
        buddy_selftest();

    printk("[MM] Memory management initialized\n\n");
}
