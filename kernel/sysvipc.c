/* System V IPC subset: message queues, semaphores and shmget metadata. */
#include "kernel/sysvipc.h"
#include "kernel/sched.h"
#include "uaccess.h"
#include "errno.h"
#include "lib/string.h"
#include "mm/slab.h"
#include "timer.h"
extern wait_queue_head_t select_wq;

#define IPC_CREAT 01000
#define IPC_EXCL 02000
#define IPC_NOWAIT 04000
#define IPC_RMID 0
#define IPC_SET 1
#define IPC_STAT 2
#define IPC_PRIVATE 0
#define MSG_NOERROR 010000
#define SEM_UNDO 0x1000

#define MAXVQ 32
typedef struct vmsg { struct vmsg *next; long type; size_t len; unsigned char *data; } vmsg_t;
typedef struct vmsgq { int used, key, id; vmsg_t *head; } vmsgq_t;
static vmsgq_t vqs[MAXVQ];
static int next_id = 1;
static vmsgq_t *find_vq(int id) { for (int i=0;i<MAXVQ;i++) if (vqs[i].used && vqs[i].id==id) return &vqs[i]; return NULL; }
static vmsgq_t *find_vq_key(int key) { for (int i=0;i<MAXVQ;i++) if (vqs[i].used && vqs[i].key==key) return &vqs[i]; return NULL; }
static vmsgq_t *new_vq(int key) {
    for (int i=0;i<MAXVQ;i++) if (!vqs[i].used) { memset(&vqs[i],0,sizeof(vqs[i])); vqs[i].used=1; vqs[i].key=key; vqs[i].id=next_id++; return &vqs[i]; }
    return NULL;
}
int sys_msgget(int key, int flag) {
    vmsgq_t *q = key == IPC_PRIVATE ? NULL : find_vq_key(key);
    if (q && (flag & IPC_CREAT) && (flag & IPC_EXCL)) return -EEXIST;
    if (!q) { if (key != IPC_PRIVATE && !(flag & IPC_CREAT)) return -ENOENT; q = new_vq(key); }
    if (!q) return -ENOSPC;
    return q->id;
}
int sys_msgsnd(int id, const void *msgp, size_t msgsz, int flag) {
    vmsgq_t *q = find_vq(id); if (!q) return -EINVAL;
    if (!msgp || !valid_user_pointer(msgp, 4 + msgsz)) return -EFAULT;
    long type=0; if (copy_from_user(&type,msgp,4)<0) return -EFAULT;
    if (type <= 0) return -EINVAL;
    vmsg_t *m=(vmsg_t*)kalloc(sizeof(*m)); if (!m) return -ENOMEM;
    memset(m,0,sizeof(*m)); m->type=type; m->len=msgsz;
    if (msgsz) { m->data=(unsigned char*)kalloc(msgsz); if(!m->data){kfree(m);return -ENOMEM;} if(copy_from_user(m->data,(const char*)msgp+4,msgsz)<0){kfree(m->data);kfree(m);return -EFAULT;} }
    m->next=q->head; q->head=m; wake_up(&select_wq); return 0;
}
int sys_msgrcv(int id, void *msgp, size_t msgsz, long msgtyp, int flag) {
    vmsgq_t *q=find_vq(id); if(!q) return -EINVAL;
    if(!msgp || !valid_user_pointer(msgp,4)) return -EFAULT;
    for (;;) {
        vmsg_t **pp=&q->head; vmsg_t *m=NULL;
        while(*pp){ if(msgtyp==0 || msgtyp==(*pp)->type || (msgtyp<0 && (*pp)->type<=-msgtyp)){m=*pp;break;} pp=&(*pp)->next; }
        if(m){
            if(m->len>msgsz && !(flag & MSG_NOERROR)) return -E2BIG;
            size_t n=m->len<msgsz?m->len:msgsz;
            if(copy_to_user(msgp,&m->type,4)<0) return -EFAULT;
            if(n && copy_to_user((char*)msgp+4,m->data,n)<0) return -EFAULT;
            *pp=m->next; if(m->data)kfree(m->data); kfree(m); wake_up(&select_wq); return (int)n;
        }
        if(flag & IPC_NOWAIT) return -ENOMSG;
        if(current->pending) return -EINTR;
        sleep_on(&select_wq);
    }
}
int sys_msgctl(int id, int cmd, void *buf) {
    vmsgq_t *q=find_vq(id); if(!q) return -EINVAL;
    if(cmd==IPC_RMID){ while(q->head){vmsg_t*m=q->head;q->head=m->next;if(m->data)kfree(m->data);kfree(m);} memset(q,0,sizeof(*q)); return 0; }
    if(cmd==IPC_STAT) { if(!buf||!valid_user_pointer(buf,4))return -EFAULT; int zero[16]; memset(zero,0,sizeof(zero)); if(copy_to_user(buf,zero,sizeof(zero))<0)return -EFAULT; return 0; }
    return 0;
}

