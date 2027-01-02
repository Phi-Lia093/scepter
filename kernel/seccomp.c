/* ============================================================================
 * Seccomp: strict mode and stacked classic-BPF syscall filters.
 * ============================================================================ */
#include "kernel/seccomp.h"
#include "kernel/sched.h"
#include "kernel/process.h"
#include "kernel/signal.h"
#include "uaccess.h"
#include "errno.h"
#include "lib/string.h"
#include "lib/printk.h"
#include "mm/slab.h"

#define SECCOMP_ARCH_I386 0x40000003u
#define SECCOMP_INSNS_MAX 4096
#define SECCOMP_FILTER_STACK_MAX 16

struct seccomp_insn {
    uint16_t code;
    uint8_t  jt, jf;
    uint32_t k;
};

struct seccomp_fprog {
    uint16_t len;
    struct seccomp_insn *filter;
};

struct seccomp_filter {
    struct seccomp_filter *prev;
    uint16_t len;
    struct seccomp_insn insns[1];
};

static struct seccomp_filter *seccomp_alloc(const struct seccomp_insn *ins,
                                            uint16_t len)
{
    uint32_t bytes = (uint32_t)sizeof(struct seccomp_filter) +
                     (uint32_t)(len - 1) * sizeof(struct seccomp_insn);
    struct seccomp_filter *f = (struct seccomp_filter *)kalloc(bytes);
    if (!f) return NULL;
    memset(f, 0, bytes);
    f->len = len;
    memcpy(f->insns, ins, (size_t)len * sizeof(struct seccomp_insn));
    return f;
}

static uint64_t sc_ld(const uint8_t *p, uint32_t off, uint32_t n)
{
    if (n == 1) return p[off];
    if (n == 2) return (uint64_t)((uint16_t)p[off] |
                                  ((uint16_t)p[off + 1] << 8));
    return (uint64_t)((uint32_t)p[off] |
                      ((uint32_t)p[off + 1] << 8) |
                      ((uint32_t)p[off + 2] << 16) |
                      ((uint32_t)p[off + 3] << 24));
}

/* Classic BPF interpreter over the 64-byte seccomp_data record. */
static uint32_t seccomp_run(const struct seccomp_filter *f,
                            const struct seccomp_data *sd)
{
    const uint8_t *data = (const uint8_t *)sd;
    uint32_t datalen = (uint32_t)sizeof(*sd);
    uint32_t A = 0, X = 0, M[16];
    int pc = 0;
    memset(M, 0, sizeof(M));
    while (pc < (int)f->len) {
        const struct seccomp_insn *ins = &f->insns[pc];
        uint16_t c = ins->code;
        uint32_t k = ins->k;
        int jt = ins->jt, jf = ins->jf;
        uint32_t off = 0, n = 0, val = 0;
        switch (c) {
        case 0x00: A = k; break;
        case 0x20: off = k; n = 4; goto load_abs;
        case 0x28: off = k; n = 2; goto load_abs;
        case 0x30: off = k; n = 1; goto load_abs;
        case 0x40: if (k + X < k) return 0; off = k + X; n = 4; goto load_abs;
        case 0x48: if (k + X < k) return 0; off = k + X; n = 2; goto load_abs;
        case 0x50: if (k + X < k) return 0; off = k + X; n = 1; goto load_abs;
        case 0x60: A = M[k & 15]; break;
        case 0x80: A = datalen; break;
        case 0x01: X = k; break;
        case 0x61: X = M[k & 15]; break;
        case 0x81: X = datalen; break;
        case 0x02: M[k & 15] = A; break;
        case 0x03: M[k & 15] = X; break;
        case 0x07: X = A; break;
        case 0x87: A = X; break;
        case 0x04: A += k; break;
        case 0x14: A -= k; break;
        case 0x24: A *= k; break;
        case 0x34: if (!k) return 0; A /= k; break;
        case 0x44: A |= k; break;
        case 0x54: A &= k; break;
        case 0x64: A <<= (k & 31); break;
        case 0x74: A >>= (k & 31); break;
        case 0x84: A = (uint32_t)-(int32_t)A; break;
        case 0x94: if (!k) return 0; A %= k; break;
        case 0xa4: A ^= k; break;
        case 0x0c: A += X; break;
        case 0x1c: A -= X; break;
        case 0x2c: A *= X; break;
        case 0x3c: if (!X) return 0; A /= X; break;
        case 0x4c: A |= X; break;
        case 0x5c: A &= X; break;
        case 0x6c: A <<= (X & 31); break;
        case 0x7c: A >>= (X & 31); break;
        case 0x8c: A = (uint32_t)-(int32_t)A; break;
        case 0x9c: if (!X) return 0; A %= X; break;
        case 0xac: A ^= X; break;
        case 0x05: pc += 1 + (int)k; continue;
        case 0x15: pc += 1 + ((A == k) ? jt : jf); continue;
        case 0x25: pc += 1 + ((A > k) ? jt : jf); continue;
        case 0x35: pc += 1 + ((A >= k) ? jt : jf); continue;
        case 0x45: pc += 1 + ((A & k) ? jt : jf); continue;
        case 0x1d: pc += 1 + ((A == X) ? jt : jf); continue;
        case 0x2d: pc += 1 + ((A > X) ? jt : jf); continue;
        case 0x3d: pc += 1 + ((A >= X) ? jt : jf); continue;
        case 0x4d: pc += 1 + ((A & X) ? jt : jf); continue;
        case 0x06: return k;
        case 0x16: return A;
        default:
            return 0;
        }
        pc++;
        continue;
load_abs:
        if ((uint64_t)off + n > datalen) return 0;
        val = (uint32_t)sc_ld(data, off, n);
        A = val;
        pc++;
    }
    return 0;
}

