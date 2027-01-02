/* ============================================================================
 * Scepter futex(2): address-keyed wait queues, requeue, bitsets, timeouts,
 * priority-inheriting PI futexes, futex_waitv and robust-list cleanup.
 *
 * The single-CPU kernel keeps a global waiter list but every operation matches
 * the exact user address (and bitset), so wakeups and requeues are exact and
 * do not disturb unrelated waiters.
 * ============================================================================ */
#include "kernel/sched.h"
#include "kernel/pidns.h"
#include "linux/time.h"
#include "kernel/process.h"
#include "uaccess.h"
#include "errno.h"
#include "lib/string.h"
#include "lib/printk.h"
#include "timer.h"

#define FUTEX_WAIT        0
#define FUTEX_WAKE        1
#define FUTEX_FD          2
#define FUTEX_REQUEUE     3
#define FUTEX_CMP_REQUEUE 4
#define FUTEX_WAKE_OP     5
#define FUTEX_LOCK_PI     6
#define FUTEX_UNLOCK_PI   7
#define FUTEX_TRYLOCK_PI  8
#define FUTEX_WAIT_BITSET 9
#define FUTEX_WAKE_BITSET 10
#define FUTEX_WAIT_REQUEUE_PI 11
#define FUTEX_CMP_REQUEUE_PI  12
#define FUTEX_PRIVATE_FLAG 128
#define FUTEX_CLOCK_REALTIME 256
#define FUTEX_TID_MASK    0x3fffffffu
#define FUTEX_WAITERS     0x80000000u
#define FUTEX_OWNER_DIED  0x40000000u

#define FW_WAIT 0
#define FW_PI   1
#define FW_WRPI 2

typedef struct futex_waiter {
    list_head_t node;
    task_struct_t *task;
    uint32_t *uaddr;
    uint32_t bitset;
    int kind;
    int queued;
    int woken;
    int wake_result;
    int pi_acquired;
    int has_timeout;
    int realtime;
    uint64_t deadline_ns;
} futex_waiter_t;

static LIST_HEAD(futex_waiters);
static int futex_ready;

typedef struct {
    int used;
    uint32_t *uaddr;
    task_struct_t *owner;
} pi_state_t;
static pi_state_t pi_states[64];

static void futex_init_once(void)
{
    if (!futex_ready) {
        INIT_LIST_HEAD(&futex_waiters);
        memset(pi_states, 0, sizeof(pi_states));
        futex_ready = 1;
    }
}

static uint64_t futex_now(int realtime)
{
    uint64_t ns = 0;
    if (realtime) {
        if (clock_get_ns(0, &ns) < 0) return clock_monotonic_ns();
        return ns;
    }
    return clock_monotonic_ns();
}

static int futex_read_word(uint32_t *uaddr, uint32_t *out)
{
    if (!uaddr || ((uintptr_t)uaddr & 3u) || !valid_user_pointer(uaddr, 4))
        return -EFAULT;
    if (copy_from_user(out, uaddr, 4) < 0) return -EFAULT;
    return 0;
}

static int futex_write_word(uint32_t *uaddr, uint32_t val)
{
    if (!uaddr || ((uintptr_t)uaddr & 3u) || !valid_user_pointer(uaddr, 4))
        return -EFAULT;
    if (copy_to_user(uaddr, &val, 4) < 0) return -EFAULT;
    return 0;
}

static uint32_t futex_visible_tid(task_struct_t *t)
{
    if (!t) return 0;
    uint32_t tid = pidns_nr_in(t, pidns_own_ns(t));
    return tid ? tid : t->pid;
}

static void fw_enqueue(futex_waiter_t *fw)
{
    if (fw->queued) return;
    list_add_tail(&fw->node, &futex_waiters);
    fw->queued = 1;
}

static void fw_remove(futex_waiter_t *fw)
{
    if (!fw->queued) return;
    list_del(&fw->node);
    fw->queued = 0;
}

static void fw_wake(futex_waiter_t *fw, int result)
{
    fw_remove(fw);
    fw->woken = 1;
    fw->wake_result = result;
    if (fw->task && fw->task != current && fw->task->state == TASK_BLOCKED)
        fw->task->state = TASK_READY;
}

