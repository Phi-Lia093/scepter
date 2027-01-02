/* ============================================================================
 * Executable Loader
 *
 * Only ELF32 (i386) executables are supported; the historical flat
 * (header-less RWX blob) format has been removed.
 *
 * All memory mapping goes through the mmu_* API (paging.h) and the VMA
 * layer.  Format dispatch is done in load_binary().
 *
 * ELF loading policy (initial implementation):
 *   - ET_EXEC (fixed load addresses) only.
 *   - Every PT_LOAD segment is mapped eagerly, page by page.  A page that is
 *     covered by several segments (a segment-boundary page) is allocated and
 *     mapped ONCE, with the union of those segments' permissions; standalone
 *     .text/.rodata pages stay non-writable.
 *   - One VMA per segment preserves the segment's own permissions for the
 *     page-fault handler.  Overlapping VMAs are safe because
 *     mmu_free_user_pages clears each PTE after freeing the page.
 * ============================================================================ */

#include "kernel/elf.h"
#include "kernel/exec.h"
#include "kernel/sched.h"
#include "paging.h"
#include "mm/buddy.h"
#include "mm/highmem.h"
#include "mm/slab.h"
#include "mm/vma.h"
#include "fs/fs.h"
#include "lib/printk.h"
#include "lib/string.h"
#include "errno.h"

#define PAGE_SIZE 4096
#define PAGE_ALIGN_DOWN(addr) ((uintptr_t)(addr) & ~((uintptr_t)PAGE_SIZE - 1))
#define PAGE_ALIGN_UP(addr)   (((uintptr_t)(addr) + (uintptr_t)PAGE_SIZE - 1) \
                               & ~((uintptr_t)PAGE_SIZE - 1))

/* Upper bound on the program-header count, so a hostile header cannot make
 * us read unbounded amounts of data. */
#define ELF_MAX_PHDRS 256

/* ============================================================================
 * ELF loader
 *
 * Strategy: segments that share a 4 KB page are grouped into page-aligned
 * regions purely so each virtual page is allocated and mapped EXACTLY ONCE
 * (a boundary page between two segments must not be double-mapped).  PTE
 * permissions are the union of the segments that cover the specific page;
 * standalone .text/.rodata pages stay non-writable.
 *
 * VMAs are created per SEGMENT (not per region) so each segment's own
 * permissions are preserved for the page-fault handler.  Segment VMAs may
 * overlap on a shared boundary page; the exec/exit teardown is safe because
 * mmu_free_user_pages clears each PTE after freeing the page, so a page
 * is never freed twice.
 * ============================================================================ */

/* One validated PT_LOAD segment (native widths). */
typedef struct {
    uintptr_t vaddr;    /* segment virtual address                */
    uintptr_t filesz;   /* bytes backed by the file               */
    uintptr_t memsz;    /* bytes in memory (>= filesz; .bss tail) */
    uintptr_t offset;   /* file offset of the segment             */
    uint32_t  flags;    /* PF_R / PF_W / PF_X                     */
} elf_seg_t;

/* A page-aligned union of one or more adjacent/overlapping segments, used
 * only as the set of pages that must be mapped (each page exactly once). */
typedef struct {
    uintptr_t lo;       /* page-aligned start             */
    uintptr_t hi;       /* page-aligned end (exclusive)   */
} elf_region_t;

/**
 * elf_load_common - map a set of validated PT_LOAD segments.
 *
 * @param segs  Array of segments (sorted in place by vaddr)
 * @param nsegs Number of segments
 * @return 0 on success, -errno on failure
 */
