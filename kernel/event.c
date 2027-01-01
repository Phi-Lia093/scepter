/* Event objects: eventfd, epoll and timerfd (Phase 3B). */
#include "kernel/event.h"
#include "kernel/posix_mq.h"
#include "kernel/inotify.h"
#include "kernel/sched.h"
#include "fs/fs.h"
#include "uaccess.h"
#include "errno.h"
#include "timer.h"
#include "lib/string.h"
#include "lib/printk.h"
#include "mm/slab.h"

extern wait_queue_head_t select_wq;

#ifndef O_CLOEXEC
#define O_CLOEXEC 02000000
#endif
#ifndef EFD_NONBLOCK
#define EFD_NONBLOCK 0x800
#define EFD_CLOEXEC  0x80000
#define EFD_SEMAPHORE 1
#endif
#ifndef EPOLL_CTL_ADD
#define EPOLL_CTL_ADD 1
#define EPOLL_CTL_DEL 2
#define EPOLL_CTL_MOD 3
#endif

typedef struct eventfd_obj {
    uint64_t count;
    uint32_t flags;
    wait_queue_head_t wq;
} eventfd_obj_t;

#ifndef EPOLLONESHOT
#define EPOLLONESHOT 0x40000000u
#endif
#ifndef EPOLLET
#define EPOLLET 0x80000000u
#endif
typedef struct epoll_watch {
    list_head_t node;
    int fd;
    uint32_t events;
    uint64_t data;
    int disabled;
    int last_ready;
} epoll_watch_t;

typedef struct epoll_obj {
    list_head_t watches;
} epoll_obj_t;

typedef struct timerfd_obj {
    int clockid;
    uint32_t flags;
    uint64_t next;
    uint64_t interval;
    wait_queue_head_t wq;
} timerfd_obj_t;

typedef struct signalfd_obj {
    uint64_t mask;       /* kernel mask */
} signalfd_obj_t;

static uint64_t event_now_ns(int clockid)
{
    uint64_t ns = 0;
    if (clockid == 1)
        return clock_monotonic_ns();
    (void)clock_get_ns(0, &ns);
    return ns;
}

int sys_eventfd2(unsigned int initval, int flags)
{
    if (flags & ~(EFD_NONBLOCK | EFD_CLOEXEC | EFD_SEMAPHORE))
        return -EINVAL;
    eventfd_obj_t *e = (eventfd_obj_t *)kalloc(sizeof(*e));
    if (!e) return -ENOMEM;
    memset(e, 0, sizeof(*e));
    e->count = initval;
    e->flags = (uint32_t)flags;
    init_waitqueue_head(&e->wq);
    int oflags = O_RDWR | ((flags & EFD_NONBLOCK) ? O_NONBLOCK : 0);
    int fd = fs_alloc_event_fd(e, EVENT_TYPE_EVENTFD, oflags,
                               (flags & EFD_CLOEXEC) != 0);
    if (fd < 0) { kfree(e); return fd; }
    return fd;
}

int sys_eventfd(unsigned int initval, int flags)
{
    return sys_eventfd2(initval, flags & (EFD_NONBLOCK | EFD_CLOEXEC | EFD_SEMAPHORE));
}

#define U64MAX 0xFFFFFFFFFFFFFFFFULL

typedef struct perf_obj { int config; uint32_t target_pid; int flags; } perf_obj_t;

