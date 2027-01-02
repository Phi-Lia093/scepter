/* ============================================================================
 * Scepter Kernel - futex(2) wait/wake for thread synchronization
 *
 * Single-CPU, level-triggered implementation: all waiters sleep on one queue
 * and re-check the user futex word after every wake.  This covers the
 * FUTEX_WAIT/FUTEX_WAKE and private-flag forms used by musl pthreads, mutexes
 * and condvars; priority inheritance, robust-list walking and PI futexes are
 * not implemented here.
 * ========================================================================= */

#include "kernel/sched.h"
#include "linux/time.h"
#include "kernel/process.h"
#include "uaccess.h"
#include "errno.h"
#include "lib/string.h"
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
#define FUTEX_PRIVATE_FLAG 128
#define FUTEX_CLOCK_REALTIME 256
#define FUTEX_WAITERS     0x80000000u

static wait_queue_head_t futex_wq;
static int futex_wq_ready;

static void futex_wq_init(void)
{
    if (!futex_wq_ready) {
        init_waitqueue_head(&futex_wq);
        futex_wq_ready = 1;
    }
}

static int futex_read_word(uint32_t *uaddr, uint32_t *out)
{
    if (!uaddr || !valid_user_pointer(uaddr, sizeof(uint32_t)))
        return -EFAULT;
    if (copy_from_user(out, uaddr, sizeof(*out)) < 0)
        return -EFAULT;
    return 0;
}

static int futex_wait_common(uint32_t *uaddr, uint32_t val,
                             const void *user_timeout, int bitset_wait,
                             int time64)
{
    uint32_t cur = 0;
    if (futex_read_word(uaddr, &cur) < 0)
        return -EFAULT;
    if (cur != val)
        return -EAGAIN;

    uint32_t deadline = 0;
    int has_timeout = 0;
    if (user_timeout) {
        int64_t sec, nsec;
        if (time64) {
            struct linux_timespec64 ts;
            if (!valid_user_pointer(user_timeout, sizeof(ts)))
                return -EFAULT;
            if (copy_from_user(&ts, user_timeout, sizeof(ts)) < 0)
                return -EFAULT;
            sec = ts.tv_sec; nsec = ts.tv_nsec;
        } else {
            /* Linux i386 timespec: two 32-bit longs. */
            struct { int32_t tv_sec; int32_t tv_nsec; } ts;
            if (copy_from_user(&ts, user_timeout, sizeof(ts)) < 0)
                return -EFAULT;
            sec = ts.tv_sec; nsec = ts.tv_nsec;
        }
        if (sec < 0 || nsec < 0 || nsec >= 1000000000LL)
            return -EINVAL;
        int64_t nsec_total = sec * 1000000000LL + nsec;
        uint64_t ticks64 = (uint64_t)((nsec_total + 9999999LL) / 10000000LL);
        if (ticks64 > 0xFFFFFFFEULL) ticks64 = 0xFFFFFFFEULL;
        uint32_t ticks = (uint32_t)ticks64;
        deadline = timer_get_ticks() + ticks;
        has_timeout = 1;
        if (!ticks)
            return -ETIMEDOUT;
    }
    (void)bitset_wait;
    futex_wq_init();
    current->futex_wait_addr = (uintptr_t)uaddr;
    uintptr_t addr = (uintptr_t)uaddr;
    for (;;) {
        if (signal_pending_deliverable(current))
            return -EINTR;
        addr = current->futex_wait_addr;
        if (futex_read_word((uint32_t *)addr, &cur) < 0)
            return -EFAULT;
        if (cur != val)
            return 0;
        if (has_timeout &&
            (int32_t)(timer_get_ticks() - deadline) >= 0)
            return -ETIMEDOUT;
        sleep_on(&futex_wq);
    }
}

#define FUTEX_TID_MASK   0x3fffffffu
#define FUTEX_OWNER_DIED 0x40000000u
#define FUTEX_WAITERS    0x80000000u
#define FUTEX_WAIT_REQUEUE_PI 11
#define FUTEX_CMP_REQUEUE_PI  12

static int futex_write_word(uint32_t *uaddr, uint32_t val)
{
    if (!uaddr || !valid_user_pointer(uaddr, sizeof(uint32_t)))
        return -EFAULT;
    if (copy_to_user(uaddr, &val, sizeof(val)) < 0)
        return -EFAULT;
    return 0;
}

/* Count currently blocked waiters for one address.  The single queue may
 * contain waiters for many addresses; wake_up() makes all runnable and each
 * rechecks its own address, so stray wakeups are harmless. */
static int futex_count_addr(uintptr_t addr)
{
    int n = 0;
    list_head_t *pos;
    list_for_each(pos, &futex_wq.task_list) {
        wait_queue_t *w = list_entry(pos, wait_queue_t, node);
        if (w->task && w->task->state == TASK_BLOCKED &&
            w->task->futex_wait_addr == addr)
            n++;
    }
    return n;
}

