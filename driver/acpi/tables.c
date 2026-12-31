/* ============================================================================
 * ACPI Table Discovery (RSDT + XSDT) and MADT Parsing
 * ============================================================================ */

#include "driver/acpi/acpi.h"
#include "driver/acpi/tables.h"
#include "lib/printk.h"
#include "lib/string.h"
#include "mm/mm.h"
#include "mm/vmalloc.h"

static acpi_table_entry_t g_tables[ACPI_MAX_TABLES];
static int g_table_count;

int acpi_validate_checksum(void *table, uint32_t length)
{
    uint8_t *ptr = (uint8_t *)table;
    uint8_t sum = 0;
    for (uint32_t i = 0; i < length; i++)
        sum += ptr[i];
    return sum == 0;
}

/* Map a physical ACPI table.  ioremap() accepts 32-bit physical addresses;
 * tables above 4 GiB are reported and skipped. */
static void *acpi_map_phys(uint64_t phys, uint32_t len)
{
    if (phys > 0xFFFFFFFFULL || (uint64_t)(uint32_t)phys + len < phys) {
        printk("[ACPI] table at 0x%08llx is above the 4 GiB ioremap limit\n",
               (unsigned long long)phys);
        return NULL;
    }
    return ioremap((uintptr_t)phys, len);
}

static int load_root_entries(void *root, uint32_t len, int is_xsdt,
                             int *out_count)
{
    uint32_t entry_size = is_xsdt ? 8 : 4;
    if (len < sizeof(acpi_sdt_header_t))
        return -1;
    uint32_t entries = (len - sizeof(acpi_sdt_header_t)) / entry_size;
    if (entries > ACPI_MAX_TABLES)
        entries = ACPI_MAX_TABLES;
    *out_count = (int)entries;

    for (uint32_t i = 0; i < entries; i++) {
        uint64_t phys = is_xsdt
            ? ((acpi_xsdt_t *)root)->entries[i]
            : (uint64_t)((acpi_rsdt_t *)root)->entries[i];
        acpi_sdt_header_t *hdr = (acpi_sdt_header_t *)acpi_map_phys(
            phys, (uint32_t)sizeof(acpi_sdt_header_t));
        if (!hdr)
            continue;
        char sig[5];
        memcpy(sig, hdr->signature, 4);
        sig[4] = '\0';
        uint32_t tlen = hdr->length;
        uint8_t trev = hdr->revision;
        iounmap(hdr);
        if (tlen < sizeof(acpi_sdt_header_t) || tlen > (4u << 20)) {
            printk("[ACPI]   [%u] %s at 0x%08llx: invalid length %u\n",
                   i, sig, (unsigned long long)phys, tlen);
            continue;
        }
        void *mapped = acpi_map_phys(phys, tlen);
        int ok = mapped ? acpi_validate_checksum(mapped, tlen) : 0;
        if (!mapped)
            continue;   /* warning printed by acpi_map_phys */
        if (!ok) {
            printk("[ACPI]   [%u] %s at 0x%08llx: BAD CHECKSUM (ignored)\n",
                   i, sig, (unsigned long long)phys);
            iounmap(mapped);
            continue;
        }
        acpi_table_entry_t *e = &g_tables[g_table_count++];
        memset(e, 0, sizeof(*e));
        memcpy(e->signature, sig, 5);
        e->phys = phys;
        e->length = tlen;
        e->revision = trev;
        e->checksum_ok = 1;
        e->mapped = mapped;
        printk("[ACPI]   [%u] %s at 0x%08llx (length=%u, rev=%u)\n",
               i, sig, (unsigned long long)phys, tlen, trev);
    }
    return 0;
}

