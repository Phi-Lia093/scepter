/* Event objects: eventfd, epoll and timerfd (Phase 3B). */
#include "kernel/event.h"
#include "kernel/posix_mq.h"
#include "kernel/inotify.h"
#include "kernel/sched.h"
#include "linux/time.h"
#include "fs/fs.h"
#include "uaccess.h"
#include "errno.h"
#include "timer.h"
#include "lib/string.h"
#include "lib/printk.h"
#include "mm/slab.h"
#include "mm/buddy.h"
#include "paging.h"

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
    uint64_t seq;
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
    int owner_tgid;
    uint64_t last_seq;
} epoll_watch_t;

typedef struct epoll_obj {
    list_head_t watches;
    list_head_t all_node;
} epoll_obj_t;
static LIST_HEAD(epoll_objs);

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

typedef struct pidfd_obj {
    uint32_t tgid;
} pidfd_obj_t;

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
    (void)flags; /* Linux legacy eventfd ignores the second register */
    return sys_eventfd2(initval, 0);
}

int event_signal_fd(int fd, uint64_t val)
{
    int type = 0;
    void *obj = fs_get_event_object(fd, &type);
    if (!obj || type != EVENT_TYPE_EVENTFD) return -EBADF;
    eventfd_obj_t *e = (eventfd_obj_t *)obj;
    if (val == 0xFFFFFFFFFFFFFFFFULL || e->count > 0xFFFFFFFFFFFFFFFFULL - val - 1) return -EAGAIN;
    e->count += val;
    e->seq++;
    wake_up(&e->wq);
    wake_up(&select_wq);
    return 0;
}

int pidfd_create_for(struct task_struct *target, int cloexec)
{
    if (!target) return -ESRCH;
    pidfd_obj_t *p = (pidfd_obj_t *)kalloc(sizeof(*p));
    if (!p) return -ENOMEM;
    p->tgid = target->tgid ? target->tgid : target->pid;
    int fd = fs_alloc_event_fd(p, EVENT_TYPE_PIDFD,
                               O_RDONLY | (cloexec ? O_CLOEXEC : 0),
                               cloexec != 0);
    if (fd < 0) { kfree(p); return fd; }
    return fd;
}

int pidfd_get_tgid(int fd, uint32_t *tgid)
{
    open_file_t *of = fs_get_file(fd);
    if (!of || of->event_type != EVENT_TYPE_PIDFD || !of->event)
        return -EBADF;
    pidfd_obj_t *p = (pidfd_obj_t *)of->event;
    if (tgid) *tgid = p->tgid;
    return 0;
}

#define U64MAX 0xFFFFFFFFFFFFFFFFULL

#define PERF_MAX_EVENTS 64
#define PERF_PAGE_SIZE 4096
#define PERF_MAX_MMAP (1u << 20)
typedef struct perf_obj {
    int used;
    uint32_t type, config;
    uint64_t sample_period;       /* period (or frequency when freq bit set) */
    uint64_t sample_type;
    uint64_t read_format;
    uint32_t wakeup_events;
    uint32_t attr_flags;          /* attr bitfield at offset 40 */
    uint8_t disabled, enabled, sampling, freq;
    int target_pid;
    uint32_t id;
    struct perf_obj *leader;
    struct perf_obj *members[PERF_MAX_EVENTS];
    int nmembers;
    uint64_t reset_base;
    uint64_t last_sample;
    uint64_t time_enabled, time_running, last_tick;
    uint8_t *mmap_mem;
    uint32_t mmap_len, mmap_phys;
    uint64_t data_head, data_tail;
    uint32_t data_size;
} perf_obj_t;
static perf_obj_t g_perf[PERF_MAX_EVENTS];
static uint32_t g_perf_next_id = 1;
static uint64_t perf_now_ns(void) { return (uint64_t)event_now_ns(1); }