static int elf_load_common(struct task_struct *task, int fd,
                           elf_seg_t *segs, uint32_t nsegs,
                           exec_image_t *img)
{
    /* Sort segments by vaddr (insertion sort; nsegs is tiny). */
    for (uint32_t i = 1; i < nsegs; i++) {
        elf_seg_t key = segs[i];
        uint32_t j = i;
        while (j > 0 && segs[j - 1].vaddr > key.vaddr) {
            segs[j] = segs[j - 1];
            j--;
        }
        segs[j] = key;
    }

    /* Merge page-aligned ranges into regions. */
    elf_region_t *regions = (elf_region_t *)kalloc(nsegs * sizeof(elf_region_t));
    if (!regions)
        return -ENOMEM;
    uint32_t nregions = 0;

    for (uint32_t i = 0; i < nsegs; i++) {
        uintptr_t r_lo = PAGE_ALIGN_DOWN(segs[i].vaddr);
        uintptr_t r_hi = PAGE_ALIGN_UP(segs[i].vaddr + segs[i].memsz);
        if (nregions > 0 && r_lo <= regions[nregions - 1].hi) {
            if (r_hi > regions[nregions - 1].hi)
                regions[nregions - 1].hi = r_hi;
        } else {
            regions[nregions].lo = r_lo;
            regions[nregions].hi = r_hi;
            nregions++;
        }
    }

    /* Map every region once: each page is allocated and mapped a single
     * time even when two segments share a page (segment boundary pages). */
    /* Bound total image size: eager allocation must respect RLIMIT_AS and a
     * sane per-image cap (prevents an unprivileged OOM via giant p_memsz). */
    {
        uint64_t total = 0;
        for (uint32_t r = 0; r < nregions; r++)
            total += (uint64_t)(regions[r].hi - regions[r].lo);
        if (total > (48ULL << 20) ||
            (task->rlimit_cur[RLIMIT_AS] != RLIM_INFINITY &&
             total + task->mm->total_vm > task->rlimit_cur[RLIMIT_AS])) {
            kfree(regions);
            return -ENOMEM;
        }
    }

    uintptr_t min_vaddr = UINTPTR_MAX;
    uintptr_t max_end   = 0;
    vma_t *last_vma = NULL;
    void *scratch = page_alloc(PAGE_SIZE);
    if (!scratch) {
        kfree(regions);
        return -ENOMEM;
    }

    for (uint32_t r = 0; r < nregions; r++) {
        uintptr_t lo = regions[r].lo;
        uintptr_t hi = regions[r].hi;

        for (uintptr_t cur = lo; cur < hi; cur += PAGE_SIZE) {
            uint64_t phys = page_alloc_user_page();
            if (!phys) {
                page_free(scratch);
                kfree(regions);
                return -ENOMEM;
            }
            task->mm->total_vm += PAGE_SIZE;

            /* Zero the whole page: this fills the pre-segment gap, the
             * p_filesz..p_memsz holes (.bss) and any unused tail. */
            memset(scratch, 0, PAGE_SIZE);

            /* Copy every segment's file-backed bytes that fall in this page. */
            for (uint32_t i = 0; i < nsegs; i++) {
                elf_seg_t *s = &segs[i];
                uintptr_t s_end = s->vaddr + s->filesz;
                if (s_end <= cur || s->vaddr >= cur + PAGE_SIZE)
                    continue;   /* this segment does not reach this page */

                uintptr_t f_lo = (s->vaddr > cur) ? s->vaddr : cur;
                uintptr_t f_hi = (s_end < cur + PAGE_SIZE) ? s_end
                                                           : (cur + PAGE_SIZE);
                if (f_hi <= f_lo)
                    continue;

                char *dst = (char *)scratch + (f_lo - cur);
                uintptr_t cnt  = f_hi - f_lo;
                uintptr_t foff = s->offset + (f_lo - s->vaddr);
                uintptr_t done = 0;
                while (done < cnt) {
                    int n = fs_pread(fd, dst + done, cnt - done,
                                     (uint32_t)(foff + done));
                    if (n <= 0) {
                        page_free_phys(phys);
                        page_free(scratch);
                        kfree(regions);
                        return -EIO;
                    }
                    done += n;
                }
            }

            /* PTE permissions = union of the segments whose memory image
             * covers THIS page.  A page truly shared by a read-only and a
             * writable segment becomes writable (as on Linux), but pages
             * only covered by .text/.rodata stay non-writable. */
            uint32_t page_flags = 0;
            for (uint32_t i = 0; i < nsegs; i++) {
                if (segs[i].vaddr < cur + PAGE_SIZE &&
                    segs[i].vaddr + segs[i].memsz > cur)
                    page_flags |= segs[i].flags;
            }
            uint32_t pte_flags = 0x5;    /* Present | User */
            if (page_flags & PF_W)
                pte_flags |= 0x2;        /* Read/Write */
            if (!(page_flags & PF_X) && paging_nx_enabled())
                pte_flags |= PTE_NX_FLAG;

            void *map = kmap_page(phys);
            if (!map) {
                page_free_phys(phys);
                page_free(scratch);
                kfree(regions);
                return -ENOMEM;
            }
            memcpy(map, scratch, PAGE_SIZE);
            kunmap_page(map);

            if (mmu_map_user(task, cur, phys, pte_flags) < 0) {
                page_free_phys(phys);
                page_free(scratch);
                kfree(regions);
                return -ENOMEM;
            }

            /* Build non-overlapping, page-granular code VMAs using the same
             * per-page union of segment permissions as the PTE.  Coalesce
             * adjacent pages with identical flags.  Per-segment VMAs would
             * overlap at segment-boundary pages and "first VMA wins" lookups
             * would then apply the wrong permissions (e.g. to a COW .bss
             * page shared with the preceding read-only segment). */
            uint32_t vm_flags = VM_READ;
            if (page_flags & PF_W)
                vm_flags |= VM_WRITE;
            if (page_flags & PF_X)
                vm_flags |= VM_EXEC;

            if (last_vma && last_vma->vm_end == cur &&
                last_vma->vm_flags == vm_flags) {
                last_vma->vm_end += PAGE_SIZE;
            } else {
                vma_t *vma = vma_create(cur, cur + PAGE_SIZE, vm_flags,
                                        VMA_CODE);
                if (!vma) {
                    page_free(scratch);
                    kfree(regions);
                    return -ENOMEM;
                }
                vma_insert(task, vma);
                last_vma = vma;
            }
        }

        if (lo < min_vaddr)
            min_vaddr = lo;
        if (hi > max_end)
            max_end = hi;
    }

    page_free(scratch);
    kfree(regions);

    if (max_end == 0)
        return -ENOEXEC;                 /* no loadable segment */

    img->code_start = min_vaddr;
    img->code_end   = max_end;
    img->brk_start  = max_end;
    if (img->brk_start < USER_HEAP_START)
        img->brk_start = USER_HEAP_START;
    return 0;
}