int event_read(void *obj, int type, void *buf, size_t count, int nonblock)
{
    if (type == EVENT_TYPE_EVENTFD) {
        eventfd_obj_t *e = (eventfd_obj_t *)obj;
        if (count < 8) return -EINVAL;
        for (;;) {
            if (e->count > 0) break;
            if (nonblock) return -EAGAIN;
            if (current->pending) return -EINTR;
            sleep_on(&e->wq);
        }
        uint64_t v = (e->flags & EFD_SEMAPHORE) ? 1 : e->count;
        e->count -= v;
        memcpy(buf, &v, 8);
        wake_up(&select_wq);
        return 8;
    }
    if (type == EVENT_TYPE_PERF) {
        perf_obj_t *pf = (perf_obj_t *)obj;
        if (count < 8) return -EINVAL;
        task_struct_t *t = (pf->target_pid == 0) ? current : find_task_by_pid(pf->target_pid);
        uint64_t val = 0;
        if (t && (pf->config == 0 || pf->config == 1))
            val = ((uint64_t)t->uticks + t->sticks) * 10000000ULL;
        memcpy(buf, &val, 8);
        return 8;
    }
    if (type == EVENT_TYPE_SIGNALFD) {
        signalfd_obj_t *sf = (signalfd_obj_t *)obj;
        if (count < 128) return -EINVAL;
        for (;;) {
            uint64_t avail = current->pending & sf->mask;
            if (avail) {
                int sig = 1;
                while (sig < NSIG && !(avail & SIG_BIT(sig))) sig++;
                current->pending &= ~SIG_BIT(sig);
                struct linux_siginfo si;
                memset(&si, 0, sizeof(si));
                if (!signal_dequeue_siginfo(current, sig, &si)) {
                    si.si_signo = sig;
                    si.si_code = 0;
                }
                struct signalfd_siginfo_x {
                    uint32_t ssi_signo, ssi_errno, ssi_code, ssi_pid, ssi_uid;
                    uint32_t ssi_fd, ssi_tid, ssi_band, ssi_overrun;
                    uint32_t ssi_trapno; int32_t ssi_status, ssi_int;
                    uint64_t ssi_ptr, ssi_utime, ssi_stime, ssi_addr;
                    uint8_t pad[48];
                } __attribute__((packed));
                struct signalfd_siginfo_x sf;
                memset(&sf, 0, sizeof(sf));
                sf.ssi_signo = (uint32_t)si.si_signo;
                sf.ssi_errno = (uint32_t)si.si_errno;
                sf.ssi_code = (uint32_t)si.si_code;
                const uint32_t *fx = (const uint32_t *)si._sifields;
                /* The first three union words are RT pid/uid/sigval for
                 * SI_QUEUE/SI_TIMER/SI_MESGQ and pid/uid for SI_USER/SI_TKILL. */
                sf.ssi_pid = fx[0]; sf.ssi_uid = fx[1];
                if (si.si_code == -1 || si.si_code == -2 || si.si_code == -3) {
                    sf.ssi_int = (int32_t)fx[2];
                    sf.ssi_ptr = (uint32_t)fx[2];
                }
                if (si.si_code == -2) { /* SI_TIMER: fx[0]=tid, fx[1]=overrun */
                    sf.ssi_tid = fx[0];
                    sf.ssi_overrun = fx[1];
                }
                if (si.si_code >= 1 && si.si_code <= 6) { /* SI_CHLD */
                    sf.ssi_status = (int32_t)fx[2];
                    sf.ssi_utime = (uint64_t)fx[3];
                    sf.ssi_stime = (uint64_t)fx[4];
                }
                memcpy(buf, &sf, sizeof(sf));
                return 128;
            }
            if (nonblock) return -EAGAIN;
            if (current->pending) return -EINTR;
            sleep_on(&current->wait);
        }
    }
    if (type == EVENT_TYPE_TIMERFD) {
        timerfd_obj_t *t = (timerfd_obj_t *)obj;
        if (count < 8) return -EINVAL;
        for (;;) {
            if (t->next && event_now_ns(t->clockid) >= t->next) break;
            if (nonblock) return -EAGAIN;
            if (current->pending) return -EINTR;
            sleep_on(&t->wq);
        }
        uint64_t now = event_now_ns(t->clockid), ticks = 1;
        if (t->interval) ticks = 1 + (now - t->next) / t->interval;
        if (t->interval) t->next += ticks * t->interval;
        else t->next = 0;
        memcpy(buf, &ticks, 8);
        wake_up(&select_wq);
        return 8;
    }
    if (type == EVENT_TYPE_INOTIFY || type == EVENT_TYPE_FANOTIFY) {
        for (;;) {
            int r = inotify_read_obj(obj, buf, count);
            if (r != -EAGAIN) return r;
            if (nonblock) return -EAGAIN;
            if (current->pending) return -EINTR;
            sleep_on(&select_wq);
        }
    }
    return -EINVAL;
}

int event_write(void *obj, int type, const void *buf, size_t count, int nonblock)
{
    if (type != EVENT_TYPE_EVENTFD) return -EINVAL;
    eventfd_obj_t *e = (eventfd_obj_t *)obj;
    if (count < 8) return -EINVAL;
    uint64_t v = 0;
    memcpy(&v, buf, 8);
    if (v == U64MAX) return -EINVAL;
    if (e->count > U64MAX - v - 1) {
        if (nonblock) return -EAGAIN;
        for (;;) {
            if (e->count <= U64MAX - v - 1) break;
            if (current->pending) return -EINTR;
            sleep_on(&e->wq);
        }
    }
    e->count += v;
    wake_up(&e->wq);
    wake_up(&select_wq);
    return 8;
}

