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
#include "driver/pci/pci.h"
#include "driver/block/block.h"
#include "driver/block/ide.h"
#include "driver/block/ahci.h"
#include "driver/block/part_mbr.h"
#include "lib/printk.h"
#include "lib/string.h"
#include "mm/mm.h"
#include "mm/slab.h"
#include "driver/block/cache.h"
#include "fs/fs.h"
#include "fs/devfs.h"
#include "fs/minix3.h"
#include "fs/ext2.h"
#include "fs/procfs.h"
#include "fs/tmpfs.h"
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

/* Pick the console=word out of the boot command line.  Only the device
 * name is needed by the kernel; userspace gets it via CONSOLE=. */
static void parse_cmdline(const char *cmd)
{
    while (*cmd) {
        const char *v;
        int n = 0;
        while (*cmd == ' ' || *cmd == '\t' || *cmd == '\r' || *cmd == '\n')
            cmd++;
        if (cmd[0] == 'c' && cmd[1] == 'o' && cmd[2] == 'n' && cmd[3] == 's' &&
            cmd[4] == 'o' && cmd[5] == 'l' && cmd[6] == 'e' && cmd[7] == '=') {
            v = cmd + 8;
            while (*v && *v != ' ' && *v != '\t' && *v != '\r' && *v != '\n' &&
                   n < (int)sizeof(boot_console) - 1)
                boot_console[n++] = *v++;
            boot_console[n] = '\0';
            if (n == 0)
                strcpy(boot_console, "tty0");
            return;
        }
        while (*cmd && *cmd != ' ' && *cmd != '\t' && *cmd != '\r' && *cmd != '\n')
            cmd++;
    }
}

/* =========================================================================
 * kernel_main
 * ========================================================================= */

void kernel_main(boot_info_t *boot)
{
    g_boot_info = boot;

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

    /* x87/FXSR state is per task; a no-FPU machine stays integer-only. */
    fpu_init();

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
            printk("[BOOT] v2 slot %u generation %u, boot volume LBA %u..%u\n",
                   g_boot_info->boot_slot, g_boot_info->boot_generation,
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
        parse_cmdline(g_boot_info->cmdline);
    } else {
        printk("[BOOT] WARNING: no valid boot protocol data; using CPU fallbacks\n");
        g_boot_info = NULL;
    }
    printk("[BOOT] console: %s\n", boot_console);

    /* /dev/ttyS0: the serial console tty (COM1). */
    serial_tty_init();

    /* Guard page below the initial (PID 0) kernel stack.  It is part of the
     * kernel image, so no allocator gets confused by the unmapped page. */
    unmap_page((uintptr_t)boot_stack_guard);

    /* ------------------------------------------------------------------
     * Memory management (detects RAM, initializes buddy & slab)
     * ------------------------------------------------------------------ */
    mm_init();

    /* ------------------------------------------------------------------
     * Kernel services
     * ------------------------------------------------------------------ */
    pagefault_init();
    sched_init();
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

    /* ------------------------------------------------------------------
     * Virtual filesystem
     * ------------------------------------------------------------------ */
    vfs_init();
    devfs_init();   /* register devfs type (init mounts it at /dev) */
    minix3_init();  /* register minix3 filesystem driver */
    ext2_init();    /* register ext2 filesystem driver */
    procfs_init();  /* register procfs type (init mounts it at /proc) */
    tmpfs_init();   /* register tmpfs type (init mounts it at /tmp) */

    printk("[KERNEL] Initialization complete (v2-syscalls)\n\n");

    /* ------------------------------------------------------------------
     * Mount root filesystem
     * ------------------------------------------------------------------ */
    /* Disk layout (see tools/mkimage.py):
     *   partition 1 = FAT16 boot partition (boot loader + /boot/kernel.elf)
     *   partition 2 = ext2 root filesystem (/init, /bin, ...)
     * The boot loader records the root partition in boot_info.  The physical
     * disk is whichever block device actually carries that partition: IDE
     * disks register their partition-table device as 4..7 and AHCI disks as
     * 12..15 (see part_mbr.c), so try each candidate instead of guessing
     * from the presence of an AHCI controller. */
    {
        static const int root_candidates[] = { 4, 5, 6, 7, 12, 13, 14, 15 };
        int root_part = 2;
        int mounted = 0;
        uint32_t i;

        if (g_boot_info && g_boot_info->root_partition)
            root_part = (int)g_boot_info->root_partition;
        if (root_part < 1 || root_part > 4)
            root_part = 2;

        for (i = 0; i < sizeof(root_candidates) / sizeof(root_candidates[0]); i++) {
            int dev = root_candidates[i];
            if (fs_mount(dev, root_part, "ext2", "/") == 0) {
                mounted = 1;
                break;
            }
            if (fs_mount(dev, root_part, "minix3", "/") == 0) {
                mounted = 1;
                break;
            }
        }
        if (!mounted) {
            printk("[KERNEL] Failed to mount root filesystem (partition %d on any IDE/AHCI disk)\n",
                   root_part);
            sti();
            while (1)
                hlt();
        }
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
