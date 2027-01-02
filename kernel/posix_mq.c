/* POSIX message queues (mq_open/unlink/send/receive/getsetattr). */
#include "kernel/posix_mq.h"
#include "kernel/event.h"
#include "kernel/sched.h"
#include "fs/fs.h"
#include "uaccess.h"
#include "errno.h"
#include "lib/string.h"
#include "lib/printk.h"
#include "mm/slab.h"
#include "timer.h"
extern wait_queue_head_t select_wq;

#define MAX_MQS 32
#define MAX_MSGS 16
#define MAX_MSG_DATA 512

typedef struct mq_msg {
    struct mq_msg *next;
    unsigned prio;
    size_t len;
    unsigned char data[MAX_MSG_DATA];
} mq_msg_t;
typedef struct mq_queue {
    int used, unlinked, refs;
    uint32_t ipc_ns;
    char name[64];
    int maxmsg;
    int msgsize;
    mq_msg_t *head;
    int curmsgs;
    uint32_t uid, gid, mode;
    int notify_active;
    int notify_pid;
    int notify_signo;
    int notify_value;
} mq_queue_t;
typedef struct mq_handle {
    mq_queue_t *q;
    int flags;
} mq_handle_t;
static mq_queue_t queues[MAX_MQS];

static int copy_mq_name(const char *uname, char *out, size_t n)
{
    if (!uname) return -EFAULT;
    for (size_t i = 0; i < n; i++) {
        char c;
        if (copy_from_user(&c, uname + i, 1) < 0) return -EFAULT;
        out[i] = c;
        if (!c) return 0;
    }
    out[n - 1] = 0;
    return -ENAMETOOLONG;
}
static uint32_t mq_ipc_ns(void)
{
    return (current && current->ns) ? current->ns->ipc_ns : 0;
}

static mq_queue_t *find_queue(const char *name)
{
    uint32_t ns = mq_ipc_ns();
    for (int i = 0; i < MAX_MQS; i++)
        if (queues[i].used && !queues[i].unlinked && queues[i].ipc_ns == ns &&
            !strcmp(queues[i].name, name))
            return &queues[i];
    return NULL;
}
static mq_handle_t *get_handle(int fd)
{
    int type = 0;
    mq_handle_t *h = (mq_handle_t *)fs_get_event_object(fd, &type);
    return (h && type == EVENT_TYPE_MQ) ? h : NULL;
}

static int mq_perm(mq_queue_t *q, int want)
{
    if (task_capable(current, CAP_IPC_OWNER)) return 1;
    uint32_t bits;
    if (current->euid == q->uid) bits = (q->mode >> 6) & 7;
    else if (current->egid == q->gid) bits = (q->mode >> 3) & 7;
    else bits = q->mode & 7;
    return (bits & want) == want;
}