#define SEM_MAX 32
#define SEM_NSEM 16
typedef struct vsem { int used, key, id, nsems; int val[SEM_NSEM]; } vsem_t;
static vsem_t vsems[SEM_MAX];
static vsem_t *find_sem(int id){for(int i=0;i<SEM_MAX;i++)if(vsems[i].used&&vsems[i].id==id)return &vsems[i];return NULL;}
int sys_semget(int key, int nsems, int flag) {
    if(nsems<=0||nsems>SEM_NSEM)return -EINVAL;
    for(int i=0;i<SEM_MAX;i++)if(vsems[i].used&&vsems[i].key==key){ if((flag&IPC_CREAT)&&(flag&IPC_EXCL))return -EEXIST; return vsems[i].id; }
    if(key!=IPC_PRIVATE && !(flag&IPC_CREAT)) return -ENOENT;
    for(int i=0;i<SEM_MAX;i++)if(!vsems[i].used){memset(&vsems[i],0,sizeof(vsems[i]));vsems[i].used=1;vsems[i].key=key;vsems[i].id=next_id++;vsems[i].nsems=nsems;return vsems[i].id;}
    return -ENOSPC;
}
static sem_undo_entry_t *sem_undo_for(task_struct_t *task, int semid, int create)
{
    for (int i=0;i<4;i++) if (task->sem_undo[i].used && task->sem_undo[i].semid==semid) return &task->sem_undo[i];
    if (!create) return NULL;
    for (int i=0;i<4;i++) if (!task->sem_undo[i].used) {
        memset(&task->sem_undo[i],0,sizeof(task->sem_undo[i]));
        task->sem_undo[i].used=1; task->sem_undo[i].semid=semid;
        return &task->sem_undo[i];
    }
    return NULL;
}
void sysvipc_sem_exit(struct task_struct *task)
{
    if (!task) return;
    for (int i=0;i<4;i++) {
        sem_undo_entry_t *u=&task->sem_undo[i];
        if (!u->used) continue;
        vsem_t *s=find_sem(u->semid);
        if (s) for (int j=0;j<s->nsems && j<16;j++) s->val[j]+=u->adj[j];
        memset(u,0,sizeof(*u));
    }
    wake_up(&select_wq);
}
static void sem_undo_record(task_struct_t *task, int semid, int num, int op)
{
    sem_undo_entry_t *u=sem_undo_for(task,semid,1);
    if (u && num>=0 && num<16) u->adj[num]-=(int16_t)op;
}
struct sembuf_x { uint16_t num, op, flg; };
int sys_semop(int id, void *usops, unsigned nsops) {
    vsem_t *s=find_sem(id); if(!s)return -EINVAL;
    if(nsops==0 || nsops>64) return nsops==0 ? -EINVAL : -E2BIG;
    if(!usops||!valid_user_pointer(usops,nsops*6))return -EFAULT;
    struct sembuf_x ops[64];
    for(unsigned i=0;i<nsops;i++){
        if(copy_from_user(&ops[i],(char*)usops+i*6,6)<0)return -EFAULT;
        if(ops[i].num>=s->nsems)return -EFBIG;
    }
    for(;;){
        int blocked=0;
        for(unsigned i=0;i<nsops;i++){
            int v=s->val[ops[i].num]; int op=(int16_t)ops[i].op;
            if(op<0 && v+op<0){blocked=1;break;}
        }
        if(blocked){
            int nowait=0;
            for(unsigned i=0;i<nsops;i++) if(ops[i].flg & IPC_NOWAIT) nowait=1;
            if(nowait)return -EAGAIN;
            if(current->pending)return -EINTR;
            sleep_on(&select_wq);
            continue;
        }
        for(unsigned i=0;i<nsops;i++){
            int op=(int16_t)ops[i].op;
            s->val[ops[i].num]+=op;
            if(ops[i].flg & SEM_UNDO) sem_undo_record(current, s->id, ops[i].num, op);
        }
        wake_up(&select_wq);
        return 0;
    }
}
int sys_semctl(int id, int semnum, int cmd, unsigned long arg) {
    vsem_t *s=find_sem(id); if(!s)return -EINVAL;
    if(cmd==IPC_RMID){memset(s,0,sizeof(*s));wake_up(&select_wq);return 0;}
    if(cmd==11){ if(semnum<0||semnum>=s->nsems)return -EINVAL; return current->pid; }
    if(cmd==12){if(semnum<0||semnum>=s->nsems)return -EINVAL;return s->val[semnum];}
    if(cmd==13){ /* GETALL */
        if(semnum!=0) return -EINVAL;
        if(!arg||!valid_user_pointer((void*)arg,s->nsems*sizeof(int)))return -EFAULT;
        for(int i=0;i<s->nsems;i++) if(copy_to_user((int*)arg+i,&s->val[i],sizeof(int))<0)return -EFAULT;
        return 0;
    }
    if(cmd==14||cmd==15) return 0; /* GETNCNT / GETZCNT not tracked */
    if(cmd==16){if(semnum<0||semnum>=s->nsems)return -EINVAL;s->val[semnum]=(int)arg;wake_up(&select_wq);return 0;}
    if(cmd==17){ /* SETALL */
        if(semnum!=0) return -EINVAL;
        if(!arg||!valid_user_pointer((void*)arg,s->nsems*sizeof(int)))return -EFAULT;
        for(int i=0;i<s->nsems;i++){ int v; if(copy_from_user(&v,(int*)arg+i,sizeof(int))<0)return -EFAULT; s->val[i]=v; }
        wake_up(&select_wq); return 0;
    }
    return 0;
}

int sys_shmget(int key, size_t size, int flag) { (void)key;(void)size;(void)flag; return -ENOSYS; }

int sys_ipc_call(int call, int first, int second, int third, void *ptr, long fifth)
{
    (void)fifth;
    switch (call) {
    case 11: return sys_msgsnd(first, ptr, (size_t)second, third);
    case 12: return sys_msgrcv(first, ptr, (size_t)second, (long)third, (int)fifth);
    case 13: return sys_msgget(first, third);
    case 14: return sys_msgctl(first, second, ptr);
    case 2: return sys_semget(first, second, third);
    case 1: return sys_semop(first, ptr, (unsigned)second);
    case 3: return sys_semctl(first, second, third, (unsigned long)ptr);
    case 23: return sys_shmget(first, (size_t)second, third);
    default: return -ENOSYS;
    }
}
