#include "cpu.h"
#include "irq.h"
#include "timer.h"
#include "kernel/sched.h"
#include "mm/pagefault.h"
#include "driver/char/vga.h"
#include "driver/char/tty.h"
#include "driver/char/kbd.h"
#include "driver/char/serial.h"
#include "driver/char/rtc.h"
#include "driver/char/char.h"
#include "driver/char/random.h"
#include "driver/char/pcspk.h"
#include "driver/char/mouse.h"
#include "kernel/kmsg.h"
#include "kernel/resource.h"
#include "driver/pci/pci.h"
#include "driver/block/block.h"
#include "driver/block/ide.h"
#include "driver/block/ahci.h"
#include "driver/block/part_mbr.h"
#include "lib/printk.h"
#include "lib/string.h"
#include "mm/mm.h"
#include "mm/swap.h"
#include "mm/buddy.h"
#include "mm/highmem.h"
#include "mm/vma.h"
#include "mm/slab.h"
#include "driver/block/cache.h"
#include "fs/fs.h"
#include "fs/devfs.h"
#include "fs/minix3.h"
#include "fs/ext2.h"
#include "fs/fat.h"
#include "fs/iso9660.h"
#include "fs/bootvol.h"
#include "fs/procfs.h"
#include "fs/tmpfs.h"
#include "fs/initramfs.h"
#include "driver/acpi/acpi.h"
#include "driver/video/video.h"
#include "kernel/exec.h"
#include "kernel/fpu.h"
#include "net/net.h"
#include "driver/net/rtl8139.h"
#include "bootinfo.h"
#include "paging.h"

extern char boot_stack_guard[];

/* Boot protocol hand-off (see include/bootinfo.h). */
boot_info_t *g_boot_info = NULL;
char boot_console[16] = "tty0";
char boot_root_spec[128] = "";
static int boot_devtest;
static int boot_force_fpu_emu;
static int boot_cputest;
static int boot_dftest;
static int boot_wptest;
static int boot_swaptest;

/* Focused swap smoke test: swapon a prepared file and swap one anonymous
 * page out, then fault it back and check its content. */
static void swap_self_test(void)
{
    const char *path = "/swapfile";
    task_struct_t *t = current;
    const uint32_t va = 0x70000000u;
    uint64_t phys, phys2;
    uint32_t flags, slot = 0;
    vma_t *vma;
    void *map;
    int ok = 1;

    if (swap_enable(path) < 0) {
        printk("[SWAPTEST] swapon %s FAILED\n", path);
        return;
    }
    printk("[SWAPTEST] swapon OK: %u pages free=%u\n",
           swap_total_pages(), swap_free_pages());

    vma = vma_create(va, va + 4096, VM_READ | VM_WRITE, VMA_MMAP);
    if (!vma) {
        printk("[SWAPTEST] vma_create FAILED\n");
        swap_disable(path);
        return;
    }
    vma->vm_fd = -1;
    vma_insert(t, vma);

    phys = page_alloc_user_page();
    map = kmap_page(phys);
    if (!phys || !map) {
        printk("[SWAPTEST] page alloc FAILED\n");
        swap_disable(path);
        return;
    }
    memset(map, 0x5A, 4096);
    kunmap_page(map);
    if (mmu_map_user(t, va, phys, 0x7u) < 0) {
        printk("[SWAPTEST] mmu_map_user FAILED\n");
        page_free_phys(phys);
        swap_disable(path);
        return;
    }

    printk("[SWAPTEST] evicting page...\n");
    if (!swap_reclaim_one_page()) {
        printk("[SWAPTEST] reclaim FAILED\n");
        ok = 0;
    } else if (!mmu_user_lookup(t, va, NULL, NULL) &&
               mmu_user_get_swap(t, va, &slot)) {
        printk("[SWAPTEST] page swapped to slot %u; used=%u\n",
               slot, (uint32_t)swap_used_pages());
        if (!swap_fault_in(va)) {
            printk("[SWAPTEST] fault-in FAILED\n");
            ok = 0;
        } else if (mmu_user_lookup(t, va, &phys2, &flags)) {
            map = kmap_page(phys2);
            if (map) {
                uint8_t *p = (uint8_t *)map;
                for (uint32_t i = 0; i < 4096; i++) {
                    if (p[i] != 0x5A) {
                        ok = 0;
                        break;
                    }
                }
                kunmap_page(map);
            } else {
                ok = 0;
            }
            printk("[SWAPTEST] faulted back: content=%s\n",
                   ok ? "OK" : "MISMATCH");
        } else {
            printk("[SWAPTEST] fault-in lookup FAILED\n");
            ok = 0;
        }
    } else {
        printk("[SWAPTEST] PTE not a swap entry\n");
        ok = 0;
    }

    /* Clean up the test VMA/page and disable swap. */
    if (mmu_user_lookup(t, va, &phys2, &flags))
        mmu_free_user_pages(t, va, va + 4096);
    vma_destroy(vma);
    if (swap_used_pages() == 0) {
        swap_disable(path);
        printk("[SWAPTEST] result: %s\n", ok ? "PASS" : "FAIL");
    } else {
        printk("[SWAPTEST] used=%u at cleanup\n", (uint32_t)swap_used_pages());
    }
    (void)slot;
}

