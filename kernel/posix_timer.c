/* POSIX interval timers (timer_create/settime/gettime/delete). */
#include "kernel/posix_timer.h"
#include "kernel/sched.h"
#include "kernel/pidns.h"
#include "kernel/signal.h"
#include "timer.h"
#include "uaccess.h"
#include "errno.h"
#include "lib/string.h"
#include "mm/slab.h"
#include "lib/printk.h"
#include "linux/time.h"

#define MAX_POSIX_TIMERS 64
#define SIGEV_SIGNAL 0
#define SIGEV_NONE   1
#define SIGEV_THREAD 2
#define SIGEV_THREAD_ID 4

typedef struct posix_timer {
    int used;
    int id;
    uint32_t owner_tgid;
    uint32_t owner_tid;
    uint32_t target_tid;   /* SIGEV_THREAD_ID target, 0 = owner thread group */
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
        unsigned long tl_flags = tasklist_lock_irqsave();
        list_for_each(p, tl) {
            task_struct_t *u = list_entry(p, task_struct_t, task_list);
            if (u->pid != 0 && u->tgid == t->owner_tgid)
                ticks += (uint64_t)u->uticks + u->sticks;
        }
        tasklist_unlock_irqrestore(tl_flags);
    }
    return ticks * 10000000ULL;
}

static posix_timer_t *find_timer(int id)
{
    for (int i = 0; i < MAX_POSIX_TIMERS; i++)
        if (timers[i].used && timers[i].id == id) return &timers[i];
    return NULL;
}

static int timer_owned(const posix_timer_t *t)
{
    return current && t->owner_tgid == (current->tgid ? current->tgid : current->pid);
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
    if (notify != SIGEV_SIGNAL && notify != SIGEV_NONE &&
        notify != SIGEV_THREAD_ID) {
        /* SIGEV_THREAD is a glibc/userspace helper-thread emulation on
         * Linux; the kernel rejects it with EINVAL. */
        return -EINVAL;
    }
    if (notify != SIGEV_NONE && (signo < 1 || signo >= NSIG))
        return -EINVAL;
    uint32_t target_tid = 0;
    if (notify == SIGEV_THREAD_ID) {
        int32_t tid = ev[3];
        if (tid <= 0) return -EINVAL;
        task_struct_t *tt = pidns_find_tid(current->pid_ns, (uint32_t)tid);
        if (!tt || tt->tgid != (current->tgid ? current->tgid : current->pid))
            return -EINVAL;
        target_tid = tt->pid;   /* internal scheduler PID, not namespace tid */
    }
    posix_timer_t *t = NULL;
    for (int i = 0; i < MAX_POSIX_TIMERS; i++) if (!timers[i].used) { t = &timers[i]; break; }
    if (!t) return -EAGAIN;
    memset(t, 0, sizeof(*t));
    t->used = 1; t->id = next_timer_id++;
    if (next_timer_id <= 0) next_timer_id = 1;
    t->owner_tgid = current->tgid ? current->tgid : current->pid;
    t->owner_tid = current->pid;
    t->target_tid = target_tid;
    t->clockid = clockid; t->notify = notify; t->signo = signo;
    t->sigev_value = sigevent ? ev[0] : t->id;
    if (copy_to_user(utimerid, &t->id, 4) < 0) { t->used = 0; return -EFAULT; }
    return 0;
}

static int read_its64(void *p, struct linux_itimerspec64 *out)
{
    if (!p || !valid_user_pointer(p, sizeof(*out))) return -EFAULT;
    if (copy_from_user(out, p, sizeof(*out)) < 0) return -EFAULT;
    return 0;
}

static int read_its32(void *p, struct linux_itimerspec64 *out)
{
    if (!p || !valid_user_pointer(p, 16)) return -EFAULT;
    struct { int32_t sec, nsec; } it[2];
    if (copy_from_user(it, p, sizeof(it)) < 0) return -EFAULT;
    out->it_interval.tv_sec = it[0].sec;
    out->it_interval.tv_nsec = it[0].nsec;
    out->it_value.tv_sec = it[1].sec;
    out->it_value.tv_nsec = it[1].nsec;
    return 0;
}

static int write_its64(void *p, const struct linux_itimerspec64 *in)
{
    if (!p) return 0;
    if (!valid_user_pointer(p, sizeof(*in))) return -EFAULT;
    return copy_to_user(p, in, sizeof(*in)) < 0 ? -EFAULT : 0;
}

static int write_its32(void *p, const struct linux_itimerspec64 *in)
{
    if (!p) return 0;
    if (!valid_user_pointer(p, 16)) return -EFAULT;
    struct { int32_t sec, nsec; } it[2];
    it[0].sec = in->it_interval.tv_sec < 0 ? 0 : (int32_t)in->it_interval.tv_sec;
    it[0].nsec = (int32_t)in->it_interval.tv_nsec;
    it[1].sec = in->it_value.tv_sec < 0 ? 0 : (int32_t)in->it_value.tv_sec;
    it[1].nsec = (int32_t)in->it_value.tv_nsec;
    return copy_to_user(p, it, sizeof(it)) < 0 ? -EFAULT : 0;
}