static uint64_t perf_value(perf_obj_t *o)
{
    task_struct_t *t = (o->target_pid > 0) ? find_task_by_pid((uint32_t)o->target_pid) : current;
    if (!t) return 0;
    uint64_t ticks = (uint64_t)t->uticks + t->sticks;
    if (o->type == 0) {          /* PERF_TYPE_HARDWARE: synthetic counters */
        uint64_t scale = 100000;
        switch (o->config) {
        case 1: scale = 50000; break;       /* instructions */
        case 2: scale = 20000; break;       /* cache refs */
        case 3: scale = 2000; break;        /* cache misses */
        case 4: scale = 10000; break;       /* branches */
        case 5: scale = 1000; break;        /* branch misses */
        default: scale = 100000; break;
        }
        return ticks * scale + o->config;
    }
    if (o->type == 1) {          /* software events */
        switch (o->config) {
        case 0: case 1: return ticks * 10000000ULL; /* cpu/task clock ns */
        case 2: return t->perf_pf_minor + t->perf_pf_major;
        case 3: return t->perf_ctx_switches;
        case 4: return 0;        /* cpu migrations: single CPU */
        case 5: return t->perf_pf_minor;
        case 6: return t->perf_pf_major;
        case 7: case 8: return 0; /* alignment/emulation faults */
        case 9: return 0;        /* dummy */
        default: return ticks;
        }
    }
    return ticks * 1000 + o->config;   /* raw/other: deterministic activity */
}

static void perf_write_ring(perf_obj_t *o, const uint8_t *rec, uint32_t len)
{
    if (!o->mmap_mem || !o->data_size) return;
    /* Userspace publishes its consumed position in data_tail. */
    o->data_tail = *(uint64_t *)(o->mmap_mem + 1032);
    if (o->data_head - o->data_tail + len > o->data_size) return;
    uint32_t off = (uint32_t)(o->data_head % o->data_size);
    for (uint32_t i = 0; i < len; i++)
        o->mmap_mem[PERF_PAGE_SIZE + ((off + i) % o->data_size)] = rec[i];
    o->data_head += len;
    *(uint64_t *)(o->mmap_mem + 1024) = o->data_head;
}

static void perf_emit_sample(perf_obj_t *o, uint64_t period)
{
    uint8_t rec[256];
    memset(rec, 0, sizeof(rec));
    uint32_t off = 8;
    task_struct_t *t = (o->target_pid > 0) ? find_task_by_pid((uint32_t)o->target_pid) : current;
    if (o->sample_type & (1ULL << 0)) {      /* IP */
        uint64_t ip = t ? (uint64_t)t->eip : 0;
        memcpy(rec + off, &ip, 8); off += 8;
    }
    if (o->sample_type & (1ULL << 1)) {      /* TID */
        uint32_t pid = t ? t->tgid : 0, tid = t ? t->pid : 0;
        memcpy(rec + off, &pid, 4); off += 4;
        memcpy(rec + off, &tid, 4); off += 4;
    }
    if (o->sample_type & (1ULL << 2)) {      /* TIME */
        uint64_t ns = perf_now_ns();
        memcpy(rec + off, &ns, 8); off += 8;
    }
    if (o->sample_type & (1ULL << 3)) off += 8; /* ADDR */
    if (o->sample_type & (1ULL << 6)) {      /* ID */
        memcpy(rec + off, &o->id, 8); off += 8;
    }
    if (o->sample_type & (1ULL << 7)) {      /* CPU */
        uint32_t cpu = 0, res = 0;
        memcpy(rec + off, &cpu, 4); off += 4;
        memcpy(rec + off, &res, 4); off += 4;
    }
    if (o->sample_type & (1ULL << 8)) {      /* PERIOD */
        memcpy(rec + off, &period, 8); off += 8;
    }
    while (off & 7u) rec[off++] = 0;
    uint32_t type = 9;                        /* PERF_RECORD_SAMPLE */
    uint16_t misc = 2;                        /* PERF_RECORD_MISC_USER */
    uint16_t size = (uint16_t)off;
    memcpy(rec + 0, &type, 4);
    memcpy(rec + 4, &misc, 2);
    memcpy(rec + 6, &size, 2);
    perf_write_ring(o, rec, off);
}