/* Load one ELF image.  For ET_DYN, dyn_base is the chosen load bias.  When
 * interp_path is non-NULL, a PT_INTERP path is copied out for the caller. */
static int elf32_load_at(struct task_struct *task, int fd, uint32_t file_size,
                         exec_image_t *img, uintptr_t dyn_base,
                         char *interp_path, size_t interp_path_size)
{
    Elf32_Ehdr ehdr;

    if (interp_path && interp_path_size)
        interp_path[0] = '\0';

    if (fs_pread(fd, &ehdr, sizeof(ehdr), 0) != (int)sizeof(ehdr))
        return -ENOEXEC;
    if (ehdr.e_type != ET_EXEC && ehdr.e_type != ET_DYN)
        return -ENOEXEC;
    if (ehdr.e_ehsize < sizeof(ehdr))
        return -ENOEXEC;
    if (ehdr.e_phentsize < sizeof(Elf32_Phdr))
        return -ENOEXEC;
    if (ehdr.e_phnum == 0 || ehdr.e_phnum > ELF_MAX_PHDRS)
        return -ENOEXEC;
    if ((uint64_t)ehdr.e_phoff + (uint64_t)ehdr.e_phnum * ehdr.e_phentsize >
        file_size)
        return -ENOEXEC;

    uintptr_t load_bias = 0;
    if (ehdr.e_type == ET_DYN) {
        if (dyn_base & (PAGE_SIZE - 1))
            return -EINVAL;
        load_bias = dyn_base;
    }

    elf_seg_t *segs = (elf_seg_t *)kalloc(ehdr.e_phnum * sizeof(elf_seg_t));
    if (!segs)
        return -ENOMEM;
    uint32_t nsegs = 0;

    for (uint16_t i = 0; i < ehdr.e_phnum; i++) {
        Elf32_Phdr ph;
        uint32_t off = (uint32_t)((uint64_t)ehdr.e_phoff +
                                  (uint64_t)i * ehdr.e_phentsize);
        if (fs_pread(fd, &ph, sizeof(ph), off) != (int)sizeof(ph)) {
            kfree(segs);
            return -ENOEXEC;
        }

        if (ph.p_type == PT_INTERP && interp_path &&
            interp_path_size > 0) {
            if (ph.p_filesz == 0 || ph.p_filesz >= interp_path_size ||
                (uint64_t)ph.p_offset + ph.p_filesz > file_size) {
                kfree(segs);
                return -ENOEXEC;
            }
            if (fs_pread(fd, interp_path, ph.p_filesz, ph.p_offset) !=
                (int)ph.p_filesz) {
                kfree(segs);
                return -ENOEXEC;
            }
            interp_path[ph.p_filesz] = '\0';
            continue;
        }

        if (ph.p_type != PT_LOAD || ph.p_memsz == 0)
            continue;

        uintptr_t vaddr = load_bias + (uintptr_t)ph.p_vaddr;
        if (vaddr < load_bias) {
            kfree(segs);
            return -ENOEXEC;
        }

        /* Range sanity: the biased segment must fit in user space and its
         * file image must lie inside the executable. */
        if (ph.p_filesz > ph.p_memsz ||
            (uint64_t)vaddr + ph.p_memsz >
                (uint64_t)(USER_STACK_TOP - USER_STACK_SIZE) ||
            (uint64_t)ph.p_offset + ph.p_filesz > file_size) {
            kfree(segs);
            return -ENOEXEC;
        }

        segs[nsegs].vaddr  = vaddr;
        segs[nsegs].filesz = ph.p_filesz;
        segs[nsegs].memsz  = ph.p_memsz;
        segs[nsegs].offset = ph.p_offset;
        segs[nsegs].flags  = ph.p_flags;
        nsegs++;
    }

    int ret = elf_load_common(task, fd, segs, nsegs, img);

    if (ret == 0) {
        uint32_t ph_end = ehdr.e_phoff +
                          (uint32_t)ehdr.e_phnum * ehdr.e_phentsize;

        img->entry = ehdr.e_entry + load_bias;
        img->main_entry = img->entry;
        img->interp_base = 0;
        img->load_base = (ehdr.e_type == ET_DYN) ? load_bias : 0;
        img->phent = ehdr.e_phentsize;
        img->phnum = ehdr.e_phnum;
        img->phdr  = 0;

        /* AT_PHDR must point at the program-header table as mapped in the
         * process image.  Usually it is part of the first PT_LOAD. */
        for (uint32_t i = 0; i < nsegs; i++) {
            if (ehdr.e_phoff >= segs[i].offset &&
                ph_end <= segs[i].offset + segs[i].filesz) {
                img->phdr = segs[i].vaddr +
                            (ehdr.e_phoff - segs[i].offset);
                break;
            }
        }
    }

    kfree(segs);
    return ret;
}