/* Wake up to nr waiters matching uaddr and bitset. */
static int futex_wake_addr(uint32_t *uaddr, uint32_t nr, uint32_t bitset,
                           int include_wrpi)
{
    int n = 0;
    list_head_t *pos, *tmp;
    list_for_each_safe(pos, tmp, &futex_waiters) {
        futex_waiter_t *fw = list_entry(pos, futex_waiter_t, node);
        if (fw->uaddr != uaddr || fw->kind == FW_PI) continue;
        if (fw->kind == FW_WRPI && !include_wrpi) continue;
        if (!(fw->bitset & bitset)) continue;
        if ((uint32_t)n >= nr) break;
        if (fw->kind == FW_WRPI) fw_wake(fw, -EAGAIN);
        else fw_wake(fw, 0);
        n++;
    }
    return n;
}

static int fw_wait(futex_waiter_t *fw)
{
    fw_enqueue(fw);
    current->futex_wait_addr = (uintptr_t)fw->uaddr;
    for (;;) {
        if (fw->woken) break;
        if (signal_pending_deliverable(current)) {
            fw_remove(fw);
            current->futex_wait_addr = 0;
            return -EINTR;
        }
        if (fw->has_timeout) {
            uint64_t now = futex_now(fw->realtime);
            if (now >= fw->deadline_ns) {
                fw_remove(fw);
                current->futex_wait_addr = 0;
                return -ETIMEDOUT;
            }
        }
        current->state = TASK_BLOCKED;
        schedule();
        if (!fw->woken) {
            /* Woke for another reason (signal/timer); loop re-checks. */
            continue;
        }
    }
    current->futex_wait_addr = 0;
    if (signal_pending_deliverable(current)) return -EINTR;
    if (fw->has_timeout && futex_now(fw->realtime) >= fw->deadline_ns)
        return -ETIMEDOUT;
    return fw->wake_result;
}

/* Parse a 32-bit (time64=0) or 64-bit timespec into an internal absolute
 * deadline in the selected clock. */
static int futex_parse_timeout(void *ut, int absolute, int realtime,
                               int time64, int *has, uint64_t *deadline)
{
    *has = 0;
    if (!ut) return 0;
    int64_t sec, nsec;
    if (time64) {
        struct linux_timespec64 ts;
        if (!valid_user_pointer(ut, sizeof(ts))) return -EFAULT;
        if (copy_from_user(&ts, ut, sizeof(ts)) < 0) return -EFAULT;
        sec = ts.tv_sec; nsec = ts.tv_nsec;
    } else {
        struct { int32_t sec, nsec; } ts;
        if (!valid_user_pointer(ut, sizeof(ts))) return -EFAULT;
        if (copy_from_user(&ts, ut, sizeof(ts)) < 0) return -EFAULT;
        sec = ts.sec; nsec = ts.nsec;
    }
    if (sec < 0 || nsec < 0 || nsec >= 1000000000LL) return -EINVAL;
    uint64_t rel = (uint64_t)sec * 1000000000ULL + (uint64_t)nsec;
    if (absolute) {
        *deadline = rel;
    } else {
        uint64_t now = futex_now(realtime);
        if (rel > UINT64_MAX - now) *deadline = UINT64_MAX;
        else *deadline = now + rel;
    }
    *has = 1;
    return 0;
}

static int futex_wait_common(uint32_t *uaddr, uint32_t val, void *ut,
                             uint32_t bitset, int absolute, int realtime,
                             int time64)
{
    if (!uaddr || ((uintptr_t)uaddr & 3u)) return -EINVAL;
    if (!bitset) return -EINVAL;
    uint32_t cur = 0;
    int r = futex_read_word(uaddr, &cur);
    if (r < 0) return r;
    if (cur != val) return -EAGAIN;
    futex_waiter_t fw;
    memset(&fw, 0, sizeof(fw));
    fw.task = current; fw.uaddr = uaddr; fw.bitset = bitset; fw.kind = FW_WAIT;
    r = futex_parse_timeout(ut, absolute, realtime, time64,
                            &fw.has_timeout, &fw.deadline_ns);
    if (r < 0) return r;
    return fw_wait(&fw);
}

/* ---- PI futex state ------------------------------------------------------ */

