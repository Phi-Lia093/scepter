#ifndef KERNEL_KMOD_H
#define KERNEL_KMOD_H

#include <stdint.h>
#include <stddef.h>

/* =========================================================================
 * Kernel modules (.kmod, ET_REL ELF32 relocatable objects)
 *
 * A .kmod is a relocatable i386 ELF object providing:
 *   - a global `kmod_init` function (int kmod_init(void));
 *   - an optional `kmod_exit` function (void kmod_exit(void));
 *   - optional string symbol `kmod_info` describing the module.
 *
 * The loader copies .text/.rodata/.data into kernel memory, zeroes .bss,
 * resolves undefined symbols through the exported KALLSYMS table and applies
 * R_386_32 / R_386_PC32 relocations.  Modules are loaded only by userland
 * (insmod via the insmod syscall); the kernel itself never hardcodes module
 * names or paths.  A module is one unit: its init returning non-zero fails
 * the load and everything is reverted.  It is never unloaded automatically
 * when init fails after side effects are the module's responsibility.
 * ========================================================================= */

struct kmod {
    char       name[64];
    void      *base;         /* contiguous allocation for all sections */
    size_t     size;
    int      (*init_fn)(void);
    void     (*exit_fn)(void);
    struct kmod *next;
};

/* Load a module from a userland-visible path (.kmod ELF file).  Returns 0 on
 * success or a negative errno.  Caller must be privileged (syscall checks). */
int kmod_insmod(const char *path);

/* Remove a previously loaded module by name.  Calls kmod_exit() then frees.
 * Returns 0 or a negative errno. */
int kmod_rmmod(const char *name);

/* Find a loaded module by name (or NULL). */
struct kmod *kmod_find(const char *name);

/* Iterate loaded modules (for /proc/modules); returns head of list. */
struct kmod *kmod_list_head(void);

const char *kmod_name_from_path(const char *path);

#endif /* KERNEL_KMOD_H */
