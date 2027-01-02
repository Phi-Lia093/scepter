/*
 * Scepter boot loader - stage 2: boot volume filesystem, single kernel.img,
 * ELF32 and initramfs loader.
 *
 * Runs as 16-bit code (clang -m16) in "unreal mode" so that 32-bit C
 * pointers can reach memory above 1 MiB.  stage2.S switches in and out of
 * unreal mode around every BIOS disk call; this file only sees the flat
 * data segments.
 *
 * The boot volume is an MBR partition of type 0xDA created by
 * tools/mk_bootpart.sh and placed on the disk by tools/assemble_image.sh.  It contains the bootfs superblock and three fixed
 * files: "bcb" (4 KiB Boot Control Block), "kernel.img" and "initrd.img"
 * (the gzip-cpio initramfs image extent).  There is a single kernel image
 * and no A/B slot or fallback; any failure is a boot error.  The optional
 * initramfs is loaded from its initrd.img extent using the BCB initramfs
 * offset/size/CRC.
 *
 * Memory use (all below 1 MiB unless noted):
 *     0x04000  bootfs superblock (512 bytes)
 *     0x05000  Boot Control Block (4 KiB)
 *     0x06000  boot_info_t hand-off area (BOOT_INFO_ADDR, see bootinfo.h)
 *     0x07C00  stack top (grows down)
 *     0x07E00  this stage (up to 16 KiB)
 *     0x10000  sector bounce buffer (64 KiB)
 *     0x20000  CRC/file buffer (64 KiB)
 *     0x100000 kernel load address (physical, above 1 MiB)
 *     0x800000 optional initramfs load address
 */
#include <stdint.h>
#include "bootinfo.h"
#include "boot_control_block.h"
#include "bootfs.h"

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;

#define NULL ((void *)0)

#define SCRATCH_ADDR     0x00005000u
#define BOOTFS_SUPER_ADDR 0x00004000u
#define BOUNCE_ADDR      0x00010000u
#define FILE_BUF_ADDR    0x00020000u
#define INITRAMFS_ADDR   0x00800000u

#define MAX_PHDRS        16
#define PT_LOAD          1
#define MIN_KERNEL_PHYS  0x00100000u

/* 32-bit ELF structures (the only format the i386 target loads). */
typedef struct {
    u8  e_ident[16];
    u16 e_type;
    u16 e_machine;
    u32 e_version;
    u32 e_entry;
    u32 e_phoff;
    u32 e_shoff;
    u32 e_flags;
    u16 e_ehsize;
    u16 e_phentsize;
    u16 e_phnum;
    u16 e_shentsize;
    u16 e_shnum;
    u16 e_shstrndx;
} __attribute__((packed)) elf32_ehdr;

typedef struct {
    u32 p_type;
    u32 p_offset;
    u32 p_vaddr;
    u32 p_paddr;
    u32 p_filesz;
    u32 p_memsz;
    u32 p_flags;
    u32 p_align;
} __attribute__((packed)) elf32_phdr;

/* BIOS disk address packet (must live below 64 KiB, we keep it on stack). */
typedef struct {
    u8  size;
    u8  zero;
    u16 count;
    u16 off;
    u16 seg;
    u32 lba_lo;
    u32 lba_hi;
} __attribute__((packed)) dap_t;

/* Provided by stage2.S */
extern u8 boot_drive;
extern void unreal_enter(void);
extern void unreal_leave(void);
extern void boot_jump(u32 entry, u32 boot_info_phys) __attribute__((noreturn));

/* ------------------------------------------------------------------------- */
/* tiny freestanding runtime                                                 */
/* ------------------------------------------------------------------------- */

void *memset(void *dst, int c, u32 n)
{
    u8 *p = (u8 *)dst;
    while (n--)
        *p++ = (u8)c;
    return dst;
}

void *memcpy(void *dst, const void *src, u32 n)
{
    u8 *d = (u8 *)dst;
    const u8 *s = (const u8 *)src;
    while (n--)
        *d++ = *s++;
    return dst;
}