/* Pick console=... and root=... out of the boot command line.  Only the
 * console device name is needed by the kernel; userspace gets it via
 * CONSOLE=.  A root= value of UUID=.../LABEL=... selects root by volume
 * identity; otherwise the BCB root_partition fallback is used. */
static void parse_cmdline(const char *cmd)
{
    while (*cmd) {
        const char *start, *v;
        int len = 0, n = 0;

        while (*cmd == ' ' || *cmd == '\t' || *cmd == '\r' || *cmd == '\n')
            cmd++;
        start = cmd;
        while (*cmd && *cmd != ' ' && *cmd != '\t' && *cmd != '\r' &&
               *cmd != '\n')
            cmd++;
        len = (int)(cmd - start);
        if (len > 8 && strncmp(start, "console=", 8) == 0) {
            v = start + 8;
            while (v < start + len && n < (int)sizeof(boot_console) - 1)
                boot_console[n++] = *v++;
            boot_console[n] = '\0';
            if (n == 0)
                strcpy(boot_console, "tty0");
        } else if (len > 5 && strncmp(start, "root=", 5) == 0) {
            v = start + 5;
            while (v < start + len && n < (int)sizeof(boot_root_spec) - 1)
                boot_root_spec[n++] = *v++;
            boot_root_spec[n] = '\0';
        } else if (len == 7 && strncmp(start, "devtest", 7) == 0) {
            boot_devtest = 1;
        } else if (len == 7 && strncmp(start, "fpu=emu", 7) == 0) {
            boot_force_fpu_emu = 1;
        } else if (len == 7 && strncmp(start, "cputest", 7) == 0) {
            boot_cputest = 1;
        } else if (len == 6 && strncmp(start, "dftest", 6) == 0) {
            boot_dftest = 1;
        } else if (len == 6 && strncmp(start, "wptest", 6) == 0) {
            boot_wptest = 1;
        } else if (len == 8 && strncmp(start, "swaptest", 8) == 0) {
            boot_swaptest = 1;
        }
    }
}

static void dev_registry_test(void)
{
    char_ops_t cops = { 0 };
    block_ops_t bops = { 0 };
    int ok = 1;

    for (int i = 0; i < 64; i++) {
        if (register_char_device(128 + i, &cops) != 0)
            ok = 0;
    }
    for (int i = 0; i < 64; i++) {
        if (register_block_device(128 + i, &bops) != 0)
            ok = 0;
    }
    if (!block_device_present(191))
        ok = 0;
    printk("[DEVTEST] dynamic block/char registration (%d extra each): %s\n",
           64, ok ? "PASS" : "FAIL");
}

static int ascii_ci_equal(const char *a, const char *b)
{
    for (;;) {
        char ca = *a++, cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
        if (ca != cb)
            return 0;
        if (ca == '\0')
            return 1;
    }
}

static int root_spec_matches(const fs_volume_info_t *info)
{
    if (strncmp(boot_root_spec, "UUID=", 5) == 0)
        return info->has_uuid && ascii_ci_equal(info->uuid, boot_root_spec + 5);
    if (strncmp(boot_root_spec, "LABEL=", 6) == 0)
        return ascii_ci_equal(info->label, boot_root_spec + 6);
    return 0;
}

static int root_is_partition_dev(int dev)
{
    return (dev >= 4 && dev <= 7) || (dev >= 12 && dev <= 15);
}