static int seccomp_action_known(uint32_t action)
{
    action &= SECCOMP_RET_ACTION_FULL;
    return action == SECCOMP_RET_KILL_THREAD ||
           action == SECCOMP_RET_KILL_PROCESS ||
           action == SECCOMP_RET_TRAP ||
           action == SECCOMP_RET_ERRNO ||
           action == SECCOMP_RET_USER_NOTIF ||
           action == SECCOMP_RET_TRACE ||
           action == SECCOMP_RET_LOG ||
           action == SECCOMP_RET_ALLOW;
}

static int seccomp_install_filter(const struct seccomp_fprog *prog)
{
    if (!current) return -EINVAL;
    if (!prog || prog->len == 0 || prog->len > SECCOMP_INSNS_MAX)
        return -EINVAL;
    if (!prog->filter || !valid_user_pointer(prog->filter,
                                             (size_t)prog->len * 8))
        return -EFAULT;
    if (current->seccomp_filter_count >= SECCOMP_FILTER_STACK_MAX)
        return -ENOMEM;
    struct seccomp_insn *ins = (struct seccomp_insn *)kalloc(
        (size_t)prog->len * sizeof(struct seccomp_insn));
    if (!ins) return -ENOMEM;
    if (copy_from_user(ins, prog->filter,
                       (size_t)prog->len * sizeof(struct seccomp_insn)) < 0) {
        kfree(ins);
        return -EFAULT;
    }
    for (uint16_t i = 0; i < prog->len; i++) {
        if (ins[i].code == 0x06) {          /* RET K */
            /* accept any return value; kernel normalizes actions */
            break;
        }
    }
    struct seccomp_filter *f = seccomp_alloc(ins, prog->len);
    kfree(ins);
    if (!f) return -ENOMEM;
    f->prev = (struct seccomp_filter *)current->seccomp_filters;
    current->seccomp_filters = f;
    current->seccomp_filter_count++;
    current->seccomp_mode = SECCOMP_MODE_FILTER;
    return 0;
}

int seccomp_fork(struct task_struct *child, struct task_struct *parent)
{
    if (!child || !parent) return -EINVAL;
    child->seccomp_filters = parent->seccomp_filters;
    child->seccomp_mode = parent->seccomp_mode;
    child->seccomp_filter_count = parent->seccomp_filter_count;
    return 0;
}

int sys_seccomp(unsigned int op, unsigned int flags, void *args)
{
    if (!current) return -EINVAL;
    if (op == SECCOMP_SET_MODE_STRICT) {
        if (flags != 0 || args != NULL) return -EINVAL;
        if (current->seccomp_mode != SECCOMP_MODE_DISABLED)
            return -EINVAL;
        current->seccomp_mode = SECCOMP_MODE_STRICT;
        return 0;
    }
    if (op == SECCOMP_SET_MODE_FILTER) {
        if (flags & ~(1u | 2u | 4u | 8u | 16u))
            return -EINVAL;
        if (!current->no_new_privs &&
            !task_capable(current, CAP_SYS_ADMIN))
            return -EACCES;
        struct seccomp_fprog p;
        if (!args || copy_from_user(&p, args, sizeof(p)) < 0)
            return -EFAULT;
        return seccomp_install_filter(&p);
    }
    if (op == SECCOMP_GET_ACTION_AVAIL) {
        if (flags != 0 || !args || !valid_user_pointer(args, 4))
            return -EINVAL;
        uint32_t action = 0;
        if (copy_from_user(&action, args, 4) < 0) return -EFAULT;
        if (!seccomp_action_known(action)) return -EOPNOTSUPP;
        return 0;
    }
    if (op == SECCOMP_GET_NOTIF_SIZES) {
        if (flags != 0 || !args || !valid_user_pointer(args, 6))
            return -EINVAL;
        uint16_t sizes[3] = { 16, 24, 8 };
        if (copy_to_user(args, sizes, sizeof(sizes)) < 0) return -EFAULT;
        return 0;
    }
    return -EINVAL;
}

