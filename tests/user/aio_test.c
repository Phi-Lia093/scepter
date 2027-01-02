#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <poll.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>

struct iocb_x {
    uint64_t data; uint32_t key; uint32_t r1;
    uint16_t opcode; int16_t prio; uint32_t fd;
    uint64_t buf, nbytes; int64_t offset;
    uint64_t r2; uint32_t flags, resfd;
} __attribute__((packed));
struct io_event_x { uint64_t data, obj; int64_t res, res2; } __attribute__((packed));
struct iovec_x { void *base; size_t len; };
static int total, fails;
static void check(const char *n, int ok){ total++; if(!ok) fails++; printf("AIO %-42s %s\n", n, ok?"ok":"FAIL"); }
static uint64_t now_ms(void){ struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t); return (uint64_t)t.tv_sec*1000+t.tv_nsec/1000000; }
static int setup_ctx(void){ uint32_t c=0; long r=syscall(245, 64, &c); return r==0 ? (int)c : -1; }
static long submit1(int ctx, struct iocb_x *cb){ void *p=cb; return syscall(248,(long)ctx,1,&p); }
static long get1(int ctx, struct io_event_x *e, int64_t ms){
    struct { int32_t s,n; } ts={(int32_t)(ms/1000),(int32_t)((ms%1000)*1000000)};
    return syscall(247,(long)ctx,1,1,e, ms<0 ? NULL : &ts);
}

int main(void)
{
    setbuf(stdout,NULL); printf("AIOTEST start\n");
    int c = setup_ctx();
    check("io_setup", c > 0);
    char path[]="/tmp/aio-data";
    int fd=open(path,O_CREAT|O_RDWR|O_TRUNC,0600);
    char wbuf[9000]; for(int i=0;i<(int)sizeof(wbuf);i++) wbuf[i]=(char)('a'+(i%26));
    write(fd,wbuf,sizeof(wbuf)); lseek(fd,0,SEEK_SET);
    /* PREAD > 4K */
    char rbuf[9000]; memset(rbuf,0,sizeof(rbuf));
    struct iocb_x cb; memset(&cb,0,sizeof(cb));
    cb.opcode=0; cb.fd=fd; cb.buf=(uint64_t)(uintptr_t)rbuf; cb.nbytes=sizeof(rbuf); cb.offset=0; cb.data=0x1111;
    long s=submit1(c,&cb);
    struct io_event_x e; memset(&e,0,sizeof(e));
    long g=get1(c,&e,1000);
    check("PREAD >4K full data/event", s==1 && g==1 && e.res==(int64_t)sizeof(rbuf) && !memcmp(rbuf,wbuf,sizeof(rbuf)) && e.data==0x1111);
    /* PWRITE + offset preservation */
    char w2[5000]; memset(w2,'Z',sizeof(w2));
    memset(&cb,0,sizeof(cb)); cb.opcode=1; cb.fd=fd; cb.buf=(uint64_t)(uintptr_t)w2; cb.nbytes=sizeof(w2); cb.offset=100; cb.data=0x22;
    s=submit1(c,&cb); memset(&e,0,sizeof(e)); g=get1(c,&e,1000);
    char chk[5000]; memset(chk,0,sizeof(chk)); int pr=pread(fd,chk,sizeof(chk),100);
    check("PWRITE >4K positional", s==1 && g==1 && e.res==(int64_t)sizeof(w2) && pr==(int)sizeof(w2) && chk[0]=='Z' && chk[4999]=='Z');
    /* PREADV/PWRITEV */
    char va[1000], vb[2000]; memset(va,0,sizeof(va)); memset(vb,0,sizeof(vb));
    struct iovec_x iovs[2]={{va,sizeof(va)},{vb,sizeof(vb)}};
    memset(&cb,0,sizeof(cb)); cb.opcode=7; cb.fd=fd; cb.buf=(uint64_t)(uintptr_t)iovs; cb.nbytes=2; cb.offset=0; cb.data=0x33;
    s=submit1(c,&cb); memset(&e,0,sizeof(e)); g=get1(c,&e,1000);
    check("PREADV gathers iovecs", s==1 && g==1 && e.res==3000 && va[0]=='a' && va[500]=='Z' && va[999]=='Z' && vb[0]=='Z' && vb[1999]=='Z');
    memset(va,'Q',sizeof(va)); memset(vb,'R',sizeof(vb));
    memset(&cb,0,sizeof(cb)); cb.opcode=8; cb.fd=fd; cb.buf=(uint64_t)(uintptr_t)iovs; cb.nbytes=2; cb.offset=300; cb.data=0x44;
    s=submit1(c,&cb); memset(&e,0,sizeof(e)); g=get1(c,&e,1000);
    char rq[1000],rr[2000]; pread(fd,rq,1000,300); pread(fd,rr,2000,1300);
    check("PWRITEV scatters iovecs", s==1 && g==1 && e.res==3000 && rq[0]=='Q' && rr[0]=='R' && rr[1999]=='R');
    /* NOOP */
    memset(&cb,0,sizeof(cb)); cb.opcode=6; cb.data=0x55;
    s=submit1(c,&cb); memset(&e,0,sizeof(e)); g=get1(c,&e,1000);
    check("NOOP", s==1 && g==1 && e.res==0 && e.data==0x55);
    /* RESFD notification via deferred progress on next syscall */
    int efd = (int)syscall(328, 0, 0);
    memset(&cb,0,sizeof(cb)); cb.opcode=6; cb.flags=1; cb.resfd=(uint32_t)efd; cb.data=0x66;
    s=submit1(c,&cb);
    struct pollfd pf={.fd=efd,.events=POLLIN};
    int po=poll(&pf,1,0);
    uint64_t val=0; int rres=read(efd,&val,8);
    check("IOCB_FLAG_RESFD wakes eventfd", s==1 && po==1 && (pf.revents&POLLIN) && rres==8 && val==1);
    close(efd);
    /* invalid opcode and invalid fd rejected at submit */
    memset(&cb,0,sizeof(cb)); cb.opcode=99;
    errno=0; s=submit1(c,&cb); int eo=errno;
    check("invalid opcode EINVAL", s==-1 && eo==EINVAL);
    memset(&cb,0,sizeof(cb)); cb.opcode=0; cb.fd=9999; cb.buf=(uint64_t)(uintptr_t)rbuf; cb.nbytes=10;
    errno=0; s=submit1(c,&cb); int ef=errno;
    check("invalid fd rejected", s==-1 && (ef==EBADF||ef==EINVAL));
    /* receive with timeout on empty ctx */
    int c2=setup_ctx(); memset(&e,0,sizeof(e));
    uint64_t t0=now_ms(); g=get1(c2,&e,120); uint64_t dt=now_ms()-t0;
    check("io_getevents timeout", g==0 && dt>=80);
    /* cancel queued iocb */
    memset(&cb,0,sizeof(cb)); cb.opcode=6; cb.data=0x77;
    s=submit1(c2,&cb);
    struct io_event_x ce; memset(&ce,0,sizeof(ce));
    long cr=syscall(249,(long)c2,&cb,&ce);
    check("io_cancel queued iocb", s==1 && cr==0 && ce.res==-125 && ce.data==0x77);
    check("io_destroy", syscall(246,(long)c)==0 && syscall(246,(long)c)==-1);
    close(fd); unlink(path);
    printf("AIOTEST total=%d failures=%d\n", total, fails);
    printf(fails ? "AIOTEST FAIL\n" : "AIOTEST OK\n");
    return 0;
}
