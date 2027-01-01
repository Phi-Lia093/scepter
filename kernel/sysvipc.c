/* System V IPC subset: message queues, semaphores and shmget metadata. */
#include "kernel/sysvipc.h"
#include "kernel/sched.h"
#include "uaccess.h"
#include "errno.h"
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
#define SEM_UNDO 0x1000

#define MAXVQ 32
typedef struct vmsg { struct vmsg *next; long type; size_t len; unsigned char *data; } vmsg_t;
typedef struct vmsgq { int used, key, id; uint32_t ipc_ns; vmsg_t *head; int cbytes, qbytes; uint32_t uid,gid,cuid,cgid,mode,cpid,lspid,lrpid,stime,rtime,ctime; } vmsgq_t;
static vmsgq_t vqs[MAXVQ];
static int next_id = 1;
static uint32_t sysv_now(void){ return rtc_get_real_boot_unix_time() + (uint32_t)(clock_monotonic_ns()/1000000000ULL); }
static vmsgq_t *find_vq(int id) { uint32_t ns=ipc_ns_id(); for (int i=0;i<MAXVQ;i++) if (vqs[i].used && vqs[i].id==id && vqs[i].ipc_ns==ns) return &vqs[i]; return NULL; }
static vmsgq_t *find_vq_key(int key) { uint32_t ns=ipc_ns_id(); for (int i=0;i<MAXVQ;i++) if (vqs[i].used && vqs[i].key==key && vqs[i].ipc_ns==ns) return &vqs[i]; return NULL; }
static vmsgq_t *new_vq(int key) {
    for (int i=0;i<MAXVQ;i++) if (!vqs[i].used) { memset(&vqs[i],0,sizeof(vqs[i])); vqs[i].used=1; vqs[i].key=key; vqs[i].id=next_id++; vqs[i].ipc_ns=ipc_ns_id(); vqs[i].qbytes=16384; return &vqs[i]; }
    return NULL;
}
static int vmsg_perm(vmsgq_t *q, int want)
{
    if (task_capable(current, CAP_IPC_OWNER)) return 1;
    uint32_t bits;
    if (current->euid == q->uid) bits = (q->mode >> 6) & 7;
    else if (current->egid == q->gid) bits = (q->mode >> 3) & 7;
    else bits = q->mode & 7;
    return (bits & want) == want;
}