static pi_state_t *pi_find(uint32_t *uaddr, int create)
{
    futex_init_once();
    for (int i = 0; i < 64; i++)
        if (pi_states[i].used && pi_states[i].uaddr == uaddr)
            return &pi_states[i];
    if (!create) return NULL;
    for (int i = 0; i < 64; i++) {
        if (!pi_states[i].used) {
            pi_states[i].used = 1;
            pi_states[i].uaddr = uaddr;
            pi_states[i].owner = NULL;
            return &pi_states[i];
        }
    }
    return NULL;
}

typedef struct { int policy, rtprio, nice; } fattr_t;
static void fw_attr(task_struct_t *t, fattr_t *a)
{
    a->policy = sched_effective_policy(t);
    a->rtprio = sched_effective_rtprio(t);
    a->nice = sched_effective_nice(t);
}
static int fattr_stronger(const fattr_t *a, const fattr_t *b)
{
    int art = (a->policy == 1 || a->policy == 2);
    int brt = (b->policy == 1 || b->policy == 2);
    if (art != brt) return art;
    if (art) return a->rtprio > b->rtprio;
    return a->nice < b->nice;
}
static int fattr_equal(const fattr_t *a, const fattr_t *b)
{
    return a->policy == b->policy && a->rtprio == b->rtprio &&
           a->nice == b->nice;
}

/* Forward declaration: task list iteration macro uses task_list_head(). */
extern list_head_t *task_list_head(void);

static void pi_recompute(void)
{
    futex_init_once();
    list_head_t *pos;
    unsigned long tl_flags = tasklist_lock_irqsave();
    list_for_each(pos, task_list_head()) {
        task_struct_t *t = list_entry(pos, task_struct_t, task_list);
        if (t->pi_policy >= 0) sched_pi_clear_boost(t);
    }
    tasklist_unlock_irqrestore(tl_flags);
    for (int iter = 0; iter < 16; iter++) {
        int changed = 0;
        for (int s = 0; s < 64; s++) {
            pi_state_t *st = &pi_states[s];
            if (!st->used || !st->owner) continue;
            task_struct_t *owner = st->owner;
            fattr_t best;
            int have = 0;
            list_head_t *wp;
            list_for_each(wp, &futex_waiters) {
                futex_waiter_t *fw = list_entry(wp, futex_waiter_t, node);
                if (fw->kind != FW_PI || fw->uaddr != st->uaddr || !fw->task)
                    continue;
                fattr_t a; fw_attr(fw->task, &a);
                if (!have || fattr_stronger(&a, &best)) { best = a; have = 1; }
            }
            if (!have) continue;
            fattr_t cur; fw_attr(owner, &cur);
            if (fattr_stronger(&best, &cur)) {
                sched_pi_set_boost(owner, best.policy, best.rtprio, best.nice);
                fattr_t now; fw_attr(owner, &now);
                if (!fattr_equal(&cur, &now)) changed = 1;
            }
        }
        if (!changed) break;
    }
}

static int pi_deadlock_check(task_struct_t *owner, task_struct_t *self)
{
    task_struct_t *cur = owner;
    for (int depth = 0; depth < 32 && cur; depth++) {
        if (cur == self) return 1;
        if (!cur->pi_wait_addr) return 0;
        pi_state_t *st = pi_find((uint32_t *)cur->pi_wait_addr, 0);
        if (!st || !st->owner || st->owner == cur) return 0;
        cur = st->owner;
    }
    return 0;
}

