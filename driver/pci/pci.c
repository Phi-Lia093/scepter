/* ============================================================================
 * PCI (Peripheral Component Interconnect) Driver
 * ============================================================================ */

#include "driver/pci/pci.h"
#include "io.h"
#include "lib/printk.h"

/* Enumerated device registry and claimed BAR resources. */
static pci_device_t g_pci_devices[PCI_MAX_DEVICES];
static uint8_t g_pci_bar_claimed[PCI_MAX_DEVICES];
static int g_pci_device_count;

#define PCI_MAX_RESOURCES 64
static struct {
    uint32_t base;
    uint32_t size;
    uint8_t  is_io;
    uint8_t  used;
    uint8_t  owner_bus, owner_slot, owner_func, owner_bar;
} g_pci_resources[PCI_MAX_RESOURCES];

/* ============================================================================
 * PCI Configuration Space Access
 * ============================================================================ */

/**
 * Build PCI configuration address
 */
static inline uint32_t pci_make_address(uint8_t bus, uint8_t slot, 
                                        uint8_t func, uint8_t offset)
{
    return (1U << 31) |              /* Enable bit */
           ((uint32_t)bus << 16) |   /* Bus number */
           ((uint32_t)slot << 11) |  /* Device/slot number */
           ((uint32_t)func << 8) |   /* Function number */
           (offset & 0xFC);          /* Register offset (4-byte aligned) */
}

uint32_t pci_config_read_dword(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset)
{
    uint32_t address = pci_make_address(bus, slot, func, offset);
    outl(PCI_CONFIG_ADDRESS, address);
    return inl(PCI_CONFIG_DATA);
}

void pci_config_write_dword(uint8_t bus, uint8_t slot, uint8_t func, 
                             uint8_t offset, uint32_t value)
{
    uint32_t address = pci_make_address(bus, slot, func, offset);
    outl(PCI_CONFIG_ADDRESS, address);
    outl(PCI_CONFIG_DATA, value);
}

uint16_t pci_config_read_word(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset)
{
    uint32_t dword = pci_config_read_dword(bus, slot, func, offset & 0xFC);
    return (uint16_t)((dword >> ((offset & 2) * 8)) & 0xFFFF);
}

uint8_t pci_config_read_byte(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset)
{
    uint32_t dword = pci_config_read_dword(bus, slot, func, offset & 0xFC);
    return (uint8_t)((dword >> ((offset & 3) * 8)) & 0xFF);
}

/* ============================================================================
 * PCI Device Detection
 * ============================================================================ */

int pci_device_exists(uint8_t bus, uint8_t slot, uint8_t func)
{
    uint16_t vendor_id = pci_config_read_word(bus, slot, func, PCI_REG_VENDOR_ID);
    return (vendor_id != 0xFFFF && vendor_id != 0x0000);
}

int pci_read_device(uint8_t bus, uint8_t slot, uint8_t func, pci_device_t *device)
{
    if (!pci_device_exists(bus, slot, func)) {
        return -1;
    }
    
    device->bus = bus;
    device->slot = slot;
    device->func = func;
    
    /* Read vendor/device ID */
    uint32_t vendor_device = pci_config_read_dword(bus, slot, func, PCI_REG_VENDOR_ID);
    device->vendor_id = vendor_device & 0xFFFF;
    device->device_id = (vendor_device >> 16) & 0xFFFF;
    
    /* Read class/subclass/prog_if/revision */
    uint32_t class_info = pci_config_read_dword(bus, slot, func, PCI_REG_REVISION_ID);
    device->revision_id = class_info & 0xFF;
    device->prog_if = (class_info >> 8) & 0xFF;
    device->subclass = (class_info >> 16) & 0xFF;
    device->class_code = (class_info >> 24) & 0xFF;
    
    /* Read all 6 BARs */
    for (int i = 0; i < 6; i++) {
        device->bar[i] = pci_config_read_dword(bus, slot, func, PCI_REG_BAR0 + (i * 4));
    }
    
    /* Read interrupt info; resolve an unset line through the PIRQ router. */
    device->interrupt_line = pci_config_read_byte(bus, slot, func, PCI_REG_INTERRUPT_LINE);
    device->interrupt_pin = pci_config_read_byte(bus, slot, func, PCI_REG_INTERRUPT_PIN);
    if (device->interrupt_pin)
        pci_assign_irq(device);
    
    return 0;
}

/* ============================================================================
 * PCI Bus Scanning
 * ============================================================================ */

