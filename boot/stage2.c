/*
 * Scepter boot loader - stage 2: FAT16 filesystem reader + ELF32 loader.
 *
 * Runs as 16-bit code (clang -m16) in "unreal mode" so that 32-bit C
 * pointers can reach memory above 1 MiB.  stage2.S switches in and out of
 * unreal mode around every BIOS disk call; this file only sees the flat
 * data segments.
 *
 * On-disk layout of the boot partition (created by tools/mkimage.py):
 *
 *     /boot/kernel.elf      ELF32, PT_LOAD segments at physical 0x100000+
 *
 * Memory use (all below 1 MiB unless noted):
 *     0x05000  scratch: MBR / volume boot record / directory sector
 *     0x06000  ELF32 header copy
 *     0x07C00  stack top (grows down)
 *     0x07E00  this stage (up to 16 KiB)
 *     0x10000  bounce buffer for cluster reads (64 KiB)
 *     0x20000  cached FAT (64 KiB)
 *     0x100000 kernel load address (physical, above 1 MiB)
 */
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;

#define NULL ((void *)0)

#define SCRATCH_ADDR     0x00005000u
#define ELF_HDR_ADDR     0x00006000u
#define BOUNCE_ADDR      0x00010000u
#define FAT_CACHE_ADDR   0x00020000u
#define FAT_CACHE_MAX    65536u

#define MAX_PHDRS        16
#define PT_LOAD          1
#define SECTOR_SIZE      512u
#define MAX_CLUSTER_SIZE 65536u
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
extern void boot_jump(u32 entry) __attribute__((noreturn));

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

