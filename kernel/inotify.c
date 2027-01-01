/* Minimal inotify fd/watch ABI (event queue delivery is not yet populated). */
#include "kernel/inotify.h"
#include "kernel/event.h"
#include "kernel/sched.h"
#include "fs/fs.h"
#include "uaccess.h"
#include "errno.h"
#include "lib/string.h"
#include "mm/slab.h"
typedef struct inotify_obj { int next_wd; } inotify_obj_t;
int sys_inotify_init1(int flags)
{
    if (flags & ~(O_NONBLOCK | O_CLOEXEC)) return -EINVAL;
    inotify_obj_t *o=(inotify_obj_t*)kalloc(sizeof(*o)); if(!o)return -ENOMEM;
    o->next_wd=1;
    int fd=fs_alloc_event_fd(o,EVENT_TYPE_INOTIFY,O_RDONLY|(flags&O_NONBLOCK?O_NONBLOCK:0),(flags&O_CLOEXEC)!=0);
    if(fd<0){kfree(o);return fd;} return fd;
}
int sys_inotify_init(void){return sys_inotify_init1(0);}
int sys_inotify_add_watch(int fd,const char *path,uint32_t mask)
{
    int type=0; inotify_obj_t *o=(inotify_obj_t*)fs_get_event_object(fd,&type);
    if(!o||type!=EVENT_TYPE_INOTIFY)return -EINVAL;
    if(!path||!valid_user_pointer(path,1))return -EFAULT;
    (void)mask; return o->next_wd++;
}
int sys_inotify_rm_watch(int fd,int wd)
{
    int type=0; inotify_obj_t *o=(inotify_obj_t*)fs_get_event_object(fd,&type);
    if(!o||type!=EVENT_TYPE_INOTIFY)return -EINVAL;
    (void)wd; return 0;
}

int sys_fanotify_init(unsigned flags, unsigned event_f_flags)
{
    (void)event_f_flags;
    if (flags & ~0x0000000Fu) return -EINVAL;
    inotify_obj_t *o=(inotify_obj_t*)kalloc(sizeof(*o)); if(!o)return -ENOMEM;
    o->next_wd=1;
    int fd=fs_alloc_event_fd(o,EVENT_TYPE_FANOTIFY,O_RDONLY,0);
    if(fd<0){kfree(o);return fd;} return fd;
}
int sys_fanotify_mark(int fd, unsigned flags, uint64_t mask, int dirfd, const char *path)
{
    (void)flags;(void)mask;(void)dirfd;(void)path;
    int type=0; void *o=fs_get_event_object(fd,&type);
    if(!o||type!=EVENT_TYPE_FANOTIFY)return -EINVAL;
    return 0;
}
