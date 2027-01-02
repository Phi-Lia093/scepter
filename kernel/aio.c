/* Linux i386 AIO ABI (aio_abi.h): per-context event rings and deferred
 * execution in the owner's syscall context (progress on syscall entry and
 * io_getevents), with full positional/vectored I/O and RESFD notification. */
#include "kernel/aio.h"
#include "kernel/sched.h"
#include "kernel/event.h"
#include "fs/fs.h"
#include "uaccess.h"
#include "errno.h"
#include "lib/string.h"
#include "mm/slab.h"
#include "timer.h"
extern wait_queue_head_t select_wq;

#define AIO_MAX_CTX 16
#ifndef ECANCELED
#define ECANCELED 125
#endif
#define AIO_MAX_EVENTS 256
#define AIO_MAX_JOBS 64
#define AIO_MAX_IOV 1024
#define IOCB_FLAG_RESFD 1
#define IOCB_CMD_PREAD 0
#define IOCB_CMD_PWRITE 1
#define IOCB_CMD_FSYNC 2
#define IOCB_CMD_FDSYNC 3
#define IOCB_CMD_NOOP 6
#define IOCB_CMD_PREADV 7
#define IOCB_CMD_PWRITEV 8

/* Exact 64-byte i386 `struct iocb` from linux/aio_abi.h. */
struct iocb_u {
    uint64_t aio_data;
    uint32_t aio_key;
    uint32_t aio_reserved1;
    uint16_t aio_lio_opcode;
    int16_t  aio_reqprio;
    uint32_t aio_fildes;
    uint64_t aio_buf;
    uint64_t aio_nbytes;
    int64_t  aio_offset;
    uint64_t aio_reserved2;
    uint32_t aio_flags;
    uint32_t aio_resfd;
} __attribute__((packed));

struct io_event_x { uint64_t data, obj; int64_t res, res2; } __attribute__((packed));
struct iovec_x { uint32_t base, len; };

typedef struct aio_ctx {
    int used;
    unsigned long id;
    struct io_event_x ev[AIO_MAX_EVENTS];
    int count;
    int jobs;
    uint32_t owner_tgid;
} aio_ctx_t;

typedef struct aio_job {
    int used;
    int running;
    aio_ctx_t *ctx;
    uint32_t iocbp;
    struct iocb_u cb;
    uint32_t owner_tgid;
} aio_job_t;

static aio_ctx_t ctxs[AIO_MAX_CTX];
static aio_job_t jobs[AIO_MAX_CTX][AIO_MAX_JOBS];
static unsigned long next_ctx = 1;

static aio_ctx_t *find_ctx(unsigned long id)
{
    for (int i = 0; i < AIO_MAX_CTX; i++)
        if (ctxs[i].used && ctxs[i].id == id) return &ctxs[i];
    return NULL;
}
static int ctx_index(aio_ctx_t *c)
{
    return (int)(c - ctxs);
}

static int aio_valid_opcode(uint16_t op)
{
    return op == IOCB_CMD_PREAD || op == IOCB_CMD_PWRITE ||
           op == IOCB_CMD_FSYNC || op == IOCB_CMD_FDSYNC ||
           op == IOCB_CMD_NOOP || op == IOCB_CMD_PREADV ||
           op == IOCB_CMD_PWRITEV;
}

