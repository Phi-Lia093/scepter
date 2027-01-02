/* Asynchronous I/O ABI (phase 3G): synchronous completion backend. */
#include "kernel/aio.h"
#include "kernel/sched.h"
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
#define AIO_MAX_EVENTS 64
#define AIO_CMD_PREAD 0
#define AIO_CMD_PWRITE 1
#define AIO_CMD_FSYNC 2
#define AIO_CMD_FDSYNC 3
#define AIO_CMD_NOOP 6
struct iocb_x {
    uint64_t data;
    uint32_t key;
    uint16_t opcode;
    int16_t reqprio;
    uint32_t fd;
    uint64_t buf;
    uint64_t nbytes;
    int64_t offset;
    uint64_t reserved2;
    uint32_t flags;
    uint32_t resfd;
} __attribute__((packed));
struct io_event_x { uint64_t data, obj; int64_t res, res2; } __attribute__((packed));
typedef struct aio_ctx { int used; unsigned long id; struct io_event_x ev[AIO_MAX_EVENTS]; int count; } aio_ctx_t;
typedef struct aio_pending { int used; aio_ctx_t *ctx; uint32_t iocbp; struct iocb_x cb; } aio_pending_t;
#define AIO_MAX_PENDING 64
static aio_ctx_t ctxs[AIO_MAX_CTX];
static aio_pending_t pending[AIO_MAX_PENDING];
static unsigned long next_ctx = 1;
static aio_ctx_t *find_ctx(unsigned long id){ for(int i=0;i<AIO_MAX_CTX;i++) if(ctxs[i].used&&ctxs[i].id==id)return &ctxs[i]; return NULL; }
static void aio_clear_pending(aio_ctx_t *c){ for(int i=0;i<AIO_MAX_PENDING;i++) if(pending[i].used&&pending[i].ctx==c) pending[i].used=0; }
static void aio_execute(aio_ctx_t *c, const struct iocb_x *cb, uint32_t iocbp)
{
    char tmp[4096]; int64_t res=-EINVAL;
    size_t n=(size_t)cb->nbytes; if(n>sizeof(tmp))n=sizeof(tmp);
    if(cb->opcode==AIO_CMD_PREAD||cb->opcode==AIO_CMD_PWRITE){
        if(cb->offset<0||cb->offset>0xFFFFFFFFLL){ res=-EINVAL; }
        else if(cb->opcode==AIO_CMD_PREAD){
            res=fs_pread((int)cb->fd,tmp,n,(uint32_t)cb->offset);
            if(res>0&&copy_to_user((void*)(uintptr_t)cb->buf,tmp,(size_t)res)<0)res=-EFAULT;
        } else {
            if(copy_from_user(tmp,(void*)(uintptr_t)cb->buf,n)<0)res=-EFAULT;
            else res=fs_pwrite((int)cb->fd,tmp,n,(uint32_t)cb->offset);
        }
    } else if(cb->opcode==AIO_CMD_FSYNC||cb->opcode==AIO_CMD_FDSYNC||cb->opcode==AIO_CMD_NOOP) res=0;
    if(c->count>=AIO_MAX_EVENTS)return;
    struct io_event_x *e=&c->ev[c->count++];
    e->data=cb->data; e->obj=(uint64_t)iocbp; e->res=res; e->res2=0;
}
static void aio_drain(aio_ctx_t *c)
{
    for(int i=0;i<AIO_MAX_PENDING && c->count<AIO_MAX_EVENTS;i++){
        if(!pending[i].used||pending[i].ctx!=c)continue;
        pending[i].used=0;
        aio_execute(c,&pending[i].cb,pending[i].iocbp);
    }
}
int sys_io_setup(unsigned nr, void *uctx)
{
    if(!uctx||!valid_user_pointer(uctx,4))return -EFAULT;
    if(nr==0||nr>AIO_MAX_EVENTS)nr=AIO_MAX_EVENTS;
    for(int i=0;i<AIO_MAX_CTX;i++) if(!ctxs[i].used){ memset(&ctxs[i],0,sizeof(ctxs[i])); ctxs[i].used=1; ctxs[i].id=next_ctx++; if(copy_to_user(uctx,&ctxs[i].id,4)<0)return -EFAULT; return 0; }
    return -EAGAIN;
}
int sys_io_destroy(unsigned long ctx)
{
    aio_ctx_t *c=find_ctx(ctx); if(!c)return -EINVAL; aio_clear_pending(c); memset(c,0,sizeof(*c)); return 0;
}
int sys_io_submit(unsigned long ctx, long nr, void *uiocbpp)
{
    aio_ctx_t *c=find_ctx(ctx); if(!c)return -EINVAL;
    if(nr<0||nr>1024)return -EINVAL;
    if(nr==0)return 0;
    if(!uiocbpp||!valid_user_pointer(uiocbpp,nr*4))return -EFAULT;
    int submitted=0;
    for(long i=0;i<nr;i++){
        uint32_t iocbp=0; if(copy_from_user(&iocbp,(char*)uiocbpp+i*4,4)<0)return -EFAULT;
        if(!iocbp)continue;
        struct iocb_x cb; if(copy_from_user(&cb,(void*)(uintptr_t)iocbp,sizeof(cb))<0)return -EFAULT;
        int slot=-1;
        for(int j=0;j<AIO_MAX_PENDING;j++) if(!pending[j].used){slot=j;break;}
        if(slot<0)return submitted?submitted:-EAGAIN;
        pending[slot].used=1; pending[slot].ctx=c; pending[slot].iocbp=iocbp; pending[slot].cb=cb;
        submitted++;
    }
    wake_up(&select_wq);
    return submitted;
}

