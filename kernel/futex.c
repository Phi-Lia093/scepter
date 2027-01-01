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
                             const void *user_timeout, int bitset_wait)
{
    uint32_t cur = 0;
    if (futex_read_word(uaddr, &cur) < 0)
        return -EFAULT;
    if (cur != val)
        return -EAGAIN;

    uint32_t deadline = 0;
    int has_timeout = 0;
    if (user_timeout) {
        /* Linux i386 timespec: two 32-bit longs. */
        struct { int32_t tv_sec; int32_t tv_nsec; } ts;
        if (copy_from_user(&ts, user_timeout, sizeof(ts)) < 0)
            return -EFAULT;
        int64_t nsec = (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
        if (nsec < 0)
            return -EINVAL;
        uint32_t ticks = (uint32_t)((nsec + 9999999LL) / 10000000LL);
        deadline = timer_get_ticks() + ticks;
        has_timeout = 1;
        if (!ticks)
            return -ETIMEDOUT;
    }
    (void)bitset_wait;
    futex_wq_init();
    for (;;) {
        if (current->pending)
            return -EINTR;
        if (futex_read_word(uaddr, &cur) < 0)
            return -EFAULT;
        if (cur != val)
            return 0;
        if (has_timeout &&
            (int32_t)(timer_get_ticks() - deadline) >= 0)
            return -ETIMEDOUT;
        sleep_on(&futex_wq);
    }
}

int sys_futex(uint32_t *uaddr, int op, uint32_t val, void *timeout,
              uint32_t *uaddr2, uint32_t val3)
{
    (void)uaddr2;
    (void)val3;
    int cmd = op & 0x7f;
    futex_wq_init();
    if (cmd == FUTEX_WAIT || cmd == FUTEX_WAIT_BITSET)
        return futex_wait_common(uaddr, val, timeout,
                                 cmd == FUTEX_WAIT_BITSET);
    if (cmd == FUTEX_WAKE || cmd == FUTEX_WAKE_BITSET) {
        if (!uaddr || !valid_user_pointer(uaddr, sizeof(uint32_t)))
            return -EFAULT;
        int n = 0;
        list_head_t *pos;
        list_for_each(pos, &futex_wq.task_list) {
            wait_queue_t *w = list_entry(pos, wait_queue_t, node);
            if (w->task && w->task->state == TASK_BLOCKED)
                n++;
        }
        wake_up(&futex_wq);
        return n;
    }
    return -ENOSYS;
}

void futex_wake_all(void)
{
    if (!futex_wq_ready)
        return;
    wake_up(&futex_wq);
}
