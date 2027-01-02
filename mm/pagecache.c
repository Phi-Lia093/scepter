/* ============================================================================
 * Unified file page cache
 *
 * Regular files on storage/tmpfs filesystems share physical pages between
 * read/write syscalls and MAP_SHARED file mappings.  A cache entry owns one
 * buddy reference; every user PTE mapping owns one more.  Dirty pages are
 * written back by msync/fsync/sync, on unmapping a shared VMA, on LRU
 * eviction, and when an inode is truncated/unlinked/renamed.
 * ============================================================================ */
#include "mm/pagecache.h"
#include "mm/buddy.h"
#include "mm/highmem.h"
#include "mm/slab.h"
#include "mm/mm.h"
#include "fs/fs.h"
#include "timer.h"
#include "errno.h"
#include "lib/string.h"
#include "lib/printk.h"

#define PC_BUCKETS     256
#define PC_MAX_PAGES   2048      /* soft cap: 8 MiB of cached file data */

typedef struct pc_page {
    list_head_t hash_node;
    list_head_t lru;
    int         fs_id;
    char        path[MAX_PATH_LEN];
    uint32_t    offset;          /* page-aligned file offset */
    uint64_t    phys;            /* buddy physical page */
    int         dirty;
    open_file_t *file;           /* refcounted backing open file */
} pc_page_t;

static list_head_t pc_hash[PC_BUCKETS];
static list_head_t pc_lru;       /* head = oldest, tail = most recent */
static int pc_ready;
static uint32_t pc_count;
static uint32_t pc_dirty;

static uint32_t pc_hash_key(int fs_id, const char *path, uint32_t offset)
{
    uint32_t h = 2166136261u ^ (uint32_t)fs_id;
    for (const char *p = path; p && *p; p++)
        h = (h ^ (uint8_t)*p) * 16777619u;
    h ^= offset >> 12;
    h *= 16777619u;
    return h & (PC_BUCKETS - 1);
}

void pagecache_init(void)
{
    if (pc_ready)
        return;
    for (int i = 0; i < PC_BUCKETS; i++)
        INIT_LIST_HEAD(&pc_hash[i]);
    INIT_LIST_HEAD(&pc_lru);
    pc_ready = 1;
    pc_count = 0;
    pc_dirty = 0;
}

static void pc_ensure_init(void)
{
    if (!pc_ready)
        pagecache_init();
}

static pc_page_t *pc_find(int fs_id, const char *path, uint32_t offset)
{
    if (!pc_ready || !path)
        return NULL;
    uint32_t b = pc_hash_key(fs_id, path, offset);
    list_head_t *pos;
    list_for_each(pos, &pc_hash[b]) {
        pc_page_t *e = list_entry(pos, pc_page_t, hash_node);
        if (e->fs_id == fs_id && e->offset == offset &&
            strcmp(e->path, path) == 0)
            return e;
    }
    return NULL;
}

static pc_page_t *pc_find_phys(uint64_t phys)
{
    if (!pc_ready || !phys)
        return NULL;
    for (int b = 0; b < PC_BUCKETS; b++) {
        list_head_t *pos;
        list_for_each(pos, &pc_hash[b]) {
            pc_page_t *e = list_entry(pos, pc_page_t, hash_node);
            if (e->phys == phys)
                return e;
        }
    }
    return NULL;
}

static int pc_file_size(open_file_t *file, uint32_t *size)
{
    if (!file || !size)
        return -1;
    fs_ops_t *ops = fs_get_ops(file->fs_id);
    if (!ops || !ops->fstat)
        return -1;
    stat_t st;
    if (ops->fstat(file->file_private, &st) < 0)
        return -1;
    *size = (uint32_t)st.size;
    return 0;
}

static void pc_sync_file_offset(open_file_t *file)
{
    if (!file)
        return;
    fs_ops_t *ops = fs_get_ops(file->fs_id);
    if (ops && ops->seek) {
        int64_t out = 0;
        (void)ops->seek(file->file_private, file->offset, SEEK_SET, &out);
    }
}

static void pc_unlink_entry(pc_page_t *e)
{
    list_del(&e->hash_node);
    list_del(&e->lru);
    if (e->dirty && pc_dirty)
        pc_dirty--;
    if (pc_count)
        pc_count--;
    if (e->file)
        fs_file_put(e->file);
    page_free_phys(e->phys);
    kfree(e);
}