void perf_timer_tick(void)
{
    uint64_t now = perf_now_ns();
    for (int i = 0; i < PERF_MAX_EVENTS; i++) {
        perf_obj_t *o = &g_perf[i];
        if (!o->used) continue;
        if (o->enabled) {
            if (o->last_tick) {
                uint64_t dt = now - o->last_tick;
                o->time_enabled += dt;
                o->time_running += dt;
            }
            o->last_tick = now;
        }
        if (!o->enabled || !o->sampling) continue;
        uint64_t period = o->sample_period;
        if (o->freq && period) period = 1000000000ULL / period;
        if (period == 0) continue;
        uint64_t val = perf_value(o);
        uint64_t guard = 0;
        while (val >= o->last_sample + period && guard++ < 64) {
            o->last_sample += period;
            perf_emit_sample(o, period);
        }
    }
}

static void perf_set_enabled(perf_obj_t *o, int on)
{
    if (!o) return;
    o->enabled = on ? 1 : 0;
    o->last_tick = on ? perf_now_ns() : 0;
    for (int i = 0; i < o->nmembers; i++)
        perf_set_enabled(o->members[i], on);
}

static void perf_close_obj(perf_obj_t *o)
{
    if (!o) return;
    if (o->mmap_mem) {
        page_free(o->mmap_mem);
        o->mmap_mem = NULL;
    }
    memset(o, 0, sizeof(*o));
}

static int perf_read_values(perf_obj_t *o, void *ubuf, size_t count)
{
    uint64_t vals[2 * (PERF_MAX_EVENTS + 1) + 4];
    uint64_t *p = vals;
    uint64_t rf = o->read_format;
    int group = (rf & 8) != 0;
    uint64_t now = perf_now_ns();
    if (o->enabled && o->last_tick) {
        o->time_enabled += now - o->last_tick;
        o->time_running += now - o->last_tick;
        o->last_tick = now;
    }
    int n = 1;
    if (group) {
        n = 1 + o->nmembers;
        *p++ = (uint64_t)n;
    }
    if (rf & 1) *p++ = o->time_enabled;
    if (rf & 2) *p++ = o->time_running;
    uint64_t v = perf_value(o) - o->reset_base;
    *p++ = v;
    if (rf & 4) { uint64_t id = o->id; *p++ = id; }
    if (group) {
        for (int i = 0; i < o->nmembers; i++) {
            perf_obj_t *m = o->members[i];
            uint64_t mv = perf_value(m) - m->reset_base;
            *p++ = mv;
            if (rf & 4) { uint64_t id = m->id; *p++ = id; }
        }
    }
    size_t bytes = (size_t)(p - vals) * 8;
    if (count < bytes) return -EINVAL;
    memcpy(ubuf, vals, bytes);
    return (int)bytes;
}

