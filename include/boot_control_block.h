#ifndef SCEPTER_BOOT_CONTROL_BLOCK_H
#define SCEPTER_BOOT_CONTROL_BLOCK_H

#include <stdint.h>

/* ============================================================================
 * Scepter raw boot volume control block
 *
 * The boot volume is an MBR partition of type 0xDA.  Its first 4 KiB is the
 * primary block; a backup copy lives at +0x1000.  All numeric fields are
 * little-endian.  CRC32 is the standard zlib/ISO-HDLC polynomial over the
 * full 4 KiB block with the crc32 field itself set to zero.
 * ========================================================================== */

#define BOOT_CONTROL_BLOCK_MAGIC    0x53434243U  /* "SCBC" */
#define BOOT_CONTROL_BLOCK_VERSION  1U
#define BOOT_CONTROL_BLOCK_SIZE     4096U
#define BOOT_CONTROL_BLOCK_BACKUP   0x1000U
#define BOOT_CONTROL_BLOCK_SLOTS    2U

#define BOOT_SLOT_EMPTY  0U
#define BOOT_SLOT_VALID  1U
#define BOOT_SLOT_BAD    2U

#define BOOT_SLOT_TYPE_ELF 1U

/* Test/force flags in the control block.  Normal images leave these clear. */
#define BOOT_FLAG_FORCE_CHS   (1U << 0)
#define BOOT_FLAG_FORCE_E820  (1U << 1)
/* Test flag: do not rewrite the control block (no attempt counting). */
#define BOOT_FLAG_FRESH       (1U << 2)

/* Per-slot boot result values (boot_slot_t.boot_result).  0 = unknown. */
#define BOOT_RESULT_UNKNOWN   0U
#define BOOT_RESULT_OK        1U  /* kernel reached init; slot is good       */
#define BOOT_RESULT_FAIL      2U  /* bounded retries failed while loading    */

/* Number of failed boot attempts before stage 2 gives up on a slot. */
#define BOOT_MAX_ATTEMPTS     3U

#define BOOT_KERNEL_CMDLINE_LEN 256U

typedef struct __attribute__((packed)) {
    uint32_t state;
    uint32_t type;
    uint32_t kernel_offset;     /* relative to slot_offset */
    uint32_t kernel_size;
    uint32_t kernel_crc32;
    uint32_t initramfs_offset;
    uint32_t initramfs_size;
    uint32_t initramfs_crc32;
    char     cmdline[BOOT_KERNEL_CMDLINE_LEN];
    uint32_t boot_result;       /* 0 = unknown, set by the kernel/loader */
    uint32_t attempt_counter;
} boot_slot_t;

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t version;
    uint32_t header_size;
    uint32_t generation;
    uint32_t active_slot;
    uint32_t previous_good_slot;
    uint32_t root_partition;
    uint32_t slot_size;
    uint32_t slot_offset[BOOT_CONTROL_BLOCK_SLOTS];
    boot_slot_t slots[BOOT_CONTROL_BLOCK_SLOTS];
    uint32_t crc32;
    uint32_t boot_flags;
    uint8_t  reserved[BOOT_CONTROL_BLOCK_SIZE - 640];
} boot_control_block_t;

_Static_assert(sizeof(boot_slot_t) == 296, "boot_slot_t layout changed");
_Static_assert(sizeof(boot_control_block_t) == BOOT_CONTROL_BLOCK_SIZE,
               "boot_control_block_t must be 4 KiB");
_Static_assert(__builtin_offsetof(boot_control_block_t, crc32) == 632,
               "boot control block crc offset changed");
_Static_assert(__builtin_offsetof(boot_control_block_t, boot_flags) == 636,
               "boot control block flags offset changed");

#endif /* SCEPTER_BOOT_CONTROL_BLOCK_H */