static inline void outb(u16 port, u8 val)
{
    __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline u8 inb(u16 port)
{
    u8 r;
    __asm__ volatile("inb %1, %0" : "=a"(r) : "Nd"(port));
    return r;
}

/* COM1 serial output: boot diagnostics before the kernel owns the UART. */
#define COM1 0x3F8u

static void serial_init(void)
{
    outb(COM1 + 1, 0x00);
    outb(COM1 + 3, 0x80);
    outb(COM1 + 0, 0x01);
    outb(COM1 + 1, 0x00);
    outb(COM1 + 3, 0x03);
    outb(COM1 + 2, 0xC7);
    outb(COM1 + 4, 0x0B);
}

static void serial_putc(char c)
{
    while (!(inb(COM1 + 5) & 0x20))
        ;
    outb(COM1, (u8)c);
}

static void serial_puts(const char *s)
{
    while (*s) {
        if (*s == '\n')
            serial_putc('\r');
        serial_putc(*s++);
    }
}

static void serial_puthex8(u8 v)
{
    static const char hex[] = "0123456789abcdef";
    serial_putc(hex[v >> 4]);
    serial_putc(hex[v & 0xF]);
}

static void __attribute__((noreturn)) fatal(const char *msg)
{
    serial_puts("BOOT ERROR: ");
    serial_puts(msg);
    serial_puts("\n");
    for (;;) {
        __asm__ volatile("cli; hlt");
    }
}

/* ------------------------------------------------------------------------- */
/* BIOS disk access (INT 13h LBA with a CHS fallback for 486-era BIOSes)     */
/* ------------------------------------------------------------------------- */

static u8 disk_force_chs;
static u8 chs_ready;
static u16 chs_sectors;
static u16 chs_heads;
static u32 chs_cylinders;

static u8 disk_read_geometry(void)
{
    u32 ax = 0x0800u, bx = 0, cx = 0, dx = (u32)boot_drive, flags = 0;

    if (chs_ready)
        return chs_sectors != 0 && chs_heads != 0;
    chs_ready = 1;

    unreal_leave();
    __asm__ volatile(
        "int $0x13\n\t"
        "pushfl\n\t"
        "popl %%esi\n\t"
        : "+a"(ax), "+b"(bx), "+c"(cx), "+d"(dx), "=S"(flags)
        :
        : "memory", "cc");
    unreal_enter();

    if (flags & 1)
        return 0;

    u32 spt = cx & 0x3Fu;
    u32 heads = ((dx >> 8) & 0xFFu) + 1u;
    u32 cyl = (((cx >> 8) & 0xFFu) | ((cx & 0xC0u) << 2)) + 1u;
    if (spt == 0 || heads == 0 || heads > 256u || cyl == 0)
        return 0;

    chs_sectors = (u16)spt;
    chs_heads = (u16)heads;
    chs_cylinders = cyl;
    serial_puts("stage2: CHS geometry heads=");
    serial_puthex8((u8)(heads & 0xFFu));
    serial_puts(" spt=");
    serial_puthex8((u8)spt);
    serial_puts("\n");
    return 1;
}

static u8 disk_read_chs_one(u32 lba, u16 seg, u16 off)
{
    u32 per_cyl = (u32)chs_sectors * chs_heads;
    u32 cyl = lba / per_cyl;
    u32 rem = lba % per_cyl;
    u32 head = rem / chs_sectors;
    u32 sector = rem % chs_sectors + 1u;
    u16 ax = 0x0201u;
    u16 bx = off;
    u16 cx = (u16)(((cyl & 0xFFu) << 8) |
                   (((cyl >> 8) & 0x3u) << 6) |
                   (sector & 0x3Fu));
    u16 dx = (u16)((head << 8) | boot_drive);
    u32 flags = 0;

    unreal_leave();
    __asm__ volatile(
        "movw %5, %%es\n\t"
        "int $0x13\n\t"
        "pushfl\n\t"
        "popl %%esi\n\t"
        : "+a"(ax), "+c"(cx), "+d"(dx), "+b"(bx), "=S"(flags)
        : "r"(seg)
        : "memory", "cc");
    unreal_enter();

    (void)flags;
    return (u8)(ax >> 8);
}

static u8 disk_read(u32 lba, u16 count, u16 seg, u16 off)
{
    dap_t dap;
    u16 ax;
    u8 dl;

    if (!disk_force_chs) {
        dap.size = 16;
        dap.zero = 0;
        dap.count = count;
        dap.off = off;
        dap.seg = seg;
        dap.lba_lo = lba;
        dap.lba_hi = 0;

        ax = 0x4200;
        dl = boot_drive;

        unreal_leave();
        __asm__ volatile("int $0x13"
                         : "+a"(ax)
                         : "d"(dl), "S"(&dap)
                         : "memory", "cc");
        unreal_enter();

        if ((ax >> 8) == 0)
            return 0;
    }

    if (!disk_read_geometry())
        return 9;

    for (u32 i = 0; i < count; i++) {
        u8 err = disk_read_chs_one(lba + i, seg, (u16)(off + i * 512u));
        if (err) {
            serial_puts("stage2: CHS read err=0x");
            serial_puthex8(err);
            serial_puts("\n");
            return err;
        }
    }
    (void)chs_cylinders;
    return 0;
}

/* ------------------------------------------------------------------------- */
/* VBE INT 10h BIOS mode setup (real mode, low-memory buffers)               */
/* ------------------------------------------------------------------------- */

/*
 * VBE 2.0 controller/mode information.  These live in low memory below
 * 64 KiB so the real-mode BIOS call can reach them with ES=0:DI=pointer
 * (unreal_leave() reloads the real-mode 64 KiB segment limits).
 */
#define VBE_INFO_ADDR     0x00003000u
#define VBE_MODEINFO_ADDR 0x00003400u

typedef struct __attribute__((packed)) {
    u8  signature[4];
    u16 version;
    u32 oem_string_ptr;
    u8  capabilities[4];
    u32 video_mode_ptr;     /* real-mode far pointer: offset:segment */
    u16 total_memory;
    u16 oem_software_rev;
    u32 oem_vendor_name_ptr;
    u32 oem_product_name_ptr;
    u32 oem_product_rev_ptr;
    u8  reserved[222];
    u8  oem_data[256];
} __attribute__((packed)) vbe_info_t;

typedef struct __attribute__((packed)) {
    u16 mode_attributes;
    u8  win_a_attributes;
    u8  win_b_attributes;
    u16 win_granularity;
    u16 win_size;
    u16 win_a_segment;
    u16 win_b_segment;
    u32 win_func_ptr;
    u16 bytes_per_scanline;
    u16 x_resolution;
    u16 y_resolution;
    u8  x_char_size;
    u8  y_char_size;
    u8  number_of_planes;
    u8  bits_per_pixel;
    u8  number_of_banks;
    u8  memory_model;
    u8  bank_size;
    u8  number_of_images;
    u8  reserved0;
    u8  red_mask_size;
    u8  red_field_position;
    u8  green_mask_size;
    u8  green_field_position;
    u8  blue_mask_size;
    u8  blue_field_position;
    u8  rsv_mask_size;
    u8  rsv_field_position;
    u8  direct_color_mode_info;
    u32 phys_base_ptr;
    u8  rest[212];
} __attribute__((packed)) vbe_mode_info_t;

/* One INT 10h VBE BIOS call, with ES=0 and DI pointing at a low buffer.
 * Mirrors e820_bios(): unreal_leave() drops to 64 KiB real-mode segments,
 * the BIOS call runs, then unreal_enter() restores the flat data segments. */
static u32 vbe_int10(u32 eax, u32 ebx, u32 ecx, u32 edx, u32 edi)
{
    u32 flags;

    unreal_leave();
    __asm__ volatile(
        "cld\n\t"
        "int $0x10\n\t"
        "pushfl\n\t"
        "popl %%esi\n\t"
        : "+a"(eax), "+b"(ebx), "+c"(ecx), "+d"(edx), "+D"(edi),
          "=S"(flags)
        :
        : "memory", "cc");
    unreal_enter();
    return eax;
}

static u32 vbe_far_to_phys(u32 far_ptr)
{
    return ((far_ptr >> 16) << 4) + (far_ptr & 0xFFFFu);
}

static u32 vbe_mask(u8 size, u8 pos)
{
    if (size == 0 || size > 32)
        return 0;
    return ((size == 32 ? 0xFFFFFFFFu : ((1u << size) - 1u)) << pos);
}

/*
 * Try the real-mode VBE INT 10h BIOS.  Uses low-memory buffers at
 * VBE_INFO_ADDR/VBE_MODEINFO_ADDR.  Returns 1 and fills the boot-info
 * framebuffer fields on success, 0 when VBE is absent/unusable.
 */
static int vbe_set_mode_int10(boot_info_t *bi)
{
    vbe_info_t *info = (vbe_info_t *)VBE_INFO_ADDR;
    vbe_mode_info_t *mi = (vbe_mode_info_t *)VBE_MODEINFO_ADDR;
    u16 mode, chosen = 0;
    int best = -1;
    u32 modes;

    memset(info, 0, 512);
    info->signature[0] = 'V';
    info->signature[1] = 'E';
    info->signature[2] = 'S';
    info->signature[3] = 'A';

    if ((vbe_int10(0x4F00u, 0, 0, 0, VBE_INFO_ADDR) & 0xFFFFu) != 0x004Fu)
        return 0;
    if (info->signature[0] != 'V' || info->signature[1] != 'E' ||
        info->signature[2] != 'S' || info->signature[3] != 'A')
        return 0;

    modes = vbe_far_to_phys(info->video_mode_ptr);
    if (modes == 0 || modes >= 0x100000u)
        return 0;

    for (u32 i = 0; i < 256; i++) {
        mode = *(volatile u16 *)(u32)(modes + i * 2);
        if (mode == 0xFFFF)
            break;

        memset(mi, 0, 256);
        if ((vbe_int10(0x4F01u, 0, mode, 0, VBE_MODEINFO_ADDR) & 0xFFFFu)
            != 0x004Fu)
            continue;
        if (!(mi->mode_attributes & 0x0001))  /* mode supported */
            continue;
        if (!(mi->mode_attributes & 0x0010))  /* graphics mode */
            continue;
        if (!(mi->mode_attributes & 0x0080))  /* linear framebuffer */
            continue;
        if (mi->memory_model != 6)            /* direct colour */
            continue;
        if (mi->bits_per_pixel != 16 && mi->bits_per_pixel != 24 &&
            mi->bits_per_pixel != 32)
            continue;
        if (mi->x_resolution < 640 || mi->y_resolution < 480 ||
            mi->x_resolution > 4096 || mi->y_resolution > 4096)
            continue;
        if (mi->phys_base_ptr == 0)
            continue;
        {
            /* Prefer 32bpp, then the resolution closest to 1024x768. */
            int dx = (int)mi->x_resolution - 1024;
            int dy = (int)mi->y_resolution - 768;
            if (dx < 0) dx = -dx;
            if (dy < 0) dy = -dy;
            int score = (int)mi->bits_per_pixel * 1000000 - dx * 1000 - dy * 1000;
            if (score > best) {
                best = score;
                chosen = mode;
            }
        }
    }
    if (chosen == 0)
        return 0;

    memset(mi, 0, 256);
    if ((vbe_int10(0x4F01u, 0, chosen, 0, VBE_MODEINFO_ADDR) & 0xFFFFu)
        != 0x004Fu)
        return 0;

    /* SetMode: BX = mode | 0x4000 (linear framebuffer). */
    if ((vbe_int10(0x4F02u, (u32)(chosen | 0x4000u), 0, 0, 0) & 0xFFFFu)
        != 0x004Fu)
        return 0;

    u32 pitch = mi->bytes_per_scanline;
    if (pitch == 0)
        pitch = (u32)mi->x_resolution * (mi->bits_per_pixel / 8);
    bi->fb_addr = mi->phys_base_ptr;
    bi->fb_width = mi->x_resolution;
    bi->fb_height = mi->y_resolution;
    bi->fb_pitch = pitch;
    bi->fb_bpp = mi->bits_per_pixel;
    bi->fb_red_mask = vbe_mask(mi->red_mask_size, mi->red_field_position);
    bi->fb_green_mask = vbe_mask(mi->green_mask_size, mi->green_field_position);
    bi->fb_blue_mask = vbe_mask(mi->blue_mask_size, mi->blue_field_position);
    bi->boot_mode = 1;

    serial_puts("stage2: VBE INT10 ");
    serial_puthex8((u8)(mi->x_resolution >> 8));
    serial_puthex8((u8)(mi->x_resolution & 0xFF));
    serial_puts("x");
    serial_puthex8((u8)(mi->y_resolution >> 8));
    serial_puthex8((u8)(mi->y_resolution & 0xFF));
    serial_puts("x");
    serial_puthex8(mi->bits_per_pixel);
    serial_puts(" base 0x");
    serial_puthex8((u8)(mi->phys_base_ptr >> 24));
    serial_puthex8((u8)(mi->phys_base_ptr >> 16));
    serial_puthex8((u8)(mi->phys_base_ptr >> 8));
    serial_puthex8((u8)(mi->phys_base_ptr & 0xFF));
    serial_puts("\n");
    return 1;
}

/* ------------------------------------------------------------------------- */
/* VBE DISPI mode setup (port 0x01CE/0x01CF)                                 */
/* ------------------------------------------------------------------------- */

/*
 * Fallback for cards that expose the VBE/DISPI register pair but where the
 * INT 10h VBE interface is absent/unusable.  This is a plain port sequence
 * that works from unreal mode; the framebuffer address is the display
 * device's largest PCI memory BAR.  Cards without either keep text mode.
 */
#define VBE_DISPI_INDEX_ID        0x0
#define VBE_DISPI_INDEX_XRES      0x1
#define VBE_DISPI_INDEX_YRES      0x2
#define VBE_DISPI_INDEX_BPP       0x3
#define VBE_DISPI_INDEX_ENABLE    0x4
#define VBE_DISPI_DISABLED        0x00
#define VBE_DISPI_ENABLED         0x01
#define VBE_DISPI_LFB_ENABLED     0x40
#define VBE_DISPI_NO_CLEARMEM     0x80
#define VBE_DISPI_ID_BOCHS        0xB0C4
#define VBE_DISPI_ID_QEMU         0xB0C5

static inline void vbe_outw(u16 port, u16 val)
{
    __asm__ volatile("outw %0, %1" : : "a"(val), "Nd"(port));
}

static inline u16 vbe_inw(u16 port)
{
    u16 v;
    __asm__ volatile("inw %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static void disp_write(u16 idx, u16 val)
{
    vbe_outw(0x01CE, idx);
    vbe_outw(0x01CF, val);
}

static u16 disp_read(u16 idx)
{
    vbe_outw(0x01CE, idx);
    return vbe_inw(0x01CF);
}

/*
 * PCI config-space access for the display device's memory BAR.  In -m16
 * the assembler runs in 16-bit mode, so use the register-port forms with
 * "d" operands (which the assembler accepts) rather than 32-bit-immediate
 * port forms that would be encoded differently.
 */
static u32 pci_cfg_read(u8 bus, u8 slot, u8 func, u8 off)
{
    u32 addr = 0x80000000u | ((u32)bus << 16) | ((u32)slot << 11) |
               ((u32)func << 8) | (off & 0xFCu);
    u32 val;
    __asm__ volatile("outl %%eax, %%dx" : : "a"(addr), "d"((u16)0x0CF8)
                     : "memory");
    __asm__ volatile("inl %%dx, %%eax" : "=a"(val) : "d"((u16)0x0CFC)
                     : "memory");
    return val;
}

static void pci_cfg_write(u8 bus, u8 slot, u8 func, u8 off, u32 val)
{
    u32 addr = 0x80000000u | ((u32)bus << 16) | ((u32)slot << 11) |
               ((u32)func << 8) | (off & 0xFCu);
    __asm__ volatile("outl %%eax, %%dx" : : "a"(addr), "d"((u16)0x0CF8)
                     : "memory");
    __asm__ volatile("outl %%eax, %%dx" : : "a"(val), "d"((u16)0x0CFC)
                     : "memory");
}

/*
 * Find the display device (PCI class 0x03) and its largest memory BAR --
 * the linear framebuffer window.  Fills the bus/slot/func and returns the
 * BAR size (> 0) or 0 when no display is found.
 */
static u32 disp_find_display(u8 *out_bus, u8 *out_slot, u8 *out_func,
                             u32 *out_base)
{
    u32 best_size = 0;
    u8 bus, slot, func;

    for (bus = 0; bus < 2; bus++) {
        for (slot = 0; slot < 32; slot++) {
            for (func = 0; func < 8; func++) {
                u32 id = pci_cfg_read(bus, slot, func, 0x00);
                if ((id & 0xFFFFu) == 0xFFFFu)
                    break;
                if ((pci_cfg_read(bus, slot, func, 0x08) >> 24) != 0x03)
                    continue;
                for (int i = 0; i < 6; i++) {
                    u8 boff = (u8)(0x10 + i * 4);
                    u32 bar = pci_cfg_read(bus, slot, func, boff);
                    if ((bar & 1u) || (bar & ~0xFu) == 0)
                        continue;               /* I/O or unassigned */
                    pci_cfg_write(bus, slot, func, boff, 0xFFFFFFFFu);
                    u32 mask = pci_cfg_read(bus, slot, func, boff);
                    pci_cfg_write(bus, slot, func, boff, bar);
                    u32 size = ~(mask & ~0xFu) + 1u;
                    if (size < 64u * 1024u)
                        continue;
                    if (size > best_size) {
                        best_size = size;
                        *out_bus = bus;
                        *out_slot = slot;
                        *out_func = func;
                        *out_base = bar & ~0xFu;
                    }
                }
            }
        }
    }
    return best_size;
}

/*
 * Switch the display to a VBE DISPI linear graphics mode.  Fills the
 * framebuffer fields of *bi and returns 1 on success, 0 when DISPI is
 * absent or no mode is usable (the caller keeps text mode).
 */
static int vbe_set_mode_bios(boot_info_t *bi)
{
    static const u16 ids[] = { VBE_DISPI_ID_QEMU, VBE_DISPI_ID_BOCHS };
    static const struct { u16 w, h, bpp; } modes[] = {
        { 1024, 768, 32 }, { 800, 600, 32 }, { 640, 480, 32 },
        { 1024, 768, 24 }, { 800, 600, 24 }, { 640, 480, 24 },
        { 1024, 768, 16 }, { 800, 600, 16 }, { 640, 480, 16 },
    };
    u8 dbus = 0, dslot = 0, dfunc = 0;
    u32 base = 0;
    u16 id = disp_read(VBE_DISPI_INDEX_ID);
    int known = 0;

    for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        if (id == ids[i])
            known = 1;
    }
    if (!known) {
        serial_puts("stage2: no VBE DISPI interface\n");
        return 0;
    }
    if (!disp_find_display(&dbus, &dslot, &dfunc, &base)) {
        serial_puts("stage2: no PCI display device for VBE\n");
        return 0;
    }
    /* Enable memory-mapped I/O on the display device. */
    pci_cfg_write(dbus, dslot, dfunc, 0x04,
                  pci_cfg_read(dbus, dslot, dfunc, 0x04) | 0x2u);

    for (unsigned i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        u16 w = modes[i].w, h = modes[i].h, bpp = modes[i].bpp;

        disp_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_DISABLED);
        disp_write(VBE_DISPI_INDEX_XRES, w);
        disp_write(VBE_DISPI_INDEX_YRES, h);
        disp_write(VBE_DISPI_INDEX_BPP, bpp);
        disp_write(VBE_DISPI_INDEX_ENABLE,
                   VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED);

        u16 rx = disp_read(VBE_DISPI_INDEX_XRES);
        u16 ry = disp_read(VBE_DISPI_INDEX_YRES);
        u16 rb = disp_read(VBE_DISPI_INDEX_BPP);
        if (rx == 0 || ry == 0 ||
            (rb != 16 && rb != 24 && rb != 32)) {
            disp_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_DISABLED);
            continue;
        }

        u32 pitch = (u32)rx * (u32)(rb / 8);
        bi->fb_addr = base;
        bi->fb_width = rx;
        bi->fb_height = ry;
        bi->fb_pitch = pitch;
        bi->fb_bpp = (u8)rb;
        if (rb == 16) {
            bi->fb_red_mask = 0xF800u;
            bi->fb_green_mask = 0x07E0u;
            bi->fb_blue_mask = 0x001Fu;
        } else {
            bi->fb_red_mask = 0xFF0000u;
            bi->fb_green_mask = 0x00FF00u;
            bi->fb_blue_mask = 0x0000FFu;
        }
        bi->boot_mode = 1;

        serial_puts("stage2: VBE DISPI ");
        serial_puthex8((u8)(rx >> 8));
        serial_puthex8((u8)(rx & 0xFF));
        serial_puts("x");
        serial_puthex8((u8)(ry >> 8));
        serial_puthex8((u8)(ry & 0xFF));
        serial_puts("x");
        serial_puthex8((u8)rb);
        serial_puts(" base 0x");
        serial_puthex8((u8)(base >> 24));
        serial_puthex8((u8)(base >> 16));
        serial_puthex8((u8)(base >> 8));
        serial_puthex8((u8)(base & 0xFF));
        serial_puts("\n");
        return 1;
    }

    serial_puts("stage2: no usable VBE DISPI mode\n");
    return 0;
}

