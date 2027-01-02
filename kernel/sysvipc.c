/* System V IPC subset: message queues, semaphores and shmget metadata. */
#include "kernel/sysvipc.h"
#include "kernel/sched.h"
#include "uaccess.h"
#include "errno.h"
#ifndef EIDRM
#define EIDRM 43
#endif
#ifndef ENOMSG
#define ENOMSG 42
#endif
#include "lib/string.h"
#include "mm/slab.h"
#include "mm/buddy.h"
#include "mm/highmem.h"
#include "mm/vma.h"
#include "paging.h"
#include "fs/fs.h"
#include "driver/char/rtc.h"
#include "timer.h"
extern wait_queue_head_t select_wq;

static uint32_t ipc_ns_id(void)
{
    return (current && current->ns) ? current->ns->ipc_ns : 0;
}

#define IPC_CREAT 01000
#define IPC_EXCL 02000
#define IPC_NOWAIT 04000
#define IPC_RMID 0
#define IPC_SET 1
#define IPC_STAT 2
#define IPC_PRIVATE 0
#define MSG_NOERROR 010000
#define MSG_EXCEPT 020000
#define MSG_COPY 040000
#define MSG_STAT 11
#define MSG_STAT_ANY 13
#define MSG_INFO 12
#define IPC_INFO 3
#define SEM_UNDO 0x1000

#define MAXVQ 32
typedef struct vmsg { struct vmsg *next; long type; size_t len; unsigned char *data; } vmsg_t;
typedef struct vmsgq { int used, key, id; uint32_t ipc_ns; vmsg_t *head, *tail; int cbytes, qbytes; uint32_t uid,gid,cuid,cgid,mode,cpid,lspid,lrpid,stime,rtime,ctime; } vmsgq_t;
static vmsgq_t vqs[MAXVQ];
static int next_id = 1;
static uint32_t sysv_now(void){ return clock_realtime_sec(); }
static vmsgq_t *find_vq(int id) { uint32_t ns=ipc_ns_id(); for (int i=0;i<MAXVQ;i++) if (vqs[i].used && vqs[i].id==id && vqs[i].ipc_ns==ns) return &vqs[i]; return NULL; }
static vmsgq_t *find_vq_key(int key) { uint32_t ns=ipc_ns_id(); for (int i=0;i<MAXVQ;i++) if (vqs[i].used && vqs[i].key==key && vqs[i].ipc_ns==ns) return &vqs[i]; return NULL; }
static vmsgq_t *new_vq(int key) {
    for (int i=0;i<MAXVQ;i++) if (!vqs[i].used) { memset(&vqs[i],0,sizeof(vqs[i])); vqs[i].used=1; vqs[i].key=key; vqs[i].id=next_id++; vqs[i].ipc_ns=ipc_ns_id(); vqs[i].qbytes=16384; return &vqs[i]; }
    return NULL;
}
static int vmsg_in_group(uint32_t gid)
{
    if (current->egid == gid) return 1;
    for (uint32_t i = 0; i < current->ngroups; i++)
        if (current->groups[i] == gid) return 1;
    return 0;
}
static int vmsg_perm(vmsgq_t *q, int want)
{
    if (task_capable(current, CAP_IPC_OWNER)) return 1;
    uint32_t bits;
    if (current->euid == q->uid) bits = (q->mode >> 6) & 7;
    else if (vmsg_in_group(q->gid)) bits = (q->mode >> 3) & 7;
    else bits = q->mode & 7;
    return (bits & want) == want;
}
static int vmsg_owner(vmsgq_t *q)
{
    return task_capable(current, CAP_IPC_OWNER) ||
           current->euid == q->uid || current->uid == q->uid;
}
static int vmsg_alloc_msg(vmsgq_t *q, vmsg_t *m)
{
    m->next = NULL;
    if (q->tail) q->tail->next = m; else q->head = m;
    q->tail = m;
    q->cbytes += (int)m->len;
}
static void vmsg_unlink(vmsgq_t *q, vmsg_t *prev, vmsg_t *m)
{
    if (prev) prev->next = m->next; else q->head = m->next;
    if (q->tail == m) q->tail = prev;
    q->cbytes -= (int)m->len;
    if (q->cbytes < 0) q->cbytes = 0;
}
static vmsgq_t *vq_by_index(int idx)
{
    uint32_t ns = ipc_ns_id();
    int rank = 0;
    for (int id = 1; ; id++) {
        vmsgq_t *found = NULL;
        for (int i = 0; i < MAXVQ; i++)
            if (vqs[i].used && vqs[i].ipc_ns == ns && vqs[i].id == id) {
                found = &vqs[i]; break;
            }
        if (!found) {
            if (id > 100000) return NULL;
            continue;
        }
        if (rank++ == idx) return found;
    }
}
static void fill_msg_stat(vmsgq_t *q, unsigned char raw[88], int ipc64)
{
    memset(raw, 0, 88);
    if (ipc64) {
        uint32_t v;
        memcpy(raw, &q->key, 4); memcpy(raw + 4, &q->uid, 4);
        memcpy(raw + 8, &q->gid, 4); memcpy(raw + 12, &q->cuid, 4);
        memcpy(raw + 16, &q->cgid, 4);
        uint16_t m = (uint16_t)q->mode; memcpy(raw + 20, &m, 2);
        v = q->stime; memcpy(raw + 36, &v, 4);
        v = q->rtime; memcpy(raw + 44, &v, 4);
        v = q->ctime; memcpy(raw + 52, &v, 4);
        v = (uint32_t)q->cbytes; memcpy(raw + 60, &v, 4);
        v = (uint32_t)(q->head ? 1 : 0); /* qnum is the real count below */
        int num = 0; for (vmsg_t *m = q->head; m; m = m->next) num++;
        v = (uint32_t)num; memcpy(raw + 64, &v, 4);
        v = (uint32_t)q->qbytes; memcpy(raw + 68, &v, 4);
        v = q->lspid; memcpy(raw + 72, &v, 4);
        v = q->lrpid; memcpy(raw + 76, &v, 4);
    } else {
        uint16_t u;
        memcpy(raw, &q->key, 4);
        u = (uint16_t)q->uid; memcpy(raw + 4, &u, 2);
        u = (uint16_t)q->gid; memcpy(raw + 6, &u, 2);
        u = (uint16_t)q->cuid; memcpy(raw + 8, &u, 2);
        u = (uint16_t)q->cgid; memcpy(raw + 10, &u, 2);
        u = (uint16_t)q->mode; memcpy(raw + 12, &u, 2);
        uint32_t v = q->stime; memcpy(raw + 16, &v, 4);
        v = q->rtime; memcpy(raw + 20, &v, 4);
        v = q->ctime; memcpy(raw + 24, &v, 4);
        v = (uint32_t)q->cbytes; memcpy(raw + 28, &v, 4);
        int num = 0; for (vmsg_t *m = q->head; m; m = m->next) num++;
        v = (uint32_t)num; memcpy(raw + 32, &v, 4);
        v = (uint32_t)q->qbytes; memcpy(raw + 36, &v, 4);
        v = q->lspid; memcpy(raw + 40, &v, 4);
        v = q->lrpid; memcpy(raw + 44, &v, 4);
    }
}

