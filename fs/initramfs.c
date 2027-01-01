/* ============================================================================
 * initramfs - load a gzip-compressed cpio archive as the initial root
 *
 * The boot loader hands a raw blob (gzip stream, RFC 1952) to the kernel via
 * boot_info.initramfs_addr/size.  initramfs_init() decompresses it and
 * extracts a newc-style cpio archive (070701/070702) into a tmpfs-backed
 * in-memory filesystem registered as "initramfs".  It is mounted at "/" so
 * /init, /bin/sh, /bin/mount, /etc/... are available before any disk root.
 *
 * Compression is pluggable: only gzip is recognized now; gzip_decompress()
 * is the first entry of a small dispatch table so xz/lz4/zstd can be added
 * without touching the cpio parser.
 * ============================================================================ */

#include "fs/initramfs.h"
#include "fs/fs.h"
#include "fs/tmpfs.h"
#include "lib/gzip.h"
#include "lib/printk.h"
#include "lib/string.h"
#include "mm/slab.h"
#include "mm/buddy.h"
#include "mm/highmem.h"
#include "mm/mm.h"
#include "kernel/sched.h"
#include "bootinfo.h"
#include <stdint.h>
#include <stddef.h>

extern boot_info_t *g_boot_info;

/* Compression dispatch table: recognized by magic; only gzip for now. */
typedef int (*decompress_fn)(const uint8_t *in, size_t in_len,
                             uint8_t *out, size_t out_cap, size_t *out_len);

static int decompress_auto(const uint8_t *in, size_t in_len,
                           uint8_t *out, size_t out_cap, size_t *out_len)
{
    if (gzip_is_gzip(in, in_len))
        return gzip_decompress(in, in_len, out, out_cap, out_len);
    return -2;      /* unknown/unsupported compression algorithm */
}

/* ---- cpio newc parser --------------------------------------------------- */