/* ------------------------------------------------------------------------- */
/* BIOS E820 memory map                                                      */
/* ------------------------------------------------------------------------- */

/*
 * One INT 15h, EAX=E820 call.  The BIOS writes the entry to ES:DI (ES is 0
 * after unreal_leave(), and buf is below 64 KiB), returns the "SMAP"
 * signature in EAX, the continuation value in EBX and the entry size in ECX.
 * CF is returned through *out_cf.  24 bytes are requested so the ACPI 3.0
 * attribute word is included when the BIOS provides it.
 */
static u32 e820_bios(u32 cont, void *buf, u32 *out_ebx, u32 *out_ecx,
                     u8 *out_cf)
{
    u32 eax = 0xE820u;
    u32 ebx = cont;
    u32 ecx = 24;
    u32 edx = 0x534D4150u;      /* "SMAP" */
    u32 flags;

    unreal_leave();
    __asm__ volatile(
        "cld\n\t"
        "int $0x15\n\t"
        "pushfl\n\t"
        "popl %%esi\n\t"
        : "+a"(eax), "+b"(ebx), "+c"(ecx), "+d"(edx), "=S"(flags)
        : "D"(buf)
        : "memory", "cc");
    unreal_enter();

    *out_ebx = ebx;
    *out_ecx = ecx;
    *out_cf = (u8)(flags & 1);
    return eax;
}