static int futex_lock_pi(uint32_t *uaddr, int trylock, void *ut,
                         int realtime, int time64)
{
    futex_init_once();
    futex_waiter_t fw;
    memset(&fw, 0, sizeof(fw));
    if (!uaddr || ((uintptr_t)uaddr & 3u)) return -EINVAL;
    int r = futex_parse_timeout(ut, 1, realtime, time64,
                                &fw.has_timeout, &fw.deadline_ns);
    if (r < 0) return r;
    fw.task = current; fw.uaddr = uaddr; fw.kind = FW_PI;
    uint32_t own = futex_visible_tid(current);

    for (;;) {
        uint32_t word = 0;
        r = futex_read_word(uaddr, &word);
        if (r < 0) return r;
        uint32_t owner_tid = word & FUTEX_TID_MASK;
        if (owner_tid == 0) {
            /* Acquire; preserve OWNER_DIED for the new owner, clear WAITERS. */
            uint32_t nw = own | (word & FUTEX_OWNER_DIED);
            r = futex_write_word(uaddr, nw);
            if (r < 0) return r;
            pi_state_t *st = pi_find(uaddr, 1);
            if (st) st->owner = current;
            pi_recompute();
            return 0;
        }
        if (owner_tid == own) return -EDEADLK;
        if (trylock) return -EBUSY;
        task_struct_t *owner = pidns_find_tid(current->pid_ns,
                                               (int)owner_tid);
        if (!owner) return -ESRCH;
        if (pi_deadlock_check(owner, current)) return -EDEADLK;
        pi_state_t *st = pi_find(uaddr, 1);
        if (!st) return -ENOMEM;
        st->owner = owner;
        uint32_t nw = word | FUTEX_WAITERS;
        (void)futex_write_word(uaddr, nw);
        fw.woken = 0; fw.wake_result = 0; fw.pi_acquired = 0;
        fw_enqueue(&fw);
        current->pi_wait_addr = (uintptr_t)uaddr;
        pi_recompute();
        r = fw_wait(&fw);
        current->pi_wait_addr = 0;
        fw_remove(&fw);
        pi_recompute();
        if (fw.pi_acquired) return 0;
        if (r == -EINTR || r == -ETIMEDOUT) return r;
        if (trylock) return -EBUSY;
        /* Woken without handoff: retry acquisition. */
    }
}

static int futex_unlock_pi(uint32_t *uaddr)
{
    futex_init_once();
    if (!uaddr || ((uintptr_t)uaddr & 3u)) return -EINVAL;
    uint32_t word = 0;
    int r = futex_read_word(uaddr, &word);
    if (r < 0) return r;
    uint32_t own = futex_visible_tid(current);
    if ((word & FUTEX_TID_MASK) != own) return -EPERM;

    pi_state_t *st = pi_find(uaddr, 0);
    /* Pick the highest-priority PI waiter. */
    futex_waiter_t *best = NULL;
    fattr_t besta;
    list_head_t *pos;
    list_for_each(pos, &futex_waiters) {
        futex_waiter_t *fw = list_entry(pos, futex_waiter_t, node);
        if (fw->kind != FW_PI || fw->uaddr != uaddr) continue;
        fattr_t a; fw_attr(fw->task, &a);
        if (!best || fattr_stronger(&a, &besta)) { best = fw; besta = a; }
    }
    if (best) {
        uint32_t tid = futex_visible_tid(best->task);
        int more = 0;
        list_for_each(pos, &futex_waiters) {
            futex_waiter_t *fw = list_entry(pos, futex_waiter_t, node);
            if (fw != best && fw->kind == FW_PI && fw->uaddr == uaddr)
                more = 1;
        }
        uint32_t nw = tid | (more ? FUTEX_WAITERS : 0);
        (void)futex_write_word(uaddr, nw);
        if (st) st->owner = best->task;
        best->pi_acquired = 1;
        fw_wake(best, 0);
    } else {
        if (st) st->owner = NULL;
        (void)futex_write_word(uaddr, 0);
    }
    pi_recompute();
    return 0;
}