int event_read(void *obj, int type, void *buf, size_t count, int nonblock)
{
    if (type == EVENT_TYPE_EVENTFD) {
        eventfd_obj_t *e = (eventfd_obj_t *)obj;
        if (count < 8) return -EINVAL;
        for (;;) {
            if (e->count > 0) break;
            if (nonblock) return -EAGAIN;
            if (signal_pending_deliverable(current)) return -EINTR;
            sleep_on(&e->wq);
        }
        uint64_t v = (e->flags & EFD_SEMAPHORE) ? 1 : e->count;
        e->count -= v;
        e->seq++;
        memcpy(buf, &v, 8);
        wake_up(&e->wq);
        wake_up(&select_wq);
        return 8;
    }
    if (type == EVENT_TYPE_PERF) {
        perf_obj_t *pf = (perf_obj_t *)obj;
        if (count < 8) return -EINVAL;
        return perf_read_values(pf, buf, count);
    }
    if (type == EVENT_TYPE_BPF) return -EINVAL;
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
                switch (si.si_code) {
                case -1: /* SI_QUEUE: pid, uid, sigval */
                    sf.ssi_pid = fx[0]; sf.ssi_uid = fx[1];
                    sf.ssi_int = (int32_t)fx[2];
                    sf.ssi_ptr = (uint32_t)fx[2];
                    break;
                case -2: /* SI_TIMER: tid, overrun, sigval */
                    sf.ssi_tid = fx[0];
                    sf.ssi_overrun = fx[1];
                    sf.ssi_int = (int32_t)fx[2];
                    sf.ssi_ptr = (uint32_t)fx[2];
                    break;
                case -3: /* SI_MESGQ: pid, uid, sigval */
                case -4: /* SI_ASYNCIO */
                    sf.ssi_pid = fx[0]; sf.ssi_uid = fx[1];
                    sf.ssi_int = (int32_t)fx[2];
                    sf.ssi_ptr = (uint32_t)fx[2];
                    break;
                case -5: /* SI_SIGIO: band, fd */
                    sf.ssi_band = fx[0];
                    sf.ssi_fd = fx[1];
                    break;
                case -6: /* SI_TKILL */
                case -7: /* SI_DETHREAD */
                case 0:  /* SI_USER */
                    sf.ssi_pid = fx[0]; sf.ssi_uid = fx[1];
                    break;
                default:
                    if (si.si_code >= 1 && si.si_code <= 6) { /* SI_CHLD */
                        sf.ssi_pid = fx[0]; sf.ssi_uid = fx[1];
                        sf.ssi_status = (int32_t)fx[2];
                        sf.ssi_utime = (uint64_t)fx[3];
                        sf.ssi_stime = (uint64_t)fx[4];
                    }
                    break;
                }
                memcpy(buf, &sf, sizeof(sf));
                return 128;
            }
            if (nonblock) return -EAGAIN;
            if (signal_pending_deliverable(current)) return -EINTR;
            sleep_on(&current->wait);
        }
    }
    if (type == EVENT_TYPE_TIMERFD) {
        timerfd_obj_t *t = (timerfd_obj_t *)obj;
        if (count < 8) return -EINVAL;
        for (;;) {
            if (t->next && event_now_ns(t->clockid) >= t->next) break;
            if (nonblock) return -EAGAIN;
            if (signal_pending_deliverable(current)) return -EINTR;
            sleep_on(&timer_wq);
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
            if (signal_pending_deliverable(current)) return -EINTR;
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
            if (signal_pending_deliverable(current)) return -EINTR;
            sleep_on(&e->wq);
        }
    }
    e->count += v;
    e->seq++;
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
    if (type == EVENT_TYPE_PERF) {
        perf_obj_t *p = (perf_obj_t *)obj;
        if (p && p->mmap_mem) {
            p->data_tail = *(uint64_t *)(p->mmap_mem + 1032);
            if (p->data_head != p->data_tail) return POLLIN;
        }
        return 0;
    }
    if (type == EVENT_TYPE_BPF) return 0;
    if (type == EVENT_TYPE_PIDFD) {
        pidfd_obj_t *p = (pidfd_obj_t *)obj;
        task_struct_t *t = p ? find_task_by_pid(p->tgid) : NULL;
        if (!t || t->state == TASK_ZOMBIE) return POLLIN;
        return 0;
    }
    if (type == EVENT_TYPE_INOTIFY || type == EVENT_TYPE_FANOTIFY) return inotify_poll_obj(obj);
    if (type == EVENT_TYPE_IO_URING) return io_uring_poll_obj(obj);
    if (type == EVENT_TYPE_EPOLL) return 0;
    return 0;
}

