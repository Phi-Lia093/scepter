/* ============================================================================
 * Swap subsystem - partition/file backed anonymous page eviction
 *
 * One swap area is active at a time.  The area is a sequence of 4 KiB swap
 * slots stored through the 512-byte block layer:
 *   - block device / partition: bread/bwrite at sector offset;
 *   - regular file: VFS pread/pwrite through the same block cache.
 *
 * Page table encoding: a non-present PTE with bit 2 set (type SWAP) and the
 * slot index in bits 4..31 (see paging.h).  Evicting a clean anonymous page
 * writes it to a free slot, installs the swap entry and frees the physical
 * page.  The page fault handler calls swap_fault_in() for non-present PTEs.
 * ============================================================================ */

#include "mm/swap.h"
#include "mm/buddy.h"
#include "mm/hugepage.h"
#include "mm/highmem.h"
#include "mm/mm.h"
#include "mm/vma.h"
#include "paging.h"
#include "kernel/sched.h"
#include "driver/block/block.h"
#include "driver/block/part_mbr.h"
#include "driver/block/cache.h"
#include "fs/fs.h"
#include "fs/devfs.h"
#include "kernel/process.h"
#include "lib/printk.h"
#include "lib/string.h"
#include "errno.h"
#include <stddef.h>
#include <stdint.h>

#define SWAP_SECTORS_PER_PAGE (SWAP_PAGE_SIZE / 512u)

typedef enum { SWAP_NONE = 0, SWAP_BLOCK, SWAP_FILE } swap_kind_t;

typedef struct {
    swap_kind_t kind;
    int dev;                 /* block device prim_id (or file fd) */
    int part;                /* partition scnd_id */
    int fd;                  /* VFS fd for file swap */
    uint64_t start_sector;   /* block swap: sector base */
    uint64_t start_off;      /* file swap: byte offset of swap area */
    uint32_t slot_count;
    uint32_t free_count;
    uint32_t next_hint;
    char path[MAX_PATH_LEN];
} swap_state_t;

static swap_state_t sw;
static uint8_t *swap_volume;   /* bit per slot: 1 = allocated */
static uint32_t swap_volume_words;

int swap_is_active(void) { return sw.kind != SWAP_NONE; }
uint32_t swap_total_pages(void) { return sw.slot_count; }
uint32_t swap_free_pages(void) { return sw.free_count; }

uint64_t swap_used_pages(void)
{
    return sw.slot_count ? (uint64_t)(sw.slot_count - sw.free_count) : 0;
}

static int slot_alloc(void)
{
    uint32_t i;

    if (!swap_is_active() || sw.free_count == 0)
        return -1;
    for (i = 0; i < sw.slot_count; i++) {
        uint32_t s = (sw.next_hint + i) % sw.slot_count;
        if (!(swap_volume[s >> 3] & (1u << (s & 7)))) {
            swap_volume[s >> 3] |= (uint8_t)(1u << (s & 7));
            sw.free_count--;
            sw.next_hint = (s + 1) % sw.slot_count;
            return (int)s;
        }
    }
    return -1;
}

static void slot_free(uint32_t slot)
{
    if (slot >= sw.slot_count)
        return;
    if (swap_volume[slot >> 3] & (1u << (slot & 7))) {
        swap_volume[slot >> 3] &= (uint8_t)~(1u << (slot & 7));
        sw.free_count++;
    }
}

/* ---- backing I/O ------------------------------------------------------- */