void pci_scan_devices(uint8_t class_code, uint8_t subclass,
                      void (*callback)(pci_device_t *device))
{
    pci_device_t device;
    
    /* Scan all buses */
    for (uint16_t bus = 0; bus < 256; bus++) {
        /* Scan all slots */
        for (uint8_t slot = 0; slot < 32; slot++) {
            /* Check function 0 first */
            if (!pci_device_exists(bus, slot, 0)) {
                continue;
            }
            
            /* Read header type to check for multi-function device */
            uint8_t header_type = pci_config_read_byte(bus, slot, 0, PCI_REG_HEADER_TYPE);
            uint8_t func_count = (header_type & 0x80) ? 8 : 1;  /* Multi-function? */
            
            /* Scan functions */
            for (uint8_t func = 0; func < func_count; func++) {
                if (pci_read_device(bus, slot, func, &device) != 0) {
                    continue;
                }
                
                /* Check if matches requested class/subclass */
                if ((class_code == 0xFF || device.class_code == class_code) &&
                    (subclass == 0xFF || device.subclass == subclass)) {
                    callback(&device);
                }
            }
        }
    }
}

/* ============================================================================
 * PCI Device Control
 * ============================================================================ */

void pci_enable_device(uint8_t bus, uint8_t slot, uint8_t func, uint16_t command_bits)
{
    uint16_t current = pci_config_read_word(bus, slot, func, PCI_REG_COMMAND);
    uint16_t new_command = current | command_bits;
    
    if (new_command != current) {
        /* Write back only if changed */
        uint32_t dword = pci_config_read_dword(bus, slot, func, PCI_REG_COMMAND);
        dword = (dword & 0xFFFF0000) | new_command;
        pci_config_write_dword(bus, slot, func, PCI_REG_COMMAND, dword);
    }
}

/* ============================================================================
 * PCI Initialization
 * ============================================================================ */

static void pci_print_device(pci_device_t *device)
{
    static const char *class_names[] = {
        "Unclassified", "Storage", "Network", "Display",
        "Multimedia", "Memory", "Bridge", "Simple Comm",
        "Base System", "Input", "Docking", "Processor",
        "Serial Bus", "Wireless", "Intelligent", "Satellite",
        "Encryption", "Signal Processing"
    };
    
    const char *class_name = (device->class_code < 18) ? 
                             class_names[device->class_code] : "Unknown";
    
    printk("[PCI] %02x:%02x.%x %s (%02x:%02x) - %04x:%04x\n",
           device->bus, device->slot, device->func,
           class_name, device->class_code, device->subclass,
           device->vendor_id, device->device_id);
}

static void pci_collect_device(pci_device_t *device)
{
    pci_print_device(device);
    if (device->interrupt_pin)
        printk("[PCI]   IRQ line %u pin %u\n",
               device->interrupt_line, device->interrupt_pin);
    if (g_pci_device_count < PCI_MAX_DEVICES)
        g_pci_devices[g_pci_device_count++] = *device;
}

void pci_init(void)
{
    printk("[PCI] Initializing PCI subsystem...\n");

    g_pci_device_count = 0;
    for (int i = 0; i < PCI_MAX_DEVICES; i++)
        g_pci_bar_claimed[i] = 0;

    /* Test if PCI is available by checking for host bridge */
    if (!pci_device_exists(0, 0, 0)) {
        printk("[PCI] No PCI host bridge found - PCI not available\n");
        return;
    }
    
    printk("[PCI] Scanning PCI bus...\n");
    
    /* Scan, print and register all devices. */
    pci_scan_devices(0xFF, 0xFF, pci_collect_device);
    
    printk("[PCI] %d devices registered\n", g_pci_device_count);
    printk("[PCI] PCI initialization complete\n");
}

/* ============================================================================
 * Resource tracking, BAR sizing, INTx/PIRQ routing and MSI
 * ============================================================================ */

static int pci_registry_index(const pci_device_t *dev)
{
    if (!dev)
        return -1;
    for (int i = 0; i < g_pci_device_count; i++) {
        if (g_pci_devices[i].bus == dev->bus &&
            g_pci_devices[i].slot == dev->slot &&
            g_pci_devices[i].func == dev->func)
            return i;
    }
    return -1;
}

int pci_get_device_count(void)
{
    return g_pci_device_count;
}

int pci_get_device(int index, pci_device_t *out)
{
    if (!out || index < 0 || index >= g_pci_device_count)
        return -1;
    *out = g_pci_devices[index];
    return 0;
}