int acpi_tables_load(acpi_rsdp_t *rsdp)
{
    if (!rsdp)
        return -1;
    g_table_count = 0;
    int entries = 0;

    /* Prefer XSDT for ACPI 2.0+ (64-bit physical entries). */
    if (rsdp->revision >= 2) {
        acpi_xrsdp_t *x = (acpi_xrsdp_t *)rsdp;
        if (x->xsdt_address) {
            acpi_sdt_header_t *hdr = (acpi_sdt_header_t *)acpi_map_phys(
                x->xsdt_address, (uint32_t)sizeof(acpi_sdt_header_t));
            if (hdr) {
                uint32_t len = hdr->length;
                iounmap(hdr);
                if (len >= sizeof(acpi_sdt_header_t) && len <= (1u << 20)) {
                    void *root = acpi_map_phys(x->xsdt_address, len);
                    if (root && memcmp(((acpi_sdt_header_t *)root)->signature,
                                       "XSDT", 4) == 0 &&
                        acpi_validate_checksum(root, len)) {
                        printk("[ACPI] Using XSDT at 0x%08llx (length %u)\n",
                               (unsigned long long)x->xsdt_address, len);
                        g_acpi_pm.using_xsdt = 1;
                        g_acpi_pm.root_table_phys = x->xsdt_address;
                        g_acpi_pm.root_table_len = len;
                        load_root_entries(root, len, 1, &entries);
                        iounmap(root);
                        return g_table_count;
                    }
                    if (root) iounmap(root);
                    printk("[ACPI] XSDT invalid; falling back to RSDT\n");
                }
            }
        }
    }

    uint64_t rphys = rsdp->rsdt_address;
    acpi_sdt_header_t *hdr = (acpi_sdt_header_t *)acpi_map_phys(
        rphys, (uint32_t)sizeof(acpi_sdt_header_t));
    if (!hdr) {
        printk("[ACPI] FATAL: cannot map RSDT header\n");
        return -1;
    }
    uint32_t rlen = hdr->length;
    iounmap(hdr);
    if (rlen < sizeof(acpi_sdt_header_t) || rlen > (1u << 20)) {
        printk("[ACPI] FATAL: invalid RSDT length %u\n", rlen);
        return -1;
    }
    void *root = acpi_map_phys(rphys, rlen);
    if (!root) {
        printk("[ACPI] FATAL: cannot map RSDT\n");
        return -1;
    }
    if (memcmp(((acpi_sdt_header_t *)root)->signature, "RSDT", 4) != 0 ||
        !acpi_validate_checksum(root, rlen)) {
        printk("[ACPI] FATAL: RSDT checksum/signature validation failed\n");
        iounmap(root);
        return -1;
    }
    printk("[ACPI] Using RSDT at 0x%08llx (length %u)\n",
           (unsigned long long)rphys, rlen);
    g_acpi_pm.using_xsdt = 0;
    g_acpi_pm.root_table_phys = rphys;
    g_acpi_pm.root_table_len = rlen;
    load_root_entries(root, rlen, 0, &entries);
    iounmap(root);
    return g_table_count;
}

int acpi_table_count(void)
{
    return g_table_count;
}

const acpi_table_entry_t *acpi_table_get(int index)
{
    if (index < 0 || index >= g_table_count)
        return NULL;
    return &g_tables[index];
}

const acpi_table_entry_t *acpi_table_by_sig(const char *signature)
{
    if (!signature)
        return NULL;
    for (int i = 0; i < g_table_count; i++) {
        if (memcmp(g_tables[i].signature, signature, 4) == 0)
            return &g_tables[i];
    }
    return NULL;
}

uint64_t acpi_find_table_phys(const char *signature)
{
    const acpi_table_entry_t *e = acpi_table_by_sig(signature);
    return e ? e->phys : 0;
}

/* Legacy helper: scan a mapped RSDT/XSDT for a signature (physical address). */
uint64_t acpi_find_table(acpi_rsdt_t *root, const char *signature)
{
    if (!root || !signature)
        return 0;
    int is_xsdt = memcmp(root->header.signature, "XSDT", 4) == 0;
    uint32_t len = root->header.length;
    uint32_t esz = is_xsdt ? 8 : 4;
    if (len < sizeof(acpi_sdt_header_t))
        return 0;
    uint32_t entries = (len - sizeof(acpi_sdt_header_t)) / esz;
    for (uint32_t i = 0; i < entries; i++) {
        uint64_t phys = is_xsdt ? ((acpi_xsdt_t *)root)->entries[i]
                                : (uint64_t)root->entries[i];
        acpi_sdt_header_t *h = (acpi_sdt_header_t *)acpi_map_phys(
            phys, (uint32_t)sizeof(acpi_sdt_header_t));
        if (!h)
            continue;
        int match = (memcmp(h->signature, signature, 4) == 0);
        iounmap(h);
        if (match)
            return phys;
    }
    return 0;
}

/* ============================================================================
 * MADT (APIC) Parsing
 * ============================================================================ */
