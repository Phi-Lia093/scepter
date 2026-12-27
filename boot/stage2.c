/*
 * Scepter boot loader - stage 2: raw Boot Control Block, ELF32 and
 * initramfs loader.
 *
 * Runs as 16-bit code (clang -m16) in "unreal mode" so that 32-bit C
 * pointers can reach memory above 1 MiB.  stage2.S switches in and out of
 * unreal mode around every BIOS disk call; this file only sees the flat
 * data segments.
 *
 * The boot volume is an MBR partition of type 0xDA created by
 * tools/mkimage.py.  Its first 4 KiB is the Boot Control Block, followed by
 * a backup, two 4 MiB slots, and the kernel ELF32 image plus optional
 * initramfs inside each slot.
 *
 * Memory use (all below 1 MiB unless noted):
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

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;

#define NULL ((void *)0)

#define SCRATCH_ADDR     0x00005000u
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

static u32 get32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) |
           ((u32)p[3] << 24);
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

static void load_initramfs_raw(u32 part_lba, boot_control_block_t *bcb,
                                u32 slot, boot_info_t *bi)
{
    boot_slot_t *s = &bcb->slots[slot];
    u32 file_byte;

    bi->initramfs_addr = 0;
    bi->initramfs_size = 0;
    bi->initramfs_crc32 = 0;
    if (s->initramfs_size == 0)
        return;

    file_byte = bcb->slot_offset[slot] + s->initramfs_offset;
    if (raw_read_file(part_lba, file_byte, 0, (void *)INITRAMFS_ADDR,
                      s->initramfs_size) < 0)
        fatal("raw initramfs read failed");

    bi->initramfs_addr = INITRAMFS_ADDR;
    bi->initramfs_size = s->initramfs_size;
    bi->initramfs_crc32 = s->initramfs_crc32;
    serial_puts("stage2: initramfs loaded, size 0x");
    {
        char tmp[9];
        static const char hex[] = "0123456789abcdef";
        u32 n = s->initramfs_size;
        for (int i = 0; i < 8; i++)
            tmp[i] = hex[(n >> (28 - i * 4)) & 0xF];
        tmp[8] = 0;
        serial_puts(tmp);
        serial_puts("\n");
    }
}

/* Returns 0 when there is no usable raw boot path; on success this loads
 * and jumps to the kernel and never returns. */
