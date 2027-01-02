#ifndef ARCH_MEM_H
#define ARCH_MEM_H

#include <stdint.h>

/* =========================================================================
 * Physical memory detection – i386 API.
 * ========================================================================= */

/**
 * mem_detect_kb - Detect total usable physical memory installed.
 * @return Total usable RAM in kilobytes (64-bit)
 */
uint64_t mem_detect_kb(void);

/**
 * mem_detect_highest_end - Highest usable physical address in the E820 map.
 * Used as the managed physical end so highmem above the direct map (and
 * above 4 GiB on PAE CPUs) can be tracked by the page allocator.
 */
uint64_t mem_detect_highest_end(void);

#endif /* ARCH_MEM_H */
