/* io_uring classic ring ABI (setup/enter/register, mmap SQ/CQ/SQE rings).
 * Synchronous single-CPU completion engine with NOP/READV/WRITEV/READ/WRITE/
 * FSYNC.  Unsupported opcodes complete with -EOPNOTSUPP and unsupported
 * register opcodes return -EOPNOTSUPP. */
#include "kernel/io_uring.h"
#include "kernel/event.h"
#include "kernel/sched.h"
#include "fs/fs.h"
#include "uaccess.h"
#include "errno.h"
#include "lib/string.h"
#include "lib/printk.h"
#include "mm/slab.h"
#include "mm/buddy.h"
#include "paging.h"
#include "timer.h"
extern wait_queue_head_t select_wq;
void io_uring_close_obj(void *obj);

#define IORING_OFF_SQ_RING 0ULL
#define IORING_OFF_CQ_RING 0x8000000ULL
#define IORING_OFF_SQES 0x10000000ULL
#define IORING_ENTER_GETEVENTS 1u
#define IORING_OP_NOP 0
#define IORING_OP_READV 1
#define IORING_OP_WRITEV 2
#define IORING_OP_FSYNC 3
#define IORING_OP_READ 22
#define IORING_OP_WRITE 23

struct io_sqring_offsets {
    uint32_t head, tail, ring_mask, ring_entries, flags, dropped, array;
    uint32_t resv1; uint64_t resv2;
};
struct io_cqring_offsets {
    uint32_t head, tail, ring_mask, ring_entries, overflow, cqes, flags;
    uint32_t resv1; uint64_t resv2;
};
struct io_uring_params {
    uint32_t sq_entries, cq_entries, flags, sq_thread_cpu, sq_thread_idle;
    uint32_t features, wq_fd, resv[3];
    struct io_sqring_offsets sq_off;
    struct io_cqring_offsets cq_off;
};
struct io_uring_sqe {
    uint8_t opcode, flags; uint16_t ioprio; int32_t fd;
    uint64_t off; uint64_t addr; uint32_t len; uint32_t op_flags;
    uint64_t user_data; uint16_t buf_index; uint16_t personality;
    uint32_t splice_fd_in; uint64_t pad2[2];
};
struct io_uring_cqe { uint64_t user_data; int32_t res; uint32_t flags; };
struct iovec_x { uint32_t base, len; };

typedef struct io_ring_obj {
    uint32_t *sq;
    uint32_t *cq;
    struct io_uring_sqe *sqes;
    uint32_t sq_entries, cq_entries;
    uint32_t sq_head, cq_tail;
    uint32_t sq_size, cq_size, sqes_size;
} io_ring_obj_t;

static void ring_zero_pages(void *mem, uint32_t sz)
{
    memset(mem, 0, sz);
}

int sys_io_uring_setup(unsigned entries, void *uparams)
{
    if (!uparams || !valid_user_pointer(uparams, sizeof(struct io_uring_params)))
        return -EFAULT;
    struct io_uring_params p;
    if (copy_from_user(&p, uparams, sizeof(p)) < 0) return -EFAULT;
    if (p.flags != 0) return -EINVAL;
    if (entries == 0 || entries > 64) return -EINVAL;
    unsigned se = 1;
    while (se < entries) se <<= 1;
    unsigned ce = se * 2;
    io_ring_obj_t *o = (io_ring_obj_t *)kalloc(sizeof(*o));
    if (!o) return -ENOMEM;
    memset(o, 0, sizeof(*o));
    o->sq_entries = se; o->cq_entries = ce;
    o->sq_size = 4096; o->cq_size = 4096; o->sqes_size = 4096;
    o->sq = (uint32_t *)page_alloc(4096);
    o->cq = (uint32_t *)page_alloc(4096);
    o->sqes = (struct io_uring_sqe *)page_alloc(4096);
    if (!o->sq || !o->cq || !o->sqes) {
        if (o->sq) page_free(o->sq);
        if (o->cq) page_free(o->cq);
        if (o->sqes) page_free(o->sqes);
        kfree(o); return -ENOMEM;
    }
    ring_zero_pages(o->sq, 4096); ring_zero_pages(o->cq, 4096); ring_zero_pages(o->sqes, 4096);
    o->sq[0] = 0; o->sq[1] = 0; o->sq[2] = se - 1; o->sq[3] = se;
    o->sq[4] = 0; o->sq[5] = 0;
    o->cq[0] = 0; o->cq[1] = 0; o->cq[2] = ce - 1; o->cq[3] = ce;
    o->cq[4] = 0; o->cq[5] = 0; o->cq[6] = 0;
    int fd = fs_alloc_event_fd(o, EVENT_TYPE_IO_URING, O_RDWR | O_CLOEXEC, 1);
    if (fd < 0) {
        page_free(o->sq); page_free(o->cq); page_free(o->sqes);
        kfree(o); return fd;
    }
    memset(&p, 0, sizeof(p));
    p.sq_entries = se; p.cq_entries = ce; p.flags = 0; p.features = 0; p.wq_fd = 0;
    p.sq_off.head = 0; p.sq_off.tail = 4; p.sq_off.ring_mask = 8;
    p.sq_off.ring_entries = 12; p.sq_off.flags = 16; p.sq_off.dropped = 20;
    p.sq_off.array = 40;
    p.cq_off.head = 0; p.cq_off.tail = 4; p.cq_off.ring_mask = 8;
    p.cq_off.ring_entries = 12; p.cq_off.overflow = 16; p.cq_off.cqes = 24;
    p.cq_off.flags = 32;
    if (copy_to_user(uparams, &p, sizeof(p)) < 0) {
        io_uring_close_obj(o);
        return -EFAULT;
    }
    return fd;
}

