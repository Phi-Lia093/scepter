/* ============================================================================
 * Memory Management Initialization
 *
 * The buddy allocator manages the complete usable physical range reported by
 * E820 (up to the metadata span limit; PAE CPUs may use pages above 4 GiB).
 * Physical pages up to the 896 MiB direct-map ceiling are lowmem; pages above
 * it are highmem and must be accessed through kmap_page().
 * ============================================================================ */

#include "mm/buddy.h"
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

static void mm_reserve_e820_holes(void)
{
    boot_e820_entry_t sorted[BOOT_INFO_MAX_E820];
    uint32_t n = 0;
    uint64_t cursor;

    if (!g_boot_info || g_boot_info->magic != BOOT_INFO_MAGIC)
        return;

    for (uint32_t i = 0; i < g_boot_info->e820_count; i++) {
        if (g_boot_info->e820[i].length == 0)
            continue;
        sorted[n++] = g_boot_info->e820[i];
    }
    /* Sort by base.  E820 is normally ordered, but do not rely on firmware. */
    for (uint32_t i = 1; i < n; i++) {
        boot_e820_entry_t key = sorted[i];
        uint32_t j = i;
        while (j > 0 && sorted[j - 1].base > key.base) {
            sorted[j] = sorted[j - 1];
            j--;
        }
        sorted[j] = key;
    }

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

void mm_init(void)
{
    uint64_t highmem_bytes;
    uintptr_t direct_map_end_virt;

    printk("\n[MM] Initializing memory management...\n");
    printk("[MM] Paging mode: %s\n",
           paging_use_pae ? "PAE (64-bit entries)"
                          : "legacy 2-level (32-bit entries)");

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
    if (!paging_use_pae && mem_managed_end > 0x100000000ULL) {
        mem_managed_end = 0x100000000ULL;
        printk("[MM] Non-PAE CPU: physical RAM above 4 GiB is not usable\n");
    }

    /* The allocator metadata is statically sized for a 3,000,000-page span
     * relative to the first free page. */
    {
        uint64_t max_end = (uint64_t)mem_first_free_phys +
                           ((uint64_t)BUDDY_MAX_PAGES << PAGE_SHIFT);
        if (mem_managed_end > max_end) {
            printk("[MM] Physical RAM above the %u-page metadata span is ignored\n",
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
    if (mem_managed_end > KERNEL_DIRECT_MAP_LIMIT)
        mem_direct_map_size = KERNEL_DIRECT_MAP_LIMIT;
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
           (unsigned long)KERNEL_VMALLOC_BASE, (unsigned long)KERNEL_VMALLOC_END);
    printk("[MM]   Fixmap kmap:     0x%08lx-0x%08lx\n",
           (unsigned long)KERNEL_FIXMAP_BASE,
           (unsigned long)(KERNEL_FIXMAP_BASE + 16 * PAGE_SIZE - 1));

    buddy_init(mem_first_free_phys, mem_managed_end, mem_direct_map_size);

    /* Reserve E820 holes and the handoff initramfs range. */
    mm_reserve_e820_holes();

    if (g_boot_info && g_boot_info->magic == BOOT_INFO_MAGIC &&
        g_boot_info->version >= 2 && g_boot_info->initramfs_size) {
        uint64_t start = g_boot_info->initramfs_addr;
        uint64_t end = start + g_boot_info->initramfs_size;
        if (start >= mem_first_free_phys && start < mem_managed_end) {
            if (end > mem_managed_end)
                end = mem_managed_end;
            buddy_reserve_range(start, end);
            printk("[MM] initramfs reserved: phys 0x%08lx-0x%08lx (%u bytes)\n",
                   (unsigned long)start, (unsigned long)(end - 1),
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