static int pc_writeback_entry(pc_page_t *e)
{
    if (!e || !e->dirty)
        return 0;
    uint32_t size = 0;
    if (pc_file_size(e->file, &size) < 0)
        return -1;
    if (e->offset >= size) {
        if (page_ref_count(e->phys) <= 1)
            e->dirty = 0;
        return 0;
    }
    uint32_t count = size - e->offset;
    if (count > PAGE_SIZE)
        count = PAGE_SIZE;
    void *scratch = page_alloc(PAGE_SIZE);
    if (!scratch)
        return -ENOMEM;
    void *mp = kmap_page(e->phys);
    if (!mp) {
        page_free(scratch);
        return -ENOMEM;
    }
    memcpy(scratch, mp, count);
    kunmap_page(mp);
    int n = fs_pwrite_file(e->file, scratch, count, e->offset);
    page_free(scratch);
    if (n < 0)
        return -1;
    if (n < (int)count)
        return -1;
    if (page_ref_count(e->phys) <= 1) {
        e->dirty = 0;
        if (pc_dirty)
            pc_dirty--;
    }
    return 0;
}

static int pc_evict_one(void)
{
    list_head_t *pos;
    list_for_each(pos, &pc_lru) {
        pc_page_t *e = list_entry(pos, pc_page_t, lru);
        if (page_ref_count(e->phys) > 1)
            continue;          /* still mapped by a PTE */
        if (e->dirty && pc_writeback_entry(e) < 0)
            continue;
        pc_unlink_entry(e);
        return 1;
    }
    return 0;
}

static uint64_t pc_load_page(open_file_t *file, uint32_t offset)
{
    uint32_t size = 0;
    int have_size = (pc_file_size(file, &size) == 0);
    uint64_t phys = page_alloc_user_page();
    if (!phys)
        return 0;
    void *scratch = page_alloc(PAGE_SIZE);
    if (!scratch) {
        page_free_phys(phys);
        return 0;
    }
    memset(scratch, 0, PAGE_SIZE);
    if (!have_size || offset < size) {
        uint32_t want = PAGE_SIZE;
        if (have_size && size - offset < want)
            want = size - offset;
        int n = fs_pread_file(file, scratch, want, offset);
        if (n < 0) {
            page_free(scratch);
            page_free_phys(phys);
            return 0;
        }
        if (n < (int)want)
            memset(scratch + n, 0, want - (size_t)n);
    }
    void *mp = kmap_page(phys);
    if (!mp) {
        page_free(scratch);
        page_free_phys(phys);
        return 0;
    }
    memcpy(mp, scratch, PAGE_SIZE);
    kunmap_page(mp);
    page_free(scratch);
    return phys;
}

uint64_t pagecache_get_page(open_file_t *file, uint32_t offset)
{
    pc_ensure_init();
    if (!file || !file->path[0] || file->fs_id < 0)
        return 0;
    offset &= ~(uint32_t)(PAGE_SIZE - 1);
    pc_page_t *e = pc_find(file->fs_id, file->path, offset);
    if (e) {
        list_del(&e->lru);
        list_add_tail(&e->lru, &pc_lru);
        return e->phys;
    }
    if (pc_count >= PC_MAX_PAGES) {
        while (pc_count >= PC_MAX_PAGES && pc_evict_one()) { }
    }
    uint64_t phys = pc_load_page(file, offset);
    if (!phys)
        return 0;
    pc_page_t *n = (pc_page_t *)kalloc(sizeof(*n));
    if (!n) {
        page_free_phys(phys);
        return 0;
    }
    memset(n, 0, sizeof(*n));
    n->fs_id = file->fs_id;
    strncpy(n->path, file->path, sizeof(n->path) - 1);
    n->offset = offset;
    n->phys = phys;
    n->dirty = 0;
    n->file = fs_file_get(file);
    if (!n->file) {
        kfree(n);
        page_free_phys(phys);
        return 0;
    }
    uint32_t b = pc_hash_key(n->fs_id, n->path, n->offset);
    list_add_tail(&n->hash_node, &pc_hash[b]);
    list_add_tail(&n->lru, &pc_lru);
    pc_count++;
    return phys;
}

static int pc_eligible_name(const char *name)
{
    if (!name)
        return 0;
    /* Regular storage filesystems plus tmpfs/initramfs (tmpfs-backed root). */
    return !strcmp(name, "tmpfs") || !strcmp(name, "initramfs") ||
           !strcmp(name, "ext2") || !strcmp(name, "minix3") ||
           !strcmp(name, "fat") || !strcmp(name, "bootvol") ||
           !strcmp(name, "iso9660");
}

int pagecache_file_eligible(open_file_t *file)
{
    if (!pc_ready || !file || !file->path[0] || file->fs_id < 0 ||
        file->pipe || file->socket || file->event)
        return 0;
    fs_ops_t *ops = fs_get_ops(file->fs_id);
    if (!ops)
        return 0;
    if (!pc_eligible_name(fs_get_name(file->fs_id)))
        return 0;
    if (!ops->fstat || !ops->seek)
        return 0;
    /* Only regular files; directories and device nodes are not page-cached. */
    stat_t st;
    if (ops->fstat(file->file_private, &st) < 0 || st.type != DT_REG)
        return 0;
    return 1;
}

