#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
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
#include <sys/epoll.h>
#include <sys/eventfd.h>

static int total, fails;
static void check(const char *n, int ok){ total++; if(!ok) fails++; printf("EVT %-42s %s\n", n, ok?"ok":"FAIL"); }
static int efd_legacy(unsigned init, int arg2){ return (int)syscall(323,init,arg2); }

int main(void)
{
    setbuf(stdout,NULL); printf("EVENTTEST start\n");
    /* eventfd basic + semaphore */
    int fd=eventfd(0,EFD_NONBLOCK|EFD_SEMAPHORE);
    uint64_t v=3; write(fd,&v,8);
    uint64_t r=0; read(fd,&r,8); uint64_t r2=0; read(fd,&r2,8);
    check("eventfd EFD_SEMAPHORE", r==1 && r2==1);
    /* overflow wake: writer blocks until read frees space */
    int ef=eventfd(0,0);
    uint64_t big=UINT64_MAX-1; write(ef,&big,8);
    pid_t p=fork();
    if(p==0){
        uint64_t one=1;
        ssize_t w=write(ef,&one,8);
        _exit(w==8?0:3);
    }
    usleep(30000);
    uint64_t got=0; read(ef,&got,8);
    int st=0; waitpid(p,&st,0);
    uint64_t rest=0; read(ef,&rest,8);
    check("eventfd read wakes overflow writer", WIFEXITED(st)&&WEXITSTATUS(st)==0 && got==UINT64_MAX-1 && rest==1);
    close(ef);
    /* legacy eventfd ignores arg2: should not be nonblocking/semaphore */
    int lf=efd_legacy(0, EFD_NONBLOCK|EFD_SEMAPHORE);
    int fl=fcntl(lf,F_GETFL);
    check("legacy eventfd ignores arg2", lf>=0 && !(fl&O_NONBLOCK));
    close(lf);
    /* epoll level + close auto-remove + fd reuse */
    int pp[2]; pipe(pp);
    int ep=epoll_create1(0);
    struct epoll_event ev; memset(&ev,0,sizeof(ev)); ev.events=EPOLLIN; ev.data.u64=0x1234;
    int ad=epoll_ctl(ep,EPOLL_CTL_ADD,pp[0],&ev);
    write(pp[1],"x",1);
    struct epoll_event out[4]; int n=epoll_wait(ep,out,4,100);
    check("epoll level readiness", ad==0 && n==1 && out[0].data.u64==0x1234 && (out[0].events&EPOLLIN));
    close(pp[0]);
    n=epoll_wait(ep,out,4,30);
    int np[2]; pipe(np);
    n+=epoll_wait(ep,out,4,30);
    check("epoll close auto-removes watch", n==0);
    close(np[0]); close(np[1]); close(pp[1]);
    /* EPOLLONESHOT + MOD rearm */
    int e2=eventfd(0,EFD_NONBLOCK);
    memset(&ev,0,sizeof(ev)); ev.events=EPOLLIN|EPOLLONESHOT; ev.data.u64=0x55;
    epoll_ctl(ep,EPOLL_CTL_ADD,e2,&ev);
    uint64_t one=1; write(e2,&one,8);
    n=epoll_wait(ep,out,4,100);
    n+=epoll_wait(ep,out,4,20);
    check("epoll ONESHOT disables", n==1);
    epoll_ctl(ep,EPOLL_CTL_MOD,e2,&ev);
    n=epoll_wait(ep,out,4,100);
    check("epoll ONESHOT MOD rearm", n==1);
    close(e2);
    /* EPOLLET edge with drain/refill */
    int e3=eventfd(0,EFD_NONBLOCK);
    memset(&ev,0,sizeof(ev)); ev.events=EPOLLIN|EPOLLET; ev.data.u64=0x66;
    epoll_ctl(ep,EPOLL_CTL_ADD,e3,&ev);
    write(e3,&one,8);
    n=epoll_wait(ep,out,4,100);
    uint64_t rv=0; read(e3,&rv,8);
    write(e3,&one,8);
    int n2=epoll_wait(ep,out,4,100);
    check("epoll ET drain + refill edge", n==1 && rv==1 && n2==1);
    close(e3);
    /* epoll error codes: closed epfd EBADF, non-epoll EINVAL, self-watch EINVAL */
    close(ep);
    errno=0; int ex=epoll_wait(ep,out,4,0); int exe=errno;
    int notep=eventfd(0,EFD_NONBLOCK);
    errno=0; int ec=epoll_ctl(notep,EPOLL_CTL_ADD,notep,&ev); int ece=errno;
    check("epoll EBADF/EINVAL errors", ex==-1 && exe==EBADF && ec==-1 && ece==EINVAL);
    close(notep);
    printf("EVENTTEST total=%d failures=%d\n", total, fails);
    printf(fails ? "EVENTTEST FAIL\n" : "EVENTTEST OK\n");
    return 0;
}
