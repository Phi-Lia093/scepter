#ifndef MM_PAGECACHE_H
#define MM_PAGECACHE_H

#include <stdint.h>
#include <stddef.h>
#include "fs/fs.h"

/* Unified page cache for regular files on cacheable filesystems.  Pages are
 * indexed by (filesystem id, absolute path, page-aligned file offset) and
 * shared by MAP_SHARED file mappings and read/write/pread/pwrite syscalls.
 * Entries hold one reference to their physical page; each user PTE mapping
 * holds an additional reference in the buddy allocator. */
void pagecache_init(void);

int  pagecache_file_eligible(open_file_t *file);
int  pagecache_file_read(open_file_t *file, void *buf, size_t count);
int  pagecache_file_write(open_file_t *file, const void *buf, size_t count);

/* Return the physical page for file->path at page-aligned offset, loading it
 * from the backing file if needed.  The returned page has one cache
 * reference; callers that map it must take a mapping reference. */
uint64_t pagecache_get_page(open_file_t *file, uint32_t offset);

int  pagecache_writeback_file(open_file_t *file,
                              uint32_t off_start, uint32_t off_end);
int  pagecache_writeback_path(const char *path, int flush_dirty);
void pagecache_invalidate_path(const char *path, int flush_dirty);
void pagecache_truncate(open_file_t *file);
void pagecache_punch_hole(open_file_t *file, uint32_t off, uint32_t len);
int  pagecache_readahead(open_file_t *file, uint32_t offset, size_t count);
int  pagecache_mincore(open_file_t *file, uint32_t offset);
int  pagecache_phys_cached(uint64_t phys);
void pagecache_mark_dirty_phys(uint64_t phys);
void pagecache_mark_clean_phys(uint64_t phys);

/* Statistics for /proc/meminfo. */
int pagecache_flush_all(void);
uint32_t pagecache_pages(void);
uint32_t pagecache_dirty_pages(void);

#endif