static void bootinfo_add_e820(boot_info_t *bi, uint64_t base,
                              uint64_t length, u32 type)
{
    if (length == 0 || bi->e820_count >= BOOT_INFO_MAX_E820)
        return;
    boot_e820_entry_t *e = &bi->e820[bi->e820_count++];
    e->base = base;
    e->length = length;
    e->type = type;
    e->acpi = 0;
}

/* E801 and INT 15h AH=88 memory fallbacks for a BIOS without E820. */
static void bootinfo_collect_e820_legacy(boot_info_t *bi)
{
    u32 ax, bx, cx, dx, flags;

    bi->e820_count = 0;

    ax = 0xE801u; bx = 0; cx = 0; dx = 0;
    unreal_leave();
    __asm__ volatile(
        "cld\n\t"
        "int $0x15\n\t"
        "pushfl\n\t"
        "popl %%esi\n\t"
        : "+a"(ax), "+b"(bx), "+c"(cx), "+d"(dx), "=S"(flags)
        :
        : "memory", "cc");
    unreal_enter();

    if (!(flags & 1)) {
        u32 low = (ax ? ax : cx) & 0xFFFFu;
        u32 high = (bx ? bx : dx) & 0xFFFFu;
        bootinfo_add_e820(bi, 0, 0x9FC00u, BOOT_E820_USABLE);
        if (low)
            bootinfo_add_e820(bi, 0x100000u,
                              (uint64_t)low * 1024u, BOOT_E820_USABLE);
        if (high)
            bootinfo_add_e820(bi, 0x1000000u,
                              (uint64_t)high * 65536u, BOOT_E820_USABLE);
    }

    if (bi->e820_count == 0) {
        ax = 0x8800u; flags = 0;
        unreal_leave();
        __asm__ volatile(
            "cld\n\t"
            "int $0x15\n\t"
            "pushfl\n\t"
            "popl %%esi\n\t"
            : "+a"(ax), "=S"(flags)
            :
            : "memory", "cc");
        unreal_enter();
        if (!(flags & 1)) {
            bootinfo_add_e820(bi, 0, 0x9FC00u, BOOT_E820_USABLE);
            if (ax)
                bootinfo_add_e820(bi, 0x100000u,
                                  (uint64_t)(ax & 0xFFFFu) * 1024u,
                                  BOOT_E820_USABLE);
        }
    }
}