/**
 * elf_check_header - validate the ELF header + program-header table of the
 * file at fd.  No memory is mapped, so this can be called before the old
 * process image is torn down.
 * @return 0 on success, -ENOEXEC on any invalid/unsupported field
 */
static int elf_check_header(int fd, uint32_t file_size)
{
    uint8_t ident[EI_NIDENT];

    if (fs_pread(fd, ident, sizeof(ident), 0) != (int)sizeof(ident))
        return -ENOEXEC;
    if (ident[EI_MAG0] != ELFMAG0 || ident[EI_MAG1] != ELFMAG1 ||
        ident[EI_MAG2] != ELFMAG2 || ident[EI_MAG3] != ELFMAG3)
        return -ENOEXEC;
    if (ident[EI_DATA] != ELFDATA2LSB)
        return -ENOEXEC;
    if (ident[EI_VERSION] != EV_CURRENT)
        return -ENOEXEC;
    if (ident[EI_CLASS] != ELFCLASS32) {
        printk("[EXEC] wrong ELF class %u (native is %d)\n",
               ident[EI_CLASS], ELFCLASS32);
        return -ENOEXEC;
    }

    Elf32_Ehdr ehdr;
    if (fs_pread(fd, &ehdr, sizeof(ehdr), 0) != (int)sizeof(ehdr))
        return -ENOEXEC;
    if (ehdr.e_type != ET_EXEC && ehdr.e_type != ET_DYN)
        return -ENOEXEC;
    if (ehdr.e_ehsize < sizeof(ehdr))
        return -ENOEXEC;
    if (ehdr.e_phentsize < sizeof(Elf32_Phdr))
        return -ENOEXEC;
    if (ehdr.e_phnum == 0 || ehdr.e_phnum > ELF_MAX_PHDRS)
        return -ENOEXEC;
    if (ehdr.e_phoff + (uint64_t)ehdr.e_phnum * ehdr.e_phentsize > file_size)
        return -ENOEXEC;
    return 0;
}