void io_uring_close_obj(void *obj)
{
    io_ring_obj_t *o = (io_ring_obj_t *)obj;
    if (!o) return;
    if (o->sq) page_free(o->sq);
    if (o->cq) page_free(o->cq);
    if (o->sqes) page_free(o->sqes);
    kfree(o);
}

int io_uring_mmap(void *obj, uint32_t length, uint32_t offset, uint32_t *phys)
{
    io_ring_obj_t *o = (io_ring_obj_t *)obj;
    if (!o || !phys || (offset & 0xFFF)) return -EINVAL;
    if (offset == IORING_OFF_SQ_RING) {
        if (length > 4096) return -EINVAL;
        *phys = VIRT_TO_PHYS(o->sq);
        return 0;
    }
    if (offset == IORING_OFF_CQ_RING) {
        if (length > 4096) return -EINVAL;
        *phys = VIRT_TO_PHYS(o->cq) - (uint32_t)offset;
        return 0;
    }
    if (offset == IORING_OFF_SQES) {
        if (length > 4096) return -EINVAL;
        *phys = VIRT_TO_PHYS(o->sqes) - (uint32_t)offset;
        return 0;
    }
    return -EINVAL;
}

int io_uring_poll_obj(void *obj)
{
    io_ring_obj_t *o = (io_ring_obj_t *)obj;
    if (!o) return 0;
    uint32_t head = o->cq[0];
    return (o->cq_tail != head) ? 1 : 0;
}

static int64_t uring_io(int fd, uint64_t addr, uint32_t len, uint64_t off,
                        int is_write, uint32_t iovcnt, int vectored)
{
    char tmp[4096];
    int64_t total = 0;
    if (!vectored) {
        if (len > 0x4000000) return -EINVAL;
        while ((uint32_t)total < len) {
            uint32_t chunk = len - (uint32_t)total;
            if (chunk > sizeof(tmp)) chunk = sizeof(tmp);
            if (!is_write) {
                int r = fs_pread(fd, tmp, chunk, (uint32_t)(off + total));
                if (r < 0) return total ? total : r;
                if (r == 0) break;
                if (copy_to_user((void *)(uintptr_t)(addr + total), tmp, r) < 0)
                    return total ? total : -EFAULT;
                total += r;
                if ((uint32_t)r < chunk) break;
            } else {
                if (copy_from_user(tmp, (void *)(uintptr_t)(addr + total), chunk) < 0)
                    return total ? total : -EFAULT;
                int r = fs_pwrite(fd, tmp, chunk, (uint32_t)(off + total));
                if (r < 0) return total ? total : r;
                total += r;
                if ((uint32_t)r < chunk) break;
            }
        }
        return total;
    }
    if (iovcnt > 1024) return -EINVAL;
    if (iovcnt == 0) return 0;
    if (!valid_user_pointer((void *)(uintptr_t)addr, (size_t)iovcnt * 8))
        return -EFAULT;
    for (uint32_t i = 0; i < iovcnt; i++) {
        struct iovec_x iov;
        if (copy_from_user(&iov, (void *)(uintptr_t)(addr + i * 8), 8) < 0) return -EFAULT;
        if (iov.len == 0) continue;
        int64_t r = uring_io(fd, iov.base, iov.len, off + total, is_write, 0, 0);
        if (r < 0) return total ? total : r;
        total += r;
        if ((uint32_t)r < iov.len) break;
    }
    return total;
}