/* Validate at submission time; returns 0 or -errno. */
static int aio_validate_iocb(const struct iocb_u *cb)
{
    if (!aio_valid_opcode(cb->aio_lio_opcode)) return -EINVAL;
    if (cb->aio_reserved2 != 0) return -EINVAL;
    if (cb->aio_flags & ~IOCB_FLAG_RESFD) return -EINVAL;
    if (cb->aio_flags & IOCB_FLAG_RESFD) {
        int type = 0;
        void *obj = fs_get_event_object((int)cb->aio_resfd, &type);
        if (!obj || type != EVENT_TYPE_EVENTFD) return -EBADF;
    }
    if (cb->aio_lio_opcode == IOCB_CMD_NOOP) return 0;
    if ((int)cb->aio_fildes < 0 || !fs_fd_valid((int)cb->aio_fildes)) return -EBADF;
    int fl = fs_fd_get_flags((int)cb->aio_fildes);
    if (fl < 0) return -EBADF;
    if (cb->aio_lio_opcode == IOCB_CMD_PREAD ||
        cb->aio_lio_opcode == IOCB_CMD_PREADV) {
        if ((fl & O_ACCMODE) == O_WRONLY) return -EBADF;
    } else if (cb->aio_lio_opcode == IOCB_CMD_PWRITE ||
               cb->aio_lio_opcode == IOCB_CMD_PWRITEV) {
        if ((fl & O_ACCMODE) == O_RDONLY) return -EBADF;
    }
    if (cb->aio_lio_opcode == IOCB_CMD_PREAD ||
        cb->aio_lio_opcode == IOCB_CMD_PWRITE ||
        cb->aio_lio_opcode == IOCB_CMD_PREADV ||
        cb->aio_lio_opcode == IOCB_CMD_PWRITEV) {
        if (cb->aio_offset < 0 || cb->aio_offset > 0xFFFFFFFFLL) return -EINVAL;
        if (cb->aio_nbytes > 0x4000000ULL) return -EINVAL;
    }
    return 0;
}

static int aio_copy_user_to_buf(void *dst, uint64_t uaddr, size_t n)
{
    if (n == 0) return 0;
    if (!valid_user_pointer((const void *)(uintptr_t)uaddr, n)) return -EFAULT;
    return copy_from_user(dst, (const void *)(uintptr_t)uaddr, n) < 0 ? -EFAULT : 0;
}
static int aio_copy_buf_to_user(uint64_t uaddr, const void *src, size_t n)
{
    if (n == 0) return 0;
    if (!valid_user_pointer((void *)(uintptr_t)uaddr, n)) return -EFAULT;
    return copy_to_user((void *)(uintptr_t)uaddr, src, n) < 0 ? -EFAULT : 0;
}

static int64_t aio_pread_chunks(int fd, uint64_t ubuf, size_t n, int64_t off)
{
    char tmp[4096];
    int64_t done = 0;
    while ((size_t)done < n) {
        size_t chunk = n - (size_t)done;
        if (chunk > sizeof(tmp)) chunk = sizeof(tmp);
        int r = fs_pread(fd, tmp, chunk, (uint32_t)(off + done));
        if (r < 0) return done ? done : (int64_t)r;
        if (r == 0) break;
        int e = aio_copy_buf_to_user(ubuf + (uint64_t)done, tmp, (size_t)r);
        if (e < 0) return done ? done : (int64_t)e;
        done += r;
        if ((size_t)r < chunk) break;
    }
    return done;
}
static int64_t aio_pwrite_chunks(int fd, uint64_t ubuf, size_t n, int64_t off)
{
    char tmp[4096];
    int64_t done = 0;
    while ((size_t)done < n) {
        size_t chunk = n - (size_t)done;
        if (chunk > sizeof(tmp)) chunk = sizeof(tmp);
        int e = aio_copy_user_to_buf(tmp, ubuf + (uint64_t)done, chunk);
        if (e < 0) return done ? done : (int64_t)e;
        int r = fs_pwrite(fd, tmp, chunk, (uint32_t)(off + done));
        if (r < 0) return done ? done : (int64_t)r;
        done += r;
        if (r == 0) break;
        if ((size_t)r < chunk) break;
    }
    return done;
}

static int64_t aio_execute_one(const struct iocb_u *cb)
{
    int fd = (int)cb->aio_fildes;
    switch (cb->aio_lio_opcode) {
    case IOCB_CMD_NOOP:
        return 0;
    case IOCB_CMD_FSYNC:
    case IOCB_CMD_FDSYNC:
        return fs_fd_valid(fd) ? 0 : -EBADF;
    case IOCB_CMD_PREAD:
        return aio_pread_chunks(fd, cb->aio_buf, (size_t)cb->aio_nbytes, cb->aio_offset);
    case IOCB_CMD_PWRITE:
        return aio_pwrite_chunks(fd, cb->aio_buf, (size_t)cb->aio_nbytes, cb->aio_offset);
    case IOCB_CMD_PREADV:
    case IOCB_CMD_PWRITEV: {
        uint32_t iovcnt = (uint32_t)cb->aio_nbytes;
        if (iovcnt > AIO_MAX_IOV) return -EINVAL;
        if (iovcnt == 0) return 0;
        if (!valid_user_pointer((const void *)(uintptr_t)cb->aio_buf,
                                (size_t)iovcnt * sizeof(struct iovec_x)))
            return -EFAULT;
        int64_t total = 0, off = cb->aio_offset;
        for (uint32_t i = 0; i < iovcnt; i++) {
            struct iovec_x iov;
            if (copy_from_user(&iov, (const void *)(uintptr_t)(cb->aio_buf + i * 8), 8) < 0)
                return -EFAULT;
            if (iov.len == 0) continue;
            int64_t r = (cb->aio_lio_opcode == IOCB_CMD_PREADV)
                            ? aio_pread_chunks(fd, iov.base, iov.len, off)
                            : aio_pwrite_chunks(fd, iov.base, iov.len, off);
            if (r < 0) return total ? total : r;
            total += r; off += r;
            if ((uint64_t)r < iov.len) break;
        }
        return total;
    }
    default:
        return -EINVAL;
    }
}