static uint32_t hex8(const uint8_t *p)
{
    uint32_t v = 0;
    for (int i = 0; i < 8; i++) {
        uint8_t c = p[i];
        uint32_t d;
        if (c >= '0' && c <= '9') d = (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (uint32_t)(c - 'A' + 10);
        else return 0;
        v = (v << 4) | d;
    }
    return v;
}

/* Extract a newc cpio archive into the given ramfs root.  Returns 0 on
 * success, -1 on error. */
static int cpio_extract(void *root, const uint8_t *buf, size_t len)
{
    size_t pos = 0;
    int files = 0;

    while (pos + 110 <= len) {
        const uint8_t *h = buf + pos;
        if (memcmp(h, "070701", 6) != 0 && memcmp(h, "070702", 6) != 0)
            break;

        uint32_t mode = hex8(h + 14);
        uint32_t filesize = hex8(h + 54);
        uint32_t namesize = hex8(h + 94);
        size_t name_off = pos + 110;
        size_t data_off, next;

        if (namesize == 0 || name_off + namesize > len)
            return -1;
        const char *name = (const char *)(buf + name_off);
        if (strcmp(name, "TRAILER!!!") == 0)
            break;

        data_off = (name_off + namesize + 3u) & ~(size_t)3u;
        if (data_off + filesize > len)
            return -1;
        next = (data_off + filesize + 3u) & ~(size_t)3u;

        /* Normalize a leading "./" or "/". */
        const char *rel = name;
        while (rel[0] == '.' && rel[1] == '/')
            rel += 2;
        while (rel[0] == '/')
            rel++;
        if (rel[0] == '\0') {
            pos = next;
            continue;
        }
        if ((int)filesize < 0) {
            /* symlinks/hardlinks not supported by ramfs; skip entry */
        }

        if ((mode & 0xF000u) == 0x4000u) {
            if (ramfs_mkdir_p(root, rel) < 0)
                return -1;
        } else if ((mode & 0xF000u) == 0xA000u) {   /* symbolic link */
            char parent[MAX_PATH_LEN];
            const char *slash = rel + strlen(rel);
            while (slash > rel && slash[-1] != '/')
                slash--;
            size_t plen = (size_t)(slash - rel);
            if (plen > 0) {
                if (plen >= sizeof(parent))
                    return -1;
                memcpy(parent, rel, plen);
                parent[plen] = '\0';
                if (ramfs_mkdir_p(root, parent) < 0)
                    return -1;
            }
            if (ramfs_add_symlink(root, rel, (const char *)(buf + data_off),
                                  filesize) < 0)
                return -1;
            files++;
        } else if ((mode & 0xF000u) == 0x8000u) {
            /* Ensure parent directories. */
            char parent[MAX_PATH_LEN];
            const char *slash = rel + strlen(rel);
            while (slash > rel && slash[-1] != '/')
                slash--;
            size_t plen = (size_t)(slash - rel);
            if (plen > 0) {
                if (plen >= sizeof(parent))
                    return -1;
                memcpy(parent, rel, plen);
                parent[plen] = '\0';
                if (ramfs_mkdir_p(root, parent) < 0)
                    return -1;
            }
            if (ramfs_add_file(root, rel, buf + data_off, filesize,
                               mode & 0xFFFu) < 0)
                return -1;
            files++;
        }
        /* Device nodes, fifo: ignored for now. */
        pos = next;
    }
    return files;
}

/* Mount callback for the "initramfs" filesystem type. */
static int initramfs_mount(int dev_id, int part_id, void **fs_private)
{
    (void)dev_id; (void)part_id;
    if (!g_boot_info || g_boot_info->magic != BOOT_INFO_MAGIC ||
        g_boot_info->version < 2 || !g_boot_info->initramfs_size)
        return -1;
    return initramfs_populate(fs_private);
}

/* Decompress the boot initramfs and fill a tmpfs root. */
int initramfs_populate(void **fs_private)
{
    uint8_t *compressed, *plain;
    size_t clen, plen, out_len = 0;
    uint64_t guessed;
    int r;

    if (!g_boot_info || g_boot_info->magic != BOOT_INFO_MAGIC ||
        !g_boot_info->initramfs_size)
        return -1;

    clen = g_boot_info->initramfs_size;
    /* Physical handoff range is direct-mapped. */
    compressed = (uint8_t *)(g_boot_info->initramfs_addr + KERNEL_VMA);

    guessed = gzip_decompressed_size(compressed, clen);
    if (guessed == 0 || guessed > 64u * 1024u * 1024u)
        guessed = 8u * 1024u * 1024u;
    plen = (size_t)guessed;

    plain = (uint8_t *)page_alloc(plen);
    if (!plain) {
        printk("[initramfs] cannot allocate %u bytes for decompressed image\n",
               (uint32_t)plen);
        return -1;
    }

    r = decompress_auto(compressed, clen, plain, plen, &out_len);
    if (r < 0) {
        printk("[initramfs] decompression failed (%d)\n", r);
        page_free(plain);
        return -1;
    }
    printk("[initramfs] decompressed %u -> %u bytes\n",
           (uint32_t)clen, (uint32_t)out_len);

    {
        void *root = NULL;
        if (tmpfs_create_root(&root) < 0) {
            page_free(plain);
            return -1;
        }
        int files = cpio_extract(root, plain, out_len);
        page_free(plain);
        if (files >= 0) {
            extern void buddy_reserved_to_free(uint64_t start_phys, uint64_t end_phys);
            uint64_t s = g_boot_info->initramfs_addr;
            uint64_t e = s + g_boot_info->initramfs_size;
            buddy_reserved_to_free(s, e);
            printk("[initramfs] released image range to buddy allocator\n");
        }
        if (files < 0) {
            printk("[initramfs] cpio extraction failed\n");
            return -1;
        }
        printk("[initramfs] extracted %d files\n", files);
        *fs_private = root;
        return 0;
    }
}

static fs_ops_t initramfs_ops;
static int initramfs_registered;

void initramfs_init(void)
{
    if (initramfs_registered)
        return;
    fs_ops_t *base = tmpfs_public_ops();
    if (!base)
        return;
    initramfs_ops = *base;
    initramfs_ops.mount = initramfs_mount;
    if (register_pseudo_filesystem("initramfs", &initramfs_ops) < 0) {
        printk("[initramfs] failed to register filesystem type\n");
        return;
    }
    initramfs_registered = 1;
    printk("[initramfs] filesystem type registered\n");
}