/* Map /dev/hda2, /dev/sda1, /dev/cd0, /dev/fd0 to (block dev, partition). */
static int root_devname_target(const char *spec, int *dev, int *part)
{
    const char *n;
    if (strncmp(spec, "/dev/", 5) != 0)
        return 0;
    n = spec + 5;
    {
        int base = -1;
        const char *p;
        int part_num = 0;

        if (strncmp(n, "hda", 3) == 0) base = 4;
        else if (strncmp(n, "hdb", 3) == 0) base = 5;
        else if (strncmp(n, "hdc", 3) == 0) base = 6;
        else if (strncmp(n, "hdd", 3) == 0) base = 7;
        else if (strncmp(n, "sda", 3) == 0) base = 12;
        else if (strncmp(n, "sdb", 3) == 0) base = 13;
        else if (strncmp(n, "sdc", 3) == 0) base = 14;
        else if (strncmp(n, "sdd", 3) == 0) base = 15;
        if (base >= 0) {
            p = n + 3;
            if (*p < '1' || *p > '9')
                return 0;
            while (*p >= '0' && *p <= '9') {
                part_num = part_num * 10 + (*p - '0');
                if (part_num > 255)
                    return 0;
                p++;
            }
            if (*p != '\0' || part_num < 1)
                return 0;
            *dev = base;
            *part = part_num;
            return 1;
        }
    }
    if (strcmp(n, "cd0") == 0) { *dev = 16; *part = 0; return 1; }
    if (strcmp(n, "fd0") == 0) { *dev = 17; *part = 0; return 1; }
    return 0;
}

static int try_mount_root_candidate(int dev, int part, int match_spec)
{
    fs_volume_info_t info;
    if (fs_probe_volume(dev, part, &info) < 0)
        return 0;
    if (match_spec && !root_spec_matches(&info))
        return 0;
    if (fs_mount(dev, part, info.fstype, "/") == 0) {
        printk("[KERNEL] root mounted: dev %d part %d type %s label '%s'\n",
               dev, part, info.fstype, info.label);
        return 1;
    }
    return 0;
}

/* Probe a device/partition and mount it at an arbitrary mount path (used to
 * put the disk root under an initramfs root before chroot). */
static int try_mount_at(int dev, int part, int match_spec, const char *mnt)
{
    fs_volume_info_t info;
    if (fs_probe_volume(dev, part, &info) < 0)
        return 0;
    if (match_spec && !root_spec_matches(&info))
        return 0;
    if (fs_mount(dev, part, info.fstype, mnt) == 0) {
        printk("[KERNEL] mounted dev %d part %d type %s label '%s' at %s\n",
               dev, part, info.fstype, info.label, mnt);
        return 1;
    }
    return 0;
}

/* Find and mount the disk root filesystem at `mnt` (root= and BCB fallback). */
static int mount_root_at(const char *mnt)
{
    int ids[256];
    int n = block_get_ids(ids, 256);
    if (boot_root_spec[0]) {
        int dev, part;
        if (root_devname_target(boot_root_spec, &dev, &part)) {
            if (try_mount_at(dev, part, 0, mnt))
                return 1;
        }
    }
    int root_part = 2;
    if (g_boot_info && g_boot_info->root_partition >= 1 &&
        g_boot_info->root_partition <= 255)
        root_part = (int)g_boot_info->root_partition;
    for (int i = 0; i < n; i++) {
        if (root_is_partition_dev(ids[i]) &&
            try_mount_at(ids[i], root_part, 0, mnt))
            return 1;
    }
    return 0;
}