int pagecache_file_read(open_file_t *file, void *buf, size_t count)
{
    pc_ensure_init();
    if (!file || !buf || !count)
        return 0;
    uint32_t size = 0;
    if (pc_file_size(file, &size) < 0)
        return -1;
    int64_t off = file->offset;
    if (off < 0 || (uint64_t)off >= size)
        return 0;
    size_t avail = size - (uint32_t)off;
    if (count > avail)
        count = avail;
    size_t done = 0;
    while (done < count) {
        uint32_t pos = (uint32_t)(off + (int64_t)done);
        uint32_t page_off = pos & ~(uint32_t)(PAGE_SIZE - 1);
        uint32_t in_page = pos & (PAGE_SIZE - 1);
        uint32_t chunk = PAGE_SIZE - in_page;
        if (chunk > count - done)
            chunk = (uint32_t)(count - done);
        uint64_t phys = pagecache_get_page(file, page_off);
        if (!phys)
            return done ? (int)done : -ENOMEM;
        void *mp = kmap_page(phys);
        if (!mp)
            return done ? (int)done : -ENOMEM;
        memcpy((char *)buf + done, (char *)mp + in_page, chunk);
        kunmap_page(mp);
        done += chunk;
    }
    file->offset = off + (int64_t)done;
    pc_sync_file_offset(file);
    return (int)done;
}

int pagecache_file_write(open_file_t *file, const void *buf, size_t count)
{
    pc_ensure_init();
    if (!file || !buf || !count)
        return 0;
    int64_t off = file->offset;
    if (file->flags & O_APPEND) {
        uint32_t sz = 0;
        if (pc_file_size(file, &sz) == 0)
            off = sz;
    }
    if (off < 0 || (uint64_t)off + count > 0xFFFFFFFFULL)
        return -EFBIG;
    /* Write-through keeps the backing store authoritative for direct file
     * readers and makes fsync/msync/truncate ordering straightforward. */
    int n = fs_pwrite_file(file, buf, count, (uint32_t)off);
    if (n <= 0)
        return n;
    size_t done = 0;
    while (done < (size_t)n) {
        uint32_t pos = (uint32_t)off + (uint32_t)done;
        uint32_t page_off = pos & ~(uint32_t)(PAGE_SIZE - 1);
        uint32_t in_page = pos & (PAGE_SIZE - 1);
        uint32_t chunk = PAGE_SIZE - in_page;
        if (chunk > (size_t)n - done)
            chunk = (uint32_t)((size_t)n - done);
        pc_page_t *e = pc_find(file->fs_id, file->path, page_off);
        if (e) {
            void *mp = kmap_page(e->phys);
            if (mp) {
                memcpy((char *)mp + in_page, (const char *)buf + done, chunk);
                kunmap_page(mp);
                if (!e->dirty) {
                    e->dirty = 1;
                    pc_dirty++;
                }
            }
        }
        done += chunk;
    }
    file->offset = off + n;
    pc_sync_file_offset(file);
    return n;
}

int pagecache_writeback_file(open_file_t *file,
                             uint32_t off_start, uint32_t off_end)
{
    pc_ensure_init();
    if (!file || !file->path[0])
        return 0;
    if (off_end <= off_start)
        return 0;
    uint32_t first = off_start & ~(uint32_t)(PAGE_SIZE - 1);
    uint32_t last = off_end;
    int err = 0;
    for (int b = 0; b < PC_BUCKETS; b++) {
        list_head_t *pos, *tmp;
        list_for_each_safe(pos, tmp, &pc_hash[b]) {
            pc_page_t *e = list_entry(pos, pc_page_t, hash_node);
            if (e->fs_id != file->fs_id || strcmp(e->path, file->path) != 0)
                continue;
            if (e->offset < first || e->offset >= last)
                continue;
            if (e->dirty && pc_writeback_entry(e) < 0)
                err = -EIO;
        }
    }
    return err;
}

int pagecache_writeback_path(const char *path, int flush_dirty)
{
    (void)flush_dirty;
    pc_ensure_init();
    if (!path)
        return 0;
    int err = 0;
    for (int b = 0; b < PC_BUCKETS; b++) {
        list_head_t *pos, *tmp;
        list_for_each_safe(pos, tmp, &pc_hash[b]) {
            pc_page_t *e = list_entry(pos, pc_page_t, hash_node);
            if (strcmp(e->path, path) != 0)
                continue;
            if (e->dirty && pc_writeback_entry(e) < 0)
                err = -EIO;
        }
    }
    return err;
}