int sys_msgget(int key, int flag) {
    vmsgq_t *q = key == IPC_PRIVATE ? NULL : find_vq_key(key);
    if (q && (flag & IPC_CREAT) && (flag & IPC_EXCL)) return -EEXIST;
    if (!q) { if (key != IPC_PRIVATE && !(flag & IPC_CREAT)) return -ENOENT; q = new_vq(key);
        if (q) { q->uid=current->uid; q->gid=current->gid; q->cuid=current->uid; q->cgid=current->gid;
                 q->mode=(uint32_t)(flag & 0777); q->cpid=current->pid; q->ctime=sysv_now(); }
    }
    if (!q) return -ENOSPC;
    return q->id;
}
int sys_msgsnd(int id, const void *msgp, size_t msgsz, int flag) {
    vmsgq_t *q = find_vq(id); if (!q) return -EINVAL;
    if (!vmsg_perm(q, 2)) return -EACCES;
    if (!msgp || !valid_user_pointer(msgp, 4 + msgsz)) return -EFAULT;
    long type=0; if (copy_from_user(&type,msgp,4)<0) return -EFAULT;
    if (type <= 0) return -EINVAL;
    if (msgsz > (size_t)q->qbytes) return -EINVAL;
    while (q->cbytes + (int)msgsz > q->qbytes) {
        if (flag & IPC_NOWAIT) return -EAGAIN;
        if (current->pending) return -EINTR;
        sleep_on(&select_wq);
    }
    vmsg_t *m=(vmsg_t*)kalloc(sizeof(*m)); if (!m) return -ENOMEM;
    memset(m,0,sizeof(*m)); m->type=type; m->len=msgsz;
    if (msgsz) { m->data=(unsigned char*)kalloc(msgsz); if(!m->data){kfree(m);return -ENOMEM;} if(copy_from_user(m->data,(const char*)msgp+4,msgsz)<0){kfree(m->data);kfree(m);return -EFAULT;} }
    m->next=q->head; q->head=m; q->cbytes+=(int)msgsz; q->lspid=current->pid; q->stime=sysv_now(); wake_up(&select_wq); return 0;
}
int sys_msgrcv(int id, void *msgp, size_t msgsz, long msgtyp, int flag) {
    vmsgq_t *q=find_vq(id); if(!q) return -EINVAL;
    if (!vmsg_perm(q, 4)) return -EACCES;
    if(!msgp || !valid_user_pointer(msgp,4)) return -EFAULT;
    for (;;) {
        vmsg_t **pp=&q->head; vmsg_t *m=NULL;
        while(*pp){ if(msgtyp==0 || msgtyp==(*pp)->type || (msgtyp<0 && (*pp)->type<=-msgtyp)){m=*pp;break;} pp=&(*pp)->next; }
        if(m){
            if(m->len>msgsz && !(flag & MSG_NOERROR)) return -E2BIG;
            size_t n=m->len<msgsz?m->len:msgsz;
            if(copy_to_user(msgp,&m->type,4)<0) return -EFAULT;
            if(n && copy_to_user((char*)msgp+4,m->data,n)<0) return -EFAULT;
            *pp=m->next; q->cbytes-= (int)m->len; if(q->cbytes<0)q->cbytes=0; q->lrpid=current->pid; q->rtime=sysv_now(); if(m->data)kfree(m->data); kfree(m); wake_up(&select_wq); return (int)n;
        }
        if(flag & IPC_NOWAIT) return -ENOMSG;
        if(current->pending) return -EINTR;
        sleep_on(&select_wq);
    }
}
int sys_msgctl(int id, int cmd, void *buf) {
    int ipc64 = (cmd & 0x100) != 0; int c = cmd & ~0x100;
    vmsgq_t *q=find_vq(id); if(!q) return -EINVAL;
    if(c==IPC_RMID){ if(!task_capable(current, CAP_IPC_OWNER) && current->uid!=(uint32_t)q->uid && current->euid!=(uint32_t)q->uid)return -EPERM; while(q->head){vmsg_t*m=q->head;q->head=m->next;if(m->data)kfree(m->data);kfree(m);} memset(q,0,sizeof(*q)); wake_up(&select_wq); return 0; }
    if(c==IPC_STAT){
        unsigned char raw[88]; memset(raw,0,sizeof(raw));
        size_t sz=ipc64?88:52;
        if(!buf||!valid_user_pointer(buf,sz))return -EFAULT;
        if(ipc64){
            uint32_t v; uint16_t m;
            memcpy(raw,&q->key,4); memcpy(raw+4,&q->uid,4); memcpy(raw+8,&q->gid,4);
            memcpy(raw+12,&q->cuid,4); memcpy(raw+16,&q->cgid,4); m=(uint16_t)q->mode; memcpy(raw+20,&m,2);
            v=q->stime; memcpy(raw+36,&v,4); v=q->rtime; memcpy(raw+44,&v,4); v=q->ctime; memcpy(raw+52,&v,4);
            v=(uint32_t)q->cbytes; memcpy(raw+60,&v,4); v=(uint32_t)(q->cbytes?1:0); memcpy(raw+64,&v,4);
            v=(uint32_t)q->qbytes; memcpy(raw+68,&v,4); v=q->lspid; memcpy(raw+72,&v,4); v=q->lrpid; memcpy(raw+76,&v,4);
        } else {
            uint16_t u; memcpy(raw,&q->key,4); u=(uint16_t)q->uid; memcpy(raw+4,&u,2); u=(uint16_t)q->gid; memcpy(raw+6,&u,2);
            u=(uint16_t)q->cuid; memcpy(raw+8,&u,2); u=(uint16_t)q->cgid; memcpy(raw+10,&u,2); u=(uint16_t)q->mode; memcpy(raw+12,&u,2);
            uint32_t v=q->stime; memcpy(raw+16,&v,4); v=q->rtime; memcpy(raw+20,&v,4); v=q->ctime; memcpy(raw+24,&v,4);
            v=(uint32_t)q->cbytes; memcpy(raw+28,&v,4); v=(uint32_t)(q->cbytes?1:0); memcpy(raw+32,&v,4); v=(uint32_t)q->qbytes; memcpy(raw+36,&v,4);
            v=q->lspid; memcpy(raw+40,&v,4); v=q->lrpid; memcpy(raw+44,&v,4);
            if(sz<52) sz=52;
        }
        if(copy_to_user(buf,raw,sz)<0)return -EFAULT; return 0;
    }
    if(c==IPC_SET){
        if(!task_capable(current, CAP_IPC_OWNER) && current->uid!=(uint32_t)q->uid)return -EPERM;
        unsigned char raw[88]; memset(raw,0,sizeof(raw)); size_t sz=ipc64?88:52;
        if(!buf||!valid_user_pointer(buf,sz))return -EFAULT;
        if(copy_from_user(raw,buf,sz)<0)return -EFAULT;
        uint32_t v; uint16_t m;
        if(ipc64){ memcpy(&v,raw+4,4); q->uid=v; memcpy(&v,raw+8,4); q->gid=v; memcpy(&m,raw+20,2); q->mode=m&0777; memcpy(&v,raw+68,4); if(v>0) q->qbytes=v; }
        else { uint16_t u; memcpy(&u,raw+4,2); q->uid=u; memcpy(&u,raw+6,2); q->gid=u; memcpy(&u,raw+12,2); q->mode=u&0777; memcpy(&v,raw+36,4); if(v>0) q->qbytes=v; }
        q->ctime=sysv_now(); wake_up(&select_wq); return 0;
    }
    return 0;
}

