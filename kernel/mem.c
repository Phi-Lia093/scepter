/* ============================================================================
 * Physical Memory Detection
 *
 * Primary source: the E820 map collected by the stage-2 boot loader and
 * handed over in boot_info_t.  The old CMOS probe is kept only as a fallback
 * for a loader that does not provide boot protocol data; on QEMU/SeaBIOS it
 * over-reports memory, so it must not be the normal path.
 * ============================================================================ */

#include "mem.h"
#include "io.h"
#include "bootinfo.h"

uint64_t mem_detect_highest_end(void)
{
    if (g_boot_info && g_boot_info->magic == BOOT_INFO_MAGIC &&
        g_boot_info->e820_count > 0) {
        uint64_t highest = 0;
        uint32_t i;

        for (i = 0; i < g_boot_info->e820_count; i++) {
            boot_e820_entry_t *e = &g_boot_info->e820[i];
            uint64_t end;

            if (e->type != BOOT_E820_USABLE || e->length == 0)
                continue;
            end = e->base + e->length;
            if (end < e->base)
                continue;               /* malformed entry */
            if (end > highest)
                highest = end;
        }
        return highest;
    }

    /* No boot protocol memory map: derive the same conservative total as
     * mem_detect_kb()'s CMOS fallback. */
    outb(0x70, 0x17);
    uint32_t low = inb(0x71);
    outb(0x70, 0x18);
    uint32_t high = inb(0x71);
    uint32_t extended_kb = (high << 8) | low;

    outb(0x70, 0x34);
    low = inb(0x71);
    outb(0x70, 0x35);
    high = inb(0x71);
    uint32_t above_16mb_kb = ((high << 8) | low) * 64;

    return (uint64_t)(1024u + extended_kb + above_16mb_kb) * 1024ULL;
}

uint64_t mem_detect_kb(void)
{
    if (g_boot_info && g_boot_info->magic == BOOT_INFO_MAGIC &&
        g_boot_info->e820_count > 0) {
        uint64_t usable = 0;
        uint32_t i;

        for (i = 0; i < g_boot_info->e820_count; i++) {
            boot_e820_entry_t *e = &g_boot_info->e820[i];
            uint64_t end;
            if (e->type != BOOT_E820_USABLE || e->length == 0)
                continue;
            end = e->base + e->length;
            if (end < e->base)
                continue;
            usable += end - e->base;
        }
        return usable >> 10;
    }

    /* ---- legacy CMOS fallback (loader without boot info) ---- */
    outb(0x70, 0x17);
    uint32_t low = inb(0x71);
    outb(0x70, 0x18);
    uint32_t high = inb(0x71);
    uint32_t extended_kb = (high << 8) | low;

    /* Memory above 16 MB from CMOS registers 0x34-0x35 (64 KB blocks) */
    outb(0x70, 0x34);
    low = inb(0x71);
    outb(0x70, 0x35);
    high = inb(0x71);
    uint32_t above_16mb_kb = ((high << 8) | low) * 64;

    return 1024 + extended_kb + above_16mb_kb;
}
