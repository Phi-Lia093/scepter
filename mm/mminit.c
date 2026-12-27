/* ============================================================================
 * Memory Management Initialization
 * ============================================================================ */

#include "mm/buddy.h"
#include "mm/slab.h"
#include "mm/mm.h"
#include "mm/vmalloc.h"
#include "mm/dma.h"
#include "mem.h"
#include "lib/printk.h"
#include "bootinfo.h"

/* External: Linker-provided symbol for end of kernel image */
extern char kernel_end[];

/* Global memory information */
uint32_t mem_total_kb = 0;
uintptr_t mem_first_free_phys = 0;
uintptr_t mem_direct_map_size = 0;  /* Actual size of direct-mapped region */

/* ============================================================================
 * Memory Management Initialization
 * ============================================================================ */

void mm_init(void)
{
    printk("\n[MM] Initializing memory management...\n");
    
    /* Detect total usable memory: E820 from the boot loader (CMOS only as
     * a fallback when no boot protocol data is available). */
    mem_total_kb = mem_detect_kb();
    uint32_t total_phys = mem_total_kb * 1024;
    printk("[MM] Detected %u KB (%u MB)\n",
           mem_total_kb, mem_total_kb / 1024);

    /* Calculate first free physical page after kernel */
    uintptr_t kernel_end_phys = (uintptr_t)kernel_end - KERNEL_VMA;
    mem_first_free_phys = (kernel_end_phys + 0xFFF) & ~0xFFFU;

    printk("[MM] Kernel image end: phys=0x%08lx  virt=0x%08lx\n",
           (unsigned long)kernel_end_phys, (unsigned long)(uintptr_t)kernel_end);
    printk("[MM] First free page:  phys=0x%08lx\n",
           (unsigned long)mem_first_free_phys);
    
    /* CRITICAL: Verify we're not allocating from low memory (below 1MB) */
    if (mem_first_free_phys < 0x100000) {
        printk("[MM] ERROR: Kernel ends below 1MB (0x%08lx)!\n", (unsigned long)mem_first_free_phys);
        printk("[MM] This would cause buddy allocator to use low memory.\n");
        printk("[MM] Low memory (0x0-0x100000) is reserved for BIOS/DMA.\n");
        while(1);  /* Halt - cannot continue safely */
    }
    printk("[MM] ✓ Low memory check passed (kernel above 1MB)\n");

    /* Use all usable low RAM below the direct-map ceiling.  This is the
     * 32-bit kernel's direct map: everything up to KERNEL_DIRECT_MAP_LIMIT
     * (896 MB) is managed by the page allocator.  RAM above that ceiling is
     * not managed; highmem/PAE is deliberately not required for the 486+
     * target matrix and can be revisited as a separate ABI decision. */
    mem_direct_map_size = total_phys;
    if (mem_direct_map_size > KERNEL_DIRECT_MAP_LIMIT) {
        mem_direct_map_size = KERNEL_DIRECT_MAP_LIMIT;
        printk("[MM] RAM above the 896 MB direct-map ceiling is not managed\n");
    }

    /* Also cap by detected RAM */
    if (mem_direct_map_size > total_phys) {
        mem_direct_map_size = total_phys;
    }
    /* The direct map is tracked in whole pages. */
    mem_direct_map_size &= ~(uintptr_t)0xFFF;
    if (mem_direct_map_size <= mem_first_free_phys) {
        printk("[MM] ERROR: not enough RAM for the kernel direct map\n");
        for (;;) __asm__ volatile("cli; hlt");
    }

    uint32_t buddy_mem_kb = (mem_direct_map_size - mem_first_free_phys) / 1024;
    uintptr_t direct_map_end_virt = KERNEL_VMA + mem_direct_map_size;

    printk("\n[MM] Memory Layout (Linux-style):\n");
    printk("[MM]   Direct-mapped:  0x%08lx-0x%08lx (%u MB)\n",
           (unsigned long)KERNEL_VMA, (unsigned long)(direct_map_end_virt - 1),
           mem_direct_map_size / (1024 * 1024));
    printk("[MM]   ├─ maps phys:   0x00000000-0x%08lx\n",
           (unsigned long)(mem_direct_map_size - 1));
    printk("[MM]   ├─ kernel code: 0x%08lx-0x%08lx\n",
           (unsigned long)KERNEL_VMA, (unsigned long)((uintptr_t)kernel_end - 1));
    printk("[MM]   └─ buddy pages: 0x%08lx-0x%08lx\n",
           (unsigned long)(KERNEL_VMA + mem_first_free_phys), (unsigned long)(direct_map_end_virt - 1));
    printk("[MM]   Reserved high:  0x%08lx-0x%08lx (vmalloc/ioremap)\n",
           (unsigned long)KERNEL_VMALLOC_BASE, (unsigned long)KERNEL_VMALLOC_END);
    printk("[MM]   Fixed mappings: 0x%08lx-0xFFFFFFFF (future)\n",
           (unsigned long)KERNEL_FIXMAP_BASE);
    
    printk("\n[MM] Buddy allocator: %u KB (%u MB) from phys 0x%08lx\n",
           buddy_mem_kb, buddy_mem_kb / 1024, (unsigned long)mem_first_free_phys);

    /* Initialize buddy allocator with direct-mapped region only */
    buddy_init(mem_first_free_phys, buddy_mem_kb);

    /* E820 describes holes/reserved ranges inside the RAM we manage.
     * Mark every non-usable range that falls into the managed span as
     * permanently allocated so the page allocator never hands it out. */
    if (g_boot_info && g_boot_info->magic == BOOT_INFO_MAGIC) {
        uint32_t i;
        for (i = 0; i < g_boot_info->e820_count; i++) {
            boot_e820_entry_t *e = &g_boot_info->e820[i];
            uint64_t end;
            if (e->type == BOOT_E820_USABLE || e->length == 0)
                continue;
            end = e->base + e->length;
            if (e->base >= 0x100000000ULL || end > 0x100000000ULL)
                continue;
            if (end <= mem_first_free_phys ||
                e->base >= (uint64_t)mem_first_free_phys +
                                 (uint64_t)buddy_mem_kb * 1024)
                continue;
            buddy_reserve_range((uintptr_t)e->base, (uintptr_t)end);
        }
    }

    /* The raw initramfs is handed off in place below the direct-map limit.
     * Keep it out of the buddy allocator until a future unpacker consumes it. */
    if (g_boot_info && g_boot_info->magic == BOOT_INFO_MAGIC &&
        g_boot_info->version >= 2 && g_boot_info->initramfs_size) {
        uint64_t start = g_boot_info->initramfs_addr;
        uint64_t end = start + g_boot_info->initramfs_size;
        if (start >= mem_first_free_phys &&
            end <= (uint64_t)mem_first_free_phys +
                       (uint64_t)buddy_mem_kb * 1024) {
            buddy_reserve_range((uintptr_t)start, (uintptr_t)end);
            printk("[MM] initramfs reserved: phys 0x%08lx-0x%08lx (%u bytes)\n",
                   (unsigned long)start, (unsigned long)(end - 1),
                   g_boot_info->initramfs_size);
        }
    }
    
    /* CRITICAL: Invalidate page table entries beyond direct-map region
     * boot.s mapped full 1GB (0x0-0x3FFFFFFF → 0xC0000000-0xFFFFFFFF)
     * but we only want to use what we calculated above.
     * This prevents accidental access to unmapped memory and prepares
     * the upper region (0xF8000000+) for future vmalloc/ioremap */
    
    printk("\n[MM] Updating page tables:\n");
    printk("[MM]   Keeping mapped:   0x%08lx-0x%08lx (%u MB)\n",
           (unsigned long)KERNEL_VMA, (unsigned long)(direct_map_end_virt - 1),
           mem_direct_map_size / (1024 * 1024));
    
    /* Unmap everything from end of direct-map to end of address space
     * This includes both the gap and the vmalloc region */
    if (direct_map_end_virt < 0xFFFFFFFF) {
        printk("[MM]   Invalidating:     0x%08lx-0xFFFFFFFF\n", (unsigned long)direct_map_end_virt);
        
        /* Unmap in chunks to avoid overflow issues */
        uintptr_t chunk_start = direct_map_end_virt;
        uintptr_t chunk_end;
        
        while (chunk_start < 0xFFFFF000) {  /* Stop before last page */
            chunk_end = chunk_start + 0x10000000;  /* 256 MB chunks */
            if (chunk_end > 0xFFFFF000 || chunk_end < chunk_start) {
                chunk_end = 0xFFFFF000;  /* Last chunk before final page */
            }
            unmap_range(chunk_start, chunk_end);
            chunk_start = chunk_end;
        }
        
        /* Handle the last page specially (0xFFFFF000-0xFFFFFFFF) */
        unmap_page(0xFFFFF000);
        printk("[MM]   Unmapped last page: 0xFFFFF000\n");
    }
    
    /* Verify page table state */
    /* End address must not wrap: KERNEL_VMA + 1 GiB is 0 in 32 bits.  Count
     * up to the last page below 4 GiB (the final page is unmapped above). */
    uint32_t mapped = count_mapped_pages(KERNEL_VMA, 0xFFFFF000U);
    printk("[MM]   Verified mapped:  %u pages (%u MB)\n",
           mapped, (mapped * PAGE_SIZE) / (1024 * 1024));
    
    /* Initialize slab allocator */
    slab_init();
    
    /* Initialize vmalloc/ioremap subsystem */
    vmalloc_init();

    /* Reserve the ISA DMA bounce-buffer pool before any driver runs. */
    dma_pool_init();
    
    printk("[MM] Memory management initialized\n\n");
}