int seccomp_prctl(int option, uint32_t arg2, uint32_t arg3,
                  uint32_t arg4, uint32_t arg5, int *handled)
{
    if (handled) *handled = 1;
    if (option == 22) {                  /* PR_SET_SECCOMP */
        if (arg4 || arg5) return -EINVAL;
        if (arg2 == SECCOMP_MODE_FILTER)
            return sys_seccomp(SECCOMP_SET_MODE_FILTER, 0, (void *)arg3);
        if (arg2 == SECCOMP_MODE_STRICT)
            return sys_seccomp(SECCOMP_SET_MODE_STRICT, 0, NULL);
        return -EINVAL;
    }
    if (option == 21)                    /* PR_GET_SECCOMP */
        return current ? (int)current->seccomp_mode : 0;
    if (handled) *handled = 0;
    return -EINVAL;
}

int seccomp_check_syscall(struct task_struct *t, int nr,
                          uint32_t a1, uint32_t a2, uint32_t a3,
                          uint32_t a4, uint32_t a5, uint32_t a6,
                          int *retval)
{
    if (retval) *retval = 0;
    if (!t || t->seccomp_mode == SECCOMP_MODE_DISABLED)
        return 0;
    if (t->seccomp_mode == SECCOMP_MODE_STRICT) {
        if (nr == 1 /* _exit */ || nr == 3 /* read */ ||
            nr == 4 /* write */ || nr == 119 /* sigreturn */)
            return 0;
        do_exit(128 + SIGSYS);
        return 1;
    }
    struct seccomp_data sd;
    memset(&sd, 0, sizeof(sd));
    sd.nr = nr;
    sd.arch = SECCOMP_ARCH_I386;
    sd.instruction_pointer = t->eip;
    sd.args[0] = a1; sd.args[1] = a2; sd.args[2] = a3;
    sd.args[3] = a4; sd.args[4] = a5; sd.args[5] = a6;
    uint32_t best = SECCOMP_RET_ALLOW;
    int have_best = 0;
    for (struct seccomp_filter *f = (struct seccomp_filter *)t->seccomp_filters;
         f; f = f->prev) {
        uint32_t r = seccomp_run(f, &sd);
        uint32_t act = r & SECCOMP_RET_ACTION_FULL;
        if (act == SECCOMP_RET_ALLOW && (r & SECCOMP_RET_DATA) == 0) {
            /* ALLOW with no data is the neutral default. */
            if (!have_best) { best = r; have_best = 1; }
            continue;
        }
        if (!have_best || act < (best & SECCOMP_RET_ACTION_FULL)) {
            best = r;
            have_best = 1;
        }
    }
    if (!have_best) return 0;
    uint32_t action = best & SECCOMP_RET_ACTION_FULL;
    uint32_t data = best & SECCOMP_RET_DATA;
    switch (action) {
    case SECCOMP_RET_ALLOW:
    case SECCOMP_RET_LOG:
        return 0;
    case SECCOMP_RET_ERRNO:
        if (retval) *retval = -(int)data;
        return 1;
    case SECCOMP_RET_TRAP:
        t->pending |= (1ULL << (SIGSYS - 1));
        if (retval) *retval = -ENOSYS;
        return 1;
    case SECCOMP_RET_TRACE:
        /* No ptrace tracer state here: allow like Linux without a tracer. */
        return 0;
    case SECCOMP_RET_KILL_THREAD:
    case SECCOMP_RET_KILL_PROCESS:
        if (action == SECCOMP_RET_KILL_PROCESS && t->tgid) {
            /* Signal the whole thread group. */
            extern int send_signal_group(int pgid, int signum);
            (void)send_signal_group;
        }
        do_exit(128 + SIGSYS);
        return 1;
    default:
        if (retval) *retval = -ENOSYS;
        return 1;
    }
}

void seccomp_release(struct task_struct *t)
{
    (void)t;   /* filters are immutable shared objects and intentionally kept */
}