static u16 get16(const u8 *p)
{
    return (u16)(p[0] | ((u16)p[1] << 8));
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
/* BIOS disk access (uses INT 13h LBA extensions; stage1 already proved it)  */
/* ------------------------------------------------------------------------- */

static u8 disk_read(u32 lba, u16 count, u16 seg, u16 off)
{
    dap_t dap;
    u16 ax;
    u8 dl;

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

    if (ax >> 8) {
        serial_puts("disk_read lba=0x");
        serial_puthex8((u8)(lba >> 24));
        serial_puthex8((u8)(lba >> 16));
        serial_puthex8((u8)(lba >> 8));
        serial_puthex8((u8)lba);
        serial_puts(" err=0x");
        serial_puthex8((u8)(ax >> 8));
        serial_puts(" dl=0x");
        serial_puthex8(boot_drive);
        serial_puts("\n");
    }

    return (u8)(ax >> 8);
}

/* ------------------------------------------------------------------------- */
/* FAT16                                                                     */
/* ------------------------------------------------------------------------- */

static u32 part_lba;
static u32 fat_lba;
static u32 root_lba;
static u32 data_lba;
static u32 sectors_per_fat;
static u32 root_dir_sectors;
static u32 cluster_bytes;
static u16 sectors_per_cluster;
static u16 root_entries;

static u16 fat_next(u16 cluster)
{
    return ((const u16 *)FAT_CACHE_ADDR)[cluster];
}

static int cluster_in_chain(u16 c)
{
    return c >= 2 && c < 0xFFF8;
}

static int name_eq(const u8 *entry, const char *name)
{
    int i;
    for (i = 0; i < 11; i++) {
        u8 c = entry[i];
        if (c >= 'a' && c <= 'z')
            c = (u8)(c - 'a' + 'A');
        if (c != (u8)name[i])
            return 0;
    }
    return 1;
}

/* Check one 512-byte directory sector; returns 1 on match, 0 otherwise. */
static int scan_dir_sector(const u8 *sec, const char *name, u32 *first,
                           u32 *size, u8 *attr)
{
    int i;
    for (i = 0; i < 16; i++) {
        const u8 *e = sec + i * 32;
        if (e[0] == 0x00)
            return 0;                       /* end of directory */
        if (e[0] == 0xE5)
            continue;                       /* deleted entry */
        if ((e[11] & 0x0F) == 0x0F)
            continue;                       /* long file name */
        if (name_eq(e, name)) {
            *attr = e[11];
            *first = (u32)get16(e + 26) | ((u32)get16(e + 20) << 16);
            *size = get32(e + 28);
            return 1;
        }
    }
    return 0;
}

/* Look up a name in the fixed FAT16 root directory. 1=found, 0=not found. */
static int find_root(const char *name, u32 *first, u32 *size, u8 *attr)
{
    u32 s;
    for (s = 0; s < root_dir_sectors; s++) {
        if (disk_read(root_lba + s, 1, 0, SCRATCH_ADDR))
            fatal("root directory read failed");
        if (scan_dir_sector((const u8 *)SCRATCH_ADDR, name, first, size, attr))
            return 1;
    }
    return 0;
}

/* Look up a name inside a subdirectory given by its first cluster. */
static int find_in_dir(u32 dir_cluster, const char *name, u32 *first,
                       u32 *size, u8 *attr)
{
    u16 c = (u16)dir_cluster;
    while (cluster_in_chain(c)) {
        u32 s;
        u32 lba = data_lba + (u32)(c - 2) * sectors_per_cluster;
        for (s = 0; s < sectors_per_cluster; s++) {
            if (disk_read(lba + s, 1, 0, SCRATCH_ADDR))
                fatal("directory read failed");
            if (scan_dir_sector((const u8 *)SCRATCH_ADDR, name, first, size,
                                attr))
                return 1;
        }
        c = fat_next(c);
    }
    return 0;
}

static void fat_init(void)
{
    const u8 *mbr = (const u8 *)SCRATCH_ADDR;
    const u8 *vbr;
    int i, found = 0;
    u16 reserved;

    if (disk_read(0, 1, 0, SCRATCH_ADDR))
        fatal("MBR read failed");
    if (mbr[510] != 0x55 || mbr[511] != 0xAA)
        fatal("no MBR signature");

    /* Find the first FAT16 partition in the MBR partition table. */
    for (i = 0; i < 4; i++) {
        const u8 *pe = mbr + 446 + i * 16;
        u8 type = pe[4];
        if (type == 0x06 || type == 0x0E || type == 0x04 || type == 0x0B ||
            type == 0x0C) {
            part_lba = get32(pe + 8);
            found = 1;
            break;
        }
    }
    if (!found || part_lba == 0)
        fatal("no FAT16 boot partition in MBR");

    if (disk_read(part_lba, 1, 0, SCRATCH_ADDR))
        fatal("boot sector read failed");
    vbr = (const u8 *)SCRATCH_ADDR;
    if (vbr[510] != 0x55 || vbr[511] != 0xAA)
        fatal("no FAT boot sector signature");
    if (get16(vbr + 11) != SECTOR_SIZE)
        fatal("unsupported FAT sector size");
    sectors_per_cluster = vbr[13];
    reserved = get16(vbr + 14);
    root_entries = get16(vbr + 17);
    sectors_per_fat = get16(vbr + 22);

    if (sectors_per_cluster == 0 ||
        (sectors_per_cluster & (sectors_per_cluster - 1)) != 0)
        fatal("bad FAT sectors-per-cluster");
    if (vbr[16] == 0 || sectors_per_fat == 0)
        fatal("not a FAT16 filesystem (missing BPB fields)");
    if (root_entries == 0)
        fatal("FAT16 root directory is empty-sized");

    fat_lba = part_lba + reserved;
    root_lba = fat_lba + (u32)vbr[16] * sectors_per_fat;
    root_dir_sectors =
        ((u32)root_entries * 32u + (SECTOR_SIZE - 1)) / SECTOR_SIZE;
    data_lba = root_lba + root_dir_sectors;
    cluster_bytes = (u32)sectors_per_cluster * SECTOR_SIZE;

    if (cluster_bytes > MAX_CLUSTER_SIZE)
        fatal("FAT cluster too large for the bounce buffer");
    if (sectors_per_fat * SECTOR_SIZE > FAT_CACHE_MAX)
        fatal("FAT is too large for the FAT cache");

    /* Cache the first FAT copy so cluster-chain walking is just memory. */
    if (disk_read(fat_lba, (u16)sectors_per_fat, 0x2000, 0))
        fatal("FAT read failed");
}

/* ------------------------------------------------------------------------- */
/* ELF32 loader                                                              */
/* ------------------------------------------------------------------------- */

static void load_elf(u32 first_cluster, u32 file_size)
{
    elf32_ehdr eh;
    elf32_phdr phdrs[MAX_PHDRS];
    u32 i, nload = 0;
    u32 bias = 0;
    u32 entry = 0;
    u32 cluster, file_off;
    int have_entry = 0;

    if (first_cluster < 2 || first_cluster >= 0xFFF8)
        fatal("kernel.elf has an invalid first cluster");
    if (file_size < sizeof(elf32_ehdr))
        fatal("kernel.elf is too small");

    /* Read the first cluster and validate the ELF32 header. */
    if (disk_read(data_lba + (first_cluster - 2) * sectors_per_cluster,
                  sectors_per_cluster, 0x1000, 0))
        fatal("kernel.elf header read failed");
    memcpy(&eh, (const void *)BOUNCE_ADDR, sizeof(eh));

    if (eh.e_ident[0] != 0x7F || eh.e_ident[1] != 'E' ||
        eh.e_ident[2] != 'L' || eh.e_ident[3] != 'F')
        fatal("kernel is not an ELF file");
    if (eh.e_ident[4] != 1)                 /* ELFCLASS32 */
        fatal("kernel is not ELF32");
    if (eh.e_ident[5] != 1)                 /* ELFDATA2LSB */
        fatal("kernel is not little-endian");
    if (eh.e_type != 2 || eh.e_machine != 3)
        fatal("kernel is not an i386 ET_EXEC");
    if (eh.e_phnum == 0 || eh.e_phnum > MAX_PHDRS ||
        eh.e_phentsize != sizeof(elf32_phdr))
        fatal("kernel has an unusable program header table");
    if (eh.e_phoff + (u32)eh.e_phnum * eh.e_phentsize > cluster_bytes ||
        eh.e_phoff + (u32)eh.e_phnum * eh.e_phentsize > file_size)
        fatal("kernel program headers do not fit in the first cluster");

    memcpy(phdrs, (const u8 *)BOUNCE_ADDR + eh.e_phoff,
           (u32)eh.e_phnum * eh.e_phentsize);

    /* Validate every PT_LOAD segment before touching any memory. */
    for (i = 0; i < eh.e_phnum; i++) {
        elf32_phdr *ph = &phdrs[i];
        if (ph->p_type != PT_LOAD || ph->p_memsz == 0)
            continue;
        if (ph->p_filesz > ph->p_memsz)
            fatal("kernel segment has filesz > memsz");
        if (ph->p_paddr < MIN_KERNEL_PHYS)
            fatal("kernel segment would load below 1 MiB");
        if (ph->p_offset > file_size ||
            ph->p_filesz > file_size - ph->p_offset)
            fatal("kernel segment exceeds file size");
        if (ph->p_paddr + ph->p_memsz < ph->p_paddr)
            fatal("kernel segment address overflow");
        if (!have_entry && eh.e_entry >= ph->p_vaddr &&
            eh.e_entry < ph->p_vaddr + ph->p_memsz) {
            entry = ph->p_paddr + (eh.e_entry - ph->p_vaddr);
            bias = ph->p_vaddr - ph->p_paddr;
            have_entry = 1;
        }
        nload++;
    }
    if (nload == 0 || !have_entry)
        fatal("kernel has no loadable entry segment");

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

    /* Walk the cluster chain once, scattering file data into PT_LOADs. */
    cluster = first_cluster;
    file_off = 0;
    while (cluster_in_chain((u16)cluster)) {
        u32 lba = data_lba + (cluster - 2) * sectors_per_cluster;
        if (disk_read(lba, sectors_per_cluster, 0x1000, 0))
            fatal("kernel.elf data read failed");

        for (i = 0; i < eh.e_phnum; i++) {
            elf32_phdr *ph = &phdrs[i];
            u32 seg_begin = ph->p_offset;
            u32 seg_end = ph->p_offset + ph->p_filesz;
            u32 a = file_off > seg_begin ? file_off : seg_begin;
            u32 b = (file_off + cluster_bytes) < seg_end
                        ? (file_off + cluster_bytes)
                        : seg_end;
            if (ph->p_type != PT_LOAD || a >= b)
                continue;
            memcpy((void *)(ph->p_paddr + (a - ph->p_offset)),
                   (const u8 *)BOUNCE_ADDR + (a - file_off), b - a);
        }

        file_off += cluster_bytes;
        if (file_off >= file_size)
            break;
        {
            u16 next = fat_next((u16)cluster);
            if (!cluster_in_chain(next))
                fatal("kernel.elf cluster chain ends early");
            cluster = next;
        }
    }
    if (file_off < file_size)
        fatal("kernel.elf is truncated");

    /* Zero the .bss tail of every loadable segment. */
    for (i = 0; i < eh.e_phnum; i++) {
        elf32_phdr *ph = &phdrs[i];
        if (ph->p_type == PT_LOAD && ph->p_memsz > ph->p_filesz)
            memset((void *)(ph->p_paddr + ph->p_filesz), 0,
                   ph->p_memsz - ph->p_filesz);
    }

    serial_puts("stage2: kernel loaded, entering protected mode\n");
    boot_jump(entry);
}

/* ------------------------------------------------------------------------- */
/* entry (called from stage2.S in unreal mode)                               */
/* ------------------------------------------------------------------------- */

void stage2_main(u32 drive)
{
    u32 boot_first = 0, boot_size = 0;
    u32 kern_first = 0, kern_size = 0;
    u8 boot_attr = 0, kern_attr = 0;

    (void)drive;                            /* boot_drive lives in stage2.S */

    serial_init();
    serial_puts("\nScepter stage2 (16-bit, FAT16 + ELF32)\n");

    fat_init();

    if (!find_root("BOOT       ", &boot_first, &boot_size, &boot_attr) ||
        !(boot_attr & 0x10))
        fatal("no /boot directory in the FAT16 boot partition");
    if (!find_in_dir(boot_first, "KERNEL  ELF", &kern_first, &kern_size,
                     &kern_attr) ||
        (kern_attr & 0x10))
        fatal("no /boot/kernel.elf in the FAT16 boot partition");

    serial_puts("stage2: loading /boot/kernel.elf\n");
    load_elf(kern_first, kern_size);

    fatal("ELF loader returned");
}