void pagecache_invalidate_path(const char *path, int flush_dirty)
{
    pc_ensure_init();
    if (!path)
        return;
    for (int b = 0; b < PC_BUCKETS; b++) {
        list_head_t *pos, *tmp;
        list_for_each_safe(pos, tmp, &pc_hash[b]) {
            pc_page_t *e = list_entry(pos, pc_page_t, hash_node);
            if (strcmp(e->path, path) != 0)
                continue;
            if (flush_dirty && e->dirty)
                (void)pc_writeback_entry(e);
            /* Drop the cache reference even if PTEs still map the page: the
             * mapping keeps its own reference and remains valid until
             * unmapped, while new lookups see the new/truncated inode. */
            pc_unlink_entry(e);
        }
    }
}

void pagecache_truncate(open_file_t *file)
{
    if (!file || !file->path[0])
        return;
    (void)pagecache_writeback_path(file->path, 1);
    pagecache_invalidate_path(file->path, 0);
}

void pagecache_punch_hole(open_file_t *file, uint32_t off, uint32_t len)
{
    pc_ensure_init();
    if (!file || !file->path[0] || !len)
        return;
    uint32_t first = off & ~(uint32_t)(PAGE_SIZE - 1);
    uint32_t end = off + len;
    if (end < off)
        end = 0xFFFFFFFFu;
    for (int b = 0; b < PC_BUCKETS; b++) {
        list_head_t *pos, *tmp;
        list_for_each_safe(pos, tmp, &pc_hash[b]) {
            pc_page_t *e = list_entry(pos, pc_page_t, hash_node);
            if (e->fs_id != file->fs_id || strcmp(e->path, file->path) != 0)
                continue;
            if (e->offset < first || e->offset >= end)
                continue;
            uint32_t start_in = off > e->offset ? off - e->offset : 0;
            uint32_t end_in = end < e->offset + PAGE_SIZE ? end - e->offset : PAGE_SIZE;
            if (end_in > PAGE_SIZE) end_in = PAGE_SIZE;
            if (end_in > start_in) {
                void *mp = kmap_page(e->phys);
                if (mp) {
                    memset((char *)mp + start_in, 0, end_in - start_in);
                    kunmap_page(mp);
                }
            }
            if (e->dirty) {
                e->dirty = 0;
                if (pc_dirty) pc_dirty--;
            }
            if (page_ref_count(e->phys) <= 1)
                pc_unlink_entry(e);
        }
    }
}

int pagecache_readahead(open_file_t *file, uint32_t offset, size_t count)
{
    pc_ensure_init();
    if (!file || !file->path[0] || !count)
        return 0;
    uint32_t start = offset & ~(uint32_t)(PAGE_SIZE - 1);
    uint64_t end64 = (uint64_t)start + count + PAGE_SIZE - 1;
    uint32_t end = end64 > 0xFFFFFFFFULL ? 0xFFFFFFFFu : (uint32_t)end64;
    /* Bound a single request so a huge readahead cannot exhaust RAM. */
    if (end - start > 256u * PAGE_SIZE)
        end = start + 256u * PAGE_SIZE;
    for (uint32_t p = start; p < end; p += PAGE_SIZE) {
        if (!pagecache_get_page(file, p))
            break;
    }
    return 0;
}

int pagecache_mincore(open_file_t *file, uint32_t offset)
{
    if (!file || !file->path[0])
        return 0;
    return pc_find(file->fs_id, file->path,
                   offset & ~(uint32_t)(PAGE_SIZE - 1)) != NULL;
}

int pagecache_phys_cached(uint64_t phys)
{
    return pc_find_phys(phys) != NULL;
}

void pagecache_mark_dirty_phys(uint64_t phys)
{
    pc_page_t *e = pc_find_phys(phys);
    if (e && !e->dirty) {
        e->dirty = 1;
        pc_dirty++;
    }
}

void pagecache_mark_clean_phys(uint64_t phys)
{
    pc_page_t *e = pc_find_phys(phys);
    if (e && e->dirty) {
        e->dirty = 0;
        if (pc_dirty) pc_dirty--;
    }
}

int pagecache_flush_all(void)
{
    pc_ensure_init();
    int err = 0;
    for (int b = 0; b < PC_BUCKETS; b++) {
        list_head_t *pos, *tmp;
        list_for_each_safe(pos, tmp, &pc_hash[b]) {
            pc_page_t *e = list_entry(pos, pc_page_t, hash_node);
            if (e->dirty && pc_writeback_entry(e) < 0)
                err = -EIO;
        }
    }
    return err;
}

uint32_t pagecache_pages(void)
{
    return pc_count;
}

uint32_t pagecache_dirty_pages(void)
{
    return pc_dirty;
}