int sys_msgget(int key, int flag) {
    vmsgq_t *q = key == IPC_PRIVATE ? NULL : find_vq_key(key);
    if (q && (flag & IPC_CREAT) && (flag & IPC_EXCL)) return -EEXIST;
    if (!q) {
        if (key != IPC_PRIVATE && !(flag & IPC_CREAT)) return -ENOENT;
        q = new_vq(key);
        if (q) {
            q->uid = current->uid; q->gid = current->gid;
            q->cuid = current->uid; q->cgid = current->gid;
            q->mode = (uint32_t)(flag & 0777); q->cpid = current->pid;
            q->ctime = sysv_now();
        }
    }
    if (!q) return -ENOSPC;
    return q->id;
}

int sys_msgsnd(int id, const void *msgp, size_t msgsz, int flag) {
    vmsgq_t *q = find_vq(id); if (!q) return -EINVAL;
    if (!vmsg_perm(q, 2)) return -EACCES;
    if (flag & ~IPC_NOWAIT) return -EINVAL;
    if (msgsz > 8192) return -EINVAL;
    if (!msgp || !valid_user_pointer(msgp, 4 + msgsz)) return -EFAULT;
    long type = 0;
    if (copy_from_user(&type, msgp, 4) < 0) return -EFAULT;
    if (type <= 0) return -EINVAL;
    if ((int)msgsz > q->qbytes) return -EINVAL;
    vmsg_t *m = (vmsg_t *)kalloc(sizeof(*m));
    if (!m) return -ENOMEM;
    memset(m, 0, sizeof(*m)); m->type = type; m->len = msgsz;
    if (msgsz) {
        m->data = (unsigned char *)kalloc(msgsz);
        if (!m->data) { kfree(m); return -ENOMEM; }
        if (copy_from_user(m->data, (const char *)msgp + 4, msgsz) < 0) {
            kfree(m->data); kfree(m); return -EFAULT;
        }
    }
    while (q->cbytes + (int)msgsz > q->qbytes) {
        if (flag & IPC_NOWAIT) { if (m->data) kfree(m->data); kfree(m); return -EAGAIN; }
        if (signal_pending_deliverable(current)) {
            if (m->data) kfree(m->data); kfree(m); return -EINTR;
        }
        sleep_on(&select_wq);
        if (!find_vq(id)) { if (m->data) kfree(m->data); kfree(m); return -EIDRM; }
    }
    vmsg_alloc_msg(q, m);
    q->lspid = current->pid; q->stime = sysv_now();
    wake_up(&select_wq);
    return 0;
}

int sys_msgrcv(int id, void *msgp, size_t msgsz, long msgtyp, int flag) {
    vmsgq_t *q = find_vq(id); if (!q) return -EINVAL;
    if (!vmsg_perm(q, 4)) return -EACCES;
    if (flag & ~(IPC_NOWAIT | MSG_NOERROR | MSG_EXCEPT | MSG_COPY)) return -EINVAL;
    if ((flag & MSG_COPY) && !(flag & IPC_NOWAIT)) return -EINVAL;
    if ((flag & MSG_EXCEPT) && msgtyp <= 0) return -EINVAL;
    if (msgtyp < 0 && (flag & MSG_EXCEPT)) return -EINVAL;
    if (!msgp || !valid_user_pointer(msgp, 4)) return -EFAULT;
    for (;;) {
        vmsg_t *prev = NULL, *m = NULL, *scan = q->head, *scan_prev = NULL;
        if (flag & MSG_COPY) {
            long idx = 0;
            while (scan) {
                if (idx++ == msgtyp) { m = scan; prev = scan_prev; break; }
                scan_prev = scan; scan = scan->next;
            }
            if (!m) return -ENOMSG;
        } else if (msgtyp == 0) {
            m = q->head;
        } else if (msgtyp > 0) {
            while (scan) {
                if ((flag & MSG_EXCEPT) ? (scan->type != msgtyp) : (scan->type == msgtyp)) {
                    m = scan; prev = scan_prev; break;
                }
                scan_prev = scan; scan = scan->next;
            }
        } else {
            long want = -msgtyp, best = 0x7fffffffL;
            while (scan) {
                if (scan->type <= want && scan->type < best) {
                    best = scan->type; m = scan; prev = scan_prev;
                }
                scan_prev = scan; scan = scan->next;
            }
        }
        if (m) {
            if (m->len > msgsz && !(flag & MSG_NOERROR)) return -E2BIG;
            size_t n = m->len < msgsz ? m->len : msgsz;
            if (copy_to_user(msgp, &m->type, 4) < 0) return -EFAULT;
            if (n && copy_to_user((char *)msgp + 4, m->data, n) < 0) return -EFAULT;
            if (!(flag & MSG_COPY)) {
                vmsg_unlink(q, prev, m);
                if (m->data) kfree(m->data);
                kfree(m);
                q->lrpid = current->pid; q->rtime = sysv_now();
                wake_up(&select_wq);
            }
            return (int)n;
        }
        if (flag & IPC_NOWAIT) return -ENOMSG;
        if (signal_pending_deliverable(current)) return -EINTR;
        sleep_on(&select_wq);
        if (!find_vq(id)) return -EIDRM;
    }
}