int event_poll_obj(void *obj, int type, int flags)
{
    (void)flags;
    if (type == EVENT_TYPE_EVENTFD) {
        eventfd_obj_t *e = (eventfd_obj_t *)obj;
        int r = 0;
        if (e->count > 0) r |= POLLIN;
        if (e->count < U64MAX - 1) r |= POLLOUT;
        return r;
    }
    if (type == EVENT_TYPE_TIMERFD) {
        timerfd_obj_t *t = (timerfd_obj_t *)obj;
        if (t->next && event_now_ns(t->clockid) >= t->next) return POLLIN;
        return 0;
    }
    if (type == EVENT_TYPE_SIGNALFD) {
        signalfd_obj_t *sf = (signalfd_obj_t *)obj;
        return (current->pending & sf->mask) ? POLLIN : 0;
    }
    if (type == EVENT_TYPE_PERF) return POLLIN | POLLOUT;
    if (type == EVENT_TYPE_INOTIFY || type == EVENT_TYPE_FANOTIFY) return inotify_poll_obj(obj);
    if (type == EVENT_TYPE_EPOLL) return 0;
    return 0;
}

void event_close_obj(void *obj, int type)
{
    if (!obj) return;
    if (type == EVENT_TYPE_INOTIFY || type == EVENT_TYPE_FANOTIFY) {
        inotify_close_obj(obj);
        return;
    }
    if (type == EVENT_TYPE_MQ) {
        posix_mq_close_handle(obj);
    } else if (type == EVENT_TYPE_EVENTFD || type == EVENT_TYPE_TIMERFD ||
        type == EVENT_TYPE_SIGNALFD || type == EVENT_TYPE_EPOLL ||
        type == EVENT_TYPE_PERF) {
        if (type == EVENT_TYPE_EPOLL) {
            epoll_obj_t *e = (epoll_obj_t *)obj;
            list_head_t *p, *n;
            list_for_each_safe(p, n, &e->watches) {
                epoll_watch_t *w = list_entry(p, epoll_watch_t, node);
                list_del(&w->node);
                kfree(w);
            }
        }
        kfree(obj);
    }
}

/* ---- epoll ---------------------------------------------------------------- */
struct epoll_event_x {
    uint32_t events;
    uint64_t data;
} __attribute__((packed));

int sys_epoll_create1(int flags)
{
    if (flags & ~O_CLOEXEC) return -EINVAL;
    epoll_obj_t *e = (epoll_obj_t *)kalloc(sizeof(*e));
    if (!e) return -ENOMEM;
    INIT_LIST_HEAD(&e->watches);
    int fd = fs_alloc_event_fd(e, EVENT_TYPE_EPOLL, O_RDWR, flags & O_CLOEXEC);
    if (fd < 0) { kfree(e); return fd; }
    return fd;
}
int sys_epoll_create(int size)
{
    return size > 0 ? sys_epoll_create1(0) : -EINVAL;
}

int sys_epoll_ctl(int epfd, int op, int fd, void *uev)
{
    int type = 0;
    epoll_obj_t *e = (epoll_obj_t *)fs_get_event_object(epfd, &type);
    if (!e || type != EVENT_TYPE_EPOLL) return -EINVAL;
    if (!fs_fd_valid(fd)) return -EBADF;
    struct epoll_event_x ev;
    if (op != EPOLL_CTL_DEL) {
        if (!uev || copy_from_user(&ev, uev, sizeof(ev)) < 0) return -EFAULT;
    } else {
        memset(&ev, 0, sizeof(ev));
    }
    epoll_watch_t *w = NULL;
    list_head_t *p;
    list_for_each(p, &e->watches) {
        epoll_watch_t *x = list_entry(p, epoll_watch_t, node);
        if (x->fd == fd) { w = x; break; }
    }
    if (op == EPOLL_CTL_ADD) {
        if (w) return -EEXIST;
        w = (epoll_watch_t *)kalloc(sizeof(*w));
        if (!w) return -ENOMEM;
        w->fd = fd; w->events = ev.events; w->data = ev.data; w->disabled = 0; w->last_ready = 0;
        list_add_tail(&w->node, &e->watches);
        return 0;
    }
    if (op == EPOLL_CTL_DEL) {
        if (!w) return -ENOENT;
        list_del(&w->node); kfree(w);
        return 0;
    }
    if (op == EPOLL_CTL_MOD) {
        if (!w) return -ENOENT;
        w->events = ev.events; w->data = ev.data; w->disabled = 0; w->last_ready = 0;
        return 0;
    }
    return -EINVAL;
}

