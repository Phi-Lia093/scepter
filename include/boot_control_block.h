#ifndef SCEPTER_BOOT_CONTROL_BLOCK_H
#define SCEPTER_BOOT_CONTROL_BLOCK_H

#include <stdint.h>

/* ============================================================================
 * Scepter Boot Control Block (version 2)
 *
 * The BCB is the "bcb" file inside the boot volume filesystem.  There is a
 * single kernel image (kernel.img); the Bcb records its actual length, CRC32,
 * command line, root default and boot flags.  It is CRC32-protected over the
 * full 4 KiB block with the crc32 field itself set to zero.
 *
 * A boot failure is an error: there is no A/B slot or previous-good fallback.
 * The running system can update the Bcb file (and kernel.img) to replace the
 * kernel; the boot volume filesystem forbids creating/removing files or
 * changing file sizes.
 * ========================================================================== */

#define BOOT_CONTROL_BLOCK_MAGIC    0x53434243U  /* "SCBC" */
#define BOOT_CONTROL_BLOCK_VERSION  2U
#define BOOT_CONTROL_BLOCK_SIZE     4096U

#define BOOT_KERNEL_CMDLINE_LEN 256U

/* Test/force flags in the control block.  Normal images leave these clear. */
#define BOOT_FLAG_FORCE_CHS   (1U << 0)
#define BOOT_FLAG_FORCE_E820  (1U << 1)
/* Historic flag; accepted but no longer has any effect (no attempt
 * bookkeeping / slot state exists in version 2). */
#define BOOT_FLAG_FRESH       (1U << 2)

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t version;
    uint32_t header_size;
    uint32_t generation;        /* bumped by kernel-update tools */

    uint32_t kernel_size;       /* actual ELF bytes in kernel.img */
    uint32_t kernel_crc32;      /* CRC32 over kernel_size bytes */
    uint32_t root_partition;    /* 1-based MBR partition fallback */
    uint32_t boot_flags;

    uint32_t initramfs_offset;  /* byte offset in the boot volume, 0 = none */
    uint32_t initramfs_size;
    uint32_t initramfs_crc32;
    uint32_t reserved0;

    char     cmdline[BOOT_KERNEL_CMDLINE_LEN];

    uint32_t crc32;             /* CRC32 of the full 4 KiB block, this = 0 */
    uint8_t  reserved[BOOT_CONTROL_BLOCK_SIZE - 308U];
} boot_control_block_t;

_Static_assert(sizeof(boot_control_block_t) == BOOT_CONTROL_BLOCK_SIZE,
               "boot_control_block_t must be 4 KiB");
_Static_assert(__builtin_offsetof(boot_control_block_t, cmdline) == 48,
               "boot control block cmdline offset changed");
_Static_assert(__builtin_offsetof(boot_control_block_t, crc32) == 304,
               "boot control block crc offset changed");

#endif /* SCEPTER_BOOT_CONTROL_BLOCK_H */