static int mount_root_filesystem(void)
{
    int ids[256];
    int n = block_get_ids(ids, 256);
    int spec_ok = 0;

    if (boot_root_spec[0]) {
        int dev, part;
        if (strncmp(boot_root_spec, "UUID=", 5) == 0 ||
            strncmp(boot_root_spec, "LABEL=", 6) == 0) {
            for (int i = 0; i < n; i++) {
                int id = ids[i];
                if (root_is_partition_dev(id)) {
                    int parts[256];
                    int pn = mbr_partition_numbers_for_prim(id, parts, 256);
                    for (int j = 0; j < pn; j++)
                        if (try_mount_root_candidate(id, parts[j], 1))
                            return 1;
                } else if (id >= 16) {
                    if (try_mount_root_candidate(id, 0, 1))
                        return 1;
                }
            }
            /* Second pass: filesystems directly on a raw IDE/AHCI disk
             * (no partition table).  Partitions were preferred above so a
             * partitioned disk is not probed as a whole. */
            for (int i = 0; i < n; i++) {
                int id = ids[i];
                if (!root_is_partition_dev(id) && id < 16 &&
                    try_mount_root_candidate(id, 0, 1))
                    return 1;
            }
            printk("[KERNEL] root= '%s' not found\n", boot_root_spec);
            return 0;
        }
        if (root_devname_target(boot_root_spec, &dev, &part)) {
            if (try_mount_root_candidate(dev, part, 0)) {
                spec_ok = 1;
            } else {
                printk("[KERNEL] root device '%s' not usable\n",
                       boot_root_spec);
            }
            if (spec_ok)
                return 1;
        } else {
            printk("[KERNEL] unsupported root= spec '%s'\n", boot_root_spec);
        }
    }

    /* Fallback: the BCB root_partition on any registered partition device. */
    int root_part = 2;
    if (g_boot_info && g_boot_info->root_partition >= 1 &&
        g_boot_info->root_partition <= 255)
        root_part = (int)g_boot_info->root_partition;
    for (int i = 0; i < n; i++) {
        if (root_is_partition_dev(ids[i]) &&
            try_mount_root_candidate(ids[i], root_part, 0))
            return 1;
    }
    printk("[KERNEL] failed to mount root filesystem (partition %d)\n",
           root_part);
    return 0;
}

/* Return 1 if `needle` appears in the NUL-terminated `haystack` text. */
static int cfg_contains(const char *hay, const char *needle)
{
    size_t n = strlen(needle);
    if (n == 0)
        return 1;
    for (; *hay; hay++) {
        size_t i;
        for (i = 0; i < n && hay[i] == needle[i]; i++)
            ;
        if (i == n)
            return 1;
    }
    return 0;
}

/* =========================================================================
 * kernel_main
 * ========================================================================= */

