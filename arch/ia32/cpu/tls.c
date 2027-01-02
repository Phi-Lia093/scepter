/* ============================================================================
 * i386 TLS / set_thread_area support
 *
 * Linux i386 gives each thread three GDT TLS slots.  Scepter uses GDT entries
 * 6-8; set_thread_area(-1) allocates the first free slot for the task and the
 * scheduler restores all three descriptors on a task switch.
 * ============================================================================ */

#include "kernel/tls.h"
#include "kernel/sched.h"
#include "gdt.h"
#include "uaccess.h"
#include "errno.h"
#include "arch/ldt.h"

#define TLS_SELECTOR_BASE 0xF2u
#define TLS_GRAN_BASE     0xCFu

_Static_assert(GDT_TLS_SLOTS == TLS_MAX_ENTRIES,
               "GDT and task TLS slot counts must match");

void tls_switch(struct task_struct *task)
{
    for (int i = 0; i < GDT_TLS_SLOTS; i++) {
        if (task && task->tls[i].valid) {
            gdt_set_tls_entry(i, task->tls[i].base, task->tls[i].limit,
                              (uint8_t)task->tls[i].access,
                              (uint8_t)task->tls[i].gran);
        } else {
            gdt_set_tls_entry(i, 0, 0xFFFFF, TLS_SELECTOR_BASE,
                              TLS_GRAN_BASE);
        }
    }
}

int sys_set_thread_area(void *user_desc)
{
    struct user_desc ud;
    int slot = -1;

    if (!user_desc)
        return -EFAULT;
    if (copy_from_user(&ud, user_desc, sizeof(ud)) < 0)
        return -EFAULT;

    if (ud.entry_number == (unsigned int)-1) {
        for (int i = 0; i < TLS_MAX_ENTRIES; i++) {
            if (!current->tls[i].valid) {
                slot = i;
                break;
            }
        }
        if (slot < 0)
            return -ESRCH;
    } else {
        if (ud.entry_number < GDT_TLS_FIRST_INDEX ||
            ud.entry_number >= GDT_TLS_FIRST_INDEX + GDT_TLS_SLOTS)
            return -EINVAL;
        slot = (int)ud.entry_number - GDT_TLS_FIRST_INDEX;
    }

    if (ud.limit > 0xFFFFFu)
        return -EINVAL;

    uint32_t limit = ud.limit;
    uint8_t gran = (uint8_t)(((ud.limit_in_pages ? 0x80u : 0u) |
                              (ud.seg_32bit ? 0x40u : 0u) |
                              ((limit >> 16) & 0x0Fu)));

    current->tls[slot].base = ud.base_addr;
    current->tls[slot].limit = limit;
    current->tls[slot].access = TLS_SELECTOR_BASE;
    current->tls[slot].gran = gran;
    current->tls[slot].valid = true;

    /* The user code loads GS itself immediately after this syscall. */
    gdt_set_tls_entry(slot, current->tls[slot].base,
                      current->tls[slot].limit,
                      (uint8_t)current->tls[slot].access,
                      (uint8_t)current->tls[slot].gran);

    ud.entry_number = (unsigned int)(GDT_TLS_FIRST_INDEX + slot);
    if (copy_to_user(user_desc, &ud, sizeof(ud)) < 0)
        return -EFAULT;
    return 0;
}

int sys_get_thread_area(void *user_desc)
{
    struct user_desc ud;
    int slot;

    if (!user_desc)
        return -EFAULT;
    if (copy_from_user(&ud, user_desc, sizeof(ud)) < 0)
        return -EFAULT;
    if (ud.entry_number < GDT_TLS_FIRST_INDEX ||
        ud.entry_number >= GDT_TLS_FIRST_INDEX + GDT_TLS_SLOTS)
        return -EINVAL;
    slot = (int)ud.entry_number - GDT_TLS_FIRST_INDEX;
    if (!current->tls[slot].valid)
        return -EINVAL;

    ud.base_addr = current->tls[slot].base;
    ud.limit = current->tls[slot].limit;
    ud.seg_32bit = (current->tls[slot].gran & 0x40u) ? 1u : 0u;
    ud.contents = 0;
    ud.read_exec_only = 0;
    ud.limit_in_pages = (current->tls[slot].gran & 0x80u) ? 1u : 0u;
    ud.seg_not_present = 0;
    ud.useable = 1;

    if (copy_to_user(user_desc, &ud, sizeof(ud)) < 0)
        return -EFAULT;
    return 0;
}