int sys_mq_open(const char *uname, int oflag, int mode, void *uattr)
{
    char name[64];
    int r = copy_mq_name(uname, name, sizeof(name));
    if (r < 0) return r;
    if (name[0] != '/' || name[1] == 0) return -EINVAL;
    mq_queue_t *q = find_queue(name);
    if (!(oflag & O_CREAT)) {
        if (!q) return -ENOENT;
    } else if (q && (oflag & O_EXCL)) return -EEXIST;
    if (q) {
        int acc = oflag & O_ACCMODE;
        int want = (acc == O_RDONLY) ? 4 : (acc == O_WRONLY) ? 2 : 6;
        if (!mq_perm(q, want)) return -EACCES;
    }
    if (!q) {
        for (int i = 0; i < MAX_MQS; i++) if (!queues[i].used) { q = &queues[i]; break; }
        if (!q) return -ENFILE;
        memset(q, 0, sizeof(*q));
        q->used = 1; strncpy(q->name, name, sizeof(q->name) - 1);
        q->ipc_ns = mq_ipc_ns();
        q->maxmsg = 10; q->msgsize = 256;
        q->uid = current->uid; q->gid = current->gid; q->mode = (uint32_t)(mode & 0777);
        if (uattr) {
            int32_t a[8];
            if (copy_from_user(a, uattr, sizeof(a)) < 0) return -EFAULT;
            if (a[1] > 0 && a[1] <= MAX_MSGS) q->maxmsg = a[1];
            if (a[2] > 0 && a[2] <= MAX_MSG_DATA) q->msgsize = a[2];
        }
    }
    mq_handle_t *h = (mq_handle_t *)kalloc(sizeof(*h));
    if (!h) return -ENOMEM;
    h->q = q; h->flags = oflag; q->refs++;
    int flags = O_RDWR | ((oflag & O_NONBLOCK) ? O_NONBLOCK : 0);
    int fd = fs_alloc_event_fd(h, EVENT_TYPE_MQ, flags, (oflag & O_CLOEXEC) != 0);
    if (fd < 0) { q->refs--; kfree(h); return fd; }
    return fd;
}
int sys_mq_unlink(const char *uname)
{
    char name[64];
    int r = copy_mq_name(uname, name, sizeof(name));
    if (r < 0) return r;
    mq_queue_t *q = find_queue(name);
    if (!q) return -ENOENT;
    if (!task_capable(current, CAP_IPC_OWNER) && current->uid != q->uid && current->euid != q->uid) return -EPERM;
    q->unlinked = 1;
    return 0;
}
void posix_mq_close_handle(void *handle)
{
    mq_handle_t *h = (mq_handle_t *)handle;
    if (!h) return;
    mq_queue_t *q = h->q;
    if (q && --q->refs <= 0 && q->unlinked) {
        mq_msg_t *m = q->head;
        while (m) { mq_msg_t *n = m->next; kfree(m); m = n; }
        memset(q, 0, sizeof(*q));
    }
    kfree(h);
}
int sys_mq_timedsend(int mqd, const char *umsg, size_t len, unsigned prio, void *timeout)
{
    (void)timeout;
    mq_handle_t *h = get_handle(mqd);
    if (!h) return -EBADF;
    if ((h->flags & O_ACCMODE) == O_RDONLY) return -EBADF;
    if (len > (size_t)h->q->msgsize || len > MAX_MSG_DATA) return -EMSGSIZE;
    if (!umsg || !valid_user_pointer(umsg, len)) return -EFAULT;
    if (h->q->curmsgs >= h->q->maxmsg) {
        if (h->flags & O_NONBLOCK) return -EAGAIN;
        return -EAGAIN;
    }
    mq_msg_t *m = (mq_msg_t *)kalloc(sizeof(*m));
    if (!m) return -ENOMEM;
    memset(m, 0, sizeof(*m));
    m->prio = prio; m->len = len;
    if (copy_from_user(m->data, umsg, len) < 0) { kfree(m); return -EFAULT; }
    mq_msg_t **pp = &h->q->head;
    while (*pp && (*pp)->prio >= prio) pp = &(*pp)->next;
    m->next = *pp; *pp = m; h->q->curmsgs++;
    if (h->q->curmsgs == 1 && h->q->notify_active) {
        int np = h->q->notify_pid, ns = h->q->notify_signo;
        int nv = h->q->notify_value;
        h->q->notify_active = 0;
        struct linux_siginfo si;
        memset(&si, 0, sizeof(si));
        si.si_signo = ns; si.si_errno = 0; si.si_code = -3; /* SI_MESGQ */
        uint32_t *fx = (uint32_t *)si._sifields;
        fx[0] = current->pid; fx[1] = current->uid; fx[2] = (uint32_t)nv;
        (void)send_signal_info((uint32_t)np, ns, &si);
    }
    wake_up(&select_wq);
    return 0;
}
int sys_mq_timedreceive(int mqd, char *umsg, size_t len, unsigned *uprio, void *timeout)
{
    (void)timeout;
    mq_handle_t *h = get_handle(mqd);
    if (!h) return -EBADF;
    if ((h->flags & O_ACCMODE) == O_WRONLY) return -EBADF;
    while (!h->q->head) {
        if (h->flags & O_NONBLOCK) return -EAGAIN;
        if (signal_pending_deliverable(current)) return -EINTR;
        sleep_on(&select_wq);
    }
    mq_msg_t *m = h->q->head;
    h->q->head = m->next; h->q->curmsgs--;
    if (!umsg || !valid_user_pointer(umsg, len)) { kfree(m); return -EFAULT; }
    size_t n = m->len < len ? m->len : len;
    if (n && copy_to_user(umsg, m->data, n) < 0) { kfree(m); return -EFAULT; }
    if (uprio && copy_to_user(uprio, &m->prio, sizeof(m->prio)) < 0) { kfree(m); return -EFAULT; }
    unsigned prio = m->prio; size_t mlen = m->len; (void)prio;
    kfree(m);
    return (int)mlen;
}
int sys_mq_notify(int mqd, void *sigevent)
{
    mq_handle_t *h = get_handle(mqd);
    if (!h) return -EBADF;
    if (!sigevent) { h->q->notify_active = 0; return 0; }
    if (!valid_user_pointer(sigevent, 12)) return -EFAULT;
    int32_t ev[4];
    memset(ev, 0, sizeof(ev));
    if (copy_from_user(ev, sigevent, sizeof(ev)) < 0) return -EFAULT;
    int notify = ev[2], signo = ev[1];
    if (notify == 1) { /* SIGEV_NONE: registration accepted, no signal */
        h->q->notify_active = 0;
        h->q->notify_pid = current->pid;
        h->q->notify_signo = 0;
        return 0;
    }
    if (notify != 0) return -EINVAL; /* SIGEV_SIGNAL; SIGEV_THREAD unsupported */
    if (signo < 1 || signo >= NSIG) return -EINVAL;
    h->q->notify_active = 1;
    h->q->notify_pid = current->pid;
    h->q->notify_signo = signo;
    h->q->notify_value = ev[0];
    return 0;
}
int sys_mq_getsetattr(int mqd, void *unew, void *uold)
{
    mq_handle_t *h = get_handle(mqd);
    if (!h) return -EBADF;
    if (uold) {
        int32_t a[8];
        memset(a, 0, sizeof(a));
        a[0] = (h->flags & O_NONBLOCK) ? O_NONBLOCK : 0;
        a[1] = h->q->maxmsg; a[2] = h->q->msgsize; a[3] = h->q->curmsgs;
        if (copy_to_user(uold, a, sizeof(a)) < 0) return -EFAULT;
    }
    if (unew) {
        int32_t a[8];
        if (copy_from_user(a, unew, sizeof(a)) < 0) return -EFAULT;
        if (a[0] & ~O_NONBLOCK) return -EINVAL;
        h->flags = (h->flags & ~O_NONBLOCK) | (a[0] & O_NONBLOCK);
        if (a[1] > 0 && a[1] <= MAX_MSGS) h->q->maxmsg = a[1];
        if (a[2] > 0 && a[2] <= MAX_MSG_DATA) h->q->msgsize = a[2];
    }
    return 0;
}