static int swap_io(uint32_t slot, void *buf, int write)
{
    uint64_t sector, off;
    uint32_t i;
    uint8_t *b = (uint8_t *)buf;

    if (!swap_is_active() || slot >= sw.slot_count)
        return -1;

    if (sw.kind == SWAP_BLOCK) {
        sector = sw.start_sector + (uint64_t)slot * SWAP_SECTORS_PER_PAGE;
        for (i = 0; i < SWAP_SECTORS_PER_PAGE; i++) {
            int r;
            if (write)
                r = bwrite(sw.dev, sw.part, b + i * 512, (uint32_t)(sector + i), 1);
            else
                r = bread(sw.dev, sw.part, b + i * 512, (uint32_t)(sector + i), 1);
            if (r <= 0)
                return -1;
        }
        return 0;
    }

    off = sw.start_off + (uint64_t)slot * SWAP_PAGE_SIZE;
    if (write) {
        int w = fs_pwrite(sw.fd, b, SWAP_PAGE_SIZE, (uint32_t)off);
        return w == (int)SWAP_PAGE_SIZE ? 0 : -1;
    } else {
        int r = fs_pread(sw.fd, b, SWAP_PAGE_SIZE, (uint32_t)off);
        return r == (int)SWAP_PAGE_SIZE ? 0 : -1;
    }
}

int swap_read_page(uint32_t slot, void *buf)
{
    return swap_io(slot, buf, 0);
}

int swap_write_page(uint32_t slot, const void *buf)
{
    return swap_io(slot, (void *)buf, 1);
}

/* ---- signature validation ---------------------------------------------- */

static int swap_check_signature(const uint8_t *page)
{
    return memcmp(page + SWAP_PAGE_SIZE - SWAP_SIGNATURE_LEN,
                  SWAP_SIGNATURE, SWAP_SIGNATURE_LEN) == 0;
}

static int swap_area_start(const char *path, swap_kind_t *kind,
                           int *dev, int *part, int *fd, uint64_t *size)
{
    uint8_t type;
    int minor, devid;
    const partition_info_t *pi;
    const char *node = path;

    if (strncmp(node, "/dev/", 5) == 0)
        node += 5;
    if (devfs_resolve(node, &type, &devid, &minor) == 0 &&
        type == DT_BLKDEV) {
        /* Partition device nodes carry prim_id of the partition family and
         * scnd_id = partition number (1-4 primary, 5+ logical).  Raw disks
         * are prim_id 0-3 etc with minor 0. */
        *kind = SWAP_BLOCK;
        *dev = devid;
        *part = minor;
        if (minor > 0) {
            /* Partition block devices: prim_id base_prim+4+disk_idx; the
             * MBR table is indexed by disk index within the family. */
            int disk = (devid >= 4 && devid <= 7) ? devid - 4
                     : (devid >= 12 && devid <= 15) ? devid - 12 : -1;
            pi = mbr_get_partition_info(disk, minor);
            if (!pi)
                return -ENODEV;
            *size = (uint64_t)pi->lba_count * 512u;
        } else {
            *size = 0;
        }
        return 0;
    }

    return -ENODEV;
}