void kernel_main(boot_info_t *boot)
{
    g_boot_info = boot;

    /* Pick up early CPU-related boot options before cpu_detect()/fpu_init(). */
    if (boot && boot->magic == BOOT_INFO_MAGIC &&
        boot->version >= BOOT_INFO_VERSION_MIN &&
        boot->version <= BOOT_INFO_VERSION)
        parse_cmdline(boot->cmdline);

    /* ------------------------------------------------------------------
     * CPU / interrupt infrastructure (i386: GDT/TSS/IDT,
     * exception gates, IRQ gates, early PIC for boot)
     * ------------------------------------------------------------------ */
    cpu_init();

    /* VGA and serial for early output */
    vga_init();
    serial_init();  /* Initialize serial port early for logging */

    /* Detect the CPU before any optional 486+/P5+ instruction is used. */
    if (!cpu_detect()) {
        printk("\n[CPU] 80386-class CPUs are not supported; stopping boot.\n");
        for (;;) {
            __asm__ volatile("cli; hlt");
        }
    }

    if (boot_force_fpu_emu) {
        cpu_force_fpu_emulation();
        printk("[CPU] fpu=emu: hardware x87 disabled, using software emulation\n");
    }

    /* x87/FXSR state is per task; a no-FPU machine stays integer-only. */
    fpu_init();

    if (boot_cputest) {
        bool ok = cpu_test_probe_fixup();
        printk("[CPUTEST] probe exception fixup: %s\n",
               ok ? "PASS" : "FAIL");
        printk("[CPUTEST] invoking NMI handler via int $2\n");
        __asm__ volatile("int $2");
        printk("[CPUTEST] NMI handler returned\n");
    }
    /* WP/SMAP tests run after mm_init() programs CR0.WP/CR4.SMAP. */
    if (boot_dftest) {
        printk("[DFTEST] triggering #DF task gate on dedicated stack\n");
        __asm__ volatile("int $8");
    }

    /* Boot protocol information from the stage-2 loader. */
    if (g_boot_info && g_boot_info->magic == BOOT_INFO_MAGIC &&
        g_boot_info->version >= BOOT_INFO_VERSION_MIN &&
        g_boot_info->version <= BOOT_INFO_VERSION) {
        uint32_t i;
        printk("[BOOT] protocol v%u, BIOS drive 0x%x, boot partition %u, root partition %u\n",
               g_boot_info->version, g_boot_info->boot_drive,
               g_boot_info->boot_partition, g_boot_info->root_partition);
        printk("[BOOT] E820 map (%u entries):\n", g_boot_info->e820_count);
        for (i = 0; i < g_boot_info->e820_count; i++) {
            boot_e820_entry_t *e = &g_boot_info->e820[i];
            printk("[E820] 0x%08x%08x - 0x%08x%08x  type %u\n",
                   (uint32_t)(e->base >> 32), (uint32_t)e->base,
                   (uint32_t)((e->base + e->length) >> 32),
                   (uint32_t)(e->base + e->length), e->type);
        }
        if (g_boot_info->version >= 2) {
            printk("[BOOT] v2 generation %u, boot volume LBA %u..%u\n",
                   g_boot_info->boot_generation,
                   g_boot_info->boot_volume_lba,
                   g_boot_info->boot_volume_lba +
                       g_boot_info->boot_volume_sectors - 1);
            if (g_boot_info->initramfs_size) {
                printk("[BOOT] initramfs at 0x%08x size %u crc 0x%08x\n",
                       g_boot_info->initramfs_addr,
                       g_boot_info->initramfs_size,
                       g_boot_info->initramfs_crc32);
            }
        }
        printk("[BOOT] cmdline: '%s'\n", g_boot_info->cmdline);
    } else {
        printk("[BOOT] WARNING: no valid boot protocol data; using CPU fallbacks\n");
        g_boot_info = NULL;
    }
    printk("[BOOT] console: %s\n", boot_console);

    /* Guard page below the initial (PID 0) kernel stack.  It is part of the
     * kernel image, so no allocator gets confused by the unmapped page. */
    unmap_page((uintptr_t)boot_stack_guard);

    /* ------------------------------------------------------------------
     * Memory management (detects RAM, initializes buddy & slab)
     * ------------------------------------------------------------------ */
    mm_init();

    if (boot_wptest) {
        bool ok = cpu_test_wp_write_fault();
        printk("[WPTEST] write-through-readonly-kernel-alias: %s\n",
               ok ? "PASS" : "FAIL");
    }
    /* SMAP is checked with a userland-issued probe (see syscall SYS_SMAPPROBE). */

    /* /dev/ttyS0: the serial console tty (COM1).  Registration uses kalloc,
     * so it must run after mm_init(). */
    serial_tty_init();

    /* ------------------------------------------------------------------
     * Kernel services
     * ------------------------------------------------------------------ */
    pagefault_init();
    sched_init();
    resource_init();
    cache_init();

    /* ------------------------------------------------------------------
     * Character drivers  (each registers itself + devfs node internally)
     * ------------------------------------------------------------------ */
    tty_init();
    video_init();  /* switch to VBE graphics + graphics console if available */
    timer_init(100);
    kbd_init();
    mouse_init();  /* PS/2 mouse: /dev/mouse */
    rtc_init();  /* RTC prints system time automatically */
    miscdev_init(); /* /dev/null, /dev/zero */
    random_init();  /* /dev/random, /dev/urandom */
    pcspk_init();   /* /dev/pcspk */
    kmsg_init();    /* /dev/kmsg (kernel log ring buffer) */

    printk("[KERNEL] Early initialization complete\n\n");

    /* ------------------------------------------------------------------
     * ACPI (Advanced Configuration and Power Interface)
     * ------------------------------------------------------------------ */
    acpi_init();           /* Discover RSDP, parse tables, setup shutdown */
    acpi_enum_devices();   /* Enumerate CPUs, I/O APICs, etc. */

    /* ------------------------------------------------------------------
     * Interrupt Controller (APIC or PIC)
     * ------------------------------------------------------------------ */
    interrupt_init();      /* Detect and initialize APIC (or fallback to PIC) */

    /* Clocksource: HPET, calibrated TSC, or the PIT tick count.  Needs the
     * ACPI tables and the timer interrupt, both initialized above. */
    clock_init();

    /* Scheduler tick source: LAPIC timer > HPET timer > PIT. */
    timer_select_sched_source(100);

    /* ------------------------------------------------------------------
     * PCI Bus Enumeration
     * ------------------------------------------------------------------ */
    pci_init();            /* Scan PCI bus and enumerate devices */

    /* ------------------------------------------------------------------
     * Networking core + NIC driver (RTL8139 via PCI)
     * ------------------------------------------------------------------ */
    net_init();            /* Loopback interface + packet pool */
    rtl8139_init();        /* Probe PCI for 10EC:8139, register eth0 */

    /* ------------------------------------------------------------------
     * Block drivers + partition scan
     * ------------------------------------------------------------------ */
    block_init();
    if (boot_devtest)
        dev_registry_test();

    /* ------------------------------------------------------------------
     * Virtual filesystem
     * ------------------------------------------------------------------ */
    vfs_init();
    devfs_init();   /* register devfs type (init mounts it at /dev) */
    minix3_init();  /* register minix3 filesystem driver */
    ext2_init();    /* register ext2 filesystem driver */
    fat_init();     /* register FAT12/16/32 driver */
    iso9660_init(); /* register ISO9660 driver */
    bootvol_init(); /* register the boot volume filesystem */
    procfs_init();  /* register procfs type (init mounts it at /proc) */
    tmpfs_init();   /* register tmpfs type (init mounts it at /tmp) */
    initramfs_init(); /* register gzip-cpio initramfs type */

    printk("[KERNEL] Initialization complete (v2-syscalls)\n\n");

    /* ------------------------------------------------------------------
     * Mount root filesystem
     * ------------------------------------------------------------------ */
    /* Root is selected by `root=UUID=...` / `root=LABEL=...` from the boot
     * command line, by `root=/dev/...`, or by the BCB root_partition
     * fallback.  Filesystem identity is probed, so ext2/FAT/ISO all work. */
    {
        int have_initramfs = g_boot_info &&
            g_boot_info->magic == BOOT_INFO_MAGIC &&
            g_boot_info->version >= 2 && g_boot_info->initramfs_size;

        if (have_initramfs) {
            if (fs_mount(0, 0, "initramfs", "/") == 0) {
                printk("[KERNEL] initramfs mounted as initial root /\n");
                /* Pseudo filesystems in the initramfs root and mirrored under
                 * the disk root mount so the chrooted disk /init can reach
                 * its console and /proc, /tmp. */
                fs_mount(0, 0, "devfs", "/dev");
                fs_mount(0, 0, "procfs", "/proc");
                fs_mount(0, 0, "tmpfs", "/tmp");
                fs_mount(0, 0, "devfs", "/mnt/dev");
                fs_mount(0, 0, "procfs", "/mnt/proc");
                fs_mount(0, 0, "tmpfs", "/mnt/tmp");
                if (mount_root_at("/mnt") == 0)
                    printk("[KERNEL] no disk root found for /mnt (initramfs-only boot)\n");
                {
                    char cfg[MAX_PATH_LEN];
                    int chroot_to_disk = fs_is_mounted("/mnt");
                    int fd = fs_open("/etc/initramfs.conf", O_RDONLY, 0);
                    if (fd >= 0) {
                        int n = fs_read(fd, cfg, sizeof(cfg) - 1);
                        fs_close(fd);
                        if (n > 0) {
                            cfg[n] = '\0';
                            if (cfg_contains(cfg, "chroot=no") ||
                                cfg_contains(cfg, "chroot=none"))
                                chroot_to_disk = 0;
                            else if (cfg_contains(cfg, "chroot=yes") ||
                                     cfg_contains(cfg, "chroot=/mnt"))
                                chroot_to_disk = fs_is_mounted("/mnt");
                        }
                    }
                    /* The initramfs /init performs the chroot to /mnt after
                     * reading /etc/initramfs.conf in userland. */
                    (void)chroot_to_disk;
                    printk("[KERNEL] initial root: initramfs; disk root at /mnt\n");
                }
            } else {
                printk("[KERNEL] initramfs mount failed, falling back to disk root\n");
                have_initramfs = 0;
            }
        }

        if (!have_initramfs) {
            if (!mount_root_filesystem()) {
                sti();
                while (1)
                    hlt();
            }
        }
    }
    
    if (boot_swaptest) {
        swap_self_test();
    }

    /* ------------------------------------------------------------------
     * Spawn init process
     * ------------------------------------------------------------------ */
    if (spawn_init("/init") < 0) {
        printk("[KERNEL] Failed to spawn init process\n");
        sti();
        while (1);
    }

    printk("[KERNEL] Init process spawned, entering scheduler loop\n\n");
    
    /* Enable interrupts and idle - scheduler will switch to init */
    sti();
    
    /* Kernel idle loop - the scheduler preempts us when a user task is
     * runnable; otherwise we halt here (true idle task).
     *
     * schedule() after hlt is essential for I/O latency: blocked tasks
     * (e.g. an AHCI DMA read waiting in sleep_on) are woken by their
     * completion IRQ while we sit in sti;hlt.  Without this, a woken
     * task would stay READY until the PIT's periodic schedule() - which
     * only fires every 10 ticks (100 ms) - turning every 512-byte sector
     * read into a ~100 ms round trip. */
    for (;;) {
        sti();
        hlt();
        schedule();
    }
}