int sys_msgctl(int id, int cmd, void *buf) {
    int ipc64 = (cmd & 0x100) != 0;
    int c = cmd & ~0x100;
    if (c == IPC_INFO || c == MSG_INFO) {
        struct { int msgpool, msgmap, msgmax, msgmnb, msgmni, msgssz, msgtql;
                 unsigned short msgseg; } mi;
        memset(&mi, 0, sizeof(mi));
        mi.msgmax = 8192; mi.msgmnb = 16384; mi.msgmni = MAXVQ;
        mi.msgssz = 8; mi.msgtql = 40;
        if (!buf || !valid_user_pointer(buf, sizeof(mi))) return -EFAULT;
        if (copy_to_user(buf, &mi, sizeof(mi)) < 0) return -EFAULT;
        int highest = 0, nmsg = 0;
        for (int i = 0; i < MAXVQ; i++)
            if (vqs[i].used) {
                if (vqs[i].id > highest) highest = vqs[i].id;
                for (vmsg_t *m = vqs[i].head; m; m = m->next) nmsg++;
            }
        return (c == IPC_INFO) ? highest : nmsg;
    }
    vmsgq_t *q = NULL;
    if (c == MSG_STAT || c == MSG_STAT_ANY) {
        q = vq_by_index(id);
        if (!q) return -EINVAL;
    } else {
        q = find_vq(id);
        if (!q) return -EINVAL;
    }
    if (c == IPC_RMID) {
        if (!vmsg_owner(q)) return -EPERM;
        while (q->head) {
            vmsg_t *m = q->head; q->head = m->next;
            if (m->data) kfree(m->data); kfree(m);
        }
        memset(q, 0, sizeof(*q));
        wake_up(&select_wq);
        return 0;
    }
    if (c == IPC_STAT || c == MSG_STAT || c == MSG_STAT_ANY) {
        if (c != MSG_STAT_ANY && !vmsg_perm(q, 4)) return -EACCES;
        unsigned char raw[88]; fill_msg_stat(q, raw, ipc64);
        size_t sz = ipc64 ? 88 : 52;
        if (!buf || !valid_user_pointer(buf, sz)) return -EFAULT;
        if (copy_to_user(buf, raw, sz) < 0) return -EFAULT;
        return (c == IPC_STAT) ? 0 : q->id;
    }
    if (c == IPC_SET) {
        if (!vmsg_owner(q)) return -EPERM;
        unsigned char raw[88]; memset(raw, 0, sizeof(raw));
        size_t sz = ipc64 ? 88 : 52;
        if (!buf || !valid_user_pointer(buf, sz)) return -EFAULT;
        if (copy_from_user(raw, buf, sz) < 0) return -EFAULT;
        uint32_t v; uint16_t m;
        if (ipc64) {
            memcpy(&v, raw + 4, 4); q->uid = v;
            memcpy(&v, raw + 8, 4); q->gid = v;
            memcpy(&m, raw + 20, 2); q->mode = m & 0777;
            memcpy(&v, raw + 68, 4);
        } else {
            uint16_t u;
            memcpy(&u, raw + 4, 2); q->uid = u;
            memcpy(&u, raw + 6, 2); q->gid = u;
            memcpy(&u, raw + 12, 2); q->mode = u & 0777;
            memcpy(&v, raw + 36, 4);
        }
        if (v > 0) {
            if (v > 16384 && !task_capable(current, CAP_SYS_RESOURCE))
                return -EPERM;
            q->qbytes = (int)v;
        }
        q->ctime = sysv_now();
        wake_up(&select_wq);
        return 0;
    }
    return -EINVAL;
}

#define SEM_MAX 32
#define SEM_NSEM 16
#define SEMVMX 32767
#define SEMOPM 32
#define GETPID 11
#define GETVAL 12
#define GETALL 13
#define GETNCNT 14
#define GETZCNT 15
#define SETVAL 16
#define SETALL 17
#define SEM_STAT 18
#define SEM_STAT_ANY 20
#define SEM_INFO 19
#define SEMUNDO 0x1000
#define SEM_UNDO 0x1000
#define IPC_NOWAIT 04000
typedef struct vsem {
    int used, key, id; uint32_t ipc_ns; int nsems; int val[SEM_NSEM];
    uint32_t uid, gid, cuid, cgid, mode, cpid, sempid;
    uint32_t otime, ctime;
    int removed;
} vsem_t;
static vsem_t vsems[SEM_MAX];
extern list_head_t *task_list_head(void);

static vsem_t *find_sem_any(int id)
{
    for (int i = 0; i < SEM_MAX; i++)
        if (vsems[i].used && vsems[i].id == id) return &vsems[i];
    return NULL;
}
static vsem_t *find_sem(int id)
{
    uint32_t ns = ipc_ns_id();
    for (int i = 0; i < SEM_MAX; i++)
        if (vsems[i].used && vsems[i].id == id && vsems[i].ipc_ns == ns)
            return &vsems[i];
    return NULL;
}
static vsem_t *sem_by_index(int idx)
{
    uint32_t ns = ipc_ns_id();
    int rank = 0;
    for (int id = 1; id < 100000; id++) {
        vsem_t *found = NULL;
        for (int i = 0; i < SEM_MAX; i++)
            if (vsems[i].used && vsems[i].ipc_ns == ns && vsems[i].id == id) {
                found = &vsems[i]; break;
            }
        if (!found) continue;
        if (rank++ == idx) return found;
    }
    return NULL;
}
static int vsem_in_group(uint32_t gid)
{
    if (current->egid == gid) return 1;
    for (uint32_t i = 0; i < current->ngroups; i++)
        if (current->groups[i] == gid) return 1;
    return 0;
}
static int vsem_perm(vsem_t *s, int want)
{
    if (task_capable(current, CAP_IPC_OWNER)) return 1;
    uint32_t bits;
    if (current->euid == s->uid) bits = (s->mode >> 6) & 7;
    else if (vsem_in_group(s->gid)) bits = (s->mode >> 3) & 7;
    else bits = s->mode & 7;
    return (bits & want) == want;
}
static int vsem_owner(vsem_t *s)
{
    return task_capable(current, CAP_IPC_OWNER) ||
           current->euid == s->uid || current->uid == s->uid;
}
int sys_semget(int key, int nsems, int flag)
{
    if (nsems <= 0 || nsems > SEM_NSEM) return -EINVAL;
    uint32_t ns = ipc_ns_id();
    for (int i = 0; i < SEM_MAX; i++)
        if (vsems[i].used && vsems[i].key == key && vsems[i].ipc_ns == ns) {
            if ((flag & IPC_CREAT) && (flag & IPC_EXCL)) return -EEXIST;
            if (nsems > vsems[i].nsems) return -EINVAL;
            return vsems[i].id;
        }
    if (key != IPC_PRIVATE && !(flag & IPC_CREAT)) return -ENOENT;
    for (int i = 0; i < SEM_MAX; i++) {
        if (!vsems[i].used) {
            memset(&vsems[i], 0, sizeof(vsems[i]));
            vsems[i].used = 1; vsems[i].key = key; vsems[i].id = next_id++;
            vsems[i].ipc_ns = ipc_ns_id(); vsems[i].nsems = nsems;
            vsems[i].uid = current->uid; vsems[i].gid = current->gid;
            vsems[i].cuid = current->uid; vsems[i].cgid = current->gid;
            vsems[i].mode = (uint32_t)(flag & 0777);
            vsems[i].cpid = current->pid; vsems[i].ctime = sysv_now();
            return vsems[i].id;
        }
    }
    return -ENOSPC;
}
static sem_undo_entry_t *sem_undo_for(task_struct_t *task, int semid, int create)
{
    for (int i = 0; i < 8; i++)
        if (task->sem_undo[i].used && task->sem_undo[i].semid == semid)
            return &task->sem_undo[i];
    if (!create) return NULL;
    for (int i = 0; i < 8; i++)
        if (!task->sem_undo[i].used) {
            memset(&task->sem_undo[i], 0, sizeof(task->sem_undo[i]));
            task->sem_undo[i].used = 1; task->sem_undo[i].semid = semid;
            return &task->sem_undo[i];
        }
    return NULL;
}
void sysvipc_sem_exit(struct task_struct *task)
{
    if (!task) return;
    for (int i = 0; i < 8; i++) {
        sem_undo_entry_t *u = &task->sem_undo[i];
        if (!u->used) continue;
        vsem_t *s = find_sem_any(u->semid);
        if (s && !s->removed)
            for (int j = 0; j < s->nsems && j < SEM_NSEM; j++)
                s->val[j] += u->adj[j];
        memset(u, 0, sizeof(*u));
    }
    wake_up(&select_wq);
}
static void sem_undo_record(task_struct_t *task, int semid, int num, int op)
{
    sem_undo_entry_t *u = sem_undo_for(task, semid, 1);
    if (u && num >= 0 && num < SEM_NSEM) u->adj[num] -= op;
}
static void sem_clear_undo(int semid, int semnum)
{
    list_head_t *pos;
    unsigned long tl_flags = tasklist_lock_irqsave();
    list_for_each(pos, task_list_head()) {
        task_struct_t *t = list_entry(pos, task_struct_t, task_list);
        for (int i = 0; i < 8; i++)
            if (t->sem_undo[i].used && t->sem_undo[i].semid == semid) {
                if (semnum < 0) memset(&t->sem_undo[i], 0, sizeof(t->sem_undo[i]));
                else if (semnum < SEM_NSEM) t->sem_undo[i].adj[semnum] = 0;
            }
    }
    tasklist_unlock_irqrestore(tl_flags);
}
struct sembuf_x { uint16_t num, op, flg; };

