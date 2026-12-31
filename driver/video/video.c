#include "driver/video/video.h"
#include "driver/video/vbe.h"
#include "driver/video/fb.h"
#include "driver/video/gfxcon.h"
#include "driver/video/fbdev.h"
#include "driver/char/tty.h"
#include "driver/char/vga.h"
#include "driver/pci/pci.h"
#include "mm/vmalloc.h"
#include "paging.h"
#include "lib/printk.h"
#include "io.h"
#include "bootinfo.h"
#include "errno.h"
#include <stddef.h>

/* Snapshot of the 80x25 text screen taken before leaving text mode, so the
 * boot log can be carried over to the graphics console. */
static uint16_t boot_text_snapshot[80 * 25];

/* The framebuffer description stays valid for the lifetime of the kernel:
 * the graphics console keeps a pointer to it. */
static fb_info_t fb;

/*
 * Put the VGA text console back into a clean 80x25 state.  Stage 2 may have
 * left the card in a real-mode VBE linear graphics mode; when that mode is
 * not usable (no framebuffer description, unsupported depth, mapping
 * failure) the kernel falls back to text and must be able to display it.
 * The standard VGA register sequence is a no-op on a card already in
 * text mode.
 */
static void vga_restore_text_mode(void)
{
    static const uint8_t crtc[] = {
        0x38, 0x28, 0x2D, 0x0A, 0x1F, 0x06, 0x19, 0x1C,
        0x02, 0x07, 0x06, 0x07, 0x00, 0x00, 0x00, 0x00,
    };
    int i;

    /* No VGA hardware present (-vga none): programing the ports is
     * harmless but there is nothing to restore. */
    if (inb(0x3CC) == 0xFF)
        return;

    /* Sequencer: reset, then the standard text-mode registers. */
    outb(0x3C4, 0x00); outb(0x3C5, 0x01);
    outb(0x3C4, 0x01); outb(0x3C5, 0x00);
    outb(0x3C4, 0x02); outb(0x3C5, 0x03);
    outb(0x3C4, 0x03); outb(0x3C5, 0x00);
    outb(0x3C4, 0x04); outb(0x3C5, 0x02);
    outb(0x3C4, 0x00); outb(0x3C5, 0x03);

    /* CRTC */
    outb(0x3D4, 0x11); outb(0x3D5, inb(0x3D5) & 0x7F);
    outb(0x3D4, 0x01); outb(0x3D5, 0x4F);
    outb(0x3D4, 0x02); outb(0x3D5, 0x4F);
    outb(0x3D4, 0x03); outb(0x3D5, 0x8F);
    outb(0x3D4, 0x07); outb(0x3D5, 0x1F);
    for (i = 0; i < 16; i++) {
        outb(0x3D4, (uint8_t)i);
        outb(0x3D5, crtc[i]);
    }

    /* Graphics controller: text mode, map B8000, odd/even. */
    outb(0x3CE, 0x06); outb(0x3CF, 0x00);
    outb(0x3CE, 0x05); outb(0x3CF, 0x10);
    outb(0x3CE, 0x04); outb(0x3CF, 0x00);
    outb(0x3CE, 0x03); outb(0x3CF, 0x00);
    outb(0x3CE, 0x02); outb(0x3CF, 0x00);
    outb(0x3CE, 0x01); outb(0x3CF, 0x00);
    outb(0x3CE, 0x08); outb(0x3CF, 0x00);

    /* Attribute controller: text attribute mode. */
    outb(0x3C0, 0x20);
    outb(0x3C0, 0x10); outb(0x3C0, 0x00);
    outb(0x3C0, 0x30); outb(0x3C0, 0x00);
    outb(0x3C0, 0x34); outb(0x3C0, 0x00);
    outb(0x3C0, 0x14); outb(0x3C0, 0x00);
}

/*
 * Try to use the linear framebuffer stage 2 set up in real mode.  Returns 0
 * when a usable framebuffer is exposed and the graphics console owns the
 * screen, -1 when the kernel keeps the VGA text console.
 */