/* Move ordinary waiters from `from` to `to` without waking; wake nr_wake. */
static int futex_requeue(uint32_t *from, uint32_t *to, uint32_t nr_wake,
                         uint32_t nr_requeue, int pi_from)
{
    int woken = 0, moved = 0;
    list_head_t *pos, *tmp;
    list_for_each_safe(pos, tmp, &futex_waiters) {
        futex_waiter_t *fw = list_entry(pos, futex_waiter_t, node);
        if (fw->uaddr != from) continue;
        if (pi_from) {
            if (fw->kind != FW_WRPI) continue;
        } else {
            if (fw->kind != FW_WAIT) continue;
        }
        if ((uint32_t)woken < nr_wake) {
            if (pi_from) {
                /* Try to acquire the target PI lock for this waiter. */
                uint32_t word = 0;
                if (futex_read_word(to, &word) == 0 &&
                    (word & FUTEX_TID_MASK) == 0) {
                    uint32_t tid = futex_visible_tid(fw->task);
                    (void)futex_write_word(to, tid | (word & FUTEX_OWNER_DIED));
                    pi_state_t *st = pi_find(to, 1);
                    if (st) st->owner = fw->task;
                    fw->pi_acquired = 1;
                    fw->uaddr = to;
                    fw->kind = FW_PI;
                    fw_wake(fw, 0);
                    woken++;
                    continue;
                }
                fw->uaddr = to;
                fw->kind = FW_PI;
                fw->task->pi_wait_addr = (uintptr_t)to;
                pi_state_t *st = pi_find(to, 1);
                if (st && !st->owner) {
                    uint32_t ow = 0;
                    if (futex_read_word(to, &ow) == 0 &&
                        (ow & FUTEX_TID_MASK) != 0)
                        st->owner = pidns_find_tid(current->pid_ns,
                                                   (int)(ow & FUTEX_TID_MASK));
                }
                woken++;
            } else {
                fw_wake(fw, 0);
                woken++;
            }
        } else if ((uint32_t)moved < nr_requeue) {
            fw->uaddr = to;
            if (pi_from) {
                fw->kind = FW_PI;
                fw->task->pi_wait_addr = (uintptr_t)to;
            }
            moved++;
        }
    }
    return woken + moved;
}

static int futex_wake_op(uint32_t *uaddr, uint32_t nr_wake, uint32_t *uaddr2,
                         uint32_t val2, uint32_t val3)
{
    if (!uaddr || !uaddr2) return -EFAULT;
    uint32_t word = 0;
    if (futex_read_word(uaddr2, &word) < 0) return -EFAULT;
    int op = (val3 >> 28) & 0xf;
    int cmp = (val3 >> 24) & 0xf;
    uint32_t oparg = (val3 >> 12) & 0xfff;
    uint32_t cmparg = val3 & 0xfff;
    int cond = 0;
    switch (cmp) {
    case 0: cond = (word == cmparg); break;
    case 1: cond = (word != cmparg); break;
    case 2: cond = ((int32_t)word < (int32_t)cmparg); break;
    case 3: cond = ((int32_t)word <= (int32_t)cmparg); break;
    case 4: cond = ((int32_t)word > (int32_t)cmparg); break;
    case 5: cond = ((int32_t)word >= (int32_t)cmparg); break;
    }
    if (op & 8) { op &= 7; oparg = 1u << (oparg & 31); }
    if (cond) {
        switch (op) {
        case 0: word = oparg; break;
        case 1: word += oparg; break;
        case 2: word |= oparg; break;
        case 3: word &= ~oparg; break;
        case 4: word ^= oparg; break;
        default: break;
        }
        (void)futex_write_word(uaddr2, word);
    }
    int n1 = futex_wake_addr(uaddr, nr_wake, 0xffffffffu, 1);
    int n2 = futex_wake_addr(uaddr2, val2, 0xffffffffu, 1);
    return n1 + n2;
}

/* ---- futex_waitv --------------------------------------------------------- */
#define FUTEX_WAITV_MAX 128
#define FUTEX_32 2
struct futex_waitv_x {
    uint64_t val;
    uint64_t uaddr;
    uint32_t flags;
    uint32_t reserved;
};