static int semop_do(int id, void *usops, unsigned nsops, uint64_t deadline,
                    int has_deadline)
{
    vsem_t *s = find_sem(id);
    if (!s) return -EINVAL;
    if (!vsem_perm(s, 2)) return -EACCES;
    if (nsops == 0) return -EINVAL;
    if (nsops > SEMOPM) return -E2BIG;
    if (!usops || !valid_user_pointer(usops, (size_t)nsops * 6)) return -EFAULT;
    struct sembuf_x ops[SEMOPM];
    for (unsigned i = 0; i < nsops; i++) {
        if (copy_from_user(&ops[i], (char *)usops + i * 6, 6) < 0) return -EFAULT;
        if (ops[i].num >= s->nsems) return -EFBIG;
        if (ops[i].flg & ~(SEM_UNDO | IPC_NOWAIT)) return -EINVAL;
    }
    for (;;) {
        if (s->removed) return -EIDRM;
        int tmp[SEM_NSEM];
        for (int i = 0; i < s->nsems; i++) tmp[i] = s->val[i];
        int blocked = 0, bnum = -1, bzero = 0;
        for (unsigned i = 0; i < nsops; i++) {
            int num = ops[i].num, op = (int16_t)ops[i].op;
            int v = tmp[num];
            if (op < 0) {
                if (v + op < 0) { blocked = 1; bnum = num; bzero = 0; break; }
            } else if (op == 0) {
                if (v != 0) { blocked = 1; bnum = num; bzero = 1; break; }
            } else if (op > 0) {
                if (v + op > SEMVMX) return -ERANGE;
            }
            tmp[num] = v + op;
        }
        if (!blocked) {
            for (int i = 0; i < s->nsems; i++) s->val[i] = tmp[i];
            for (unsigned i = 0; i < nsops; i++)
                if (ops[i].flg & SEM_UNDO)
                    sem_undo_record(current, s->id, ops[i].num, (int16_t)ops[i].op);
            s->sempid = current->pid;
            s->otime = sysv_now();
            wake_up(&select_wq);
            return 0;
        }
        int nowait = 0;
        for (unsigned i = 0; i < nsops; i++)
            if (ops[i].flg & IPC_NOWAIT) nowait = 1;
        if (nowait) return -EAGAIN;
        if (signal_pending_deliverable(current)) return -EINTR;
        if (has_deadline && clock_monotonic_ns() >= deadline) return -EAGAIN;
        current->sem_wait_id = s->id;
        current->sem_wait_num = bnum;
        current->sem_wait_zero = (uint8_t)bzero;
        sleep_on(&select_wq);
        current->sem_wait_id = 0;
        current->sem_wait_num = 0;
        current->sem_wait_zero = 0;
        if (!find_sem(id)) return -EIDRM;
    }
}
int sys_semop(int id, void *usops, unsigned nsops)
{
    return semop_do(id, usops, nsops, 0, 0);
}
int sys_semtimedop_time64(int id, void *usops, unsigned nsops, void *timeout64)
{
    uint64_t deadline = 0;
    int has = 0;
    if (timeout64) {
        struct { int64_t sec, nsec; } ts;
        if (!valid_user_pointer(timeout64, sizeof(ts))) return -EFAULT;
        if (copy_from_user(&ts, timeout64, sizeof(ts)) < 0) return -EFAULT;
        if (ts.sec < 0 || ts.nsec < 0 || ts.nsec >= 1000000000LL) return -EINVAL;
        uint64_t rel = (uint64_t)ts.sec * 1000000000ULL + (uint64_t)ts.nsec;
        deadline = clock_monotonic_ns() + rel;
        has = 1;
    }
    return semop_do(id, usops, nsops, deadline, has);
}
int sys_semtimedop_legacy(int id, void *usops, unsigned nsops, void *timeout)
{
    uint64_t deadline = 0;
    int has = 0;
    if (timeout) {
        struct { int32_t sec, nsec; } ts;
        if (!valid_user_pointer(timeout, sizeof(ts))) return -EFAULT;
        if (copy_from_user(&ts, timeout, sizeof(ts)) < 0) return -EFAULT;
        if (ts.sec < 0 || ts.nsec < 0 || ts.nsec >= 1000000000) return -EINVAL;
        uint64_t rel = (uint64_t)ts.sec * 1000000000ULL + (uint64_t)ts.nsec;
        deadline = clock_monotonic_ns() + rel;
        has = 1;
    }
    return semop_do(id, usops, nsops, deadline, has);
}