int pci_find_device(uint16_t vendor, uint16_t device, pci_device_t *out)
{
    for (int i = 0; i < g_pci_device_count; i++) {
        if (g_pci_devices[i].vendor_id == vendor &&
            g_pci_devices[i].device_id == device) {
            if (out)
                *out = g_pci_devices[i];
            return 0;
        }
    }
    return -1;
}

uint32_t pci_bar_size(uint8_t bus, uint8_t slot, uint8_t func, int bar)
{
    if (bar < 0 || bar >= 6)
        return 0;
    uint8_t off = (uint8_t)(PCI_REG_BAR0 + bar * 4);
    uint32_t orig = pci_config_read_dword(bus, slot, func, off);
    if (orig == 0 || orig == 0xFFFFFFFF)
        return 0;

    int is_io = (orig & PCI_BAR_IO) ? 1 : 0;
    pci_config_write_dword(bus, slot, func, off, 0xFFFFFFFFu);
    uint32_t mask = pci_config_read_dword(bus, slot, func, off);
    pci_config_write_dword(bus, slot, func, off, orig);
    mask &= is_io ? ~0x3u : ~0xFu;
    if (mask == 0)
        return 0;
    return (~mask) + 1u;
}

int pci_claim_bar(const pci_device_t *dev, int bar)
{
    if (!dev || bar < 0 || bar >= 6)
        return -1;
    int idx = pci_registry_index(dev);
    if (idx < 0)
        return -1;
    uint32_t raw = g_pci_devices[idx].bar[bar];
    if (raw == 0 || (g_pci_bar_claimed[idx] & (1u << bar)))
        return -1;

    uint32_t size = pci_bar_size(dev->bus, dev->slot, dev->func, bar);
    if (size == 0)
        return -1;
    int is_io = (raw & PCI_BAR_IO) ? 1 : 0;
    uint32_t base = is_io ? (raw & ~0x3u) : (raw & ~0xFu);

    /* Reject overlaps with other claimed PCI ranges. */
    uint32_t end = base + size;
    for (int i = 0; i < PCI_MAX_RESOURCES; i++) {
        if (!g_pci_resources[i].used || g_pci_resources[i].is_io != is_io)
            continue;
        uint32_t r_end = g_pci_resources[i].base + g_pci_resources[i].size;
        if (base < r_end && g_pci_resources[i].base < end) {
            printk("[PCI] BAR conflict: %02x:%02x.%x bar%d 0x%x+0x%x\n",
                   dev->bus, dev->slot, dev->func, bar, base, size);
            return -1;
        }
    }

    for (int i = 0; i < PCI_MAX_RESOURCES; i++) {
        if (g_pci_resources[i].used)
            continue;
        g_pci_resources[i].base = base;
        g_pci_resources[i].size = size;
        g_pci_resources[i].is_io = (uint8_t)is_io;
        g_pci_resources[i].used = 1;
        g_pci_resources[i].owner_bus = dev->bus;
        g_pci_resources[i].owner_slot = dev->slot;
        g_pci_resources[i].owner_func = dev->func;
        g_pci_resources[i].owner_bar = (uint8_t)bar;
        g_pci_bar_claimed[idx] |= (uint8_t)(1u << bar);
        return 0;
    }
    return -1;
}

void pci_release_bar(const pci_device_t *dev, int bar)
{
    if (!dev || bar < 0 || bar >= 6)
        return;
    int idx = pci_registry_index(dev);
    if (idx < 0)
        return;
    g_pci_bar_claimed[idx] &= (uint8_t)~(1u << bar);
    for (int i = 0; i < PCI_MAX_RESOURCES; i++) {
        if (g_pci_resources[i].used &&
            g_pci_resources[i].owner_bus == dev->bus &&
            g_pci_resources[i].owner_slot == dev->slot &&
            g_pci_resources[i].owner_func == dev->func &&
            g_pci_resources[i].owner_bar == bar) {
            g_pci_resources[i].used = 0;
        }
    }
}

/* Locate a PIIX/ICH ISA bridge and read one PIRQ link (A-D) register.
 * Returns the routed IRQ or -1. */