#define SEM_MAX 32
#define SEM_NSEM 16
typedef struct vsem { int used, key, id; uint32_t ipc_ns; int nsems; int val[SEM_NSEM]; uint32_t uid,gid,cuid,cgid,mode,cpid,otime,ctime; } vsem_t;
static vsem_t vsems[SEM_MAX];
static vsem_t *find_sem_any(int id){for(int i=0;i<SEM_MAX;i++)if(vsems[i].used&&vsems[i].id==id)return &vsems[i];return NULL;}
static vsem_t *find_sem(int id){uint32_t ns=ipc_ns_id();for(int i=0;i<SEM_MAX;i++)if(vsems[i].used&&vsems[i].id==id&&vsems[i].ipc_ns==ns)return &vsems[i];return NULL;}
int sys_semget(int key, int nsems, int flag) {
    if(nsems<=0||nsems>SEM_NSEM)return -EINVAL;
    uint32_t ns=ipc_ns_id(); for(int i=0;i<SEM_MAX;i++)if(vsems[i].used&&vsems[i].key==key&&vsems[i].ipc_ns==ns){ if((flag&IPC_CREAT)&&(flag&IPC_EXCL))return -EEXIST; return vsems[i].id; }
    if(key!=IPC_PRIVATE && !(flag&IPC_CREAT)) return -ENOENT;
    for(int i=0;i<SEM_MAX;i++)if(!vsems[i].used){memset(&vsems[i],0,sizeof(vsems[i]));vsems[i].used=1;vsems[i].key=key;vsems[i].id=next_id++;vsems[i].ipc_ns=ipc_ns_id();vsems[i].nsems=nsems;
        vsems[i].uid=current->uid;vsems[i].gid=current->gid;vsems[i].cuid=current->uid;vsems[i].cgid=current->gid;
        vsems[i].mode=(uint32_t)(flag&0777);vsems[i].cpid=current->pid;vsems[i].ctime=sysv_now();return vsems[i].id;}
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
        vsem_t *s=find_sem_any(u->semid);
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
static int vsem_perm(vsem_t *s, int want)
{
    if (task_capable(current, CAP_IPC_OWNER)) return 1;
    uint32_t bits;
    if (current->euid == s->uid) bits = (s->mode >> 6) & 7;
    else if (current->egid == s->gid) bits = (s->mode >> 3) & 7;
    else bits = s->mode & 7;
    return (bits & want) == want;
}

struct sembuf_x { uint16_t num, op, flg; };
int sys_semop(int id, void *usops, unsigned nsops) {
    vsem_t *s=find_sem(id); if(!s)return -EINVAL;
    if(!vsem_perm(s,2))return -EACCES;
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
        s->otime=sysv_now();
        wake_up(&select_wq);
        return 0;
    }
}
static void sem_clear_undo(int semid, int semnum)
{
    extern list_head_t *task_list_head(void);
    list_head_t *pos;
    list_for_each(pos, task_list_head()) {
        task_struct_t *t = list_entry(pos, task_struct_t, task_list);
        for (int i=0;i<4;i++) if (t->sem_undo[i].used && t->sem_undo[i].semid==semid) {
            if (semnum < 0) memset(&t->sem_undo[i],0,sizeof(t->sem_undo[i]));
            else if (semnum >= 0 && semnum < 16) t->sem_undo[i].adj[semnum] = 0;
        }
    }
}