static int timer_settime_common(int timerid, int flags, void *unew, void *uold,
                                int is64)
{
    if (flags & ~0x01) return -EINVAL;
    posix_timer_t *t = find_timer(timerid);
    if (!t) return -EINVAL;
    if (!timer_owned(t)) return -EPERM;
    if (!unew) return -EFAULT;
    struct linux_itimerspec64 ns;
    int r = is64 ? read_its64(unew, &ns) : read_its32(unew, &ns);
    if (r < 0) return r;
    if (ns.it_interval.tv_sec < 0 || ns.it_interval.tv_nsec < 0 ||
        ns.it_interval.tv_nsec >= 1000000000LL ||
        ns.it_value.tv_sec < 0 || ns.it_value.tv_nsec < 0 ||
        ns.it_value.tv_nsec >= 1000000000LL)
        return -EINVAL;

    if (uold) {
        uint64_t now = timer_now(t);
        uint64_t rem = t->next > now ? t->next - now : 0;
        struct linux_itimerspec64 os;
        os.it_interval.tv_sec = (int64_t)(t->interval / 1000000000ULL);
        os.it_interval.tv_nsec = (int64_t)(t->interval % 1000000000ULL);
        os.it_value.tv_sec = (int64_t)(rem / 1000000000ULL);
        os.it_value.tv_nsec = (int64_t)(rem % 1000000000ULL);
        r = is64 ? write_its64(uold, &os) : write_its32(uold, &os);
        if (r < 0) return r;
    }
    t->interval = (uint64_t)ns.it_interval.tv_sec * 1000000000ULL +
                  (uint64_t)ns.it_interval.tv_nsec;
    uint64_t val = (uint64_t)ns.it_value.tv_sec * 1000000000ULL +
                   (uint64_t)ns.it_value.tv_nsec;
    t->next = val ? (((flags & 0x01) ? val : timer_now(t) + val)) : 0;
    t->overrun = 0;
    return 0;
}

int sys_timer_settime(int timerid, int flags, void *unew, void *uold)
{
    return timer_settime_common(timerid, flags, unew, uold, 0);
}

int sys_timer_settime64(int timerid, int flags, void *unew, void *uold)
{
    return timer_settime_common(timerid, flags, unew, uold, 1);
}

static int timer_gettime_common(int timerid, void *uval, int is64)
{
    posix_timer_t *t = find_timer(timerid);
    if (!t) return -EINVAL;
    if (!uval) return -EFAULT;
    uint64_t now = timer_now(t);
    uint64_t rem = t->next > now ? t->next - now : 0;
    struct linux_itimerspec64 os;
    os.it_interval.tv_sec = (int64_t)(t->interval / 1000000000ULL);
    os.it_interval.tv_nsec = (int64_t)(t->interval % 1000000000ULL);
    os.it_value.tv_sec = (int64_t)(rem / 1000000000ULL);
    os.it_value.tv_nsec = (int64_t)(rem % 1000000000ULL);
    return is64 ? write_its64(uval, &os) : write_its32(uval, &os);
}

int sys_timer_gettime(int timerid, void *uval)
{
    return timer_gettime_common(timerid, uval, 0);
}

int sys_timer_gettime64(int timerid, void *uval)
{
    return timer_gettime_common(timerid, uval, 1);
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
    if (!timer_owned(t)) return -EPERM;
    memset(t, 0, sizeof(*t));
    return 0;
}

void posix_timer_cleanup_tgid(uint32_t tgid)
{
    for (int i = 0; i < MAX_POSIX_TIMERS; i++)
        if (timers[i].used && timers[i].owner_tgid == tgid)
            memset(&timers[i], 0, sizeof(timers[i]));
}

void posix_timer_tick(void)
{
    for (int i = 0; i < MAX_POSIX_TIMERS; i++) {
        posix_timer_t *t = &timers[i];
        if (!t->used || !t->next) continue;
        uint64_t now = timer_now(t);
        if (now < t->next) continue;

        uint64_t missed = 0;
        if (t->interval) {
            uint64_t behind = now - t->next;
            missed = behind / t->interval;
            if (missed > 1000) missed = 1000;
            t->overrun += (int)missed;
            t->next += (missed + 1) * t->interval;
        } else {
            t->next = 0;
        }

        if (t->notify == SIGEV_SIGNAL || t->notify == SIGEV_THREAD_ID) {
            uint32_t target = (t->notify == SIGEV_THREAD_ID && t->target_tid)
                                  ? t->target_tid : t->owner_tgid;
            task_struct_t *tt = find_task_by_pid(target);
            int already_pending = tt &&
                (tt->pending & SIG_BIT(t->signo)) != 0 &&
                t->signo < SIGRTMIN;
            if (already_pending) {
                /* Standard timer signal is still pending: this expiration is
                 * an overrun and is reported by timer_getoverrun(2). */
                t->overrun++;
            } else {
                struct linux_siginfo si;
                memset(&si, 0, sizeof(si));
                si.si_signo = t->signo; si.si_errno = 0; si.si_code = -2; /* SI_TIMER */
                uint32_t *fx = (uint32_t *)si._sifields;
                fx[0] = (uint32_t)t->id;
                fx[1] = (uint32_t)t->overrun;
                fx[2] = (uint32_t)t->sigev_value;
                /* For SIGEV_SIGNAL, signal the thread group leader. */
                (void)send_signal_info(target, t->signo, &si);
            }
        }
    }
}