static void bootinfo_collect_e820(boot_info_t *bi)
{
    u32 cont = 0;
    u32 count = 0;

    while (count < BOOT_INFO_MAX_E820) {
        u32 ebx = 0, ecx = 0;
        u8 cf = 0;
        u32 sig = e820_bios(cont, &bi->e820[count], &ebx, &ecx, &cf);

        if (cf)
            break;
        if (sig != 0x534D4150u)
            break;
        if (ecx >= 20 && bi->e820[count].length != 0)
            count++;            /* zero-length entries are ignored */
        if (ebx == 0)
            break;
        cont = ebx;
    }
    bi->e820_count = count;
}

/* ------------------------------------------------------------------------- */
/* Raw boot volume / Boot Control Block                                     */
/* ------------------------------------------------------------------------- */

static u32 crc32_update(u32 crc, const u8 *p, u32 n)
{
    while (n--) {
        crc ^= *p++;
        for (int i = 0; i < 8; i++)
            crc = (crc >> 1) ^ (0xEDB88320u & (u32)(-(int)(crc & 1)));
    }
    return crc;
}

static u32 crc32_buf(const void *p, u32 n)
{
    return crc32_update(0xFFFFFFFFu, (const u8 *)p, n) ^ 0xFFFFFFFFu;
}

