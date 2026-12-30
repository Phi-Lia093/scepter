/* ============================================================================
 * GPT (GUID Partition Table) parser
 * ============================================================================ */

#include "driver/block/part_gpt.h"
#include "lib/printk.h"
#include "mm/slab.h"
#include "lib/string.h"
#include <stdint.h>
#include <stddef.h>

typedef struct __attribute__((packed)) {
    uint64_t signature;        /* "EFI PART" */
    uint32_t revision;
    uint32_t header_size;
    uint32_t header_crc32;
    uint32_t reserved;
    uint64_t current_lba;
    uint64_t backup_lba;
    uint64_t first_usable_lba;
    uint64_t last_usable_lba;
    uint8_t  disk_guid[16];
    uint64_t entries_lba;
    uint32_t entry_count;
    uint32_t entry_size;
    uint32_t entries_crc32;
} gpt_header_t;

typedef struct __attribute__((packed)) {
    uint8_t  type_guid[16];
    uint8_t  unique_guid[16];
    uint64_t first_lba;
    uint64_t last_lba;
    uint64_t attributes;
    uint16_t name[36];
} gpt_entry_t;

#define GPT_SIGNATURE 0x5452415020494645ULL   /* "EFI PART" little-endian */

static uint32_t gpt_crc32(const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int)(crc & 1)));
    }
    return crc ^ 0xFFFFFFFFu;
}

static uint64_t get64(const uint8_t *p)
{
    return (uint64_t)p[0] | ((uint64_t)p[1] << 8) | ((uint64_t)p[2] << 16) |
           ((uint64_t)p[3] << 24) | ((uint64_t)p[4] << 32) |
           ((uint64_t)p[5] << 40) | ((uint64_t)p[6] << 48) |
           ((uint64_t)p[7] << 56);
}