int sys_semctl(int id, int semnum, int cmd, unsigned long arg) {
    int c = cmd & ~0x100;
    vsem_t *s=find_sem(id); if(!s)return -EINVAL;
    if(c==IPC_RMID){ if(!task_capable(current, CAP_IPC_OWNER)&&current->uid!=(uint32_t)s->uid&&current->euid!=(uint32_t)s->uid)return -EPERM; sem_clear_undo(s->id,-1); memset(s,0,sizeof(*s));wake_up(&select_wq);return 0; }
    if(c==12 || c==11 || c==13 || c==14 || c==15){ if(!vsem_perm(s,4))return -EACCES; }
    if(c==16 || c==17){ if(!vsem_perm(s,2))return -EACCES; }
    if(c==11){ if(semnum<0||semnum>=s->nsems)return -EINVAL; return current->pid; }
    if(c==12){if(semnum<0||semnum>=s->nsems)return -EINVAL;return s->val[semnum];}
    if(c==13){
        if(semnum!=0) return -EINVAL;
        if(!arg||!valid_user_pointer((void*)arg,s->nsems*sizeof(int)))return -EFAULT;
        for(int i=0;i<s->nsems;i++) if(copy_to_user((int*)arg+i,&s->val[i],sizeof(int))<0)return -EFAULT;
        return 0;
    }
    if(c==14||c==15) return 0;
    if(c==16){if(semnum<0||semnum>=s->nsems)return -EINVAL;s->val[semnum]=(int)arg;sem_clear_undo(s->id,semnum);s->otime=sysv_now();wake_up(&select_wq);return 0;}
    if(c==17){
        if(semnum!=0) return -EINVAL;
        if(!arg||!valid_user_pointer((void*)arg,s->nsems*sizeof(int)))return -EFAULT;
        for(int i=0;i<s->nsems;i++){ int v; if(copy_from_user(&v,(int*)arg+i,sizeof(int))<0)return -EFAULT; s->val[i]=v; }
        sem_clear_undo(s->id,-1);
        s->otime=sysv_now();wake_up(&select_wq); return 0;
    }
    return 0;
}

