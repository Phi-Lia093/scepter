/* inotify/fanotify event-object backend: watch table and event queue. */
#include "kernel/inotify.h"
#include "kernel/event.h"
#include "kernel/sched.h"
#include "fs/fs.h"
#include "uaccess.h"
#include "errno.h"
#include "lib/string.h"
#include "lib/printk.h"
#include "mm/slab.h"
extern wait_queue_head_t select_wq;

#define IN_MAX_WATCH 64
#define IN_MAX_EVENT 16
#define IN_PATH_MAX 128
#define IN_NAME_MAX 64
typedef struct inotify_obj {
    int next_wd;
    struct iwatch *dummy;
} inotify_obj_t;
typedef struct iwatch {
    int used, wd;
    inotify_obj_t *owner;
    char path[IN_PATH_MAX];
    uint32_t mask;
    uint32_t addflags;
} iwatch_t;
typedef struct ievent {
    int wd;
    uint32_t mask, cookie, len;
    char name[IN_NAME_MAX];
} ievent_t;
typedef struct ievent_queue {
    ievent_t ev[IN_MAX_EVENT];
    int head, count;
    uint32_t next_cookie;
} ievent_queue_t;
static iwatch_t watches[IN_MAX_WATCH];
static iwatch_t *find_watch(inotify_obj_t *o, int wd) {
    for (int i=0;i<IN_MAX_WATCH;i++) if(watches[i].used&&watches[i].owner==o&&watches[i].wd==wd)return &watches[i];
    return NULL;
}
static int copy_in_path(const char *u, char *out, size_t n) {
    if(!u||!valid_user_pointer(u,1))return -EFAULT;
    for(size_t i=0;i<n;i++){ if(copy_from_user(out+i,u+i,1)<0)return -EFAULT; if(!out[i])return 0; }
    out[n-1]=0; return -ENAMETOOLONG;
}
static uint32_t next_move_cookie = 1;
static int enqueue_event(inotify_obj_t *o, int wd, uint32_t mask, const char *name, uint32_t cookie) {
    ievent_queue_t *q=(ievent_queue_t*)o;
    if(q->count>=IN_MAX_EVENT){
        int last=(q->head+q->count-1)%IN_MAX_EVENT;
        if(q->ev[last].mask==IN_Q_OVERFLOW)return 0;
        /* Drop the oldest event and append one coalesced overflow record. */
        q->head=(q->head+1)%IN_MAX_EVENT;
        q->count--;
        int p=(q->head+q->count)%IN_MAX_EVENT;
        memset(&q->ev[p],0,sizeof(q->ev[p]));
        q->ev[p].wd=-1; q->ev[p].mask=IN_Q_OVERFLOW;
        q->count++;
        wake_up(&select_wq);
        return 0;
    }
    int pos=(q->head+q->count)%IN_MAX_EVENT;
    memset(&q->ev[pos],0,sizeof(q->ev[pos]));
    q->ev[pos].wd=wd; q->ev[pos].mask=mask; q->ev[pos].cookie=cookie;
    if(name&&name[0]){ strncpy(q->ev[pos].name,name,IN_NAME_MAX-1); q->ev[pos].len=(uint32_t)((strlen(name)+4)&~3u); }
    q->count++; wake_up(&select_wq); return 0;
}
static void inotify_notify_cookie(const char *path, uint32_t mask,
                                 const char *name, uint32_t cookie) {
    if(!path)return;
    for(int i=0;i<IN_MAX_WATCH;i++) if(watches[i].used && (watches[i].mask & mask)) {
        size_t wl = strlen(watches[i].path), pl = strlen(path);
        const char *evname = NULL;
        int match = 0;
        if (strcmp(watches[i].path, path) == 0) {
            match = 1;
        } else if (wl > 0 && pl > wl + 1) {
            /* Directory watch: allow a mount prefix before watch.path. */
            for (const char *q = path; *q; q++) {
                if (strncmp(q, watches[i].path, wl) == 0 && q[wl] == '/') {
                    const char *child = q + wl + 1;
                    if (name) evname = name;
                    else if (!strchr(child + 1, '/')) evname = child;
                    if (evname) { match = 1; break; }
                }
            }
        }
        if (!match && wl < pl && strcmp(path + (pl - wl), watches[i].path) == 0) {
            match = 1;
            /* suffix match (mount-prefix tolerant): derive basename */
            if (name) evname = name;
            else {
                const char *sl = path;
                for (const char *q = path; *q; q++) if (*q == '/') sl = q + 1;
                if (sl != path) evname = sl;
            }
        }
        if (match) {
            (void)enqueue_event(watches[i].owner, watches[i].wd, mask, evname, cookie);
            if (watches[i].addflags & IN_ONESHOT) watches[i].used = 0;
        }
    }
}
void inotify_notify(const char *path, uint32_t mask, const char *name) {
    inotify_notify_cookie(path, mask, name, 0);
}
void inotify_notify_move(const char *old_path, const char *new_path) {
    uint32_t c = next_move_cookie++;
    if (next_move_cookie == 0) next_move_cookie = 1;
    inotify_notify_cookie(old_path, IN_MOVED_FROM, NULL, c);
    inotify_notify_cookie(new_path, IN_MOVED_TO, NULL, c);
}
int inotify_poll_obj(void *obj){ ievent_queue_t *q=(ievent_queue_t*)obj; return q->count ? POLLIN : 0; }
int inotify_read_obj(void *obj, void *buf, size_t count) {
    ievent_queue_t *q=(ievent_queue_t*)obj;
    size_t used=0;
    while(q->count>0){
        ievent_t *e=&q->ev[q->head];
        size_t nlen=e->len;
        size_t need=16+nlen;
        if(used+need>count)break;
        memcpy((char*)buf+used,e,16);
        if(nlen)memcpy((char*)buf+used+16,e->name,nlen);
        used+=need; q->head=(q->head+1)%IN_MAX_EVENT; q->count--;
    }
    if(used==0)return q->count? -EINVAL : -EAGAIN;
    return (int)used;
}
void inotify_close_obj(void *obj) {
    for(int i=0;i<IN_MAX_WATCH;i++) if(watches[i].used && watches[i].owner==(inotify_obj_t*)obj) watches[i].used=0;
    kfree(obj);
}
int sys_inotify_init1(int flags) {
    if(flags&~(O_NONBLOCK|O_CLOEXEC))return -EINVAL;
    inotify_obj_t *o=(inotify_obj_t*)kalloc(sizeof(ievent_queue_t)); if(!o)return -ENOMEM;
    memset(o,0,sizeof(ievent_queue_t)); o->next_wd=1;
    int fd=fs_alloc_event_fd(o,EVENT_TYPE_INOTIFY,O_RDONLY|(flags&O_NONBLOCK?O_NONBLOCK:0),(flags&O_CLOEXEC)!=0);
    if(fd<0){kfree(o);return fd;} return fd;
}
int sys_inotify_init(void){return sys_inotify_init1(0);}
int sys_inotify_add_watch(int fd,const char *path,uint32_t mask) {
    int type=0; inotify_obj_t *o=(inotify_obj_t*)fs_get_event_object(fd,&type);
    if(!o||type!=EVENT_TYPE_INOTIFY)return -EINVAL;
    char kp[IN_PATH_MAX]; int r=copy_in_path(path,kp,sizeof(kp)); if(r<0)return r;
    uint32_t addflags=mask & (IN_ONLYDIR|IN_DONT_FOLLOW|IN_EXCL_UNLINK|IN_MASK_ADD|IN_ONESHOT);
    uint32_t evmask=mask & ~addflags;
    stat_t st;
    if(fs_stat(kp,&st)<0)return -ENOENT;
    if((addflags & IN_ONLYDIR) && st.type != DT_DIR)return -ENOTDIR;
    for(int i=0;i<IN_MAX_WATCH;i++) if(watches[i].used&&watches[i].owner==o&&!strcmp(watches[i].path,kp)){
        if(addflags & IN_MASK_ADD) watches[i].mask |= evmask; else watches[i].mask = evmask;
        watches[i].addflags = addflags;
        return watches[i].wd;
    }
    for(int i=0;i<IN_MAX_WATCH;i++) if(!watches[i].used){
        watches[i].used=1; watches[i].owner=o; watches[i].wd=o->next_wd++; watches[i].mask=evmask; watches[i].addflags=addflags;
        strncpy(watches[i].path,kp,IN_PATH_MAX-1); return watches[i].wd;
    }
    return -ENOSPC;
}
int sys_inotify_rm_watch(int fd,int wd) {
    int type=0; inotify_obj_t *o=(inotify_obj_t*)fs_get_event_object(fd,&type);
    if(!o||type!=EVENT_TYPE_INOTIFY)return -EINVAL;
    iwatch_t *w=find_watch(o,wd); if(!w)return -EINVAL;
    (void)enqueue_event(o,wd,IN_IGNORED,NULL,0);
    w->used=0; return 0;
}
int sys_fanotify_init(unsigned flags, unsigned event_f_flags) {
    (void)event_f_flags; if(flags&~0x0000000Fu)return -EINVAL;
    inotify_obj_t *o=(inotify_obj_t*)kalloc(sizeof(ievent_queue_t)); if(!o)return -ENOMEM;
    memset(o,0,sizeof(ievent_queue_t)); o->next_wd=1;
    int fd=fs_alloc_event_fd(o,EVENT_TYPE_FANOTIFY,O_RDONLY,0);
    if(fd<0){kfree(o);return fd;} return fd;
}
int sys_fanotify_mark(int fd,unsigned flags,uint64_t mask,int dirfd,const char *path) {
    (void)flags;(void)dirfd;
    int type=0; inotify_obj_t *o=(inotify_obj_t*)fs_get_event_object(fd,&type);
    if(!o||type!=EVENT_TYPE_FANOTIFY)return -EINVAL;
    if(!path)return 0;
    char kp[IN_PATH_MAX]; int r=copy_in_path(path,kp,sizeof(kp)); if(r<0)return r;
    for(int i=0;i<IN_MAX_WATCH;i++) if(watches[i].used&&watches[i].owner==o&&!strcmp(watches[i].path,kp)){ watches[i].mask=(uint32_t)mask; return 0; }
    for(int i=0;i<IN_MAX_WATCH;i++) if(!watches[i].used){
        watches[i].used=1; watches[i].owner=o; watches[i].wd=o->next_wd++; watches[i].mask=(uint32_t)mask;
        strncpy(watches[i].path,kp,IN_PATH_MAX-1); return 0;
    }
    return -ENOSPC;
}
