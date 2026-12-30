#ifndef KMOD_SDK_H
#define KMOD_SDK_H

/* =========================================================================
 * Scepter kmod SDK
 *
 * A .kmod is an ELF32 relocatable i386 object (ET_REL) exporting:
 *   int  kmod_init(void);   // required, return 0 for success
 *   void kmod_exit(void);   // optional, called on rmmod
 * Undefined external symbols are resolved against the kernel's exported
 * KALLSYMS table (printk, kalloc, kfree, ...).  See docs/modding.md.
 * ========================================================================= */

#define KMOD_USED __attribute__((used))
#define KMOD_PACKED __attribute__((packed))

/* Kernel helper prototypes available to modules (resolved via KALLSYMS). */
extern int printk(const char *fmt, ...);
extern void *kalloc(unsigned long size);
extern void kfree(void *ptr);

/* Optional module metadata: a NUL-terminated string in .rodata. */
#define MODULE_INFO(desc) \
    const char kmod_info[] __attribute__((used)) = desc

#endif /* KMOD_SDK_H */