static void fill_sem_stat(vsem_t *s, unsigned char raw[80], int ipc64)
{
    memset(raw, 0, 80);
    if (ipc64) {
        uint32_t v = s->key; memcpy(raw, &v, 4);
        memcpy(raw + 4, &s->uid, 4); memcpy(raw + 8, &s->gid, 4);
        memcpy(raw + 12, &s->cuid, 4); memcpy(raw + 16, &s->cgid, 4);
        uint16_t m = (uint16_t)s->mode; memcpy(raw + 20, &m, 2);
        v = s->otime; memcpy(raw + 36, &v, 4);
        v = s->ctime; memcpy(raw + 44, &v, 4);
        uint16_t n = (uint16_t)s->nsems; memcpy(raw + 52, &n, 2);
    } else {
        uint16_t u;
        uint32_t k = (uint32_t)s->key; memcpy(raw, &k, 4);
        u = (uint16_t)s->uid; memcpy(raw + 4, &u, 2);
        u = (uint16_t)s->gid; memcpy(raw + 6, &u, 2);
        u = (uint16_t)s->cuid; memcpy(raw + 8, &u, 2);
        u = (uint16_t)s->cgid; memcpy(raw + 10, &u, 2);
        memcpy(raw + 12, &u, 2);
        uint16_t o = (uint16_t)s->otime; memcpy(raw + 16, &o, 2);
        uint16_t c = (uint16_t)s->ctime; memcpy(raw + 18, &c, 2);
        u = (uint16_t)s->nsems; memcpy(raw + 20, &u, 2);
    }
}
static int sem_nwait(vsem_t *s, int num, int zero)
{
    int n = 0;
    list_head_t *pos;
    unsigned long tl_flags = tasklist_lock_irqsave();
    list_for_each(pos, task_list_head()) {
        task_struct_t *t = list_entry(pos, task_struct_t, task_list);
        if (t->sem_wait_id == s->id && t->sem_wait_num == num &&
            t->sem_wait_zero == (uint8_t)zero)
            n++;
    }
    tasklist_unlock_irqrestore(tl_flags);
    return n;
}
int sys_semctl(int id, int semnum, int cmd, unsigned long arg)
{
    int ipc64 = (cmd & 0x100) != 0;
    int c = cmd & ~0x100;
    if (c == IPC_INFO || c == SEM_INFO) {
        int si[10];
        memset(si, 0, sizeof(si));
        si[1] = SEM_MAX; si[2] = SEM_MAX * SEM_NSEM; si[4] = SEM_NSEM;
        si[5] = SEMOPM; si[6] = 8; si[7] = 20; si[8] = SEMVMX;
        if (!arg || !valid_user_pointer((void *)arg, sizeof(si))) return -EFAULT;
        if (copy_to_user((void *)arg, si, sizeof(si)) < 0) return -EFAULT;
        int highest = 0, used = 0;
        for (int i = 0; i < SEM_MAX; i++)
            if (vsems[i].used) { used++; if (vsems[i].id > highest) highest = vsems[i].id; }
        return (c == IPC_INFO) ? highest : used;
    }
    vsem_t *s = (c == SEM_STAT || c == SEM_STAT_ANY) ? sem_by_index(id) : find_sem(id);
    if (!s) return -EINVAL;
    if (c == IPC_RMID) {
        if (!vsem_owner(s)) return -EPERM;
        sem_clear_undo(s->id, -1);
        s->removed = 1;
        wake_up(&select_wq);
        s->used = 0;
        return 0;
    }
    if (c == SEM_STAT || c == SEM_STAT_ANY) {
        if (c == SEM_STAT && !vsem_perm(s, 4)) return -EACCES;
        unsigned char raw[80]; fill_sem_stat(s, raw, ipc64);
        size_t sz = ipc64 ? 80 : 24;
        if (!arg || !valid_user_pointer((void *)arg, sz)) return -EFAULT;
        if (copy_to_user((void *)arg, raw, sz) < 0) return -EFAULT;
        return s->id;
    }
    if (c == IPC_STAT || c == IPC_SET) {
        if (c == IPC_STAT && !vsem_perm(s, 4)) return -EACCES;
        if (c == IPC_SET && !vsem_owner(s)) return -EPERM;
        unsigned char raw[80]; memset(raw, 0, sizeof(raw));
        size_t sz = ipc64 ? 80 : 24;
        if (!arg || !valid_user_pointer((void *)arg, sz)) return -EFAULT;
        if (c == IPC_STAT) {
            fill_sem_stat(s, raw, ipc64);
            if (copy_to_user((void *)arg, raw, sz) < 0) return -EFAULT;
            return 0;
        }
        if (copy_from_user(raw, (void *)arg, sz) < 0) return -EFAULT;
        if (ipc64) {
            uint32_t v; memcpy(&v, raw + 4, 4); s->uid = v;
            memcpy(&v, raw + 8, 4); s->gid = v;
            uint16_t m; memcpy(&m, raw + 20, 2); s->mode = m & 0777;
        } else {
            uint16_t u;
            memcpy(&u, raw + 4, 2); s->uid = u;
            memcpy(&u, raw + 6, 2); s->gid = u;
            memcpy(&u, raw + 12, 2); s->mode = u & 0777;
        }
        s->ctime = sysv_now();
        return 0;
    }
    if (c == GETPID) {
        if (!vsem_perm(s, 4)) return -EACCES;
        if (semnum < 0 || semnum >= s->nsems) return -EINVAL;
        return (int)s->sempid;
    }
    if (c == GETVAL) {
        if (!vsem_perm(s, 4)) return -EACCES;
        if (semnum < 0 || semnum >= s->nsems) return -EINVAL;
        return s->val[semnum];
    }
    if (c == GETNCNT || c == GETZCNT) {
        if (!vsem_perm(s, 4)) return -EACCES;
        if (semnum < 0 || semnum >= s->nsems) return -EINVAL;
        return sem_nwait(s, semnum, c == GETZCNT);
    }
    if (c == GETALL) {
        if (!vsem_perm(s, 4)) return -EACCES;
        if (!arg || !valid_user_pointer((void *)arg, s->nsems * sizeof(unsigned short)))
            return -EFAULT;
        for (int i = 0; i < s->nsems; i++) {
            unsigned short v = (unsigned short)s->val[i];
            if (copy_to_user((unsigned short *)arg + i, &v, sizeof(v)) < 0)
                return -EFAULT;
        }
        return 0;
    }
    if (c == SETVAL) {
        if (!vsem_perm(s, 2)) return -EACCES;
        if (semnum < 0 || semnum >= s->nsems) return -EINVAL;
        if (arg > SEMVMX) return -ERANGE;
        s->val[semnum] = (int)arg;
        s->sempid = current->pid;
        sem_clear_undo(s->id, semnum);
        s->otime = s->ctime = sysv_now();
        wake_up(&select_wq);
        return 0;
    }
    if (c == SETALL) {
        if (!vsem_perm(s, 2)) return -EACCES;
        if (!arg || !valid_user_pointer((void *)arg, s->nsems * sizeof(unsigned short)))
            return -EFAULT;
        int tmp[SEM_NSEM];
        for (int i = 0; i < s->nsems; i++) {
            unsigned short v;
            if (copy_from_user(&v, (unsigned short *)arg + i, sizeof(v)) < 0)
                return -EFAULT;
            if (v > SEMVMX) return -ERANGE;
            tmp[i] = v;
        }
        for (int i = 0; i < s->nsems; i++) s->val[i] = tmp[i];
        sem_clear_undo(s->id, -1);
        s->sempid = current->pid;
        s->otime = s->ctime = sysv_now();
        wake_up(&select_wq);
        return 0;
    }
    return -EINVAL;
}