/* Canonical GUID text to on-disk mixed-endian bytes. */
static void guid_from_text(const char *s, uint8_t out[16])
{
    uint8_t raw[16];
    int n = 0;
    for (const char *p = s; *p && n < 16; p++) {
        char c = *p;
        uint8_t v;
        if (c >= '0' && c <= '9') v = (uint8_t)(c - '0');
        else if (c >= 'a' && c <= 'f') v = (uint8_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v = (uint8_t)(c - 'A' + 10);
        else continue;
        if ((n & 1) == 0) raw[n / 2] = (uint8_t)(v << 4);
        else raw[n / 2] |= v;
        n++;
    }
    if (n != 32) {
        memset(out, 0, 16);
        return;
    }
    out[0] = raw[3]; out[1] = raw[2]; out[2] = raw[1]; out[3] = raw[0];
    out[4] = raw[5]; out[5] = raw[4];
    out[6] = raw[7]; out[7] = raw[6];
    for (int i = 8; i < 16; i++)
        out[i] = raw[i];
}

typedef struct {
    const char *name;
    const char *guid;        /* canonical text */
    uint8_t     mbr_type;
} gpt_type_map_t;

static const gpt_type_map_t gpt_types[] = {
    { "Linux filesystem", "0FC63DAF-8483-4772-8E79-3D69D8477DE4", 0x83 },
    { "Linux swap",       "0657FD6D-A4AB-43C4-84E5-0933C84B4F4F", 0x82 },
    { "Linux root (x86)", "44479540-F297-41B2-9AF7-D131D5F0458A", 0x83 },
    { "EFI System",       "C12A7328-F81F-11D2-BA4B-00A0C93EC93B", 0xEF },
    { "BIOS boot",        "21686148-6449-6E6F-744E-656564454649", 0xEF },
    { "Microsoft basic data", "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7", 0x07 },
    { "Microsoft reserved", "E3C9E316-0B5C-4DB8-817D-F92DF00215AE", 0x07 },
    { "Windows recovery", "DE94BBA4-06D1-4D40-A16A-BFD50179D6AC", 0x27 },
    { "Linux extended boot", "BC13C2FF-59E6-4262-A352-B275FD6F7172", 0xEA },
    { "FreeBSD UFS",      "516E7CB6-6ECF-11D6-8FF8-00022D09712B", 0xA5 },
    { "FreeBSD swap",     "516E7CB5-6ECF-11D6-8FF8-00022D09712B", 0xA5 },
    { "Apple HFS+",       "48465300-0000-11AA-AA11-00306543ECAC", 0xAF },
};

uint8_t gpt_type_to_mbr(const uint8_t guid[16])
{
    for (unsigned i = 0; i < sizeof(gpt_types) / sizeof(gpt_types[0]); i++) {
        uint8_t t[16];
        guid_from_text(gpt_types[i].guid, t);
        if (memcmp(t, guid, 16) == 0)
            return gpt_types[i].mbr_type;
    }
    /* Unknown type: Linux filesystem-like default so it can be mounted. */
    return 0x83;
}

const char *gpt_type_name(const uint8_t guid[16])
{
    for (unsigned i = 0; i < sizeof(gpt_types) / sizeof(gpt_types[0]); i++) {
        uint8_t t[16];
        guid_from_text(gpt_types[i].guid, t);
        if (memcmp(t, guid, 16) == 0)
            return gpt_types[i].name;
    }
    return "Unknown GPT";
}

static void decode_name(const uint16_t name[36], char out[GPT_MAX_LABELS])
{
    int n = 0;
    for (int i = 0; i < 36 && n < GPT_MAX_LABELS - 1; i++) {
        uint16_t c = name[i];
        if (c == 0)
            break;
        if (c < 0x80)
            out[n++] = (char)c;
        else
            out[n++] = '?';
    }
    out[n] = '\0';
}

static int read_sector(uint32_t disk_idx, uint32_t sectors, uint32_t lba,
                       uint8_t *buf,
                       int (*read)(uint32_t, uint32_t, uint8_t, void *))
{
    if (lba >= sectors)
        return -1;
    return read(disk_idx, lba, 1, buf) == 0 ? 0 : -1;
}

int gpt_parse(uint32_t disk_idx, uint32_t sectors,
              int (*read)(uint32_t disk_idx, uint32_t lba, uint8_t count,
                          void *buffer),
              int (*cb)(void *ctx, const gpt_partition_t *part), void *ctx)
{
    uint8_t sector_buf[512];
    gpt_header_t hdr;
    uint32_t hdr_crc, entries_crc;
    uint8_t *entries = NULL;
    uint32_t entries_size;
    int accepted = 0;

    if (!read || !cb || sectors < 3)
        return -1;
    if (read_sector(disk_idx, sectors, 1, sector_buf, read) != 0)
        return -1;
    memcpy(&hdr, sector_buf, sizeof(hdr));
    if (hdr.signature != GPT_SIGNATURE)
        return -1;
    if (hdr.revision != 0x00010000u)
        return -1;
    if (hdr.header_size < sizeof(gpt_header_t) || hdr.header_size > 512)
        return -1;
    /* Header CRC: computed over header_size bytes with CRC field zeroed. */
    hdr_crc = hdr.header_crc32;
    memcpy(&hdr, sector_buf, sizeof(hdr));
    hdr.header_crc32 = 0;
    {
        uint8_t copy[512];
        memcpy(copy, sector_buf, 512);
        memset(copy + 16, 0, 4);
        if (gpt_crc32(copy, hdr.header_size) != hdr_crc)
            return -1;
    }
    memcpy(&hdr, sector_buf, sizeof(hdr));

    if (hdr.current_lba != 1)
        return -1;
    if (hdr.backup_lba >= sectors || hdr.backup_lba <= hdr.current_lba)
        return -1;
    if (hdr.first_usable_lba > hdr.last_usable_lba ||
        hdr.last_usable_lba >= sectors)
        return -1;
    if (hdr.entry_size < sizeof(gpt_entry_t) || hdr.entry_size > 4096 ||
        (hdr.entry_size & 7u) != 0)
        return -1;
    if (hdr.entry_count == 0 || hdr.entry_count > 1024)
        return -1;
    entries_size = hdr.entry_count * hdr.entry_size;
    if (entries_size / hdr.entry_size != hdr.entry_count)
        return -1;
    if (hdr.entries_lba == 0 ||
        hdr.entries_lba >= sectors ||
        entries_size > (uint64_t)(sectors - hdr.entries_lba) * 512u)
        return -1;

    entries = (uint8_t *)kalloc(entries_size);
    if (!entries)
        return -1;
    {
        uint32_t remaining = entries_size;
        uint32_t lba = (uint32_t)hdr.entries_lba;
        uint8_t *dst = entries;
        /* Read the entry array in sector-sized chunks. */
        while (remaining > 0) {
            uint32_t chunk = remaining > 512 ? 512 : remaining;
            if (read_sector(disk_idx, sectors, lba, sector_buf, read) != 0) {
                kfree(entries);
                return -1;
            }
            memcpy(dst, sector_buf, chunk);
            dst += chunk;
            remaining -= chunk;
            lba++;
        }
    }
    entries_crc = gpt_crc32(entries, entries_size);
    if (entries_crc != hdr.entries_crc32) {
        kfree(entries);
        return -1;
    }

    for (uint32_t i = 0; i < hdr.entry_count; i++) {
        const gpt_entry_t *e = (const gpt_entry_t *)(entries + (size_t)i * hdr.entry_size);
        gpt_partition_t part;
        int zero = 1;
        for (int b = 0; b < 16; b++)
            if (e->type_guid[b] != 0) { zero = 0; break; }
        if (zero)
            continue;
        if (e->first_lba > e->last_lba ||
            e->first_lba < hdr.first_usable_lba ||
            e->last_lba > hdr.last_usable_lba ||
            e->last_lba >= sectors)
            continue;
        uint64_t count = e->last_lba - e->first_lba + 1;
        if (count == 0 || count > 0xFFFFFFFFULL || e->first_lba > 0xFFFFFFFFULL)
            continue;
        memset(&part, 0, sizeof(part));
        part.valid = true;
        part.disk_id = (uint8_t)disk_idx;
        part.partition_num = (uint8_t)(i + 1);
        part.type = gpt_type_to_mbr(e->type_guid);
        part.bootable = (e->attributes & (1ULL << 2)) != 0;
        part.lba_start = (uint32_t)e->first_lba;
        part.lba_count = (uint32_t)count;
        part.attributes = e->attributes;
        part.type_guid_lo = get64(e->type_guid);
        part.type_guid_hi = get64(e->type_guid + 8);
        part.unique_guid_lo = get64(e->unique_guid);
        part.unique_guid_hi = get64(e->unique_guid + 8);
        decode_name(e->name, part.name);
        if (cb(ctx, &part) == 0)
            accepted++;
    }
    kfree(entries);
    return accepted;
}