static int video_init_from_bootinfo(void)
{
    boot_info_t *bi = g_boot_info;
    int w, h, bpp;

    if (!bi || bi->magic != BOOT_INFO_MAGIC || bi->version < 2 ||
        bi->boot_mode != 1 || bi->fb_addr == 0)
        return -1;
    w = (int)bi->fb_width;
    h = (int)bi->fb_height;
    bpp = (int)bi->fb_bpp;
    if (w <= 0 || h <= 0 || bi->fb_pitch == 0 ||
        (bpp != 16 && bpp != 24 && bpp != 32) ||
        bi->fb_pitch < (uint32_t)w * (uint32_t)(bpp / 8))
        return -1;

    uint8_t *virt = ioremap(bi->fb_addr, bi->fb_pitch * (uint32_t)h);
    if (!virt) {
        printk("[VIDEO] Failed to ioremap boot framebuffer 0x%08x\n",
               bi->fb_addr);
        return -1;
    }

    fb.phys   = bi->fb_addr;
    fb.virt   = virt;
    fb.width  = (uint32_t)w;
    fb.height = (uint32_t)h;
    fb.pitch  = bi->fb_pitch;
    fb.bpp    = (uint8_t)bpp;
    fb.type   = FB_TYPE_RGB;
    fb.r_mask = bi->fb_red_mask ? bi->fb_red_mask
                                : (bpp == 16 ? 0xF800 : 0xFF0000);
    fb.g_mask = bi->fb_green_mask ? bi->fb_green_mask
                                  : (bpp == 16 ? 0x07E0 : 0x00FF00);
    fb.b_mask = bi->fb_blue_mask ? bi->fb_blue_mask
                                 : (bpp == 16 ? 0x001F : 0x0000FF);

    gfxcon_init(&fb);
    tty_backend_t be;
    gfxcon_fill_tty_backend(&be);
    tty_attach_backend(&be);
    console_set_putchar(gfxcon_putchar);

    printk("[VIDEO] boot VBE %dx%dx%d, LFB phys 0x%08x -> virt 0x%08x\n",
           w, h, bpp, bi->fb_addr, (uint32_t)virt);
    fbdev_init(&fb);
    return 0;
}

void video_init(void)
{
    vbe_display_t disp;
    int w = 0, h = 0, bpp = 0;

    /* If stage 2 set a VBE mode in real mode, use its framebuffer.  The
     * text console is restored if the description is unusable. */
    if (video_init_from_bootinfo() == 0)
        return;

    /* A real-mode VBE mode that stage 2 could not describe, or any other
     * leftover graphics state, must not hide the text console. */
    vga_restore_text_mode();

    /* No stage-2 framebuffer: try the DISPI interface (dynamic switch). */
    if (!vbe_find_display(&disp)) {
        printk("[VIDEO] No VBE-capable display controller found - "
               "keeping 80x25 text mode\n");
        return;
    }

    /* Snapshot the boot log and hardware cursor while still in text mode. */
    volatile uint16_t *text = (volatile uint16_t *)PHYS_TO_VIRT(0xB8000);
    for (int i = 0; i < 80 * 25; i++)
        boot_text_snapshot[i] = text[i];
    uint8_t tcol = 0, trow = 0;
    vga_get_cursor(&tcol, &trow);

    /* Preferred modes, in order of desirability.  The controller is
     * authoritative: it may clamp to a supported mode (reported via
     * out_w/out_h/out_bpp), which we then use as-is. */
    static const struct { int w, h, bpp; } modes[] = {
        { 1024, 768, 32 }, { 800, 600, 32 }, { 640, 480, 32 },
        { 1024, 768, 16 }, { 800, 600, 16 }, { 640, 480, 16 },
    };

    for (unsigned i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        if (vbe_set_mode(modes[i].w, modes[i].h, modes[i].bpp,
                         &w, &h, &bpp) == 0)
            break;
        w = h = bpp = 0;
    }

    if (w == 0 || h == 0 || (bpp != 16 && bpp != 24 && bpp != 32)) {
        printk("[VIDEO] VBE mode set failed - keeping 80x25 text mode\n");
        return;
    }

    /* Enable PCI memory space so the linear framebuffer is decodable. */
    pci_enable_device(disp.bus, disp.slot, disp.func, PCI_COMMAND_MEMORY);

    /* The framebuffer lives in high physical memory, beyond the direct map,
     * so it must be ioremapped. */
    uint32_t pitch = (uint32_t)w * (uint32_t)(bpp / 8);
    uint32_t fb_bytes = pitch * (uint32_t)h;
    uint8_t *virt = ioremap(disp.lfb_phys, fb_bytes);
    if (!virt) {
        printk("[VIDEO] Failed to ioremap framebuffer 0x%08x\n", disp.lfb_phys);
        return;
    }

    fb.phys   = disp.lfb_phys;
    fb.virt   = virt;
    fb.width  = (uint32_t)w;
    fb.height = (uint32_t)h;
    fb.pitch  = pitch;
    fb.bpp    = (uint8_t)bpp;
    fb.type   = FB_TYPE_RGB;
    if (bpp == 16) {
        fb.r_mask = 0xF800; fb.g_mask = 0x07E0; fb.b_mask = 0x001F;
    } else {
        fb.r_mask = 0xFF0000; fb.g_mask = 0x00FF00; fb.b_mask = 0x0000FF;
    }

    gfxcon_init(&fb);

    /* Carry the boot log over, then point the kernel console and the tty at
     * the graphics console. */
    gfxcon_import_textbuf(boot_text_snapshot, 80, 25, tcol, trow);

    tty_backend_t be;
    gfxcon_fill_tty_backend(&be);
    tty_attach_backend(&be);

    console_set_putchar(gfxcon_putchar);

    printk("[VIDEO] VBE %dx%dx%d, LFB phys 0x%08x -> virt 0x%08x\n",
           w, h, bpp, disp.lfb_phys, (uint32_t)virt);

    /* Expose the framebuffer to userland as /dev/fb0 (mmap + ioctls). */
    fbdev_init(&fb);
}