void event_close_obj(void *obj, int type)
{
    if (!obj) return;
    if (type == EVENT_TYPE_IO_URING) {
        io_uring_close_obj(obj);
        return;
    }
    if (type == EVENT_TYPE_BPF) {
        extern int bpf_close_obj(void *);
        bpf_close_obj(obj);
        return;
    }
    if (type == EVENT_TYPE_INOTIFY || type == EVENT_TYPE_FANOTIFY) {
        inotify_close_obj(obj);
        return;
    }
    if (type == EVENT_TYPE_MQ) {
        posix_mq_close_handle(obj);
    } else if (type == EVENT_TYPE_EVENTFD || type == EVENT_TYPE_TIMERFD ||
        type == EVENT_TYPE_SIGNALFD || type == EVENT_TYPE_EPOLL ||
        type == EVENT_TYPE_PERF || type == EVENT_TYPE_PIDFD) {
        if (type == EVENT_TYPE_PERF) {
            perf_close_obj((perf_obj_t *)obj);
            return;
        }
        if (type == EVENT_TYPE_EPOLL) {
            epoll_obj_t *e = (epoll_obj_t *)obj;
            list_del(&e->all_node);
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
    INIT_LIST_HEAD(&e->all_node);
    list_add_tail(&e->all_node, &epoll_objs);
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
    if (!fs_fd_valid(epfd)) return -EBADF;
    int type = 0;
    epoll_obj_t *e = (epoll_obj_t *)fs_get_event_object(epfd, &type);
    if (!e || type != EVENT_TYPE_EPOLL) return -EINVAL;
    if (!fs_fd_valid(fd)) return -EBADF;
    if (fd == epfd) return -EINVAL;
    {
        int t2 = 0;
        if (fs_get_event_object(fd, &t2) && t2 == EVENT_TYPE_EPOLL) return -EINVAL;
    }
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
        w->owner_tgid = current ? (int)current->tgid : 0;
        w->last_seq = 0;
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

static uint64_t event_poll_seq(void *obj, int type)
{
    if (type == EVENT_TYPE_EVENTFD && obj)
        return ((eventfd_obj_t *)obj)->seq;
    return 0;
}

int sys_epoll_wait(int epfd, void *uevents, int maxevents, int timeout)
{
    if (maxevents <= 0 || maxevents > 65536) return -EINVAL;
    if (!uevents || !valid_user_pointer(uevents, (size_t)maxevents * sizeof(struct epoll_event_x)))
        return -EFAULT;
    if (!fs_fd_valid(epfd)) return -EBADF;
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
                uint64_t seq = 0;
                {
                    int t2 = 0;
                    void *o2 = fs_get_event_object(w->fd, &t2);
                    if (o2) seq = event_poll_seq(o2, t2);
                }
                int deliver = ready && (!w->last_ready || seq != w->last_seq);
                w->last_ready = ready;
                if (deliver) w->last_seq = seq;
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
        if (signal_pending_deliverable(current)) return -EINTR;
        sleep_on(&select_wq);
    }
}
int sys_epoll_pwait(int epfd, void *events, int maxevents, int timeout,
                    const void *sigmask)
{
    (void)sigmask;
    return sys_epoll_wait(epfd, events, maxevents, timeout);
}

void epoll_notify_close(int fd)
{
    int tgid = current ? (int)current->tgid : 0;
    list_head_t *op, *on;
    list_for_each_safe(op, on, &epoll_objs) {
        epoll_obj_t *e = list_entry(op, epoll_obj_t, all_node);
        list_head_t *wp, *wn;
        list_for_each_safe(wp, wn, &e->watches) {
            epoll_watch_t *w = list_entry(wp, epoll_watch_t, node);
            if (w->fd == fd && w->owner_tgid == tgid) {
                list_del(&w->node);
                kfree(w);
            }
        }
    }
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

static int timerfd_read_its(void *unew, struct linux_itimerspec64 *out, int is64)
{
    if (!unew) return -EFAULT;
    if (is64) {
        if (!valid_user_pointer(unew, sizeof(*out))) return -EFAULT;
        if (copy_from_user(out, unew, sizeof(*out)) < 0) return -EFAULT;
    } else {
        if (!valid_user_pointer(unew, 16)) return -EFAULT;
        struct { int32_t sec, nsec; } it[2];
        if (copy_from_user(it, unew, sizeof(it)) < 0) return -EFAULT;
        out->it_interval.tv_sec = it[0].sec;
        out->it_interval.tv_nsec = it[0].nsec;
        out->it_value.tv_sec = it[1].sec;
        out->it_value.tv_nsec = it[1].nsec;
    }
    return 0;
}

static int timerfd_write_its(void *uold,
                             const struct linux_itimerspec64 *in, int is64)
{
    if (!uold) return 0;
    if (is64) {
        if (!valid_user_pointer(uold, sizeof(*in))) return -EFAULT;
        return copy_to_user(uold, in, sizeof(*in)) < 0 ? -EFAULT : 0;
    }
    if (!valid_user_pointer(uold, 16)) return -EFAULT;
    struct { int32_t sec, nsec; } it[2];
    it[0].sec = (int32_t)in->it_interval.tv_sec;
    it[0].nsec = (int32_t)in->it_interval.tv_nsec;
    it[1].sec = (int32_t)in->it_value.tv_sec;
    it[1].nsec = (int32_t)in->it_value.tv_nsec;
    return copy_to_user(uold, it, sizeof(it)) < 0 ? -EFAULT : 0;
}

static int timerfd_settime_common(int fd, int flags, void *unew, void *uold,
                                  int is64)
{
    timerfd_obj_t *t;
    if (flags & ~0x03) return -EINVAL;
    int r = timerfd_clear_get(fd, &t);
    if (r < 0) return r;
    if (!unew) return -EFAULT;
    struct linux_itimerspec64 ns;
    r = timerfd_read_its(unew, &ns, is64);
    if (r < 0) return r;
    if (ns.it_interval.tv_sec < 0 || ns.it_interval.tv_nsec < 0 ||
        ns.it_interval.tv_nsec >= 1000000000LL ||
        ns.it_value.tv_sec < 0 || ns.it_value.tv_nsec < 0 ||
        ns.it_value.tv_nsec >= 1000000000LL)
        return -EINVAL;
    uint64_t now = event_now_ns(t->clockid);
    struct linux_itimerspec64 os;
    memset(&os, 0, sizeof(os));
    os.it_interval.tv_sec = (int64_t)(t->interval / 1000000000ULL);
    os.it_interval.tv_nsec = (int64_t)(t->interval % 1000000000ULL);
    if (t->next) {
        uint64_t rem = t->next > now ? t->next - now : 0;
        os.it_value.tv_sec = (int64_t)(rem / 1000000000ULL);
        os.it_value.tv_nsec = (int64_t)(rem % 1000000000ULL);
    }
    uint64_t iv = (uint64_t)ns.it_interval.tv_sec * 1000000000ULL +
                  (uint64_t)ns.it_interval.tv_nsec;
    uint64_t vv = (uint64_t)ns.it_value.tv_sec * 1000000000ULL +
                  (uint64_t)ns.it_value.tv_nsec;
    if (uold) {
        r = timerfd_write_its(uold, &os, is64);
        if (r < 0) return r;
    }
    t->interval = iv;
    t->next = vv ? (((flags & 0x01) ? vv : now + vv)) : 0;
    wake_up(&timer_wq);
    wake_up(&select_wq);
    return 0;
}

int sys_timerfd_settime(int fd, int flags, void *unew, void *uold)
{
    return timerfd_settime_common(fd, flags, unew, uold, 0);
}

int sys_timerfd_settime64(int fd, int flags, void *unew, void *uold)
{
    return timerfd_settime_common(fd, flags, unew, uold, 1);
}

static int timerfd_gettime_common(int fd, void *uval, int is64)
{
    timerfd_obj_t *t;
    int r = timerfd_clear_get(fd, &t);
    if (r < 0) return r;
    if (!uval) return -EFAULT;
    uint64_t now = event_now_ns(t->clockid);
    uint64_t rem = t->next > now ? t->next - now : 0;
    struct linux_itimerspec64 os;
    os.it_interval.tv_sec = (int64_t)(t->interval / 1000000000ULL);
    os.it_interval.tv_nsec = (int64_t)(t->interval % 1000000000ULL);
    os.it_value.tv_sec = (int64_t)(rem / 1000000000ULL);
    os.it_value.tv_nsec = (int64_t)(rem % 1000000000ULL);
    return timerfd_write_its(uval, &os, is64);
}

int sys_timerfd_gettime(int fd, void *uval)
{
    return timerfd_gettime_common(fd, uval, 0);
}

int sys_timerfd_gettime64(int fd, void *uval)
{
    return timerfd_gettime_common(fd, uval, 1);
}


/* ---- signalfd ------------------------------------------------------------- */
static uint64_t signalfd_kernel_mask(uint64_t m)
{
    return m & ~(SIG_BIT(SIGKILL) | SIG_BIT(SIGSTOP));
}

int sys_signalfd4(int fd, void *umask, size_t sigsetsize, int flags)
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
    return sys_signalfd4(fd, umask, sigsetsize, 0);
}

int event_ioctl(void *obj, int type, uint32_t cmd, uint32_t arg)
{
    (void)obj; (void)type; (void)cmd; (void)arg;
    if (type == EVENT_TYPE_BPF) return -ENOTTY;
    if (type != EVENT_TYPE_PERF) return -ENOTTY;
    perf_obj_t *o = (perf_obj_t *)obj;
    if (!o || !o->used) return -EBADF;
    uint32_t nr = cmd & 0xffu;
    int group = (arg & 1u) != 0;
    switch (nr) {
    case 0: /* PERF_EVENT_IOC_ENABLE */
        perf_set_enabled(o, 1);
        if (o->sampling && o->mmap_mem && o->data_size && o->data_head == 0) {
            uint64_t period = o->sample_period;
            if (o->freq && period) period = 1000000000ULL / period;
            if (period) {
                perf_emit_sample(o, period);
                o->last_sample = perf_value(o);
            }
        }
        return 0;
    case 1: /* DISABLE */
        perf_set_enabled(o, 0);
        return 0;
    case 2: /* REFRESH */
        perf_set_enabled(o, 1);
        return 0;
    case 3: /* RESET */
        o->reset_base = perf_value(o);
        o->last_sample = perf_value(o);
        if (group || o->leader == o) {
            for (int i = 0; i < o->nmembers; i++) {
                o->members[i]->reset_base = perf_value(o->members[i]);
                o->members[i]->last_sample = o->members[i]->reset_base;
            }
        }
        return 0;
    case 4: { /* PERIOD */
        uint64_t period = 0;
        if (arg && copy_from_user(&period, (void *)arg, 8) < 0)
            return -EFAULT;
        if (period == 0) return -EINVAL;
        o->sample_period = period;
        o->last_sample = perf_value(o);
        return 0;
    }
    case 5: /* SET_OUTPUT */
        return (int)arg == -1 ? 0 : 0;
    case 6: /* SET_FILTER */
    case 8: /* MODIFY_ATTRIBUTES */
    case 10: /* SET_BPF */
    case 11: /* PAUSE_OUTPUT */
        return 0;
    case 7: /* ID */ {
        uint64_t id = o->id;
        if (!arg || copy_to_user((void *)arg, &id, 8) < 0) return -EFAULT;
        return 0;
    }
    default:
        return -ENOTTY;
    }
}

int event_mmap(void *obj, int type, uint32_t length, uint32_t *phys, uint32_t offset)
{
    if (type == EVENT_TYPE_IO_URING) return io_uring_mmap(obj, length, offset, phys);
    if (type != EVENT_TYPE_PERF) return -1;
    (void)offset;
    perf_obj_t *o = (perf_obj_t *)obj;
    if (!o || !o->used || !phys) return -1;
    if (length < 2 * PERF_PAGE_SIZE || length > PERF_MAX_MMAP ||
        (length & (PERF_PAGE_SIZE - 1)) != 0)
        return -EINVAL;
    if (o->mmap_mem) {
        if (o->mmap_len == length) { *phys = o->mmap_phys; return 0; }
        page_free(o->mmap_mem);
        o->mmap_mem = NULL;
    }
    void *mem = page_alloc(length);
    if (!mem) return -ENOMEM;
    memset(mem, 0, length);
    o->mmap_mem = (uint8_t *)mem;
    o->mmap_len = length;
    o->mmap_phys = VIRT_TO_PHYS(mem);
    o->data_size = length - PERF_PAGE_SIZE;
    o->data_head = 0;
    o->data_tail = 0;
    uint32_t *meta = (uint32_t *)mem;
    meta[0] = 1;                  /* version */
    meta[1] = 0;                  /* compat_version */
    /* data_head at 1024, data_tail at 1032 (u64), data_offset/size at 1040/1044 */
    *(uint64_t *)((uint8_t *)mem + 1024) = 0;
    *(uint64_t *)((uint8_t *)mem + 1032) = 0;
    *(uint32_t *)((uint8_t *)mem + 1040) = PERF_PAGE_SIZE;
    *(uint32_t *)((uint8_t *)mem + 1044) = o->data_size;
    if (o->sampling && o->enabled && o->data_size && o->data_head == 0) {
        uint64_t period = o->sample_period;
        if (o->freq && period) period = 1000000000ULL / period;
        if (period) {
            perf_emit_sample(o, period);
            o->last_sample = perf_value(o);
        }
    }
    *phys = o->mmap_phys;
    return 0;
}

int sys_perf_event_open_legacy(void *attr, int pid, int cpu, int group_fd, unsigned long flags)
{
    if (!attr || !valid_user_pointer(attr, 64)) return -EFAULT;
    if (flags & ~(8UL | 16UL)) return -EINVAL;
    unsigned char raw[128];
    memset(raw, 0, sizeof(raw));
    if (copy_from_user(raw, attr, 64) < 0) return -EFAULT;
    uint32_t type, sz;
    memcpy(&type, raw, 4); memcpy(&sz, raw + 4, 4);
    if (sz < 64) return -EINVAL;
    if (sz > 128) sz = 128;
    if (sz > 64 && copy_from_user(raw + 64, (uint8_t *)attr + 64, sz - 64) < 0)
        return -EFAULT;
    uint64_t config, sample_period, sample_type, read_format, flags_bits;
    memcpy(&config, raw + 8, 8);
    memcpy(&sample_period, raw + 16, 8);
    memcpy(&sample_type, raw + 24, 8);
    memcpy(&read_format, raw + 32, 8);
    memcpy(&flags_bits, raw + 40, 8);
    uint32_t wakeup = 0;
    memcpy(&wakeup, raw + 48, 4);
    if (type > 14) return -EINVAL;
    if (type == 1 && config > 9) return -EINVAL;
    if (type == 0 && config > 9) return -EINVAL;
    if (read_format & ~0x7fULL) return -EINVAL;
    if (pid < -1 || cpu < -1 || cpu > 0) return -EINVAL;
    if (pid > 0) {
        task_struct_t *t = find_task_by_pid((uint32_t)pid);
        if (!t) return -ESRCH;
        if (t != current && !task_capable(current, CAP_SYS_ADMIN) &&
            current->euid != t->uid)
            return -EPERM;
    }
    perf_obj_t *leader = NULL;
    if (group_fd != -1) {
        if (group_fd < 0) return -EINVAL;
        void *obj = fs_get_event_object(group_fd, NULL);
        if (!obj) return -EBADF;
        leader = (perf_obj_t *)obj;
        if (!leader->used || leader->type != type) return -EINVAL;
        if (leader->leader && leader->leader != leader) leader = leader->leader;
        if (leader->nmembers >= PERF_MAX_EVENTS) return -ENOSPC;
        if (pid < 0 || (leader->target_pid > 0 && pid > 0 &&
                        leader->target_pid != (uint32_t)pid))
            return -EINVAL;
    }
    perf_obj_t *o = NULL;
    for (int i = 0; i < PERF_MAX_EVENTS; i++)
        if (!g_perf[i].used) { o = &g_perf[i]; break; }
    if (!o) return -ENOMEM;
    memset(o, 0, sizeof(*o));
    o->used = 1;
    o->type = type;
    o->config = (uint32_t)config;
    o->sample_period = sample_period;
    o->sample_type = sample_type;
    o->read_format = read_format;
    o->wakeup_events = wakeup;
    o->attr_flags = (uint32_t)flags_bits;
    o->disabled = (uint8_t)(flags_bits & 1);
    o->sampling = (sample_period != 0 && (flags_bits & (1ULL << 10) ||
                                          sample_period != 0));
    o->freq = (uint8_t)((flags_bits >> 10) & 1);
    o->target_pid = pid > 0 ? pid : 0;
    o->id = g_perf_next_id++;
    o->leader = leader ? leader : o;
    if (leader) {
        leader->members[leader->nmembers++] = o;
        if (!leader->disabled) o->enabled = 1;  /* inherit group state? */
    }
    if (!o->disabled) {
        o->enabled = 1;
        o->last_tick = perf_now_ns();
    }
    o->last_sample = perf_value(o);
    o->reset_base = 0;
    int oflags = O_RDWR | ((flags & 8UL) ? O_CLOEXEC : 0);
    int fd = fs_alloc_event_fd(o, EVENT_TYPE_PERF, oflags,
                               (flags & 8UL) != 0);
    if (fd < 0) { o->used = 0; return fd; }
    return fd;
}