static int load_elf(struct task_struct *task, int fd, uint32_t file_size,
                    exec_image_t *img)
{
    int ret = elf_check_header(fd, file_size);
    if (ret < 0)
        return ret;

    char interp[MAX_PATH_LEN];
    exec_image_t main_img;
    ret = elf32_load_at(task, fd, file_size, &main_img, USER_TEXT_START,
                        interp, sizeof(interp));
    if (ret < 0)
        return ret;

    if (interp[0]) {
        if (interp[0] != '/')
            return -ENOEXEC;

        stat_t ist;
        int ifd = fs_open_exec(interp, &ist);
        if (ifd < 0)
            return -ENOENT;

        int isize = fs_seek(ifd, 0, SEEK_END);
        if (isize <= 0) {
            fs_close(ifd);
            return -ENOEXEC;
        }
        fs_seek(ifd, 0, SEEK_SET);

        exec_image_t interp_img;
        ret = elf32_load_at(task, ifd, (uint32_t)isize, &interp_img,
                            USER_INTERP_START, NULL, 0);
        fs_close(ifd);
        if (ret < 0)
            return ret;

        main_img.entry = interp_img.entry;
        main_img.interp_base = interp_img.load_base;
        printk("[EXEC] interpreter %s base=0x%08x entry=0x%08x\n",
               interp, main_img.interp_base, main_img.entry);
    }

    *img = main_img;
    return 0;
}

/* ============================================================================
 * Format detection / dispatch
 * ============================================================================ */

/* ============================================================================
 * Legacy i386 a.out (OMAGIC/NMAGIC/ZMAGIC/QMAGIC) support.
 * ============================================================================ */
struct aout_exec_user {
    uint32_t a_info;
    uint32_t a_text, a_data, a_bss, a_syms, a_entry;
    uint32_t a_trsize, a_drsize;
};

#define AOUT_OMAGIC 0x0107u
#define AOUT_NMAGIC 0x0108u
#define AOUT_ZMAGIC 0x010bu
#define AOUT_QMAGIC 0x00ccu

static int aout_info(const struct aout_exec_user *e, uint32_t *txtaddr,
                     uint32_t *txtoff, uint32_t *dataddr, uint32_t *datoff)
{
    uint32_t magic = e->a_info & 0xffffu;
    if (magic != AOUT_OMAGIC && magic != AOUT_NMAGIC &&
        magic != AOUT_ZMAGIC && magic != AOUT_QMAGIC)
        return -1;
    *txtaddr = (magic == AOUT_QMAGIC) ? 0x1000u : 0u;
    *txtoff  = (magic == AOUT_ZMAGIC) ? 0x400u :
               (magic == AOUT_QMAGIC) ? 0u : 0x20u;
    if (magic == AOUT_OMAGIC) {
        *dataddr = *txtaddr + e->a_text;
    } else {
        uint32_t end = *txtaddr + e->a_text;
        *dataddr = (end + 1023u) & ~1023u;
    }
    *datoff = *txtoff + e->a_text;
    return 0;
}

static int aout_check_header(int fd, uint32_t file_size)
{
    struct aout_exec_user e;
    if (file_size < sizeof(e) ||
        fs_pread(fd, &e, sizeof(e), 0) != (int)sizeof(e))
        return -ENOEXEC;
    uint32_t ta, to, da, doff;
    if (aout_info(&e, &ta, &to, &da, &doff) < 0)
        return -ENOEXEC;
    if (e.a_text == 0 || e.a_data > (48u << 20) ||
        e.a_bss > (48u << 20) || e.a_text > (48u << 20))
        return -ENOEXEC;
    if ((uint64_t)e.a_text + e.a_data + e.a_bss > (48u << 20))
        return -ENOEXEC;
    if ((uint64_t)to + e.a_text > file_size ||
        (uint64_t)doff + e.a_data > file_size)
        return -ENOEXEC;
    if ((uint64_t)da + e.a_data + e.a_bss > (uint64_t)(USER_STACK_TOP - USER_STACK_SIZE) ||
        e.a_entry >= USER_STACK_TOP)
        return -ENOEXEC;
    if (e.a_entry < ta ||
        e.a_entry >= ta + e.a_text + e.a_data + e.a_bss)
        return -ENOEXEC;
    return 0;
}