int sys_io_getevents(unsigned long ctx, long min_nr, long nr, void *uevents, void *timeout)
{
    aio_ctx_t *c=find_ctx(ctx); if(!c)return -EINVAL;
    if(min_nr<0||nr<=0||nr>AIO_MAX_EVENTS)return -EINVAL;
    if(!uevents||!valid_user_pointer(uevents,(size_t)nr*sizeof(struct io_event_x)))return -EFAULT;
    int32_t ts_sec=0, ts_nsec=0;
    if(timeout){
        if(!valid_user_pointer(timeout,8))return -EFAULT;
        struct { int32_t sec,nsec; } ts;
        if(copy_from_user(&ts,timeout,sizeof(ts))<0)return -EFAULT;
        if(ts.sec<0||ts.nsec<0||ts.nsec>=1000000000)return -EINVAL;
        ts_sec=ts.sec; ts_nsec=ts.nsec;
    }
    uint64_t ticks=0; uint32_t start=timer_get_ticks();
    if(timeout){ ticks=(uint64_t)ts_sec*100ULL+((uint64_t)ts_nsec+9999999ULL)/10000000ULL; if(ticks>0xFFFFFFFEULL)ticks=0xFFFFFFFEULL; }
    aio_drain(c);
    while(c->count<min_nr){
        if(timeout && (uint32_t)(timer_get_ticks()-start)>=ticks) break;
        if(signal_pending_deliverable(current)) return c->count ? (int)c->count : -EINTR;
        sleep_on(&select_wq);
        aio_drain(c);
    }
    long n=c->count<nr?c->count:nr;
    for(long i=0;i<n;i++) if(copy_to_user((char*)uevents+i*sizeof(struct io_event_x),&c->ev[i],sizeof(struct io_event_x))<0)return -EFAULT;
    for(long i=n;i<c->count;i++)c->ev[i-n]=c->ev[i];
    c->count-=(int)n; return (int)n;
}
int sys_io_cancel(unsigned long ctx, void *iocb, void *event)
{
    aio_ctx_t *c=find_ctx(ctx); if(!c)return -EINVAL;
    for(int i=0;i<AIO_MAX_PENDING;i++) if(pending[i].used&&pending[i].ctx==c){
        if(!iocb || pending[i].iocbp==(uint32_t)(uintptr_t)iocb){
            struct io_event_x ev; memset(&ev,0,sizeof(ev));
            ev.data=pending[i].cb.data; ev.obj=(uint64_t)pending[i].iocbp; ev.res=-ECANCELED;
            pending[i].used=0;
            if(event && copy_to_user(event,&ev,sizeof(ev))<0)return -EFAULT;
            return 0;
        }
    }
    return -EINVAL;
}