int sys_futex_waitv(void *user_waiters, uint32_t nr_futexes,
                    uint32_t flags, void *user_timeout, uint32_t clockid)
{
    futex_init_once();
    if (flags != 0 || !user_waiters || nr_futexes == 0 ||
        nr_futexes > FUTEX_WAITV_MAX)
        return -EINVAL;
    if (!valid_user_pointer(user_waiters,
                            (size_t)nr_futexes * sizeof(struct futex_waitv_x)))
        return -EFAULT;
    if (clockid != 0 && clockid != 1) return -EINVAL;

    uint32_t uaddrs[FUTEX_WAITV_MAX];
    uint32_t vals[FUTEX_WAITV_MAX];
    for (uint32_t i = 0; i < nr_futexes; i++) {
        struct futex_waitv_x wv;
        if (copy_from_user(&wv, (char *)user_waiters + i * sizeof(wv),
                           sizeof(wv)) < 0)
            return -EFAULT;
        if (wv.flags & ~(FUTEX_32 | FUTEX_PRIVATE_FLAG) ||
            wv.reserved || wv.uaddr > 0xffffffffULL ||
            !wv.uaddr || (wv.uaddr & 3))
            return -EINVAL;
        if (wv.flags & FUTEX_PRIVATE_FLAG) { /* same key model */ }
        uaddrs[i] = (uint32_t)wv.uaddr;
        vals[i] = (uint32_t)wv.val;
    }
    int has_to = 0;
    uint64_t deadline = 0;
    if (user_timeout) {
        struct linux_timespec64 ts;
        if (!valid_user_pointer(user_timeout, sizeof(ts))) return -EFAULT;
        if (copy_from_user(&ts, user_timeout, sizeof(ts)) < 0) return -EFAULT;
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000LL)
            return -EINVAL;
        deadline = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
        has_to = 1;
    }
    uint32_t cur;
    for (uint32_t i = 0; i < nr_futexes; i++) {
        if (futex_read_word((uint32_t *)(uintptr_t)uaddrs[i], &cur) < 0)
            return -EFAULT;
        if (cur != vals[i]) return -EAGAIN;
    }
    futex_waiter_t fws[FUTEX_WAITV_MAX];
    memset(fws, 0, sizeof(fws));
    for (uint32_t i = 0; i < nr_futexes; i++) {
        fws[i].task = current;
        fws[i].uaddr = (uint32_t *)(uintptr_t)uaddrs[i];
        fws[i].bitset = 0xffffffffu;
        fws[i].kind = FW_WAIT;
        fws[i].has_timeout = has_to;
        fws[i].deadline_ns = deadline;
        fws[i].realtime = (clockid == 0);
        fw_enqueue(&fws[i]);
    }
    int result = 0;
    for (;;) {
        if (signal_pending_deliverable(current)) { result = -EINTR; break; }
        if (has_to && futex_now(clockid == 0) >= deadline) {
            result = -ETIMEDOUT; break;
        }
        int woken_idx = -1;
        for (uint32_t i = 0; i < nr_futexes; i++) {
            if (fws[i].woken) {
                woken_idx = (int)i;
                result = (int)i;
                break;
            }
        }
        if (woken_idx >= 0) break;
        current->state = TASK_BLOCKED;
        schedule();
    }
    for (uint32_t i = 0; i < nr_futexes; i++) fw_remove(&fws[i]);
    if (result >= 0 && has_to && futex_now(clockid == 0) >= deadline &&
        signal_pending_deliverable(current) == 0) {
        /* A real wake at the deadline still counts; otherwise timeout. */
        int woke = 0;
        for (uint32_t i = 0; i < nr_futexes; i++) if (fws[i].woken) woke = 1;
        if (!woke) result = -ETIMEDOUT;
    }
    return result;
}

/* ---- Exported helpers ----------------------------------------------------- */

void futex_timeout_tick(void)
{
    if (!futex_ready) return;
    list_head_t *pos, *tmp;
    list_for_each_safe(pos, tmp, &futex_waiters) {
        futex_waiter_t *fw = list_entry(pos, futex_waiter_t, node);
        int wake = 0;
        if (fw->has_timeout && futex_now(fw->realtime) >= fw->deadline_ns)
            wake = 1;
        if (fw->task && signal_pending_deliverable(fw->task))
            wake = 1;
        if (wake) fw_wake(fw, fw->kind == FW_WRPI ? -EAGAIN : 0);
    }
}

/* CLONE_CHILD_CLEARTID / set_tid_address: wake waiters on the cleared TID
 * futex only (not unrelated futexes). */
void futex_wake_cleartid(uintptr_t uaddr)
{
    if (!futex_ready || !uaddr) return;
    (void)futex_wake_addr((uint32_t *)uaddr, 0x7fffffffu,
                          0xffffffffu, 1);
}

void futex_wake_all(void)
{
    if (!futex_ready) return;
    list_head_t *pos, *tmp;
    list_for_each_safe(pos, tmp, &futex_waiters) {
        futex_waiter_t *fw = list_entry(pos, futex_waiter_t, node);
        fw_wake(fw, fw->kind == FW_WRPI ? -EAGAIN : 0);
    }
}