static int load_aout(struct task_struct *task, int fd, uint32_t file_size,
                     exec_image_t *img)
{
    struct aout_exec_user e;
    if (file_size < sizeof(e) ||
        fs_pread(fd, &e, sizeof(e), 0) != (int)sizeof(e))
        return -ENOEXEC;
    uint32_t ta, to, da, doff;
    if (aout_info(&e, &ta, &to, &da, &doff) < 0)
        return -ENOEXEC;
    if (aout_check_header(fd, file_size) < 0)
        return -ENOEXEC;
    elf_seg_t segs[2];
    memset(segs, 0, sizeof(segs));
    segs[0].vaddr = ta;
    segs[0].filesz = e.a_text;
    segs[0].memsz = e.a_text;
    segs[0].offset = to;
    segs[0].flags = 5u;       /* PF_R | PF_X */
    segs[1].vaddr = da;
    segs[1].filesz = e.a_data;
    segs[1].memsz = e.a_data + e.a_bss;
    segs[1].offset = doff;
    segs[1].flags = 7u;       /* PF_R | PF_W | PF_X (traditional a.out data) */
    int r = elf_load_common(task, fd, segs, 2, img);
    if (r < 0) return r;
    img->entry = e.a_entry;
    img->main_entry = e.a_entry;
    img->interp_base = 0;
    img->load_base = 0;
    img->phdr = 0; img->phent = 0; img->phnum = 0;
    printk("[EXEC] %s: a.out image magic=0x%x entry=0x%x\n",
           task->name, e.a_info & 0xffffu, e.a_entry);
    return 0;
}

/**
 * exec_format_check - cheap pre-flight check that the file at fd is a
 * loadable executable.  Only ELF32 headers are accepted.  Call this BEFORE
 * tearing down the old process image, so a malformed/foreign executable
 * fails without destroying the caller's memory.
 * @return 0 if the file is a loadable ELF, -errno otherwise
 */
int exec_format_check(int fd, uint32_t file_size)
{
    uint8_t magic[4];
    int n = fs_pread(fd, magic, sizeof(magic), 0);
    if (n < 0)
        return -EIO;

    if (n != 4) return -ENOEXEC;
    if (magic[0] == ELFMAG0 && magic[1] == ELFMAG1 &&
        magic[2] == ELFMAG2 && magic[3] == ELFMAG3)
        return elf_check_header(fd, file_size);

    uint32_t info = 0;
    if (fs_pread(fd, &info, sizeof(info), 0) == (int)sizeof(info)) {
        uint32_t m = info & 0xffffu;
        if (m == AOUT_OMAGIC || m == AOUT_NMAGIC ||
            m == AOUT_ZMAGIC || m == AOUT_QMAGIC)
            return aout_check_header(fd, file_size);
    }
    return -ENOEXEC;
}

/**
 * load_binary - load an executable image into a task's freshly-cleared user
 * address space (the caller has already freed the old image).  Maps all
 * segments/pages, creates the VMAs and fills *img.
 * @param task       Target task (page tables already initialized)
 * @param fd         Open file descriptor, positioned at offset 0
 * @param file_size  File size in bytes
 * @param img        Out: entry + memory region bounds
 * @return 0 on success, -errno (ENOEXEC/ENOMEM/EIO) on failure
 */
int load_binary(struct task_struct *task, int fd, uint32_t file_size,
                exec_image_t *img)
{
    uint8_t magic[4];
    int n = fs_pread(fd, magic, sizeof(magic), 0);
    if (n < 0)
        return -EIO;

    if (n == 4 && magic[0] == ELFMAG0 && magic[1] == ELFMAG1 &&
        magic[2] == ELFMAG2 && magic[3] == ELFMAG3) {
        printk("[EXEC] %s: ELF image\n", task->name);
        return load_elf(task, fd, file_size, img);
    }
    uint32_t info = 0;
    if (n == 4 && fs_pread(fd, &info, sizeof(info), 0) == (int)sizeof(info)) {
        uint32_t m = info & 0xffffu;
        if (m == AOUT_OMAGIC || m == AOUT_NMAGIC ||
            m == AOUT_ZMAGIC || m == AOUT_QMAGIC)
            return load_aout(task, fd, file_size, img);
    }
    printk("[EXEC] %s: unrecognized executable format\n", task->name);
    return -ENOEXEC;
}