int sys_epoll_wait(int epfd, void *uevents, int maxevents, int timeout)
{
    if (maxevents <= 0 || maxevents > 1024) return -EINVAL;
    if (!uevents || !valid_user_pointer(uevents, maxevents * sizeof(struct epoll_event_x)))
        return -EFAULT;
    int type = 0;
    epoll_obj_t *e = (epoll_obj_t *)fs_get_event_object(epfd, &type);
    if (!e || type != EVENT_TYPE_EPOLL) return -EINVAL;
    uint64_t deadline = timeout > 0 ? clock_monotonic_ns() +
                                      (uint64_t)timeout * 1000000ULL : 0;
    for (;;) {
        int n = 0;
        list_head_t *p;
        list_for_each(p, &e->watches) {
            if (n >= maxevents) break;
            epoll_watch_t *w = list_entry(p, epoll_watch_t, node);
            if (w->disabled) continue;
            if (!fs_fd_valid(w->fd)) continue;
            int rev = fs_poll(w->fd) & (w->events | POLLERR | POLLHUP | POLLNVAL);
            if (w->events & EPOLLET) {
                int ready = rev != 0;
                int deliver = ready && !w->last_ready;
                w->last_ready = ready;
                if (!deliver) continue;
            } else if (!rev) continue;
            {
                struct epoll_event_x out;
                out.events = (uint32_t)rev; out.data = w->data;
                if (copy_to_user((char *)uevents + n * sizeof(out),
                                 &out, sizeof(out)) < 0) return -EFAULT;
                if (w->events & EPOLLONESHOT) w->disabled = 1;
                n++;
            }
        }
        if (n) return n;
        if (timeout == 0) return 0;
        if (timeout > 0 && clock_monotonic_ns() >= deadline) return 0;
        if (current->pending) return -EINTR;
        sleep_on(&select_wq);
    }
}
int sys_epoll_pwait(int epfd, void *events, int maxevents, int timeout,
                    const void *sigmask)
{
    (void)sigmask;
    return sys_epoll_wait(epfd, events, maxevents, timeout);
}

/* ---- timerfd -------------------------------------------------------------- */
int sys_timerfd_create(int clockid, int flags)
{
    if (clockid != 0 && clockid != 1) return -EINVAL;
    if (flags & ~(O_NONBLOCK | O_CLOEXEC)) return -EINVAL;
    timerfd_obj_t *t = (timerfd_obj_t *)kalloc(sizeof(*t));
    if (!t) return -ENOMEM;
    memset(t, 0, sizeof(*t));
    t->clockid = clockid; t->flags = (uint32_t)flags;
    init_waitqueue_head(&t->wq);
    int fd = fs_alloc_event_fd(t, EVENT_TYPE_TIMERFD,
                               O_RDWR | (flags & O_NONBLOCK ? O_NONBLOCK : 0),
                               (flags & O_CLOEXEC) != 0);
    if (fd < 0) { kfree(t); return fd; }
    return fd;
}

static int timerfd_clear_get(int fd, timerfd_obj_t **out)
{
    int type = 0;
    timerfd_obj_t *t = (timerfd_obj_t *)fs_get_event_object(fd, &type);
    if (!t || type != EVENT_TYPE_TIMERFD) return -EINVAL;
    *out = t;
    return 0;
}

int sys_timerfd_settime(int fd, int flags, void *unew, void *uold)
{
    timerfd_obj_t *t;
    if (flags & ~0x03) return -EINVAL;
    int r = timerfd_clear_get(fd, &t);
    if (r < 0) return r;
    if (!unew) return -EFAULT;
    struct { int32_t sec, nsec; } it_interval, it_value, old_it, old_val;
    if (copy_from_user(&it_interval, unew, 8) < 0) return -EFAULT;
    if (copy_from_user(&it_value, (char *)unew + 8, 8) < 0) return -EFAULT;
    uint64_t now = event_now_ns(t->clockid);
    old_val.sec = t->next ? (int32_t)((t->next > now ? t->next - now : 0) / 1000000000ULL) : 0;
    old_val.nsec = t->next ? (int32_t)((t->next > now ? t->next - now : 0) % 1000000000ULL) : 0;
    old_it.sec = (int32_t)(t->interval / 1000000000ULL);
    old_it.nsec = (int32_t)(t->interval % 1000000000ULL);
    if (it_interval.sec < 0 || it_interval.nsec < 0 || it_interval.nsec >= 1000000000 ||
        it_value.sec < 0 || it_value.nsec < 0 || it_value.nsec >= 1000000000)
        return -EINVAL;
    uint64_t iv = (uint64_t)it_interval.sec * 1000000000ULL + it_interval.nsec;
    uint64_t vv = (uint64_t)it_value.sec * 1000000000ULL + it_value.nsec;
    t->interval = iv;
    t->next = vv ? (((flags & 0x01) ? vv : now + vv)) : 0;
    if (uold) {
        char ob[16];
        memcpy(ob, &old_it, 8); memcpy(ob + 8, &old_val, 8);
        if (copy_to_user(uold, ob, 16) < 0) return -EFAULT;
    }
    return 0;
}

