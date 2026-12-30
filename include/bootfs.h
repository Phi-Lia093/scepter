#ifndef SCEPTER_BOOTFS_H
#define SCEPTER_BOOTFS_H

#include <stdint.h>

/* ============================================================================
 * Scepter boot volume filesystem ("bootvol")
 *
 * The boot volume is an MBR partition of type 0xDA.  Its first sector is this
 * superblock; it describes fixed-size files:
 *
 *   bcb         4 KiB Boot Control Block (see boot_control_block.h)
 *   kernel.img   8 MiB kernel image area (actual ELF length + CRC in the BCB)
 *   initrd.img   4 MiB initramfs image area (gzip-cpio blob)
 *
 * The kernel can mount this filesystem to replace kernel.img, update the
 * bcb file, and read/write initrd.img in place (for self-update).  Existing
 * files can be overwritten within their fixed size, but the filesystem
 * denies file creation/deletion, directory creation and any size change.
 * ========================================================================== */

#define BOOTFS_MAGIC        0x31464253U   /* "SBF1" */
#define BOOTFS_VERSION      1U
#define BOOTFS_BLOCK_SIZE   512U
#define BOOTFS_SUPER_SECTORS 1U
#define BOOTFS_MAX_FILES    3U
#define BOOTFS_NAME_LEN     16U

#define BOOTFS_BCB_SECTOR       8U        /* byte 0x1000 */
#define BOOTFS_BCB_SIZE         4096U
#define BOOTFS_KERNEL_SECTOR    16U       /* byte 0x2000 */
#define BOOTFS_KERNEL_CAPACITY  (8U * 1024U * 1024U)
#define BOOTFS_INITRAMFS_SECTOR 0x04080U  /* byte 0x810000, initrd.img extent */
#define BOOTFS_INITRAMFS_CAPACITY (4U * 1024U * 1024U)
#define BOOTFS_TOTAL_SECTORS    32768U    /* 16 MiB boot volume */

typedef struct __attribute__((packed)) {
    char     name[BOOTFS_NAME_LEN];
    uint32_t start_sector;
    uint32_t size;          /* fixed file size in bytes (capacity) */
    uint32_t flags;         /* reserved, must be 0 */
    uint32_t reserved;
} bootfs_file_t;

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t version;
    uint32_t block_size;
    uint32_t total_sectors;
    uint32_t file_count;
    uint32_t reserved0[3];
    bootfs_file_t files[BOOTFS_MAX_FILES];
    uint8_t  reserved[BOOTFS_BLOCK_SIZE - 32U -
                      BOOTFS_MAX_FILES * 32U];
} bootfs_super_t;

_Static_assert(sizeof(bootfs_file_t) == 32, "bootfs_file_t layout");
_Static_assert(sizeof(bootfs_super_t) == BOOTFS_BLOCK_SIZE,
               "bootfs_super_t must be one sector");

#endif /* SCEPTER_BOOTFS_H */