static int raw_read_file(u32 part_lba, u32 file_byte, u32 off,
                         void *dst, u32 len)
{
    u32 done = 0;
    while (done < len) {
        u32 chunk = len - done;
        if (chunk > 32768u)
            chunk = 32768u;
        u32 abs = file_byte + off + done;
        u32 lba = part_lba + abs / 512u;
        u32 skip = abs & 511u;
        u32 sectors = (skip + chunk + 511u) / 512u;
        if (disk_read(lba, (u16)sectors, 0x1000, 0))
            return -1;
        memcpy((u8 *)dst + done, (const u8 *)BOUNCE_ADDR + skip, chunk);
        done += chunk;
    }
    return 0;
}

static u32 raw_file_crc(u32 part_lba, u32 file_byte, u32 size)
{
    u32 crc = 0xFFFFFFFFu;
    u32 off = 0;
    while (off < size) {
        u32 chunk = size - off;
        if (chunk > 32768u)
            chunk = 32768u;
        if (raw_read_file(part_lba, file_byte, off,
                          (void *)FILE_BUF_ADDR, chunk) < 0)
            return 0;
        crc = crc32_update(crc, (const u8 *)FILE_BUF_ADDR, chunk);
        off += chunk;
    }
    return crc ^ 0xFFFFFFFFu;
}

static u32 load_elf_raw(u32 part_lba, u32 file_byte, u32 file_size)
{
    elf32_ehdr eh;
    elf32_phdr phdrs[MAX_PHDRS];
    u32 i, nload = 0, bias = 0, entry = 0;
    int have_entry = 0;

    if (file_size < sizeof(eh))
        fatal("raw kernel.elf is too small");
    if (raw_read_file(part_lba, file_byte, 0, &eh, sizeof(eh)) < 0)
        fatal("raw kernel.elf header read failed");

    if (eh.e_ident[0] != 0x7F || eh.e_ident[1] != 'E' ||
        eh.e_ident[2] != 'L' || eh.e_ident[3] != 'F')
        fatal("raw kernel is not an ELF file");
    if (eh.e_ident[4] != 1)
        fatal("raw kernel is not ELF32");
    if (eh.e_ident[5] != 1)
        fatal("raw kernel is not little-endian");
    if (eh.e_type != 2 || eh.e_machine != 3)
        fatal("raw kernel is not an i386 ET_EXEC");
    if (eh.e_phnum == 0 || eh.e_phnum > MAX_PHDRS ||
        eh.e_phentsize != sizeof(elf32_phdr))
        fatal("raw kernel has an unusable program header table");
    {
        u32 phsize = (u32)eh.e_phnum * eh.e_phentsize;
        if (eh.e_phoff > file_size || phsize > file_size - eh.e_phoff)
            fatal("raw kernel program header table exceeds file size");
        if (raw_read_file(part_lba, file_byte, eh.e_phoff, phdrs, phsize) < 0)
            fatal("raw kernel program headers read failed");
    }

    for (i = 0; i < eh.e_phnum; i++) {
        elf32_phdr *ph = &phdrs[i];
        if (ph->p_type != PT_LOAD || ph->p_memsz == 0)
            continue;
        if (ph->p_filesz > ph->p_memsz)
            fatal("raw kernel segment has filesz > memsz");
        if (ph->p_paddr < MIN_KERNEL_PHYS)
            fatal("raw kernel segment would load below 1 MiB");
        if (ph->p_offset > file_size ||
            ph->p_filesz > file_size - ph->p_offset)
            fatal("raw kernel segment exceeds file size");
        if (ph->p_paddr + ph->p_memsz < ph->p_paddr)
            fatal("raw kernel segment address overflow");
        if (!have_entry && eh.e_entry >= ph->p_vaddr &&
            eh.e_entry < ph->p_vaddr + ph->p_memsz) {
            entry = ph->p_paddr + (eh.e_entry - ph->p_vaddr);
            bias = ph->p_vaddr - ph->p_paddr;
            have_entry = 1;
        }
        nload++;
    }
    if (nload == 0 || !have_entry)
        fatal("raw kernel has no loadable entry segment");

    serial_puts("stage2: ELF32 load bias 0x");
    {
        char tmp[9];
        static const char hex[] = "0123456789abcdef";
        for (i = 0; i < 8; i++)
            tmp[i] = hex[(bias >> (28 - i * 4)) & 0xF];
        tmp[8] = 0;
        serial_puts(tmp);
        serial_puts("\n");
    }

    for (i = 0; i < eh.e_phnum; i++) {
        elf32_phdr *ph = &phdrs[i];
        if (ph->p_type != PT_LOAD || ph->p_filesz == 0)
            continue;
        if (raw_read_file(part_lba, file_byte, ph->p_offset,
                          (void *)ph->p_paddr, ph->p_filesz) < 0)
            fatal("raw kernel segment read failed");
    }

    for (i = 0; i < eh.e_phnum; i++) {
        elf32_phdr *ph = &phdrs[i];
        if (ph->p_type == PT_LOAD && ph->p_memsz > ph->p_filesz)
            memset((void *)(ph->p_paddr + ph->p_filesz), 0,
                   ph->p_memsz - ph->p_filesz);
    }

    serial_puts("stage2: kernel ELF loaded\n");
    return entry;
}

