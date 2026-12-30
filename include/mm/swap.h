#ifndef MM_SWAP_H
#define MM_SWAP_H

#include <stdint.h>

/* =========================================================================
 * Swap subsystem
 *
 * One swap area at a time (partition or regular file).  Anonymous user
 * pages are evicted by reclaim to swap slots; their PTE becomes a swap
 * entry and a fault brings the page back.  Backing is the 512-byte block
 * layer (device/partition) or the VFS file path (read/write through the
 * page cache), so both use the same cache sized in driver/block/cache.c.
 * ========================================================================= */

#define SWAP_SIGNATURE      "SWAPSPACE2"
#define SWAP_SIGNATURE_LEN  10
#define SWAP_MAX_SLOTS      65536u
#define SWAP_PAGE_SIZE      4096u

/* Configure swap with a device path or regular file path.  Returns 0 on
 * success, negative errno on failure. */
int swap_enable(const char *path);
int swap_disable(const char *path);

int swap_is_active(void);
uint32_t swap_total_pages(void);
uint32_t swap_free_pages(void);
uint64_t swap_used_pages(void);
int swap_read_page(uint32_t slot, void *buf);
int swap_write_page(uint32_t slot, const void *buf);

/* Try to free one anonymous user page (reclaim).  Returns 1 if a page was
 * evicted, 0 if nothing could be evicted. */
int swap_reclaim_one_page(void);

/* Handle a user fault on a swap PTE.  Returns 1 if the pte was a swap entry
 * and the page was faulted back in (or could not be and the task killed),
 * 0 if the pte is not a swap entry. */
int swap_fault_in(uint32_t vaddr);

#endif /* MM_SWAP_H */
