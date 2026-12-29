#ifndef ARCH_UACCESS_H
#define ARCH_UACCESS_H

#include <stddef.h>
#include "cpu.h"

/* =========================================================================
 * User-space memory access – i386 API.
 *
 * Implemented in kernel/uaccess.c (walks the current task's page tables).
 * Supervisory access to user pages requires AC=1 when SMAP is enabled; the
 * copy helpers and the x87 emulator bracket direct accesses with stac/clac.
 * ========================================================================= */

/**
 * Validate a user pointer is within user address space.
 * @return 1 if valid, 0 if invalid
 */
int valid_user_pointer(const void *ptr, size_t len);

/**
 * Copy data from userspace to kernel space safely.
 * @return 0 on success, -1 if user pointer is invalid
 */
int copy_from_user(void *kernel_dst, const void *user_src, size_t n);

/**
 * Copy data from kernel space to userspace safely.
 * @return 0 on success, -1 if user pointer is invalid
 */
int copy_to_user(void *user_dst, const void *kernel_src, size_t n);

/* SMAP-safe supervisory user access: AC is set only over the direct
 * user-memory window and cleared afterwards.  stac/clac are newer
 * instructions (#UD before SMAP exists), so they are emitted only when
 * CR4.SMAP was actually enabled at paging setup. */
static inline void user_access_begin(void)
{
    if (g_cpu_info.smap_enabled)
        __asm__ volatile("stac" ::: "memory");
}

static inline void user_access_end(void)
{
    if (g_cpu_info.smap_enabled)
        __asm__ volatile("clac" ::: "memory");
}

#endif /* ARCH_UACCESS_H */