int sys_timerfd_gettime(int fd, void *uval)
{
    timerfd_obj_t *t;
    int r = timerfd_clear_get(fd, &t);
    if (r < 0) return r;
    if (!uval) return -EFAULT;
    struct { int32_t sec, nsec; } it, val;
    uint64_t now = event_now_ns(t->clockid);
    uint64_t rem = t->next > now ? t->next - now : 0;
    it.sec = (int32_t)(t->interval / 1000000000ULL);
    it.nsec = (int32_t)(t->interval % 1000000000ULL);
    val.sec = (int32_t)(rem / 1000000000ULL);
    val.nsec = (int32_t)(rem % 1000000000ULL);
    char ob[16]; memcpy(ob, &it, 8); memcpy(ob + 8, &val, 8);
    if (copy_to_user(uval, ob, 16) < 0) return -EFAULT;
    return 0;
}


/* ---- signalfd ------------------------------------------------------------- */
static uint64_t signalfd_kernel_mask(uint64_t m)
{
    return m & ~(SIG_BIT(SIGKILL) | SIG_BIT(SIGSTOP));
}

int sys_signalfd4(int fd, void *umask, int flags, size_t sigsetsize)
{
    if (sigsetsize != 8) return -EINVAL;
    if (!umask || !valid_user_pointer(umask, 8)) return -EFAULT;
    uint64_t m = 0;
    if (copy_from_user(&m, umask, 8) < 0) return -EFAULT;
    if (flags & ~(O_NONBLOCK | O_CLOEXEC)) return -EINVAL;
    signalfd_obj_t *sf = NULL;
    if (fd == -1) {
        sf = (signalfd_obj_t *)kalloc(sizeof(*sf));
        if (!sf) return -ENOMEM;
        sf->mask = signalfd_kernel_mask(m);
        fd = fs_alloc_event_fd(sf, EVENT_TYPE_SIGNALFD,
                               O_RDONLY | (flags & O_NONBLOCK ? O_NONBLOCK : 0),
                               (flags & O_CLOEXEC) != 0);
        if (fd < 0) { kfree(sf); return fd; }
        return fd;
    }
    int type = 0;
    sf = (signalfd_obj_t *)fs_get_event_object(fd, &type);
    if (!sf || type != EVENT_TYPE_SIGNALFD) return -EINVAL;
    sf->mask = signalfd_kernel_mask(m);
    return fd;
}

int sys_signalfd(int fd, void *umask, size_t sigsetsize)
{
    return sys_signalfd4(fd, umask, 0, sigsetsize);
}

int sys_perf_event_open_legacy(void *attr, int pid, int cpu, int group_fd, unsigned long flags)
{
    if (!attr || !valid_user_pointer(attr, 64)) return -EFAULT;
    if (flags & ~0x08UL) return -EINVAL;
    unsigned char raw[64]; memset(raw, 0, sizeof(raw));
    if (copy_from_user(raw, attr, sizeof(raw)) < 0) return -EFAULT;
    uint32_t type, sz; uint64_t config;
    memcpy(&type, raw, 4); memcpy(&sz, raw + 4, 4); memcpy(&config, raw + 8, 8);
    (void)sz;
    if (type != 1 || config > 9) return -EINVAL; /* PERF_TYPE_SOFTWARE */
    if (pid < -1 || cpu < -1 || cpu > 0) return -EINVAL;
    if (pid > 0) {
        task_struct_t *t = find_task_by_pid((uint32_t)pid);
        if (!t) return -ESRCH;
        if (t != current && !task_capable(current, CAP_SYS_ADMIN) && current->euid != t->uid) return -EPERM;
    }
    if (group_fd != -1) return -EINVAL;
    perf_obj_t *o = (perf_obj_t *)kalloc(sizeof(*o));
    if (!o) return -ENOMEM;
    memset(o, 0, sizeof(*o));
    o->config = (int)config;
    o->target_pid = (pid > 0) ? (uint32_t)pid : 0;
    o->flags = (int)(flags & 0x08UL);
    int fd = fs_alloc_event_fd(o, EVENT_TYPE_PERF, O_RDONLY | (flags ? O_NONBLOCK : 0), flags & 0x08UL);
    if (fd < 0) { kfree(o); return fd; }
    return fd;
}