void acpi_parse_madt(acpi_madt_t *madt)
{
    if (!madt)
        return;

    printk("[ACPI] MADT (Multiple APIC Description Table):\n");
    printk("[ACPI]   Local APIC Address: 0x%08x\n", madt->local_apic_address);
    printk("[ACPI]   Flags: 0x%08x%s\n", madt->flags,
           (madt->flags & ACPI_MADT_PCAT_COMPAT) ? " (8259 PICs present)" : "");

    uint8_t *ptr = (uint8_t *)madt + sizeof(acpi_madt_t);
    uint8_t *end = (uint8_t *)madt + madt->header.length;
    int cpu_count = 0, ioapic_count = 0, override_count = 0, x2apic_count = 0;

    while (ptr + sizeof(acpi_madt_entry_header_t) <= end) {
        acpi_madt_entry_header_t *entry = (acpi_madt_entry_header_t *)ptr;
        if (entry->length < 2 || ptr + entry->length > end) {
            printk("[ACPI]   MADT truncated entry\n");
            break;
        }
        switch (entry->type) {
        case ACPI_MADT_TYPE_LOCAL_APIC: {
            if (entry->length >= sizeof(acpi_madt_local_apic_t)) {
                acpi_madt_local_apic_t *l = (acpi_madt_local_apic_t *)ptr;
                printk("[ACPI]   CPU %u: ACPI Processor ID=%u, APIC ID=%u%s\n",
                       cpu_count, l->acpi_processor_id, l->apic_id,
                       (l->flags & 1) ? " (enabled)" : " (disabled)");
                if (l->flags & 1) cpu_count++;
            }
            break;
        }
        case ACPI_MADT_TYPE_IO_APIC: {
            if (entry->length >= sizeof(acpi_madt_io_apic_t)) {
                acpi_madt_io_apic_t *io = (acpi_madt_io_apic_t *)ptr;
                printk("[ACPI]   I/O APIC %u: ID=%u, Address=0x%08x, GSI Base=%u\n",
                       ioapic_count, io->io_apic_id, io->io_apic_address,
                       io->global_system_interrupt_base);
                ioapic_count++;
            }
            break;
        }
        case ACPI_MADT_TYPE_INTERRUPT_OVERRIDE: {
            if (entry->length >= sizeof(acpi_madt_interrupt_override_t)) {
                acpi_madt_interrupt_override_t *ov =
                    (acpi_madt_interrupt_override_t *)ptr;
                printk("[ACPI]   Interrupt Override %u: IRQ %u -> GSI %u (flags=0x%04x)\n",
                       override_count, ov->source,
                       ov->global_system_interrupt, ov->flags);
                override_count++;
            }
            break;
        }
        case ACPI_MADT_TYPE_LOCAL_APIC_NMI:
            printk("[ACPI]   Local APIC NMI entry (proc=%u, lint=%u, flags=0x%04x)\n",
                   ((acpi_madt_local_apic_nmi_t *)ptr)->acpi_processor_id,
                   ((acpi_madt_local_apic_nmi_t *)ptr)->lint,
                   ((acpi_madt_local_apic_nmi_t *)ptr)->flags);
            break;
        case ACPI_MADT_TYPE_LOCAL_APIC_OVERRIDE: {
            acpi_madt_local_apic_override_t *ov =
                (acpi_madt_local_apic_override_t *)ptr;
            printk("[ACPI]   Local APIC Address Override: 0x%08llx\n",
                   (unsigned long long)ov->local_apic_address);
            break;
        }
        case ACPI_MADT_TYPE_LOCAL_X2APIC: {
            if (entry->length >= sizeof(acpi_madt_local_x2apic_t)) {
                acpi_madt_local_x2apic_t *x = (acpi_madt_local_x2apic_t *)ptr;
                printk("[ACPI]   x2APIC %u: APIC ID=%u, ACPI Processor ID=%u%s\n",
                       x2apic_count, x->apic_id, x->acpi_processor_id,
                       (x->flags & 1) ? " (enabled)" : " (disabled)");
                x2apic_count++;
            }
            break;
        }
        case ACPI_MADT_TYPE_NMI_SOURCE:
            printk("[ACPI]   NMI Source entry\n");
            break;
        case ACPI_MADT_TYPE_LOCAL_X2APIC_NMI:
            printk("[ACPI]   Local x2APIC NMI entry\n");
            break;
        default:
            printk("[ACPI]   MADT entry type %u (length %u)\n",
                   entry->type, entry->length);
            break;
        }
        ptr += entry->length;
    }
    printk("[ACPI] MADT Summary: %u CPUs, %u x2APIC, %u I/O APICs, %u IRQ overrides\n",
           cpu_count, x2apic_count, ioapic_count, override_count);
}