int swap_enable(const char *path)
{
    stat_t st;
    int fd;
    uint8_t *page;
    uint32_t i;
    uint64_t pages;

    if (!path || !*path)
        return -EINVAL;
    if (swap_is_active())
        return -EBUSY;
    if (strlen(path) >= MAX_PATH_LEN)
        return -ENAMETOOLONG;

    /* Resolve block device nodes directly: devfs lookup does not require
     * /dev to be mounted, and block devices need no VFS stat. */
    {
        uint8_t node_type;
        int node_dev, node_minor;
        const char *node_path = path;
        if (strncmp(node_path, "/dev/", 5) == 0)
            node_path += 5;
        if (devfs_resolve(node_path, &node_type, &node_dev, &node_minor) == 0 &&
            node_type == DT_BLKDEV) {
            st.type = DT_BLKDEV;
            st.size = 0;
            } else {
            int sr = fs_stat(path, &st);
            if (sr != 0) {
                return -ENOENT;
            }
        }
    }

    page = (uint8_t *)page_alloc(SWAP_PAGE_SIZE);
    if (!page)
        return -ENOMEM;

    if (st.type == DT_REG) {
        if (st.size < SWAP_PAGE_SIZE || (st.size % SWAP_PAGE_SIZE) != 0) {
            page_free(page);
            return -EINVAL;
        }
        fd = fs_open(path, O_RDONLY, 0);
        if (fd < 0) {
            page_free(page);
            return -EACCES;
        }
        if (fs_pread(fd, page, SWAP_PAGE_SIZE, st.size - SWAP_PAGE_SIZE) !=
                (int)SWAP_PAGE_SIZE || !swap_check_signature(page)) {
            fs_close(fd);
            page_free(page);
            return -EINVAL;
        }
        fs_close(fd);

        fd = fs_open(path, O_RDWR, 0);
        if (fd < 0) {
            page_free(page);
            return -EACCES;
        }
        pages = st.size / SWAP_PAGE_SIZE;
        if (pages > SWAP_MAX_SLOTS)
            pages = SWAP_MAX_SLOTS;
        sw.kind = SWAP_FILE;
        sw.dev = 0;
        sw.part = 0;
        sw.fd = fd;
        sw.start_sector = 0;
        sw.start_off = 0;
        sw.slot_count = (uint32_t)pages;
        sw.free_count = (uint32_t)pages;
        sw.next_hint = 0;
        memset(sw.path, 0, sizeof(sw.path));
        strncpy(sw.path, path, sizeof(sw.path) - 1);
        swap_volume_words = (sw.slot_count + 7u) / 8u;
        swap_volume = (uint8_t *)page_alloc(swap_volume_words);
        if (!swap_volume) {
            fs_close(fd);
            sw.kind = SWAP_NONE;
            page_free(page);
            return -ENOMEM;
        }
        memset(swap_volume, 0, swap_volume_words);
        page_free(page);
        printk("[SWAP] enabled file %s: %u pages (%u KiB)\n",
               path, sw.slot_count, sw.slot_count * 4u);
        return 0;
    }

    if (st.type == DT_BLKDEV) {
        swap_kind_t kind;
        int dev = -1, part = -1, fd2 = -1;
        uint64_t size = 0;
        int r = swap_area_start(path, &kind, &dev, &part, &fd2, &size);
        (void)kind; (void)fd2;
        if (r < 0) {
            page_free(page);
            return r;
        }

        if (size == 0) {
            page_free(page);
            return -EINVAL;
        }
        pages = size / SWAP_PAGE_SIZE;
        if (pages > SWAP_MAX_SLOTS)
            pages = SWAP_MAX_SLOTS;
        if (pages == 0) {
            page_free(page);
            return -EINVAL;
        }
        /* Read the last candidate page to validate the signature. */
        {
            uint32_t s;
            uint8_t *b = page;
            for (i = 0; i < SWAP_SECTORS_PER_PAGE; i++) {
                s = (uint32_t)((size / 512u) - SWAP_SECTORS_PER_PAGE + i);
                if (bread(dev, part, b + i * 512, s, 1) <= 0) {
                    page_free(page);
                    return -EIO;
                }
            }
            if (!swap_check_signature(page)) {
                page_free(page);
                return -EINVAL;
            }
        }
        sw.kind = SWAP_BLOCK;
        sw.dev = dev;
        sw.part = part;
        sw.fd = -1;
        sw.start_sector = 0;
        sw.start_off = 0;
        sw.slot_count = (uint32_t)pages;
        sw.free_count = (uint32_t)pages;
        sw.next_hint = 0;
        memset(sw.path, 0, sizeof(sw.path));
        strncpy(sw.path, path, sizeof(sw.path) - 1);
        swap_volume_words = (sw.slot_count + 7u) / 8u;
        swap_volume = (uint8_t *)page_alloc(swap_volume_words);
        if (!swap_volume) {
            sw.kind = SWAP_NONE;
            page_free(page);
            return -ENOMEM;
        }
        memset(swap_volume, 0, swap_volume_words);
        page_free(page);
        printk("[SWAP] enabled block %s: %u pages (%u KiB)\n",
               path, sw.slot_count, sw.slot_count * 4u);
        return 0;
    }

    page_free(page);
    return -EINVAL;
}