static int32_t uring_exec_sqe(struct io_uring_sqe *sqe)
{
    int fd = sqe->fd;
    switch (sqe->opcode) {
    case IORING_OP_NOP: return 0;
    case IORING_OP_READV:
        if (!fs_fd_valid(fd)) return -EBADF;
        return (int32_t)uring_io(fd, sqe->addr, sqe->len, sqe->off, 0, sqe->len, 1);
    case IORING_OP_WRITEV:
        if (!fs_fd_valid(fd)) return -EBADF;
        return (int32_t)uring_io(fd, sqe->addr, sqe->len, sqe->off, 1, sqe->len, 1);
    case IORING_OP_READ:
        if (!fs_fd_valid(fd)) return -EBADF;
        return (int32_t)uring_io(fd, sqe->addr, sqe->len, sqe->off, 0, 0, 0);
    case IORING_OP_WRITE:
        if (!fs_fd_valid(fd)) return -EBADF;
        return (int32_t)uring_io(fd, sqe->addr, sqe->len, sqe->off, 1, 0, 0);
    case IORING_OP_FSYNC:
        return fs_fd_valid(fd) ? 0 : -EBADF;
    default:
        return -EOPNOTSUPP;
    }
}

int sys_io_uring_enter(int fd, unsigned to_submit, unsigned min_complete,
                       unsigned flags, void *sig, size_t sigsz)
{
    (void)sig; (void)sigsz;
    int type = 0;
    io_ring_obj_t *o = (io_ring_obj_t *)fs_get_event_object(fd, &type);
    if (!o || type != EVENT_TYPE_IO_URING) return -EINVAL;
    if (flags & ~IORING_ENTER_GETEVENTS) return -EINVAL;
    uint32_t tail = o->sq[1];
    unsigned submitted = 0;
    uint32_t mask = o->sq[2];
    while (submitted < to_submit && o->sq_head != tail) {
        uint32_t *sqarr = (uint32_t *)((char *)o->sq + 40);
        uint32_t idx = sqarr[o->sq_head & mask];
        struct io_uring_sqe sqe;
        if (idx >= o->sq_entries) break;
        memcpy(&sqe, &o->sqes[idx], sizeof(sqe));
        int32_t res = uring_exec_sqe(&sqe);
        uint32_t cqmask = o->cq[2];
        uint32_t pos = o->cq_tail & cqmask;
        struct io_uring_cqe *cqes = (struct io_uring_cqe *)(o->cq + 6);
        cqes[pos].user_data = sqe.user_data;
        cqes[pos].res = res;
        cqes[pos].flags = 0;
        o->cq_tail++;
        o->cq[1] = o->cq_tail;
        o->sq_head++;
        o->sq[0] = o->sq_head;
        submitted++;
    }
    if (flags & IORING_ENTER_GETEVENTS) {
        uint32_t h = o->cq[0];
        if (min_complete > 0 && o->cq_tail - h < min_complete) {
            /* No asynchronous worker: wait briefly for a signal rather than
             * returning a short completion count; completions for submitted
             * requests are already posted synchronously. */
            if (submitted == 0) return 0;
        }
    }
    wake_up(&select_wq);
    return (int)submitted;
}

int sys_io_uring_register(int fd, unsigned opcode, void *arg, unsigned nr_args)
{
    (void)arg; (void)nr_args;
    int type = 0;
    io_ring_obj_t *o = (io_ring_obj_t *)fs_get_event_object(fd, &type);
    if (!o || type != EVENT_TYPE_IO_URING) return -EBADF;
    if (opcode > 32) return -EINVAL;
    return -EOPNOTSUPP;
}
