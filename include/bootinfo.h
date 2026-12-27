#ifndef SCEPTER_BOOTINFO_H
#define SCEPTER_BOOTINFO_H

#include <stdint.h>

/* ============================================================================
 * Scepter boot protocol v2
 *
 * The boot loader fills one boot_info_t in low memory (BOOT_INFO_ADDR) and
 * enters the kernel with EAX = physical address of the structure.  The kernel
 * entry copies that pointer into the higher half and passes it to
 * kernel_main().  Everything the kernel needs to know about how it was
 * booted lives here: BIOS drive / partition, E820 memory map, optional
 * command line, raw boot slot/volume identity and an optional initramfs.
 * Version 1 layouts are still accepted by the kernel; the version 2 fields
 * follow the E820 array.  The framebuffer fields remain reserved for a later
 * stage-2 graphics mode setup (zero means "not provided").
 *
 * The structure is packed and contains only fixed-width little-endian fields
 * (the i386 native byte order).
 * ========================================================================== */

#define BOOT_INFO_MAGIC          0x53435054U   /* "SCPT" */
#define BOOT_INFO_VERSION        2U
#define BOOT_INFO_VERSION_MIN    1U
#define BOOT_INFO_ADDR           0x00006000U   /* low-memory hand-off area */
#define BOOT_INFO_MAX_E820       128U
#define BOOT_INFO_CMDLINE_LEN    256U

/* E820 entry types */
#define BOOT_E820_USABLE         1U
#define BOOT_E820_RESERVED       2U
#define BOOT_E820_ACPI_RECLAIM   3U
#define BOOT_E820_ACPI_NVS       4U
#define BOOT_E820_BAD            5U

typedef struct __attribute__((packed)) {
    uint64_t base;
    uint64_t length;
    uint32_t type;
    uint32_t acpi;              /* ACPI 3.0 extended attributes (if provided) */
} boot_e820_entry_t;

typedef struct __attribute__((packed)) {
    uint32_t magic;             /* BOOT_INFO_MAGIC */
    uint32_t version;           /* BOOT_INFO_VERSION */
    uint32_t boot_drive;        /* BIOS drive number (0x80 = first HDD) */
    uint32_t boot_partition;    /* 1-based MBR partition holding /boot */
    uint32_t root_partition;    /* 1-based MBR partition for the root fs */
    uint32_t e820_count;        /* valid entries in e820[] */
    uint32_t flags;             /* reserved, must be 0 */
    uint32_t fb_addr;           /* linear framebuffer physical address (0 = none) */
    uint32_t fb_width;
    uint32_t fb_height;
    uint32_t fb_pitch;          /* bytes per scan line */
    uint32_t fb_bpp;
    char     cmdline[BOOT_INFO_CMDLINE_LEN];
    boot_e820_entry_t e820[BOOT_INFO_MAX_E820];

    /* Protocol v2.  Ignore these fields when version < 2. */
    uint32_t boot_slot;             /* 0 = A, 1 = B */
    uint32_t boot_generation;
    uint32_t boot_volume_lba;       /* MBR LBA of the raw boot volume */
    uint32_t boot_volume_sectors;
    uint32_t initramfs_addr;        /* physical address (0 = none) */
    uint32_t initramfs_size;
    uint32_t initramfs_crc32;
    uint32_t boot_flags;            /* copy of the control block's boot_flags */
    uint32_t boot_mode;             /* 0 = text, 1 = stage-2 VBE linear mode */
    uint32_t fb_red_mask;           /* VBE mode colour masks (when boot_mode=1) */
    uint32_t fb_green_mask;
    uint32_t fb_blue_mask;
    uint32_t reserved2[5];
} boot_info_t;

/* Set by kernel_main() before any subsystem runs.  NULL if the kernel was
 * entered without a valid boot_info (legacy/alternate loader): memory
 * detection then falls back to the old CMOS path. */
extern boot_info_t *g_boot_info;

/* Console device name selected by the kernel command line ("console=...");
 * defaults to "tty0" (the VGA console).  spawn_init() passes it to init as
 * the CONSOLE environment variable. */
extern char boot_console[16];

#endif /* SCEPTER_BOOTINFO_H */