int swap_disable(const char *path)
{
    uint32_t i;

    if (!swap_is_active())
        return -EINVAL;
    if (path && *path && strcmp(path, sw.path) != 0)
        return -EINVAL;
    if (swap_used_pages() != 0)
        return -EBUSY;

    if (sw.kind == SWAP_FILE && sw.fd >= 0)
        fs_close(sw.fd);
    if (swap_volume) {
        page_free(swap_volume);
        swap_volume = NULL;
    }
    for (i = 0; i < sw.slot_count; i++)
        slot_free(i);
    sw.kind = SWAP_NONE;
    sw.slot_count = 0;
    sw.free_count = 0;
    printk("[SWAP] disabled %s\n", sw.path);
    return 0;
}

/* ---- eviction / fault-in ------------------------------------------------ */

/* Evict one anonymous page of the current task.  The page is written to a
 * swap slot and the PTE replaced by a swap entry; the physical page is
 * released.  Returns 1 on success, 0 if no candidate was found. */
int swap_reclaim_one_page(void)
{
    task_struct_t *task = current;
    uint8_t *page;
    list_head_t *pos;
    int slot = -1;

    if (!swap_is_active() || sw.free_count == 0 || !task)
        return 0;

    page = (uint8_t *)page_alloc(SWAP_PAGE_SIZE);
    if (!page)
        return 0;

    list_for_each(pos, &task->mm->vma_list) {
        vma_t *vma = list_entry(pos, vma_t, list);
        if (vma->vm_type != VMA_MMAP || vma->vm_shared ||
            (vma->vm_flags & (VM_IO | VM_LOCKED | VM_SHARED)))
            continue;
        if (vma->vm_file || vma->vm_fd >= 0)
            continue;
        for (uint32_t a = vma->vm_start; a < vma->vm_end; a += PAGE_SIZE) {
            uint64_t phys;
            uint32_t flags;
            void *kmap;

            if (!mmu_user_lookup(task, a, &phys, &flags))
                continue;
            if (page_ref_count(phys) != 1 || hugepage_is_phys(phys))
                continue;             /* shared/COW/hugepage: skip */
            slot = slot_alloc();
            if (slot < 0)
                goto out;
            kmap = kmap_page(phys);
            if (!kmap) {
                slot_free((uint32_t)slot);
                goto out;
            }
            memcpy(page, kmap, SWAP_PAGE_SIZE);
            kunmap_page(kmap);
            if (swap_write_page((uint32_t)slot, page) < 0) {
                slot_free((uint32_t)slot);
                goto out;
            }
            if (mmu_user_set_swap(task, a, (uint32_t)slot) < 0) {
                slot_free((uint32_t)slot);
                goto out;
            }
            page_free_phys(phys);
            page_free(page);
            return 1;
        }
    }

out:
    page_free(page);
    return 0;
}

int swap_fault_in(uint32_t vaddr)
{
    task_struct_t *task = current;
    uint32_t slot;
    uint64_t phys;
    void *kmap;
    uint8_t *page;
    uint32_t addr = vaddr & ~(PAGE_SIZE - 1u);

    if (!task || !mmu_user_get_swap(task, addr, &slot))
        return 0;
    if (!swap_is_active() || slot >= sw.slot_count)
        return 0;

    page = (uint8_t *)page_alloc(SWAP_PAGE_SIZE);
    if (!page)
        return 0;
    if (swap_read_page(slot, page) < 0) {
        page_free(page);
        return 0;
    }
    phys = page_alloc_user_page();
    if (!phys) {
        page_free(page);
        return 0;
    }
    kmap = kmap_page(phys);
    if (!kmap) {
        page_free_phys(phys);
        page_free(page);
        return 0;
    }
    memcpy(kmap, page, SWAP_PAGE_SIZE);
    kunmap_page(kmap);
    page_free(page);

    if (mmu_map_user(task, addr, phys, 0x7u) < 0) {
        page_free_phys(phys);
        return 0;
    }
    slot_free(slot);
    return 1;
}