/* ------------------------------------------------------------------------- */
/* Boot volume filesystem + single kernel.img boot                           */
/* ------------------------------------------------------------------------- */

static int bootfs_name_eq(const char *a, const char *b)
{
    int i;
    for (i = 0; i < (int)BOOTFS_NAME_LEN; i++) {
        if (a[i] != b[i])
            return 0;
        if (a[i] == 0)
            return 1;
    }
    return 1;
}

static void load_initramfs_bootvol(u32 part_lba, u32 part_sectors,
                                   boot_control_block_t *bcb, boot_info_t *bi)
{
    u32 max = part_sectors * 512u;

    bi->initramfs_addr = 0;
    bi->initramfs_size = 0;
    bi->initramfs_crc32 = 0;
    if (bcb->initramfs_size == 0)
        return;
    if (bcb->initramfs_offset > max ||
        bcb->initramfs_size > max - bcb->initramfs_offset)
        fatal("boot failure: initramfs is outside the boot volume");
    if (raw_read_file(part_lba, bcb->initramfs_offset, 0,
                      (void *)INITRAMFS_ADDR, bcb->initramfs_size) < 0)
        fatal("boot failure: initramfs read failed");
    if (raw_file_crc(part_lba, bcb->initramfs_offset,
                     bcb->initramfs_size) != bcb->initramfs_crc32)
        fatal("boot failure: initramfs checksum mismatch");

    bi->initramfs_addr = INITRAMFS_ADDR;
    bi->initramfs_size = bcb->initramfs_size;
    bi->initramfs_crc32 = bcb->initramfs_crc32;
    serial_puts("stage2: initramfs loaded, size 0x");
    {
        char tmp[9];
        static const char hex[] = "0123456789abcdef";
        u32 n = bcb->initramfs_size;
        for (int i = 0; i < 8; i++)
            tmp[i] = hex[(n >> (28 - i * 4)) & 0xF];
        tmp[8] = 0;
        serial_puts(tmp);
        serial_puts("\n");
    }
}

/* Clang's -m16 code generator can fold a constant address above 64 KiB into
 * a 16-bit absolute address, dropping the segment offset.  Load the MBR via a
 * noinline helper whose address argument stays in a 32-bit register. */
static __attribute__((noinline)) u8 load_byte(u32 addr)
{
    return *(const volatile u8 *)(uintptr_t)addr;
}

/* Find the 0xDA boot volume, validate bootfs, then load the single kernel
 * image described by its bcb file.  Any error is fatal: there is no A/B
 * slot or fallback image. */