static void aio_post_event(aio_ctx_t *c, const struct iocb_u *cb, uint32_t iocbp,
                           int64_t res)
{
    if (c->count >= AIO_MAX_EVENTS) return;
    struct io_event_x *e = &c->ev[c->count++];
    e->data = cb->aio_data;
    e->obj = iocbp;
    e->res = res;
    e->res2 = 0;
    if (cb->aio_flags & IOCB_FLAG_RESFD) {
        extern int event_signal_fd(int fd, uint64_t val);
        event_signal_fd((int)cb->aio_resfd, 1);
    }
    wake_up(&select_wq);
}

/* Execute all queued jobs owned by the current task. */
void aio_progress(void)
{
    if (!current) return;
    for (int ci = 0; ci < AIO_MAX_CTX; ci++) {
        aio_ctx_t *c = &ctxs[ci];
        if (!c->used) continue;
        for (int j = 0; j < AIO_MAX_JOBS; j++) {
            aio_job_t *job = &jobs[ci][j];
            if (!job->used || job->running) continue;
            if (job->owner_tgid != (uint32_t)current->tgid) continue;
            job->running = 1;
            int64_t res = aio_execute_one(&job->cb);
            aio_post_event(c, &job->cb, job->iocbp, res);
            job->used = 0;
            job->running = 0;
            c->jobs--;
        }
    }
}

static int aio_round_nr(unsigned nr)
{
    unsigned n = 1;
    while (n < nr && n < 1024) n <<= 1;
    if (nr > 1024) return 1024;
    return (int)(n < 1 ? 1 : n);
}

int sys_io_setup(unsigned nr, void *uctx)
{
    if (!uctx || !valid_user_pointer(uctx, 4)) return -EFAULT;
    uint32_t zero = 0;
    if (copy_to_user(uctx, &zero, 4) < 0) return -EFAULT;
    if (nr == 0) return -EINVAL;
    nr = (unsigned)aio_round_nr(nr);
    for (int i = 0; i < AIO_MAX_CTX; i++) {
        if (!ctxs[i].used) {
            memset(&ctxs[i], 0, sizeof(ctxs[i]));
            memset(jobs[i], 0, sizeof(jobs[i]));
            ctxs[i].used = 1;
            ctxs[i].id = next_ctx++;
            ctxs[i].owner_tgid = (uint32_t)current->tgid;
            if (copy_to_user(uctx, &ctxs[i].id, 4) < 0) {
                ctxs[i].used = 0;
                return -EFAULT;
            }
            return 0;
        }
    }
    return -EAGAIN;
}

int sys_io_destroy(unsigned long ctx)
{
    aio_ctx_t *c = find_ctx(ctx);
    if (!c) return -EINVAL;
    int ci = ctx_index(c);
    for (int j = 0; j < AIO_MAX_JOBS; j++) jobs[ci][j].used = 0;
    memset(c, 0, sizeof(*c));
    wake_up(&select_wq);
    return 0;
}

