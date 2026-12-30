#ifndef PART_GPT_H
#define PART_GPT_H

#include <stdint.h>
#include <stdbool.h>

/* ============================================================================
 * GPT (GUID Partition Table) support
 *
 * A GPT disk has a protective MBR (partition type 0xEE) at LBA 0, a primary
 * GPT header at LBA 1 (signature "EFI PART", revision 1.0), a partition entry
 * array (usually 128 entries x 128 bytes), and a backup header at the last
 * LBA.  This parser validates the header/entry-array CRCs, the bounds of
 * every usable and allocated LBA range, and returns partitions through a
 * caller-provided add callback so the caller can place them in its own
 * per-disk table (partition numbers 1..N as in the GPT entry index).
 *
 * The partition type GUID is mapped to a legacy MBR type code where a known
 * equivalent exists (Linux 0x83, swap 0x82, FAT/NTFS/EFI System, ...).
 * ========================================================================== */

#define GPT_SIGNATURE_LEN   8
#define GPT_MAX_ENTRIES     128
#define GPT_MAX_LABELS      72       /* 36 UTF-16 code units */

typedef struct {
    bool     valid;
    uint8_t  disk_id;               /* underlying disk index */
    uint8_t  partition_num;         /* 1..N (GPT entry index + 1) */
    uint8_t  type;                  /* legacy MBR type code (0x83 etc.) */
    bool     bootable;              /* legacy BIOS bootable attribute bit 2 */
    uint32_t lba_start;             /* first LBA of partition */
    uint32_t lba_count;             /* number of sectors */
    uint64_t unique_guid_lo;
    uint64_t unique_guid_hi;
    uint64_t type_guid_lo;
    uint64_t type_guid_hi;
    uint64_t attributes;
    char     name[GPT_MAX_LABELS];  /* UTF-8 (ASCII subset) label */
} gpt_partition_t;

/* Parse the GPT on a disk.  read(disk_idx, lba, count, buffer) reads sectors.
 * sectors is the total number of 512-byte sectors on the disk.
 * `cb` is called for each valid partition (in GPT entry order); it returns 0
 * on success.  Returns the number of partitions accepted, or -1 when the
 * disk has no valid GPT (bad signature/CRC/bounds). */
int gpt_parse(uint32_t disk_idx, uint32_t sectors,
              int (*read)(uint32_t disk_idx, uint32_t lba, uint8_t count,
                          void *buffer),
              int (*cb)(void *ctx, const gpt_partition_t *part), void *ctx);

/* Translate an on-disk GUID-LE type GUID to a legacy MBR type code, or 0 if
 * unknown. */
uint8_t gpt_type_to_mbr(const uint8_t guid[16]);

/* Human-readable name for a GPT partition type (static string). */
const char *gpt_type_name(const uint8_t guid[16]);

#endif /* PART_GPT_H */