static int raw_try_boot(boot_info_t *bi)
{
    const u8 *mbr = (const u8 *)BOUNCE_ADDR;
    boot_control_block_t *bcb = (boot_control_block_t *)SCRATCH_ADDR;
    u32 part_lba = 0, part_sectors = 0, part_num = 0;
    int i, part_found = 0, bcb_found = 0;

    if (disk_read(0, 1, 0x1000, 0))
        return 0;
    if (mbr[510] != 0x55 || mbr[511] != 0xAA)
        return 0;
    for (i = 0; i < 4; i++) {
        const u8 *pe = mbr + 446 + i * 16;
        if (pe[4] == 0xDA) {
            part_lba = get32(pe + 8);
            part_sectors = get32(pe + 12);
            part_num = (u32)i + 1;
            part_found = 1;
            break;
        }
    }
    if (!part_found || part_lba == 0) {
        serial_puts("stage2: no raw 0xDA boot partition\n");
        return 0;
    }

    for (i = 0; i < 2; i++) {
        u32 lba = part_lba + (i ? BOOT_CONTROL_BLOCK_BACKUP / 512u : 0);
        if (disk_read(lba, BOOT_CONTROL_BLOCK_SIZE / 512u, 0, SCRATCH_ADDR))
            continue;
        if (bcb->magic != BOOT_CONTROL_BLOCK_MAGIC ||
            bcb->version != BOOT_CONTROL_BLOCK_VERSION ||
            bcb->header_size != BOOT_CONTROL_BLOCK_SIZE)
            continue;
        u32 saved = bcb->crc32;
        bcb->crc32 = 0;
        u32 crc = crc32_buf(bcb, BOOT_CONTROL_BLOCK_SIZE);
        bcb->crc32 = saved;
        if (crc == saved) {
            bcb_found = 1;
            break;
        }
    }
    if (!bcb_found) {
        serial_puts("stage2: no valid raw control block\n");
        return 0;
    }

    serial_puts("stage2: raw BCB valid, active slot ");
    serial_puthex8((u8)bcb->active_slot);
    serial_puts("\n");

    disk_force_chs = (bcb->boot_flags & BOOT_FLAG_FORCE_CHS) ? 1 : 0;
    if (disk_force_chs)
        serial_puts("stage2: forcing CHS disk reads\n");

    bi->boot_partition = part_num;
    bi->root_partition = bcb->root_partition;

    if (bcb->boot_flags & BOOT_FLAG_FORCE_E820) {
        serial_puts("stage2: forcing E801/88 memory fallback\n");
        bootinfo_collect_e820_legacy(bi);
    } else {
        bootinfo_collect_e820(bi);
        if (bi->e820_count == 0)
            bootinfo_collect_e820_legacy(bi);
    }
    if (bi->e820_count == 0)
        fatal("BIOS memory map unavailable");
    serial_puts("stage2: E820 entries: ");
    serial_puthex8((u8)bi->e820_count);
    serial_puts("\n");

    u8 tried[2] = { 0, 0 };
    for (i = 0; i < 2; i++) {
        u32 slot = (i == 0) ? bcb->active_slot : bcb->previous_good_slot;
        if (slot >= BOOT_CONTROL_BLOCK_SLOTS || tried[slot])
            continue;
        tried[slot] = 1;
        boot_slot_t *s = &bcb->slots[slot];
        if (s->state != BOOT_SLOT_VALID || s->type != BOOT_SLOT_TYPE_ELF)
            continue;
        if (s->kernel_offset > bcb->slot_size ||
            s->kernel_size > bcb->slot_size - s->kernel_offset)
            continue;
        if (bcb->slot_offset[slot] + bcb->slot_size >
            part_sectors * 512u)
            continue;
        if (s->initramfs_size &&
            (s->initramfs_offset > bcb->slot_size ||
             s->initramfs_size > bcb->slot_size - s->initramfs_offset))
            continue;
        u32 file_byte = bcb->slot_offset[slot] + s->kernel_offset;
        if (raw_file_crc(part_lba, file_byte, s->kernel_size) !=
            s->kernel_crc32) {
            serial_puts("stage2: slot CRC mismatch\n");
            continue;
        }
        if (s->initramfs_size) {
            u32 ifile = bcb->slot_offset[slot] + s->initramfs_offset;
            if (raw_file_crc(part_lba, ifile, s->initramfs_size) !=
                s->initramfs_crc32) {
                serial_puts("stage2: initramfs CRC mismatch\n");
                continue;
            }
        }

        u32 ncmd = 0;
        while (ncmd + 1 < BOOT_KERNEL_CMDLINE_LEN && s->cmdline[ncmd])
            ncmd++;
        memcpy(bi->cmdline, s->cmdline, ncmd);
        bi->cmdline[ncmd] = '\0';

        serial_puts("stage2: loading kernel from raw slot\n");
        u32 entry = load_elf_raw(part_lba, file_byte, s->kernel_size);
        bi->boot_slot = slot;
        bi->boot_generation = bcb->generation;
        bi->boot_volume_lba = part_lba;
        bi->boot_volume_sectors = part_sectors;
        load_initramfs_raw(part_lba, bcb, slot, bi);
        serial_puts("stage2: entering protected mode\n");
        boot_jump(entry, BOOT_INFO_ADDR);
    }

    serial_puts("stage2: no valid raw slot\n");
    return 0;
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

    raw_try_boot(bi);
    fatal("no valid raw boot volume or slot");
}