int sys_io_submit(unsigned long ctx, long nr, void *uiocbpp)
{
    aio_ctx_t *c = find_ctx(ctx);
    if (!c) return -EINVAL;
    if (nr < 0) return -EINVAL;
    if (nr == 0) return 0;
    if (!uiocbpp || !valid_user_pointer(uiocbpp, (size_t)nr * 4)) return -EFAULT;
    int ci = ctx_index(c);
    int submitted = 0;
    for (long i = 0; i < nr; i++) {
        uint32_t iocbp = 0;
        if (copy_from_user(&iocbp, (char *)uiocbpp + i * 4, 4) < 0)
            return submitted ? submitted : -EFAULT;
        if (!iocbp) continue;
        struct iocb_u cb;
        if (copy_from_user(&cb, (const void *)(uintptr_t)iocbp, sizeof(cb)) < 0)
            return submitted ? submitted : -EFAULT;
        int v = aio_validate_iocb(&cb);
        if (v < 0) return submitted ? submitted : v;
        int slot = -1;
        for (int j = 0; j < AIO_MAX_JOBS; j++)
            if (!jobs[ci][j].used) { slot = j; break; }
        if (slot < 0) return submitted ? submitted : -EAGAIN;
        aio_job_t *job = &jobs[ci][slot];
        memset(job, 0, sizeof(*job));
        job->used = 1;
        job->ctx = c;
        job->iocbp = iocbp;
        job->cb = cb;
        job->owner_tgid = (uint32_t)current->tgid;
        c->jobs++;
        submitted++;
    }
    return submitted;
}

int sys_io_getevents(unsigned long ctx, long min_nr, long nr, void *uevents, void *timeout)
{
    aio_ctx_t *c = find_ctx(ctx);
    if (!c) return -EINVAL;
    if (min_nr < 0 || nr <= 0 || min_nr > nr) return -EINVAL;
    if (!uevents || !valid_user_pointer(uevents, (size_t)nr * sizeof(struct io_event_x)))
        return -EFAULT;
    int32_t ts_sec = 0, ts_nsec = 0;
    if (timeout) {
        if (!valid_user_pointer(timeout, 8)) return -EFAULT;
        struct { int32_t sec, nsec; } ts;
        if (copy_from_user(&ts, timeout, sizeof(ts)) < 0) return -EFAULT;
        if (ts.sec < 0 || ts.nsec < 0 || ts.nsec >= 1000000000) return -EINVAL;
        ts_sec = ts.sec; ts_nsec = ts.nsec;
    }
    uint64_t ticks = 0;
    uint32_t start = timer_get_ticks();
    if (timeout) {
        ticks = (uint64_t)ts_sec * 100ULL + ((uint64_t)ts_nsec + 9999999ULL) / 10000000ULL;
        if (ticks > 0xFFFFFFFEULL) ticks = 0xFFFFFFFEULL;
    }
    aio_progress();
    while (c->count < min_nr) {
        if (timeout && (uint32_t)(timer_get_ticks() - start) >= ticks) break;
        if (signal_pending_deliverable(current))
            return c->count ? (int)c->count : -EINTR;
        sleep_on(&select_wq);
        if (!c->used) return -EINVAL;
        aio_progress();
    }
    long n = c->count < nr ? c->count : nr;
    for (long i = 0; i < n; i++)
        if (copy_to_user((char *)uevents + i * sizeof(struct io_event_x),
                         &c->ev[i], sizeof(struct io_event_x)) < 0)
            return -EFAULT;
    for (long i = n; i < c->count; i++) c->ev[i - n] = c->ev[i];
    c->count -= (int)n;
    return (int)n;
}

int sys_io_cancel(unsigned long ctx, void *iocb, void *event)
{
    aio_ctx_t *c = find_ctx(ctx);
    if (!c) return -EINVAL;
    if (!iocb) return -EINVAL;
    int ci = ctx_index(c);
    uint32_t iocbp = (uint32_t)(uintptr_t)iocb;
    for (int j = 0; j < AIO_MAX_JOBS; j++) {
        aio_job_t *job = &jobs[ci][j];
        if (!job->used || job->iocbp != iocbp) continue;
        struct io_event_x ev;
        memset(&ev, 0, sizeof(ev));
        ev.data = job->cb.aio_data;
        ev.obj = iocbp;
        ev.res = -ECANCELED;
        job->used = 0;
        if (c->jobs > 0) c->jobs--;
        if (event && copy_to_user(event, &ev, sizeof(ev)) < 0) return -EFAULT;
        return 0;
    }
    return -EAGAIN;
}
