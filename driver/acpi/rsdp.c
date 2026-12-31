/* ============================================================================
 * ACPI RSDP (Root System Description Pointer) Discovery
 *
 * Supports ACPI 1.0 RSDP (revision 0) and ACPI 2.0+ extended RSDP
 * (revision 2, 64-bit XSDT address, extended checksum).
 * ============================================================================ */

#include "driver/acpi/acpi.h"
#include "lib/printk.h"
#include "lib/string.h"
#include "mm/mm.h"
#include "mm/vmalloc.h"

static int validate_rsdp_checksum(acpi_rsdp_t *rsdp)
{
    uint8_t *ptr = (uint8_t *)rsdp;
    uint8_t sum = 0;
    for (int i = 0; i < 20; i++)
        sum += ptr[i];
    return sum == 0;
}

static int validate_xrsdp_checksum(acpi_xrsdp_t *x)
{
    uint8_t *ptr = (uint8_t *)x;
    uint8_t sum = 0;
    if (x->length < 36 || x->length > 4096)
        return 0;
    for (uint32_t i = 0; i < x->length; i++)
        sum += ptr[i];
    return sum == 0;
}

/* Physical address of RSDP found so far (upgraded to rev 2 when available). */
static uint64_t g_rsdp_phys;
static int g_rsdp_rev;
static int g_rsdp_len;

static uint64_t search_rsdp_range(uint32_t start, uint32_t end,
                                  uint64_t *found_phys, int *found_len,
                                  int *found_rev)
{
    uint32_t size = end - start;
    uint8_t *mapped = (uint8_t *)ioremap(start, size);
    if (!mapped)
        return 0;

    for (uint32_t off = 0; off + 20 <= size; off += 16) {
        if (memcmp(mapped + off, "RSD PTR ", 8) != 0)
            continue;
        acpi_rsdp_t *r = (acpi_rsdp_t *)(mapped + off);
        if (!validate_rsdp_checksum(r))
            continue;

        int rev = r->revision;
        int len = 20;
        acpi_xrsdp_t *x = (acpi_xrsdp_t *)(mapped + off);
        if ((rev >= 2 || r->revision == 2) && off + 36 <= size &&
            x->length >= 36 && x->length <= 4096 &&
            off + x->length <= size && validate_xrsdp_checksum(x)) {
            rev = 2;
            len = (int)x->length;
        } else if (rev >= 2) {
            /* Extended checksum is mandatory for rev 2; fall back to 1.0 fields. */
            rev = 0;
        }
        /* Prefer an ACPI 2.0+ RSDP over a legacy one, but remember the first
         * valid legacy RSDP as fallback. */
        if (!*found_phys || (rev >= 2 && *found_rev < 2)) {
            *found_phys = start + off;
            *found_len = len;
            *found_rev = rev;
        }
        if (rev >= 2)
            break;
    }
    iounmap(mapped);
    return *found_phys;
}

uint64_t acpi_find_rsdp_phys(void)
{
    printk("[ACPI] Searching for RSDP...\n");
    uint64_t found = 0;
    int len = 0, rev = 0;

    uint16_t *ebda_ptr = (uint16_t *)PHYS_TO_VIRT(0x40E);
    uint32_t ebda_addr = ((uint32_t)(*ebda_ptr)) << 4;
    if (ebda_addr >= 0x400 && ebda_addr < 0x100000) {
        printk("[ACPI]   Searching EBDA at 0x%08x...\n", ebda_addr);
        search_rsdp_range(ebda_addr, ebda_addr + 1024, &found, &len, &rev);
        if (found && rev < 2)
            printk("[ACPI]   Found RSDP in EBDA at phys 0x%08llx\n",
                   (unsigned long long)found);
    }

    printk("[ACPI]   Searching BIOS ROM area 0xE0000-0xFFFFF...\n");
    search_rsdp_range(0xE0000, 0x100000, &found, &len, &rev);
    if (found) {
        printk("[ACPI]   Found RSDP at phys 0x%08llx (rev %d, %d bytes)\n",
               (unsigned long long)found, rev, len);
        g_rsdp_phys = found;
        g_rsdp_rev = rev;
        g_rsdp_len = len;
    }
    return found;
}

acpi_rsdp_t *acpi_find_rsdp(void)
{
    uint64_t phys = acpi_find_rsdp_phys();
    if (!phys)
        return NULL;
    if (phys > 0xFFFFFFFFULL) {
        printk("[ACPI] RSDP above 4 GiB cannot be mapped by 32-bit ioremap\n");
        return NULL;
    }
    int len = g_rsdp_len > 0 ? g_rsdp_len : 36;
    acpi_rsdp_t *r = (acpi_rsdp_t *)ioremap((uintptr_t)phys, (uintptr_t)len);
    if (r && r->revision >= 2) {
        acpi_xrsdp_t *x = (acpi_xrsdp_t *)r;
        if (x->length < 36 || x->length > 4096) {
            /* Keep only the legacy part usable. */
            iounmap(r);
            r = (acpi_rsdp_t *)ioremap((uintptr_t)phys, 20);
        }
    }
    return r;
}

void acpi_print_rsdp_info(acpi_rsdp_t *rsdp)
{
    if (!rsdp)
        return;
    char oem_id[7];
    memcpy(oem_id, rsdp->oem_id, 6);
    oem_id[6] = '\0';

    printk("[ACPI] RSDP Information:\n");
    printk("[ACPI]   OEM ID: %s\n", oem_id);
    printk("[ACPI]   Revision: %u (%s)\n", rsdp->revision,
           rsdp->revision == 0 ? "ACPI 1.0, RSDT" : "ACPI 2.0+, XSDT");
    printk("[ACPI]   RSDT Address: 0x%08x\n", rsdp->rsdt_address);
    if (rsdp->revision >= 2) {
        acpi_xrsdp_t *x = (acpi_xrsdp_t *)rsdp;
        printk("[ACPI]   XSDT Address: 0x%08llx (length %u)\n",
               (unsigned long long)x->xsdt_address, x->length);
    }
}
