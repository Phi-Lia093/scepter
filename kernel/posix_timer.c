/* POSIX interval timers (timer_create/settime/gettime/delete). */
#include "kernel/posix_timer.h"
#include "kernel/sched.h"
#include "kernel/signal.h"
#include "timer.h"
#include "uaccess.h"
#include "errno.h"
#include "lib/string.h"
#include "mm/slab.h"
#include "lib/printk.h"

#define MAX_POSIX_TIMERS 64
#define SIGEV_SIGNAL 0
#define SIGEV_NONE   1
#define SIGEV_THREAD 2

typedef struct posix_timer {
    int used;
    int id;
    uint32_t owner_tgid;
    uint32_t owner_tid;
    int clockid;
    int notify;
    int signo;
    int sigev_value;
    uint64_t next;
    uint64_t interval;
    int overrun;
} posix_timer_t;

static posix_timer_t timers[MAX_POSIX_TIMERS];
static int next_timer_id = 1;

static uint64_t timer_now(const posix_timer_t *t)
{
    if (t->clockid == 1) return clock_monotonic_ns();
    if (t->clockid == 0) {
        uint64_t ns = 0;
        (void)clock_get_ns(0, &ns);
        return ns;
    }
    /* CLOCK_PROCESS_CPUTIME_ID(2) / CLOCK_THREAD_CPUTIME_ID(3): account CPU
     * time in 10 ms scheduler ticks. */
    uint64_t ticks = 0;
    if (t->clockid == 3) {
        task_struct_t *o = find_task_by_pid(t->owner_tid);
        if (o) ticks = (uint64_t)o->uticks + o->sticks;
    } else {
        extern list_head_t *task_list_head(void);
        list_head_t *tl = task_list_head(), *p;
        list_for_each(p, tl) {
            task_struct_t *u = list_entry(p, task_struct_t, task_list);
            if (u->pid != 0 && u->tgid == t->owner_tgid)
                ticks += (uint64_t)u->uticks + u->sticks;
        }
    }
    return ticks * 10000000ULL;
}

static posix_timer_t *find_timer(int id)
{
    for (int i = 0; i < MAX_POSIX_TIMERS; i++)
        if (timers[i].used && timers[i].id == id) return &timers[i];
    return NULL;
}

static int read_itimer_ts(void *ptr, int32_t *sec, int32_t *nsec)
{
    return copy_from_user(sec, ptr, 4) < 0 || copy_from_user(nsec, (char *)ptr + 4, 4) < 0 ? -EFAULT : 0;
}

int sys_timer_create(int clockid, void *sigevent, void *utimerid)
{
    if (clockid < 0 || clockid > 3) return -EINVAL;
    if (!utimerid || !valid_user_pointer(utimerid, 4)) return -EFAULT;
    int32_t ev[4];
    memset(ev, 0, sizeof(ev));
    if (sigevent && copy_from_user(ev, sigevent, sizeof(ev)) < 0) return -EFAULT;
    int notify = sigevent ? ev[2] : SIGEV_SIGNAL;
    int signo = sigevent ? ev[1] : SIGALRM;
    if (notify != SIGEV_SIGNAL && notify != SIGEV_NONE) return -EINVAL;
    if (notify == SIGEV_SIGNAL && (signo < 1 || signo >= NSIG)) return -EINVAL;
    posix_timer_t *t = NULL;
    for (int i = 0; i < MAX_POSIX_TIMERS; i++) if (!timers[i].used) { t = &timers[i]; break; }
    if (!t) return -EAGAIN;
    memset(t, 0, sizeof(*t));
    t->used = 1; t->id = next_timer_id++;
    if (next_timer_id <= 0) next_timer_id = 1;
    t->owner_tgid = current->tgid ? current->tgid : current->pid;
    t->owner_tid = current->pid;
    t->clockid = clockid; t->notify = notify; t->signo = signo; t->sigev_value = ev[0];
    if (copy_to_user(utimerid, &t->id, 4) < 0) { t->used = 0; return -EFAULT; }
    return 0;
}