#define SHM_MAX_SEGS 16
#define SHM_MAX_PAGES 64
#define SHM_RDONLY 010000
#define SHM_RND 020000
#define SHM_REMAP 040000
#define SHM_EXEC 0100000
typedef struct vshm { int used,key,id; uint32_t ipc_ns; int rmid,nattch,size,npages; uint32_t pages[SHM_MAX_PAGES]; uint32_t uid,gid,cuid,cgid,mode,cpid,lpid,atime,dtime,ctime; } vshm_t;
static vshm_t shms[SHM_MAX_SEGS];
static vshm_t *find_shm_any(int id){ for(int i=0;i<SHM_MAX_SEGS;i++) if(shms[i].used&&shms[i].id==id)return &shms[i]; return NULL; }
static vshm_t *find_shm(int id){ uint32_t ns=ipc_ns_id(); for(int i=0;i<SHM_MAX_SEGS;i++) if(shms[i].used&&shms[i].id==id&&shms[i].ipc_ns==ns)return &shms[i]; return NULL; }
static vshm_t *find_shm_key(int key){ uint32_t ns=ipc_ns_id(); for(int i=0;i<SHM_MAX_SEGS;i++) if(shms[i].used&&shms[i].key==key&&shms[i].ipc_ns==ns)return &shms[i]; return NULL; }
static void shm_free_seg(vshm_t *s){ if(!s)return; for(int i=0;i<SHM_MAX_PAGES;i++) if(s->pages[i]){ page_free_phys(s->pages[i]); s->pages[i]=0; } memset(s,0,sizeof(*s)); }
static uint32_t shm_now(void){ return rtc_get_real_boot_unix_time() + (uint32_t)(clock_monotonic_ns()/1000000000ULL); }
int sys_shmget(int key, size_t size, int flag){
    if(key != IPC_PRIVATE){
        vshm_t *q=find_shm_key(key);
        if(q){ if((flag&IPC_CREAT)&&(flag&IPC_EXCL))return -EEXIST; if(size>q->size)return -EINVAL; return q->id; }
        if(!(flag&IPC_CREAT))return -ENOENT;
    }
    if(size==0)return -EINVAL;
    uint32_t round=(uint32_t)((size+4095)&~4095ULL);
    if(round==0||round>SHM_MAX_PAGES*4096)return -EINVAL;
    vshm_t *s=NULL; for(int i=0;i<SHM_MAX_SEGS;i++) if(!shms[i].used){s=&shms[i];break;}
    if(!s)return -ENOSPC;
    memset(s,0,sizeof(*s)); s->used=1; s->key=key; s->id=next_id++; s->ipc_ns=ipc_ns_id(); s->size=(int)round;
    s->npages=(int)(round/4096);
    s->uid=current->uid; s->gid=current->gid; s->cuid=current->uid; s->cgid=current->gid;
    s->mode=(uint32_t)(flag & 0777); s->cpid=current->pid; s->lpid=current->pid; s->ctime=shm_now();
    for(int i=0;i<s->npages;i++){
        uint64_t ph=page_alloc_user_page(); if(!ph){ s->npages=i; shm_free_seg(s); return -ENOMEM; }
        s->pages[i]=(uint32_t)ph;
        void *mp=kmap_page(ph); if(mp){ memset(mp,0,4096); kunmap_page(mp); }
    }
    return s->id;
}
static int shm_attach(int id, uint32_t addr, int flags, uint32_t *out){
    vshm_t *s=find_shm(id); if(!s)return -EINVAL;
    if(flags & ~(SHM_RDONLY|SHM_RND|SHM_REMAP|SHM_EXEC)){ return -EINVAL; }
    if(!task_capable(current, CAP_IPC_OWNER)){
        uint32_t bits;
        if(current->euid==(uint32_t)s->uid) bits=(s->mode>>6)&7;
        else if(current->egid==(uint32_t)s->gid) bits=(s->mode>>3)&7;
        else bits=s->mode&7;
        if(!(bits&4) || (!(flags&SHM_RDONLY) && !(bits&2))) return -EACCES;
    }
    uint32_t len=(uint32_t)s->size;
    if(addr){
        if(flags & SHM_RND) addr &= ~0xFFFu;
        else if(addr & 0xFFFu) return -EINVAL;
    } else {
        addr=vma_find_free_region(current,len,0);
        if(!addr)return -ENOMEM;
    }
    if(addr+len<addr || addr+len>USER_STACK_TOP)return -EINVAL;
    if(vma_overlaps(current,addr,addr+len))return -EINVAL;
    vma_t *v=vma_create(addr,addr+len,VM_READ|((flags&SHM_RDONLY)?0:VM_WRITE)|VM_SHARED,VMA_MMAP);
    if(!v)return -ENOMEM;
    v->vm_fd=-1; v->vm_shared=1; v->vm_shm_id=s->id;
    uint32_t pf=0x01|0x04|((flags&SHM_RDONLY)?0:0x02);
    for(int i=0;i<s->npages;i++){
        if(mmu_map_user(current,addr+(uint32_t)i*4096,s->pages[i],pf)<0){
            mmu_unmap_user_range(current,addr,addr+(uint32_t)i*4096);
            vma_destroy(v); return -ENOMEM;
        }
    }
    vma_insert(current,v); s->nattch++; s->atime=shm_now(); s->lpid=current->pid; *out=addr; return 0;
}
int sys_shmat(int id, uint32_t addr, int flags, uint32_t *out_addr){
    uint32_t a=0; int r=shm_attach(id,addr,flags,&a);
    if(r<0)return r;
    *out_addr=a; return 0;
}
int sys_shmdt(uint32_t addr){
    vma_t *v=vma_find(current,addr); if(!v||v->vm_start!=addr||!v->vm_shm_id)return -EINVAL;
    vshm_t *s=find_shm(v->vm_shm_id);
    mmu_unmap_user_range(current,v->vm_start,v->vm_end);
    vma_destroy(v);
    if(s){ if(s->nattch>0)s->nattch--; s->dtime=shm_now(); s->lpid=current->pid; if(s->rmid&&s->nattch==0)shm_free_seg(s); }
    return 0;
}
int sys_shmctl(int id,int cmd,void *buf){
    int ipc64 = (cmd & 0x100) != 0;
    int c = cmd & ~0x100;
    vshm_t *s=find_shm(id); if(!s)return -EINVAL;
    if(c==IPC_RMID){ s->rmid=1; if(s->nattch==0)shm_free_seg(s); return 0; }
    if(c==IPC_STAT){
        unsigned char raw[84]; memset(raw,0,sizeof(raw));
        size_t sz = ipc64 ? 84 : 52;
        if(!buf||!valid_user_pointer(buf,sz))return -EFAULT;
        if(ipc64){
            uint32_t v;
            memcpy(raw+0,&s->key,4);
            memcpy(raw+4,&s->uid,4); memcpy(raw+8,&s->gid,4);
            memcpy(raw+12,&s->cuid,4); memcpy(raw+16,&s->cgid,4);
            v=s->mode; memcpy(raw+20,&v,2);
            v=s->size; memcpy(raw+36,&v,4);
            v=s->atime; memcpy(raw+40,&v,4);
            v=s->dtime; memcpy(raw+48,&v,4);
            v=s->ctime; memcpy(raw+56,&v,4);
            v=s->cpid; memcpy(raw+64,&v,4); v=s->lpid; memcpy(raw+68,&v,4);
            v=(uint32_t)s->nattch; memcpy(raw+72,&v,4);
        } else {
            uint16_t u16;
            memcpy(raw+0,&s->key,4);
            u16=(uint16_t)s->uid; memcpy(raw+4,&u16,2); u16=(uint16_t)s->gid; memcpy(raw+6,&u16,2);
            u16=(uint16_t)s->cuid; memcpy(raw+8,&u16,2); u16=(uint16_t)s->cgid; memcpy(raw+10,&u16,2);
            u16=(uint16_t)s->mode; memcpy(raw+12,&u16,2);
            uint32_t v=s->size; memcpy(raw+16,&v,4);
            v=s->atime; memcpy(raw+20,&v,4); v=s->dtime; memcpy(raw+24,&v,4); v=s->ctime; memcpy(raw+28,&v,4);
            v=s->cpid; memcpy(raw+32,&v,4); v=s->lpid; memcpy(raw+36,&v,4);
            u16=(uint16_t)s->nattch; memcpy(raw+40,&u16,2);
        }
        if(copy_to_user(buf,raw,sz)<0)return -EFAULT; return 0;
    }
    if(c==IPC_SET){
        if(!task_capable(current, CAP_IPC_OWNER) && current->uid!=(uint32_t)s->uid) return -EPERM;
        unsigned char raw[84]; memset(raw,0,sizeof(raw));
        size_t sz=ipc64?84:52;
        if(!buf||!valid_user_pointer(buf,sz))return -EFAULT;
        if(copy_from_user(raw,buf,sz)<0)return -EFAULT;
        if(ipc64){
            uint32_t v; uint16_t m;
            memcpy(&v,raw+4,4); s->uid=v; memcpy(&v,raw+8,4); s->gid=v;
            memcpy(&m,raw+20,2); s->mode=m & 0777;
        } else {
            uint16_t u16; memcpy(&u16,raw+4,2); s->uid=u16; memcpy(&u16,raw+6,2); s->gid=u16;
            memcpy(&u16,raw+12,2); s->mode=u16 & 0777;
        }
        s->ctime=shm_now(); s->lpid=current->pid; return 0;
    }
    if(c==11||c==12) return 0; /* SHM_LOCK / SHM_UNLOCK */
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
    (void)fifth;
    switch (call) {
    case 11: return sys_msgsnd(first, ptr, (size_t)second, third);
    case 12: return sys_msgrcv(first, ptr, (size_t)second, (long)third, (int)fifth);
    case 13: return sys_msgget(first, third);
    case 14: return sys_msgctl(first, second, ptr);
    case 2: return sys_semget(first, second, third);
    case 1: return sys_semop(first, ptr, (unsigned)second);
    case 3: return sys_semctl(first, second, third, (unsigned long)ptr);
    case 21: {
        uint32_t out=0; int r=sys_shmat(first, (uint32_t)second, third, &out);
        if(r<0)return r; if(!ptr||copy_to_user(ptr,&out,sizeof(out))<0)return -EFAULT; return 0;
    }
    case 22: return sys_shmdt((uint32_t)first);
    case 23: return sys_shmget(first, (size_t)second, third);
    case 24: return sys_shmctl(first, second, ptr);
    default: return -ENOSYS;
    }
}