/* -------------------------------------------------------------------------
 * Runtime mode switch (VBE DISPI).  The new mode is programmed through the
 * DISPI interface (if available), the framebuffer is re-described and the
 * graphics console + /dev/fb0 are updated.  Existing mmap()ed user mappings
 * of the framebuffer remain valid because the physical BAR does not change.
 * ------------------------------------------------------------------------- */
int video_set_mode(int width, int height, int bpp)
{
    vbe_display_t disp;
    int w = 0, h = 0, pb = 0;
    uint32_t pitch, bytes;
    uint8_t *virt;

    if (width <= 0 || height <= 0 ||
        (bpp != 16 && bpp != 24 && bpp != 32))
        return -EINVAL;
    if (!vbe_find_display(&disp))
        return -ENODEV;
    if (vbe_set_mode(width, height, bpp, &w, &h, &pb) != 0)
        return -EINVAL;
    if (w <= 0 || h <= 0 || (pb != 16 && pb != 24 && pb != 32))
        return -EINVAL;
    pitch = (uint32_t)w * (uint32_t)(pb / 8);
    bytes = pitch * (uint32_t)h;
    virt = ioremap(disp.lfb_phys, bytes);
    if (!virt)
        return -ENOMEM;
    pci_enable_device(disp.bus, disp.slot, disp.func, PCI_COMMAND_MEMORY);

    fb.phys = disp.lfb_phys;
    fb.virt = virt;
    fb.width = (uint32_t)w;
    fb.height = (uint32_t)h;
    fb.pitch = pitch;
    fb.bpp = (uint8_t)pb;
    fb.type = FB_TYPE_RGB;
    if (pb == 16) {
        fb.r_mask = 0xF800; fb.g_mask = 0x07E0; fb.b_mask = 0x001F;
    } else {
        fb.r_mask = 0xFF0000; fb.g_mask = 0x00FF00; fb.b_mask = 0x0000FF;
    }
    gfxcon_init(&fb);
    tty_backend_t be;
    gfxcon_fill_tty_backend(&be);
    tty_attach_backend(&be);
    console_set_putchar(gfxcon_putchar);
    fbdev_update(&fb);
    printk("[VIDEO] mode switched to %dx%dx%d\n", w, h, pb);
    return 0;
}