static int pci_pirq_irq(uint8_t link)
{
    for (int bus = 0; bus < 256; bus++) {
        for (int slot = 0; slot < 32; slot++) {
            for (int func = 0; func < 8; func++) {
                if (!pci_device_exists((uint8_t)bus, (uint8_t)slot,
                                       (uint8_t)func))
                    continue;
                uint16_t vendor = pci_config_read_word((uint8_t)bus,
                                        (uint8_t)slot, (uint8_t)func,
                                        PCI_REG_VENDOR_ID);
                uint32_t cls = pci_config_read_dword((uint8_t)bus,
                                        (uint8_t)slot, (uint8_t)func,
                                        PCI_REG_REVISION_ID);
                if (vendor == 0x8086 && ((cls >> 24) & 0xFF) == 0x06 &&
                    ((cls >> 16) & 0xFF) == 0x01) {
                    uint8_t v = pci_config_read_byte((uint8_t)bus,
                                    (uint8_t)slot, (uint8_t)func,
                                    (uint8_t)(0x60 + (link & 3)));
                    if (v & 0x80)
                        return -1;      /* link disabled */
                    int irq = v & 0x0F;
                    if (irq == 0 || irq == 2)
                        return -1;
                    return irq;
                }
                if (func == 0) {
                    uint8_t hdr = pci_config_read_byte((uint8_t)bus,
                                        (uint8_t)slot, 0,
                                        PCI_REG_HEADER_TYPE);
                    if (!(hdr & 0x80))
                        break;
                }
            }
        }
    }
    return -1;
}

int pci_assign_irq(pci_device_t *dev)
{
    if (!dev || !dev->interrupt_pin)
        return -1;
    if (dev->interrupt_line < 16 && dev->interrupt_line != 0)
        return dev->interrupt_line;
    /* Standard PIRQ swizzle: pin A..D rotated by slot number. */
    uint8_t link = (uint8_t)((dev->slot + dev->interrupt_pin - 1) & 3);
    int irq = pci_pirq_irq(link);
    if (irq < 0)
        return -1;
    uint32_t dword = pci_config_read_dword(dev->bus, dev->slot, dev->func,
                                           PCI_REG_INTERRUPT_LINE);
    dword = (dword & 0xFFFFFF00u) | (uint32_t)irq;
    pci_config_write_dword(dev->bus, dev->slot, dev->func,
                           PCI_REG_INTERRUPT_LINE, dword);
    dev->interrupt_line = (uint8_t)irq;
    return irq;
}

uint8_t pci_find_capability(const pci_device_t *dev, uint8_t cap_id)
{
    if (!dev)
        return 0;
    uint16_t status = pci_config_read_word(dev->bus, dev->slot, dev->func,
                                           PCI_REG_STATUS);
    if (!(status & 0x10))
        return 0;
    uint8_t ptr = pci_config_read_byte(dev->bus, dev->slot, dev->func,
                                       0x34) & 0xFC;
    for (int guard = 0; guard < 48 && ptr >= 0x40; guard++) {
        uint8_t id = pci_config_read_byte(dev->bus, dev->slot, dev->func,
                                          ptr);
        if (id == cap_id)
            return ptr;
        uint8_t next = pci_config_read_byte(dev->bus, dev->slot, dev->func,
                                            (uint8_t)(ptr + 1)) & 0xFC;
        if (next == 0 || next == ptr)
            break;
        ptr = next;
    }
    return 0;
}

int pci_msi_enable(const pci_device_t *dev, uint8_t vector)
{
    uint8_t cap = pci_find_capability(dev, 0x05);
    if (!cap)
        return -1;
    uint32_t ctrl_dword = pci_config_read_dword(dev->bus, dev->slot,
                        dev->func, (uint8_t)((cap + 2) & ~3));
    uint32_t shift = (cap + 2) & 3;
    uint16_t ctrl = (uint16_t)(ctrl_dword >> (shift * 8));
    int is64 = (ctrl & 0x80) != 0;
    uint32_t addr = 0xFEE00000u;    /* LAPIC message address */
    uint32_t data = vector;

    pci_config_write_dword(dev->bus, dev->slot, dev->func,
                           (uint8_t)(cap + 4), addr);
    if (is64) {
        pci_config_write_dword(dev->bus, dev->slot, dev->func,
                               (uint8_t)(cap + 8), 0);
        pci_config_write_dword(dev->bus, dev->slot, dev->func,
                               (uint8_t)(cap + 12), data);
    } else {
        pci_config_write_dword(dev->bus, dev->slot, dev->func,
                               (uint8_t)(cap + 8), data);
    }
    ctrl |= 0x0001u;    /* MSI enable */
    uint32_t v = pci_config_read_dword(dev->bus, dev->slot, dev->func,
                                       (uint8_t)((cap + 2) & ~3));
    uint32_t mask = 0xFFFFu << (shift * 8);
    v = (v & ~mask) | ((uint32_t)ctrl << (shift * 8));
    pci_config_write_dword(dev->bus, dev->slot, dev->func,
                           (uint8_t)((cap + 2) & ~3), v);
    return 0;
}