static int futex_do(uint32_t *uaddr, int op, uint32_t val, void *timeout,
                    uint32_t *uaddr2, uint32_t val3, int time64)
{
    futex_init_once();
    int cmd = op & 0x7f;
    int fl = op & ~0x7f;
    if (fl & ~(FUTEX_PRIVATE_FLAG | FUTEX_CLOCK_REALTIME)) return -EINVAL;
    int rtime = (fl & FUTEX_CLOCK_REALTIME) != 0;
    int r = 0;
    if (rtime && cmd != FUTEX_WAIT_BITSET && cmd != FUTEX_WAIT_REQUEUE_PI &&
        cmd != FUTEX_LOCK_PI)
        return -EINVAL;

    switch (cmd) {
    case FUTEX_WAIT:
        return futex_wait_common(uaddr, val, timeout, 0xffffffffu,
                                 0, 0, time64);
    case FUTEX_WAIT_BITSET:
        if (!val3) return -EINVAL;
        return futex_wait_common(uaddr, val, timeout, val3,
                                 1, rtime, time64);
    case FUTEX_WAKE:
        if (!uaddr) return -EFAULT;
        return futex_wake_addr(uaddr, val, 0xffffffffu, 1);
    case FUTEX_WAKE_BITSET:
        if (!uaddr || !val3) return -EINVAL;
        return futex_wake_addr(uaddr, val, val3, 1);
    case FUTEX_REQUEUE:
    case FUTEX_CMP_REQUEUE: {
        if (!uaddr || !uaddr2 || uaddr == uaddr2) return -EINVAL;
        uint32_t nr_requeue = (uint32_t)(uintptr_t)timeout;
        if (cmd == FUTEX_CMP_REQUEUE) {
            uint32_t cur = 0;
            if (futex_read_word(uaddr, &cur) < 0) return -EFAULT;
            if (cur != val3) return -EAGAIN;
        }
        return futex_requeue(uaddr, uaddr2, val, nr_requeue, 0);
    }
    case FUTEX_WAKE_OP:
        return futex_wake_op(uaddr, val, uaddr2,
                             (uint32_t)(uintptr_t)timeout, val3);
    case FUTEX_LOCK_PI:
        return futex_lock_pi(uaddr, 0, timeout, rtime, time64);
    case FUTEX_TRYLOCK_PI:
        return futex_lock_pi(uaddr, 1, timeout, rtime, time64);
    case FUTEX_UNLOCK_PI:
        return futex_unlock_pi(uaddr);
    case FUTEX_WAIT_REQUEUE_PI: {
        if (!uaddr || !uaddr2 || uaddr == uaddr2) return -EINVAL;
        futex_waiter_t fw;
        memset(&fw, 0, sizeof(fw));
        fw.task = current; fw.uaddr = uaddr; fw.bitset = 0xffffffffu;
        fw.kind = FW_WRPI;
        r = futex_parse_timeout(timeout, 1, rtime, time64,
                                &fw.has_timeout, &fw.deadline_ns);
        if (r < 0) return r;
        uint32_t cur = 0;
        if (futex_read_word(uaddr, &cur) < 0) return -EFAULT;
        if (cur != val) return -EAGAIN;
        r = fw_wait(&fw);
        if (fw.pi_acquired) return 0;
        if (r == -EAGAIN) return -EAGAIN;
        return r;
    }
    case FUTEX_CMP_REQUEUE_PI: {
        if (!uaddr || !uaddr2 || uaddr == uaddr2 || val != 1)
            return -EINVAL;
        uint32_t cur = 0;
        if (futex_read_word(uaddr, &cur) < 0) return -EFAULT;
        if (cur != val3) return -EAGAIN;
        uint32_t nr_requeue = (uint32_t)(uintptr_t)timeout;
        /* Ensure target PI state/owner is known. */
        uint32_t tw = 0;
        if (futex_read_word(uaddr2, &tw) < 0) return -EFAULT;
        pi_state_t *st = pi_find(uaddr2, 1);
        if (st) {
            uint32_t ot = tw & FUTEX_TID_MASK;
            st->owner = ot ? pidns_find_tid(current->pid_ns, (int)ot) : NULL;
        }
        int n = futex_requeue(uaddr, uaddr2, 1, nr_requeue, 1);
        pi_recompute();
        return n;
    }
    default:
        return -ENOSYS;
    }
}

