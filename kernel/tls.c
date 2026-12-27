/* ============================================================================
 * i386 TLS / set_thread_area support
 *
 * Linux i386 gives each thread a segment descriptor (normally selected by GS)
 * whose base points at its thread control block.  musl's startup uses
 * SYS_set_thread_area with entry_number = -1; this implementation reserves
 * GDT entry 6 for the current task and reloads that descriptor's base in the
 * scheduler on every task switch.
 * ============================================================================ */

#include "kernel/tls.h"
#include "kernel/sched.h"
#include "gdt.h"
#include "uaccess.h"
#include "errno.h"
#include "asm/ldt.h"

#define TLS_SELECTOR_BASE 0xF2u
#define TLS_GRAN_BASE     0xCFu

void tls_switch(struct task_struct *task)
{
    if (task && task->tls_valid)
        gdt_set_tls_entry(task->tls_base, task->tls_limit,
                          (uint8_t)task->tls_access,
                          (uint8_t)task->tls_gran);
    else
        gdt_set_tls_entry(0, 0xFFFFF, TLS_SELECTOR_BASE, TLS_GRAN_BASE);
}

int sys_set_thread_area(void *user_desc)
{
    struct user_desc ud;

    if (!user_desc)
        return -EFAULT;
    if (copy_from_user(&ud, user_desc, sizeof(ud)) < 0)
        return -EFAULT;

    /* Only one task TLS slot is routed through the shared GDT for now.
     * musl asks for the first available entry by passing -1. */
    if (ud.entry_number != (unsigned int)-1 &&
        ud.entry_number != GDT_TLS_INDEX)
        return -EINVAL;

    if (ud.limit > 0xFFFFFu)
        return -EINVAL;

    uint32_t limit = ud.limit;
    uint8_t gran = (uint8_t)(((ud.limit_in_pages ? 0x80u : 0u) |
                              (ud.seg_32bit ? 0x40u : 0u) |
                              ((limit >> 16) & 0x0Fu)));

    current->tls_base = ud.base_addr;
    current->tls_limit = limit;
    current->tls_access = TLS_SELECTOR_BASE;
    current->tls_gran = gran;
    current->tls_valid = true;

    /* The user code loads GS itself immediately after this syscall.  Updating
     * the GDT memory is enough for that load. */
    gdt_set_tls_entry(current->tls_base, current->tls_limit,
                      (uint8_t)current->tls_access,
                      (uint8_t)current->tls_gran);

    ud.entry_number = GDT_TLS_INDEX;
    if (copy_to_user(user_desc, &ud, sizeof(ud)) < 0)
        return -EFAULT;
    return 0;
}

int sys_get_thread_area(void *user_desc)
{
    struct user_desc ud;

    if (!user_desc)
        return -EFAULT;
    if (copy_from_user(&ud, user_desc, sizeof(ud)) < 0)
        return -EFAULT;
    if (ud.entry_number != GDT_TLS_INDEX)
        return -EINVAL;

    ud.base_addr = current->tls_base;
    ud.limit = current->tls_limit;
    ud.seg_32bit = (current->tls_gran & 0x40u) ? 1u : 0u;
    ud.contents = 0;
    ud.read_exec_only = 0;
    ud.limit_in_pages = (current->tls_gran & 0x80u) ? 1u : 0u;
    ud.seg_not_present = 0;
    ud.useable = 1;

    if (copy_to_user(user_desc, &ud, sizeof(ud)) < 0)
        return -EFAULT;
    return 0;
}