static int write_itimerspec(int32_t *is, int32_t *val, void *out)
{
    char b[16];
    memcpy(b, is, 8); memcpy(b + 8, val, 8);
    return copy_to_user(out, b, 16) < 0 ? -EFAULT : 0;
}

int sys_timer_settime(int timerid, int flags, void *unew, void *uold)
{
    if (flags & ~0x05) return -EINVAL;
    posix_timer_t *t = find_timer(timerid);
    if (!t) return -EINVAL;
    if (t->owner_tgid != (current->tgid ? current->tgid : current->pid)) return -EPERM;
    if (!unew) return -EFAULT;
    int32_t ni_s, ni_n, nv_s, nv_n;
    if (read_itimer_ts(unew, &ni_s, &ni_n) < 0 ||
        read_itimer_ts((char *)unew + 8, &nv_s, &nv_n) < 0)
        return -EFAULT;
    if (ni_s < 0 || ni_n < 0 || ni_n >= 1000000000 || nv_s < 0 || nv_n < 0 || nv_n >= 1000000000)
        return -EINVAL;
    if (uold) {
        uint64_t now = timer_now(t);
        int32_t oi_s = (int32_t)(t->interval / 1000000000ULL);
        int32_t oi_n = (int32_t)(t->interval % 1000000000ULL);
        uint64_t rem = t->next > now ? t->next - now : 0;
        int32_t ov_s = (int32_t)(rem / 1000000000ULL);
        int32_t ov_n = (int32_t)(rem % 1000000000ULL);
        int32_t oi[2] = { oi_s, oi_n }, ov[2] = { ov_s, ov_n };
        if (write_itimerspec(oi, ov, uold) < 0) return -EFAULT;
    }
    t->interval = (uint64_t)ni_s * 1000000000ULL + (uint64_t)ni_n;
    uint64_t val = (uint64_t)nv_s * 1000000000ULL + (uint64_t)nv_n;
    t->next = val ? (((flags & 0x01) ? val : timer_now(t) + val)) : 0;
    t->overrun = 0;
    return 0;
}

int sys_timer_gettime(int timerid, void *uval)
{
    posix_timer_t *t = find_timer(timerid);
    if (!t) return -EINVAL;
    if (!uval) return -EFAULT;
    uint64_t now = timer_now(t);
    uint64_t rem = t->next > now ? t->next - now : 0;
    int32_t is[2] = { (int32_t)(t->interval / 1000000000ULL), (int32_t)(t->interval % 1000000000ULL) };
    int32_t val[2] = { (int32_t)(rem / 1000000000ULL), (int32_t)(rem % 1000000000ULL) };
    return write_itimerspec(is, val, uval);
}

int sys_timer_getoverrun(int timerid)
{
    posix_timer_t *t = find_timer(timerid);
    if (!t) return -EINVAL;
    return t->overrun;
}

int sys_timer_delete(int timerid)
{
    posix_timer_t *t = find_timer(timerid);
    if (!t) return -EINVAL;
    if (t->owner_tgid != (current->tgid ? current->tgid : current->pid)) return -EPERM;
    memset(t, 0, sizeof(*t));
    return 0;
}

void posix_timer_tick(void)
{
    for (int i = 0; i < MAX_POSIX_TIMERS; i++) {
        posix_timer_t *t = &timers[i];
        if (!t->used || !t->next) continue;
        uint64_t now = timer_now(t);
        if (now < t->next) continue;
        if (t->notify == SIGEV_SIGNAL) {
            struct linux_siginfo si;
            memset(&si, 0, sizeof(si));
            si.si_signo = t->signo; si.si_errno = 0; si.si_code = -2; /* SI_TIMER */
            uint32_t *fx = (uint32_t *)si._sifields;
            fx[0] = (uint32_t)t->id; fx[1] = (uint32_t)t->overrun; fx[2] = (uint32_t)t->sigev_value;
            (void)send_signal_info(t->owner_tgid, t->signo, &si);
        }
        if (t->interval) {
            uint64_t behind = now - t->next;
            uint64_t missed = behind / t->interval;
            if (missed > 1000) missed = 1000;
            t->overrun += (int)missed;
            t->next += (missed + 1) * t->interval;
        } else {
            t->next = 0;
        }
    }
}