#define SHM_MAX_SEGS 16
#define SHM_MAX_PAGES 2048
#define SHM_RDONLY 010000
#define SHM_RND 020000
#define SHM_REMAP 040000
#define SHM_EXEC 0100000
#define SHM_LOCK 11
#define SHM_UNLOCK 12
#define SHM_STAT 13
#define SHM_INFO 14
#define SHM_STAT_ANY 15
#define SHM_DEST 01000
#define SHM_LOCKED 02000
#define SHM_HUGETLB 04000
#define SHM_NORESERVE 010000
typedef struct vshm {
    int used, key, id; uint32_t ipc_ns;
    int rmid, nattch, size, req_size, npages, locked, huge;
    uint32_t pages[SHM_MAX_PAGES];
    uint32_t uid, gid, cuid, cgid, mode, cpid, lpid, atime, dtime, ctime;
} vshm_t;
static vshm_t shms[SHM_MAX_SEGS];
static vshm_t *find_shm_any(int id)
{
    for (int i = 0; i < SHM_MAX_SEGS; i++)
        if (shms[i].used && shms[i].id == id) return &shms[i];
    return NULL;
}
static vshm_t *find_shm(int id)
{
    uint32_t ns = ipc_ns_id();
    for (int i = 0; i < SHM_MAX_SEGS; i++)
        if (shms[i].used && shms[i].id == id && shms[i].ipc_ns == ns)
            return &shms[i];
    return NULL;
}
static vshm_t *find_shm_key(int key)
{
    uint32_t ns = ipc_ns_id();
    for (int i = 0; i < SHM_MAX_SEGS; i++)
        if (shms[i].used && shms[i].key == key && shms[i].ipc_ns == ns)
            return &shms[i];
    return NULL;
}
static vshm_t *shm_by_index(int idx)
{
    uint32_t ns = ipc_ns_id();
    int rank = 0;
    for (int id = 1; id < 100000; id++) {
        vshm_t *found = NULL;
        for (int i = 0; i < SHM_MAX_SEGS; i++)
            if (shms[i].used && shms[i].ipc_ns == ns && shms[i].id == id) {
                found = &shms[i]; break;
            }
        if (!found) continue;
        if (rank++ == idx) return found;
    }
    return NULL;
}
static void shm_free_seg(vshm_t *s)
{
    if (!s) return;
    for (int i = 0; i < SHM_MAX_PAGES; i++)
        if (s->pages[i]) { page_free_phys(s->pages[i]); s->pages[i] = 0; }
    memset(s, 0, sizeof(*s));
}
static uint32_t shm_now(void) { return clock_realtime_sec(); }
static int shm_in_group(uint32_t gid)
{
    if (current->egid == gid) return 1;
    for (uint32_t i = 0; i < current->ngroups; i++)
        if (current->groups[i] == gid) return 1;
    return 0;
}
static int shm_perm(vshm_t *s, int want)
{
    if (task_capable(current, CAP_IPC_OWNER)) return 1;
    uint32_t bits;
    if (current->euid == s->uid) bits = (s->mode >> 6) & 7;
    else if (shm_in_group(s->gid)) bits = (s->mode >> 3) & 7;
    else bits = s->mode & 7;
    return (bits & want) == want;
}
static int shm_owner(vshm_t *s)
{
    return task_capable(current, CAP_IPC_OWNER) ||
           current->euid == s->uid || current->uid == s->uid;
}
int sys_shmget(int key, size_t size, int flag)
{
    if (flag & ~(0777 | IPC_CREAT | IPC_EXCL | SHM_HUGETLB | SHM_NORESERVE))
        return -EINVAL;
    if (flag & SHM_HUGETLB) {
        if (!task_capable(current, CAP_IPC_LOCK)) return -EPERM;
    }
    if (key != IPC_PRIVATE) {
        vshm_t *q = find_shm_key(key);
        if (q) {
            if ((flag & IPC_CREAT) && (flag & IPC_EXCL)) return -EEXIST;
            if (size > (size_t)q->req_size) return -EINVAL;
            return q->id;
        }
        if (!(flag & IPC_CREAT)) return -ENOENT;
    }
    if (size == 0) return -EINVAL;
    uint64_t round = ((uint64_t)size + 4095ULL) & ~4095ULL;
    if (round == 0 || round > (uint64_t)SHM_MAX_PAGES * 4096ULL) return -EINVAL;
    vshm_t *s = NULL;
    for (int i = 0; i < SHM_MAX_SEGS; i++)
        if (!shms[i].used) { s = &shms[i]; break; }
    if (!s) return -ENOSPC;
    memset(s, 0, sizeof(*s));
    s->used = 1; s->key = key; s->id = next_id++; s->ipc_ns = ipc_ns_id();
    s->size = (int)round; s->req_size = (int)size;
    s->npages = (int)(round / 4096);
    s->uid = current->uid; s->gid = current->gid;
    s->cuid = current->uid; s->cgid = current->gid;
    s->mode = (uint32_t)(flag & 0777);
    s->cpid = current->pid; s->lpid = current->pid; s->ctime = shm_now();
    if (flag & SHM_HUGETLB) { s->huge = 1; s->locked = 1; }
    for (int i = 0; i < s->npages; i++) {
        uint64_t ph = page_alloc_user_page();
        if (!ph) { s->npages = i; shm_free_seg(s); return -ENOMEM; }
        s->pages[i] = (uint32_t)ph;
        void *mp = kmap_page(ph);
        if (mp) { memset(mp, 0, 4096); kunmap_page(mp); }
    }
    return s->id;
}
static int shm_attach(int id, uint32_t addr, int flags, uint32_t *out)
{
    vshm_t *s = find_shm(id);
    if (!s || s->rmid) return -EINVAL;
    if (flags & ~(SHM_RDONLY | SHM_RND | SHM_REMAP | SHM_EXEC)) return -EINVAL;
    uint32_t bits;
    if (!task_capable(current, CAP_IPC_OWNER)) {
        if (current->euid == s->uid) bits = (s->mode >> 6) & 7;
        else if (shm_in_group(s->gid)) bits = (s->mode >> 3) & 7;
        else bits = s->mode & 7;
        if (!(bits & 4) || (!(flags & SHM_RDONLY) && !(bits & 2))) return -EACCES;
    }
    uint32_t len = (uint32_t)s->size;
    if (flags & SHM_REMAP) {
        if (!addr || (flags & SHM_RND) || (addr & 0xFFFu)) return -EINVAL;
    } else if (addr) {
        if (flags & SHM_RND) addr &= ~0xFFFu;
        else if (addr & 0xFFFu) return -EINVAL;
    } else {
        addr = vma_find_free_region(current, len, 0);
        if (!addr) return -ENOMEM;
    }
    if (addr + len < addr || addr + len > USER_STACK_TOP) return -EINVAL;
    {
        list_head_t *pos, *tmp;
        list_for_each_safe(pos, tmp, &current->mm->vma_list) {
            vma_t *v = list_entry(pos, vma_t, list);
            if (v->vm_end <= addr || v->vm_start >= addr + len) continue;
            if (!(flags & SHM_REMAP)) return -EINVAL;
            if (v->vm_shm_id) {
                vshm_t *os = find_shm_any(v->vm_shm_id);
                if (os) {
                    if (os->nattch > 0) os->nattch--;
                    os->dtime = shm_now(); os->lpid = current->pid;
                    if (os->rmid && os->nattch == 0) shm_free_seg(os);
                }
            }
            mmu_unmap_user_range(current, v->vm_start, v->vm_end);
            vma_destroy(v);
        }
    }
    uint32_t vmflags = VM_READ | ((flags & SHM_RDONLY) ? 0 : VM_WRITE) |
                       VM_SHARED | ((flags & SHM_EXEC) ? VM_EXEC : 0);
    vma_t *v = vma_create(addr, addr + len, vmflags, VMA_MMAP);
    if (!v) return -ENOMEM;
    v->vm_fd = -1; v->vm_shared = 1; v->vm_shm_id = s->id;
    uint32_t pf = 0x01 | 0x04 | ((flags & SHM_RDONLY) ? 0 : 0x02);
    for (int i = 0; i < s->npages; i++) {
        if (mmu_map_user(current, addr + (uint32_t)i * 4096, s->pages[i], pf) < 0) {
            mmu_unmap_user_range(current, addr, addr + (uint32_t)i * 4096);
            vma_destroy(v);
            return -ENOMEM;
        }
    }
    vma_insert(current, v);
    s->nattch++;
    s->atime = shm_now(); s->lpid = current->pid;
    *out = addr;
    return 0;
}
int sys_shmat(int id, uint32_t addr, int flags, uint32_t *out_addr)
{
    uint32_t a = 0;
    int r = shm_attach(id, addr, flags, &a);
    if (r < 0) return r;
    *out_addr = a;
    return 0;
}
int sys_shmdt(uint32_t addr)
{
    vma_t *v = vma_find(current, addr);
    if (!v || v->vm_start != addr || !v->vm_shm_id) return -EINVAL;
    vshm_t *s = find_shm_any(v->vm_shm_id);
    mmu_unmap_user_range(current, v->vm_start, v->vm_end);
    vma_destroy(v);
    if (s) {
        if (s->nattch > 0) s->nattch--;
        s->dtime = shm_now(); s->lpid = current->pid;
        if (s->rmid && s->nattch == 0) shm_free_seg(s);
    }
    return 0;
}
static void fill_shm_stat(vshm_t *s, unsigned char raw[84], int ipc64)
{
    memset(raw, 0, 84);
    uint32_t mode = (s->mode & 0777) | (s->rmid ? SHM_DEST : 0) |
                    (s->locked ? SHM_LOCKED : 0);
    if (ipc64) {
        uint32_t v = s->key; memcpy(raw, &v, 4);
        memcpy(raw + 4, &s->uid, 4); memcpy(raw + 8, &s->gid, 4);
        memcpy(raw + 12, &s->cuid, 4); memcpy(raw + 16, &s->cgid, 4);
        uint16_t m = (uint16_t)mode; memcpy(raw + 20, &m, 2);
        v = (uint32_t)s->req_size; memcpy(raw + 36, &v, 4);
        v = s->atime; memcpy(raw + 40, &v, 4);
        v = s->dtime; memcpy(raw + 48, &v, 4);
        v = s->ctime; memcpy(raw + 56, &v, 4);
        v = s->cpid; memcpy(raw + 64, &v, 4);
        v = s->lpid; memcpy(raw + 68, &v, 4);
        v = (uint32_t)s->nattch; memcpy(raw + 72, &v, 4);
    } else {
        uint16_t u;
        uint32_t k = (uint32_t)s->key; memcpy(raw, &k, 4);
        u = (uint16_t)s->uid; memcpy(raw + 4, &u, 2);
        u = (uint16_t)s->gid; memcpy(raw + 6, &u, 2);
        u = (uint16_t)s->cuid; memcpy(raw + 8, &u, 2);
        u = (uint16_t)s->cgid; memcpy(raw + 10, &u, 2);
        u = (uint16_t)mode; memcpy(raw + 12, &u, 2);
        uint32_t v = (uint32_t)s->req_size; memcpy(raw + 16, &v, 4);
        v = s->atime; memcpy(raw + 20, &v, 4);
        v = s->dtime; memcpy(raw + 24, &v, 4);
        v = s->ctime; memcpy(raw + 28, &v, 4);
        v = s->cpid; memcpy(raw + 32, &v, 4);
        v = s->lpid; memcpy(raw + 36, &v, 4);
        u = (uint16_t)s->nattch; memcpy(raw + 40, &u, 2);
    }
}
int sys_shmctl(int id, int cmd, void *buf)
{
    int ipc64 = (cmd & 0x100) != 0;
    int c = cmd & ~0x100;
    if (c == IPC_INFO) {
        unsigned long si[9];
        memset(si, 0, sizeof(si));
        si[0] = (unsigned long)SHM_MAX_PAGES * 4096UL;
        si[1] = 1; si[2] = SHM_MAX_SEGS; si[3] = SHM_MAX_PAGES;
        si[4] = (unsigned long)SHM_MAX_SEGS * SHM_MAX_PAGES;
        if (!buf || !valid_user_pointer(buf, sizeof(si))) return -EFAULT;
        if (copy_to_user(buf, si, sizeof(si)) < 0) return -EFAULT;
        int highest = 0;
        for (int i = 0; i < SHM_MAX_SEGS; i++)
            if (shms[i].used && shms[i].id > highest) highest = shms[i].id;
        return highest;
    }
    if (c == SHM_INFO) {
        struct { int used_ids; unsigned long shm_tot, shm_rss, shm_swp;
                 unsigned long swap_attempts, swap_successes; } si;
        memset(&si, 0, sizeof(si));
        for (int i = 0; i < SHM_MAX_SEGS; i++)
            if (shms[i].used) {
                si.used_ids++;
                si.shm_tot += (unsigned long)shms[i].npages;
                si.shm_rss += (unsigned long)shms[i].npages;
            }
        if (!buf || !valid_user_pointer(buf, sizeof(si))) return -EFAULT;
        if (copy_to_user(buf, &si, sizeof(si)) < 0) return -EFAULT;
        return si.used_ids;
    }
    vshm_t *s = (c == SHM_STAT || c == SHM_STAT_ANY) ? shm_by_index(id) : find_shm(id);
    if (!s) return -EINVAL;
    if (c == IPC_RMID) {
        if (!shm_owner(s)) return -EPERM;
        s->rmid = 1;
        s->key = IPC_PRIVATE;
        if (s->nattch == 0) shm_free_seg(s);
        return 0;
    }
    if (c == IPC_STAT || c == SHM_STAT || c == SHM_STAT_ANY) {
        if (c != SHM_STAT_ANY && !shm_perm(s, 4)) return -EACCES;
        unsigned char raw[84]; fill_shm_stat(s, raw, ipc64);
        size_t sz = ipc64 ? 84 : 52;
        if (!buf || !valid_user_pointer(buf, sz)) return -EFAULT;
        if (copy_to_user(buf, raw, sz) < 0) return -EFAULT;
        return (c == IPC_STAT) ? 0 : s->id;
    }
    if (c == IPC_SET) {
        if (!shm_owner(s)) return -EPERM;
        unsigned char raw[84]; memset(raw, 0, sizeof(raw));
        size_t sz = ipc64 ? 84 : 52;
        if (!buf || !valid_user_pointer(buf, sz)) return -EFAULT;
        if (copy_from_user(raw, buf, sz) < 0) return -EFAULT;
        if (ipc64) {
            uint32_t v; memcpy(&v, raw + 4, 4); s->uid = v;
            memcpy(&v, raw + 8, 4); s->gid = v;
            uint16_t m; memcpy(&m, raw + 20, 2); s->mode = m & 0777;
        } else {
            uint16_t u;
            memcpy(&u, raw + 4, 2); s->uid = u;
            memcpy(&u, raw + 6, 2); s->gid = u;
            memcpy(&u, raw + 12, 2); s->mode = u & 0777;
        }
        s->ctime = shm_now(); s->lpid = current->pid;
        return 0;
    }
    if (c == SHM_LOCK) {
        if (!task_capable(current, CAP_IPC_LOCK)) return -EPERM;
        s->locked = 1; s->ctime = shm_now();
        return 0;
    }
    if (c == SHM_UNLOCK) {
        if (!task_capable(current, CAP_IPC_LOCK) && !shm_owner(s)) return -EPERM;
        if (s->huge) return -EPERM;
        s->locked = 0; s->ctime = shm_now();
        return 0;
    }
    return -EINVAL;
}