int sys_futex(uint32_t *uaddr, int op, uint32_t val, void *timeout,
              uint32_t *uaddr2, uint32_t val3)
{
    return futex_do(uaddr, op, val, timeout, uaddr2, val3, 0);
}

int sys_futex_time64(uint32_t *uaddr, int op, uint32_t val, void *timeout,
                     uint32_t *uaddr2, uint32_t val3)
{
    return futex_do(uaddr, op, val, timeout, uaddr2, val3, 1);
}

/* ---- Robust list --------------------------------------------------------- */

struct robust_list_head_user {
    uint32_t list;
    int32_t  futex_offset;
    uint32_t list_op_pending;
};

#define ROBUST_LIST_LIMIT 2048

static int robust_wake_one(uint32_t *addr)
{
    return futex_wake_addr(addr, 1, 0xffffffffu, 1);
}

static void robust_fixup(task_struct_t *task, uint32_t entry, int32_t off,
                         int pi, int pending)
{
    if (!entry) return;
    uint32_t tid = futex_visible_tid(task);
    uint32_t addr = entry + (uint32_t)off;
    if ((addr & 3u) || addr >= 0xFFFFF000u) return;
    uint32_t word = 0;
    if (copy_from_user(&word, (void *)addr, 4) < 0) return;
    uint32_t owner = word & FUTEX_TID_MASK;
    if (pending && owner == 0 && !pi) {
        robust_wake_one((uint32_t *)addr);
        return;
    }
    if (owner != tid) return;
    if (pi) {
        /* PI robust death: transfer to highest-priority waiter if any. */
        pi_state_t *st = pi_find((uint32_t *)addr, 0);
        futex_waiter_t *best = NULL;
        fattr_t besta;
        list_head_t *pos;
        list_for_each(pos, &futex_waiters) {
            futex_waiter_t *fw = list_entry(pos, futex_waiter_t, node);
            if (fw->kind != FW_PI || fw->uaddr != (uint32_t *)addr) continue;
            fattr_t a; fw_attr(fw->task, &a);
            if (!best || fattr_stronger(&a, &besta)) { best = fw; besta = a; }
        }
        if (best) {
            uint32_t nt = futex_visible_tid(best->task);
            (void)futex_write_word((uint32_t *)addr,
                                   nt | FUTEX_OWNER_DIED | FUTEX_WAITERS);
            if (st) st->owner = best->task;
            best->pi_acquired = 1;
            fw_wake(best, 0);
        } else {
            (void)futex_write_word((uint32_t *)addr,
                                   (word & FUTEX_WAITERS) | FUTEX_OWNER_DIED);
            if (st) st->owner = NULL;
        }
        pi_recompute();
        return;
    }
    (void)futex_write_word((uint32_t *)addr, word | FUTEX_OWNER_DIED);
    /* Wake one waiter even if the user word lacked FUTEX_WAITERS: raw
     * FUTEX_WAIT users do not always set that advisory bit. */
    robust_wake_one((uint32_t *)addr);
}

void robust_list_walk(task_struct_t *task)
{
    if (!task || !task->robust_list || task->robust_len < 12)
        return;
    uint32_t head = (uint32_t)task->robust_list;
    struct robust_list_head_user h;
    if ((head & 3u) || copy_from_user(&h, (void *)head, sizeof(h)) < 0)
        return;
    uint32_t pending = h.list_op_pending & ~1u;
    int pending_pi = (h.list_op_pending & 1u) != 0;
    uint32_t entry = h.list & ~1u;
    int seen_pending = 0;
    for (int guard = 0; guard < ROBUST_LIST_LIMIT; guard++) {
        if (!entry || entry == head) break;
        int pi = (entry & 1u) != 0;
        uint32_t e = entry & ~1u;
        uint32_t next = 0;
        if (copy_from_user(&next, (void *)e, 4) < 0) break;
        if (pending && e == pending) {
            if (seen_pending) { entry = next & ~1u; continue; }
            seen_pending = 1;
        }
        robust_fixup(task, e, h.futex_offset, pi, 0);
        entry = next & ~1u;
    }
    if (pending && pending != head && !seen_pending)
        robust_fixup(task, pending, h.futex_offset, pending_pi, 1);
    task->robust_list = 0;
    task->robust_len = 0;
}