/* FUTEX_REQUEUE/FUTEX_CMP_REQUEUE move blocked waiters from one user word to
 * another without waking them first.  In this single-queue implementation we
 * retarget matching waiter task records and then wake the queue; retargeted
 * waiters recheck the new uaddr2 word with their original expected value. */
static int futex_requeue_addr(uint32_t *from, uint32_t *to,
                              uint32_t nr_wake, uint32_t nr_requeue)
{
    if (!from || !to || !valid_user_pointer(to, sizeof(uint32_t)))
        return -EFAULT;
    int woken = 0, moved = 0;
    list_head_t *pos;
    list_for_each(pos, &futex_wq.task_list) {
        wait_queue_t *w = list_entry(pos, wait_queue_t, node);
        task_struct_t *t = w->task;
        if (!t || t->state != TASK_BLOCKED ||
            t->futex_wait_addr != (uintptr_t)from)
            continue;
        if ((uint32_t)woken < nr_wake) {
            woken++;
        } else if ((uint32_t)moved < nr_requeue) {
            t->futex_wait_addr = (uintptr_t)to;
            moved++;
        }
    }
    wake_up(&futex_wq);
    return woken + moved;
}

static int futex_lock_pi(uint32_t *uaddr, int trylock)
{
    futex_wq_init();
    for (;;) {
        uint32_t word = 0;
        if (futex_read_word(uaddr, &word) < 0)
            return -EFAULT;
        uint32_t owner = word & FUTEX_TID_MASK;
        if (owner == 0) {
            int r = futex_write_word(uaddr, (uint32_t)current->pid);
            return r;
        }
        if (owner == current->pid)
            return -EDEADLK;
        if (trylock)
            return -EBUSY;
        if (signal_pending_deliverable(current))
            return -EINTR;
        (void)futex_write_word(uaddr, word | FUTEX_WAITERS);
        sleep_on(&futex_wq);
    }
}

static int futex_unlock_pi(uint32_t *uaddr)
{
    uint32_t word = 0;
    if (futex_read_word(uaddr, &word) < 0)
        return -EFAULT;
    uint32_t owner = word & FUTEX_TID_MASK;
    if (owner != 0 && owner != current->pid)
        return -EPERM;
    if (futex_write_word(uaddr, word & FUTEX_OWNER_DIED) < 0)
        return -EFAULT;
    futex_wake_all();
    return 0;
}

static int futex_wake_op(uint32_t *uaddr, uint32_t *uaddr2, uint32_t val3)
{
    if (!uaddr || !uaddr2)
        return -EFAULT;
    uint32_t word = 0;
    if (futex_read_word(uaddr2, &word) < 0)
        return -EFAULT;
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
    if (cond) {
        switch (op) {
        case 0: word = oparg; break;
        case 1: word += oparg; break;
        case 2: word |= oparg; break;
        case 3: word &= ~oparg; break;
        case 4: word ^= oparg; break;
        case 8: word = (word || oparg); break;
        case 9: word = (word && oparg); break;
        }
        (void)futex_write_word(uaddr2, word);
    }
    int n = futex_count_addr((uintptr_t)uaddr) +
            futex_count_addr((uintptr_t)uaddr2);
    wake_up(&futex_wq);
    return n;
}

#define FUTEX_WAITV_MAX 128
struct linux_futex_waitv {
    uint64_t val;
    uint64_t uaddr;
    uint32_t flags;
    uint32_t reserved[3];
};

int sys_futex_waitv(void *user_waiters, uint32_t nr_futexes,
                    uint32_t flags, void *user_timeout, uint32_t clockid)
{
    (void)clockid;
    if (flags != 0 || !user_waiters || nr_futexes == 0 ||
        nr_futexes > FUTEX_WAITV_MAX)
        return -EINVAL;
    if (!user_timeout) {
        /* no timeout */
    }
    futex_wq_init();
    for (;;) {
        int all_equal = 1;
        for (uint32_t i = 0; i < nr_futexes; i++) {
            struct linux_futex_waitv wv;
            if (copy_from_user(&wv, (void *)((uintptr_t)user_waiters +
                                             i * sizeof(wv)), sizeof(wv)) < 0)
                return -EFAULT;
            uint32_t *uaddr = (uint32_t *)(uintptr_t)wv.uaddr;
            uint32_t cur = 0;
            if (futex_read_word(uaddr, &cur) < 0)
                return -EFAULT;
            if (cur != (uint32_t)wv.val) {
                all_equal = 0;
                break;
            }
        }
        if (!all_equal)
            return 0;
        if (signal_pending_deliverable(current))
            return -EINTR;
        if (user_timeout) {
            int32_t ts[2];
            if (copy_from_user(ts, user_timeout, sizeof(ts)) < 0)
                return -EFAULT;
            if (ts[0] == 0 && ts[1] == 0)
                return -ETIMEDOUT;
        }
        sleep_on(&futex_wq);
    }
}