void sysvipc_shm_fork(int id){ vshm_t *s=find_shm_any(id); if(s)s->nattch++; }
void sysvipc_shm_release_task(struct task_struct *task){
    if(!task||!task->mm)return;
    list_head_t *pos; list_for_each(pos,&task->mm->vma_list){
        vma_t *v=list_entry(pos,vma_t,list);
        if(!v->vm_shm_id)continue;
        vshm_t *s=find_shm_any(v->vm_shm_id);
        if(s){ if(s->nattch>0)s->nattch--; if(s->rmid&&s->nattch==0)shm_free_seg(s); }
    }
}

int sys_ipc_call(int call, int first, int second, int third, void *ptr, long fifth)
{
    int version = (call >> 16) & 0xffff;
    int op = call & 0xffff;
    switch (op) {
    case 1: /* semop */
        return sys_semop(first, ptr, (unsigned)second);
    case 4: /* semtimedop */
        return sys_semtimedop_legacy(first, ptr, (unsigned)second,
                                     (void *)fifth);
    case 2: /* semget(key, nsems, flags) */
        return sys_semget(first, second, third);
    case 3: { /* semctl(semid, semnum, cmd, arg) */
        uint32_t argval = 0;
        if (!ptr || copy_from_user(&argval, ptr, sizeof(argval)) < 0)
            return -EFAULT;
        return sys_semctl(first, second, third, (unsigned long)argval);
    }
    case 11: /* msgsnd */
        return sys_msgsnd(first, ptr, (size_t)second, third);
    case 12: { /* msgrcv */
        if (!ptr) return -EFAULT;
        if (version == 0) {
            struct { uint32_t msgp; long msgtyp; } kludge;
            if (copy_from_user(&kludge, ptr, sizeof(kludge)) < 0)
                return -EFAULT;
            return sys_msgrcv(first, (void *)(uintptr_t)kludge.msgp,
                              (size_t)second, kludge.msgtyp, third);
        }
        return sys_msgrcv(first, (void *)(uintptr_t)second, (size_t)third,
                          fifth, (int)(uintptr_t)ptr);
    }
    case 13: /* msgget(key, flags) */
        return sys_msgget(first, second);
    case 14: /* msgctl */
        return sys_msgctl(first, second, ptr);
    case 21: { /* shmat */
        uint32_t out = 0;
        int r = sys_shmat(first, (uint32_t)(uintptr_t)ptr, second, &out);
        if (r < 0) return r;
        if (!third || copy_to_user((void *)(uintptr_t)third, &out, 4) < 0)
            return -EFAULT;
        return 0;
    }
    case 22: /* shmdt */
        return sys_shmdt((uint32_t)(uintptr_t)ptr);
    case 23: /* shmget */
        return sys_shmget(first, (size_t)second, third);
    case 24: /* shmctl */
        return sys_shmctl(first, second, ptr);
    default:
        return -ENOSYS;
    }
}