static void __attribute__((noreturn)) bootfs_try_boot(boot_info_t *bi)
{
    const u8 *mbr;
    bootfs_super_t *fs = (bootfs_super_t *)BOOTFS_SUPER_ADDR;
    boot_control_block_t *bcb = (boot_control_block_t *)SCRATCH_ADDR;
    bootfs_file_t *bcb_file = NULL;
    bootfs_file_t *kernel_file = NULL;
    bootfs_file_t *initrd_file = NULL;
    u32 part_lba = 0, part_sectors = 0, part_num = 0;
    int i, part_found = 0;
    u32 saved, crc, ncmd;

    if (disk_read(0, 1, 0x1000, 0))
        fatal("boot failure: cannot read MBR");
    mbr = (const u8 *)BOUNCE_ADDR;
    if (load_byte((u32)(uintptr_t)(mbr + 510)) != 0x55 ||
        load_byte((u32)(uintptr_t)(mbr + 511)) != 0xAA)
        fatal("boot failure: invalid MBR signature");
    for (i = 0; i < 4; i++) {
        const u8 *pe = mbr + 446 + i * 16;
        if (load_byte((u32)(uintptr_t)(pe + 4)) == 0xDA) {
            part_lba = (u32)load_byte((u32)(uintptr_t)(pe + 8)) |
                       ((u32)load_byte((u32)(uintptr_t)(pe + 9)) << 8) |
                       ((u32)load_byte((u32)(uintptr_t)(pe + 10)) << 16) |
                       ((u32)load_byte((u32)(uintptr_t)(pe + 11)) << 24);
            part_sectors = (u32)load_byte((u32)(uintptr_t)(pe + 12)) |
                           ((u32)load_byte((u32)(uintptr_t)(pe + 13)) << 8) |
                           ((u32)load_byte((u32)(uintptr_t)(pe + 14)) << 16) |
                           ((u32)load_byte((u32)(uintptr_t)(pe + 15)) << 24);
            part_num = (u32)i + 1;
            part_found = 1;
            break;
        }
    }
    if (!part_found || part_lba == 0 || part_sectors == 0)
        fatal("boot failure: no raw 0xDA boot volume");

    if (raw_read_file(part_lba, 0, 0, fs, sizeof(*fs)) < 0)
        fatal("boot failure: boot volume superblock read failed");
    if (fs->magic != BOOTFS_MAGIC ||
        fs->version != BOOTFS_VERSION ||
        fs->block_size != BOOTFS_BLOCK_SIZE ||
        fs->file_count != BOOTFS_MAX_FILES ||
        fs->total_sectors == 0 ||
        fs->total_sectors > part_sectors)
        fatal("boot failure: invalid boot volume superblock");

    for (i = 0; i < (int)BOOTFS_MAX_FILES; i++) {
        bootfs_file_t *f = &fs->files[i];
        u32 secs = (f->size + 511u) / 512u;
        if (f->size == 0 || f->start_sector >= fs->total_sectors ||
            secs > fs->total_sectors - f->start_sector)
            fatal("boot failure: invalid boot volume file extent");
        if (bootfs_name_eq(f->name, "bcb"))
            bcb_file = f;
        else if (bootfs_name_eq(f->name, "kernel.img"))
            kernel_file = f;
        else if (bootfs_name_eq(f->name, "initrd.img"))
            initrd_file = f;
        else
            fatal("boot failure: unexpected boot volume file");
    }
    if (!bcb_file || !kernel_file)
        fatal("boot failure: boot volume is missing bcb, kernel.img or initrd.img");
    if (bcb_file->size < BOOT_CONTROL_BLOCK_SIZE)
        fatal("boot failure: bcb file is too small");

    if (raw_read_file(part_lba, bcb_file->start_sector * 512u, 0,
                      bcb, BOOT_CONTROL_BLOCK_SIZE) < 0)
        fatal("boot failure: bcb read failed");
    if (bcb->magic != BOOT_CONTROL_BLOCK_MAGIC ||
        bcb->version != BOOT_CONTROL_BLOCK_VERSION ||
        bcb->header_size != BOOT_CONTROL_BLOCK_SIZE)
        fatal("boot failure: invalid bcb");
    saved = bcb->crc32;
    bcb->crc32 = 0;
    crc = crc32_buf(bcb, BOOT_CONTROL_BLOCK_SIZE);
    bcb->crc32 = saved;
    if (crc != saved)
        fatal("boot failure: bcb checksum mismatch");

    if (bcb->kernel_size == 0 || bcb->kernel_size > kernel_file->size)
        fatal("boot failure: kernel size exceeds kernel.img");
    if (raw_file_crc(part_lba, kernel_file->start_sector * 512u,
                     bcb->kernel_size) != bcb->kernel_crc32)
        fatal("boot failure: kernel.img checksum mismatch");

    bi->boot_partition = part_num;
    bi->root_partition = bcb->root_partition;
    bi->boot_slot = 0;
    bi->boot_generation = bcb->generation;
    bi->boot_volume_lba = part_lba;
    bi->boot_volume_sectors = part_sectors;
    bi->boot_flags = bcb->boot_flags;

    ncmd = 0;
    while (ncmd + 1 < BOOT_KERNEL_CMDLINE_LEN && bcb->cmdline[ncmd])
        ncmd++;
    memcpy(bi->cmdline, bcb->cmdline, ncmd);
    bi->cmdline[ncmd] = '\0';

    disk_force_chs = (bcb->boot_flags & BOOT_FLAG_FORCE_CHS) ? 1 : 0;
    if (disk_force_chs)
        serial_puts("stage2: forcing CHS disk reads\n");

    if (bcb->boot_flags & BOOT_FLAG_FORCE_E820) {
        serial_puts("stage2: forcing E801/88 memory fallback\n");
        bootinfo_collect_e820_legacy(bi);
    } else {
        bootinfo_collect_e820(bi);
        if (bi->e820_count == 0)
            bootinfo_collect_e820_legacy(bi);
    }
    if (bi->e820_count == 0)
        fatal("boot failure: BIOS memory map unavailable");
    serial_puts("stage2: E820 entries: ");
    serial_puthex8((u8)bi->e820_count);
    serial_puts("\n");

    serial_puts("stage2: boot volume valid (bcb + kernel.img + initrd.img), kernel size 0x");
    {
        char tmp[9];
        static const char hex[] = "0123456789abcdef";
        u32 n = bcb->kernel_size;
        for (i = 0; i < 8; i++)
            tmp[i] = hex[(n >> (28 - i * 4)) & 0xF];
        tmp[8] = 0;
        serial_puts(tmp);
        serial_puts("\n");
    }

    load_initramfs_bootvol(part_lba, part_sectors, bcb, bi);

    serial_puts("stage2: loading kernel from kernel.img\n");
    u32 entry = load_elf_raw(part_lba, kernel_file->start_sector * 512u,
                             bcb->kernel_size);

    if (!vbe_set_mode_int10(bi) && !vbe_set_mode_bios(bi)) {
        /* Text-mode fallback: stage 2 does not touch the video mode. */
        bi->boot_mode = 0;
        bi->fb_addr = 0;
        bi->fb_width = 0;
        bi->fb_height = 0;
        bi->fb_pitch = 0;
        bi->fb_bpp = 0;
        serial_puts("stage2: no VBE, staying in text mode\n");
    }
    serial_puts("stage2: entering protected mode\n");
    boot_jump(entry, BOOT_INFO_ADDR);
}

/* ------------------------------------------------------------------------- */
/* entry (called from stage2.S in unreal mode)                               */
/* ------------------------------------------------------------------------- */

void stage2_main(u32 drive)
{
    boot_info_t *bi = (boot_info_t *)BOOT_INFO_ADDR;
    (void)drive;                            /* boot_drive lives in stage2.S */

    serial_init();
    serial_puts("\nScepter stage2 (16-bit, raw BCB + ELF32)\n");

    memset(bi, 0, sizeof(*bi));
    bi->magic = BOOT_INFO_MAGIC;
    bi->version = BOOT_INFO_VERSION;
    bi->boot_drive = boot_drive;
    bi->root_partition = 2;
    bi->cmdline[0] = '\0';

    bootfs_try_boot(bi);
    fatal("boot failure");
}