int sys_futex(uint32_t *uaddr, int op, uint32_t val, void *timeout,
              uint32_t *uaddr2, uint32_t val3)
{
    int cmd = op & 0x7f;
    futex_wq_init();
    if (cmd == FUTEX_WAIT || cmd == FUTEX_WAIT_BITSET)
        return futex_wait_common(uaddr, val, timeout,
                                 cmd == FUTEX_WAIT_BITSET, 0);
    if (cmd == FUTEX_WAKE || cmd == FUTEX_WAKE_BITSET) {
        if (!uaddr || !valid_user_pointer(uaddr, sizeof(uint32_t)))
            return -EFAULT;
        int n = futex_count_addr((uintptr_t)uaddr);
        wake_up(&futex_wq);
        return n;
    }
    if (cmd == FUTEX_LOCK_PI)
        return futex_lock_pi(uaddr, 0);
    if (cmd == FUTEX_TRYLOCK_PI)
        return futex_lock_pi(uaddr, 1);
    if (cmd == FUTEX_UNLOCK_PI)
        return futex_unlock_pi(uaddr);
    if (cmd == FUTEX_WAKE_OP)
        return futex_wake_op(uaddr, uaddr2, val3);
    if (cmd == FUTEX_REQUEUE || cmd == FUTEX_CMP_REQUEUE ||
        cmd == FUTEX_CMP_REQUEUE_PI) {
        uint32_t cur = 0;
        if (futex_read_word(uaddr, &cur) < 0)
            return -EFAULT;
        if (cmd == FUTEX_CMP_REQUEUE && cur != val)
            return -EAGAIN;
        uint32_t nr_wake, nr_requeue;
        if (cmd == FUTEX_REQUEUE) {
            nr_wake = val;
            nr_requeue = (uint32_t)(uintptr_t)timeout;
        } else {
            nr_wake = (uint32_t)(uintptr_t)timeout;
            nr_requeue = val3;
        }
        return futex_requeue_addr(uaddr, uaddr2, nr_wake, nr_requeue);
    }
    if (cmd == FUTEX_WAIT_REQUEUE_PI) {
        int r = futex_wait_common(uaddr, val, timeout, 0, 0);
        if (r == 0)
            return futex_lock_pi(uaddr, 0);
        return r;
    }
    return -ENOSYS;
}

int sys_futex_time64(uint32_t *uaddr, int op, uint32_t val, void *timeout,
                     uint32_t *uaddr2, uint32_t val3)
{
    int cmd = op & 0x7f;
    futex_wq_init();
    if (cmd == FUTEX_WAIT || cmd == FUTEX_WAIT_BITSET)
        return futex_wait_common(uaddr, val, timeout,
                                 cmd == FUTEX_WAIT_BITSET, 1);
    if (cmd == FUTEX_WAIT_REQUEUE_PI) {
        int r = futex_wait_common(uaddr, val, timeout, 0, 1);
        if (r == 0) return futex_lock_pi(uaddr, 0);
        return r;
    }
    return sys_futex(uaddr, op, val, timeout, uaddr2, val3);
}

void futex_wake_all(void)
{
    if (!futex_wq_ready)
        return;
    wake_up(&futex_wq);
}


#define FUTEX_OWNER_DIED 0x40000000u

struct robust_list_head_user {
    uint32_t list;
    int32_t  futex_offset;
    uint32_t list_op_pending;
};

static void robust_fixup_entry(task_struct_t *task, uint32_t entry,
                               int32_t futex_offset)
{
    struct { uint32_t next; } e;
    if (!entry || copy_from_user(&e, (void *)entry, sizeof(e)) < 0)
        return;
    uint32_t addr = entry + (uint32_t)futex_offset;
    uint32_t word = 0;
    if (copy_from_user(&word, (void *)addr, sizeof(word)) < 0)
        return;
    word |= FUTEX_OWNER_DIED;
    (void)copy_to_user((void *)addr, &word, sizeof(word));
    futex_wake_all();
    (void)e;
}

/* Linux robust futex exit handling: walk the per-thread robust-list chain
 * (terminated by the list head address) and mark each owned futex with
 * FUTEX_OWNER_DIED, waking any waiters.  The pending list_op entry is handled
 * too, as required by the ABI. */
void robust_list_walk(task_struct_t *task)
{
    if (!task || !task->robust_list || task->robust_len <
        sizeof(struct robust_list_head_user))
        return;
    uint32_t head = (uint32_t)task->robust_list;
    struct robust_list_head_user h;
    if (copy_from_user(&h, (void *)head, sizeof(h)) < 0)
        return;
    uint32_t entry = h.list;
    for (int guard = 0; entry && entry != head && guard < 100000; guard++) {
        struct { uint32_t next; } e;
        if (copy_from_user(&e, (void *)entry, sizeof(e)) < 0)
            break;
        robust_fixup_entry(task, entry, h.futex_offset);
        entry = e.next;
    }
    if (h.list_op_pending)
        robust_fixup_entry(task, h.list_op_pending, h.futex_offset);
}
