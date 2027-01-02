/* ============================================================================
 * Restartable sequences (rseq) i386 ABI: registration, cpu_id maintenance,
 * rseq_cs critical-section abort on preemption/signal delivery.
 * ============================================================================ */
#include "kernel/rseq.h"
#include "kernel/sched.h"
#include "kernel/signal.h"
#include "uaccess.h"
#include "errno.h"
#include "lib/string.h"

#define RSEQ_FLAG_UNREGISTER 1
#define RSEQ_STRUCT_SIZE     32

struct rseq_user {
    uint32_t cpu_id_start;
    uint32_t cpu_id;
    uint64_t rseq_cs;
    uint32_t flags;
    uint32_t pad[3];
};

struct rseq_cs_user {
    uint32_t version;
    uint32_t flags;
    uint64_t start_ip;
    uint64_t post_commit_offset;
    uint64_t abort_ip;
};

static int rseq_write_ids(uintptr_t ptr)
{
    uint32_t v[2] = { 0, 0 };
    return copy_to_user((void *)ptr, v, sizeof(v));
}
static int rseq_write_unreg(uintptr_t ptr)
{
    uint32_t v[2] = { 0, 0xffffffffu };
    return copy_to_user((void *)ptr, v, sizeof(v));
}

int rseq_syscall(void *rseq, uint32_t len, int flags, uint32_t sig)
{
    if ((flags & RSEQ_FLAG_UNREGISTER) && rseq == NULL && len == 0) {
        /* canonical unregister with stored pointer omitted */
        if (current->rseq_ptr) {
            uintptr_t p = current->rseq_ptr;
            current->rseq_ptr = 0;
            current->rseq_len = 0;
            current->rseq_sig = 0;
            current->rseq_preempted = 0;
            current->rseq_abort_ip = 0;
            (void)rseq_write_unreg(p);
        }
        return 0;
    }
    if (!rseq) {
        if (len != 0 || flags != 0 || sig != 0) return -EINVAL;
        if (current->rseq_ptr) {
            uintptr_t p = current->rseq_ptr;
            current->rseq_ptr = 0;
            current->rseq_len = 0;
            current->rseq_sig = 0;
            current->rseq_preempted = 0;
            current->rseq_abort_ip = 0;
            (void)rseq_write_unreg(p);
        }
        return 0;
    }
    if (flags & RSEQ_FLAG_UNREGISTER) {
        if (!current->rseq_ptr || current->rseq_ptr != (uintptr_t)rseq ||
            current->rseq_len != len || current->rseq_sig != sig)
            return -EINVAL;
        current->rseq_ptr = 0;
        current->rseq_len = 0;
        current->rseq_sig = 0;
        current->rseq_preempted = 0;
        current->rseq_abort_ip = 0;
        (void)rseq_write_unreg((uintptr_t)rseq);
        return 0;
    }
    if (flags != 0) return -EINVAL;
    if (current->rseq_ptr) return -EBUSY;
    if (len < RSEQ_STRUCT_SIZE || len > 4096 || ((uintptr_t)rseq & 31u))
        return -EINVAL;
    if (!valid_user_pointer(rseq, len)) return -EFAULT;
    struct rseq_user z;
    memset(&z, 0, sizeof(z));
    if (copy_to_user(rseq, &z, sizeof(z)) < 0) return -EFAULT;
    current->rseq_ptr = (uintptr_t)rseq;
    current->rseq_len = len;
    current->rseq_sig = sig;
    current->rseq_preempted = 0;
    current->rseq_abort_ip = 0;
    return 0;
}

void rseq_on_preempt(struct task_struct *task)
{
    if (!task || task->pid == 0 || !task->rseq_ptr) return;
    task->rseq_preempted = 1;
}

void rseq_notify_resume(registers_t *regs)
{
    task_struct_t *t = current;
    if (!t || t->pid == 0 || !t->rseq_ptr || !regs) return;
    uintptr_t ptr = t->rseq_ptr;
    struct rseq_user rs;
    if (copy_from_user(&rs, (void *)ptr, sizeof(rs)) < 0) {
        t->rseq_preempted = 0;
        return;
    }
    uint32_t cs_lo = (uint32_t)rs.rseq_cs;
    int need = t->rseq_preempted || signal_pending_deliverable(t);
    t->rseq_preempted = 0;
    /* Maintain cpu IDs on every return to user space. */
    rs.cpu_id_start = 0;
    rs.cpu_id = 0;
    if (copy_to_user((void *)ptr, &rs, 8) < 0) return;
    if (!need || cs_lo == 0) return;
    if ((cs_lo & 3u) || cs_lo >= 0xF0000000u) {
        signal_raise_pending(t, SIGSEGV);
        return;
    }
    struct rseq_cs_user cs;
    if (copy_from_user(&cs, (void *)(uintptr_t)cs_lo, sizeof(cs)) < 0) {
        signal_raise_pending(t, SIGSEGV);
        return;
    }
    if (cs.version != 0 || cs.flags != 0 || cs.abort_ip >= 0xC0000000ULL ||
        cs.start_ip >= 0xC0000000ULL || cs.post_commit_offset > 0xffffffffULL) {
        signal_raise_pending(t, SIGSEGV);
        return;
    }
    uint64_t ip = regs->eip;
    uint64_t start = cs.start_ip & 0xffffffffULL;
    int in_cs = (ip >= start && ip - start < cs.post_commit_offset);
    /* Clear rseq_cs (the abort handler or next critical section installs a
     * fresh descriptor). */
    uint64_t zero = 0;
    (void)copy_to_user((void *)(ptr + 8), &zero, sizeof(zero));
    if (in_cs) {
        t->rseq_abort_ip = cs.abort_ip & 0xffffffffULL;
        regs->eip = (uint32_t)(cs.abort_ip & 0xffffffffULL);
    }
}
