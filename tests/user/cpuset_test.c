#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/syscall.h>

static int rd(const char *p, char *b, int cap)
{ int fd=open(p,O_RDONLY); if(fd<0)return -1; int n=read(fd,b,cap-1); close(fd); if(n<0)return -1; b[n]=0; return n; }
static int wr(const char *p, const char *s)
{ int fd=open(p,O_WRONLY); if(fd<0)return -1; int r=write(fd,s,strlen(s)); close(fd); return r?r:1; }
static void busy_ms(int ms)
{
    struct timespec a,b; clock_gettime(CLOCK_MONOTONIC,&a);
    for (;;) { clock_gettime(CLOCK_MONOTONIC,&b);
        long d=(b.tv_sec-a.tv_sec)*1000+(b.tv_nsec-a.tv_nsec)/1000000;
        if (d>=ms) break; }
}
int main(void)
{
    setbuf(stdout, NULL);
    mkdir("/tmp/cgcp", 0777);
    long m = syscall(21, "cgroup", "/tmp/cgcp", "cgroup", 0, 0);
    mkdir("/tmp/cgcp/A", 0777);
    volatile int *ctr = mmap(0, 4096, PROT_READ|PROT_WRITE, MAP_SHARED|MAP_ANONYMOUS, -1, 0);
    *ctr = 0;
    int pfd[2]; pipe(pfd);
    pid_t pid = fork();
    if (pid == 0) {
        close(pfd[1]); char c; read(pfd[0], &c, 1);
        for (;;) { (*ctr)++; syscall(SYS_getpid); }
    }
    close(pfd[0]);
    char b[32]; snprintf(b, sizeof(b), "%d", (int)pid);
    int moved = wr("/tmp/cgcp/A/tasks", b) > 0;
    int w0 = wr("/tmp/cgcp/A/cpuset.cpus", "0\n") > 0;
    write(pfd[1], "x", 1);
    usleep(120000);
    int c1 = *ctr;
    int wd = wr("/tmp/cgcp/A/cpuset.cpus", "\n") > 0;
    char cs[32]; memset(cs,0,sizeof(cs)); rd("/tmp/cgcp/A/cpuset.cpus", cs, sizeof(cs));
    int read_empty = (cs[0] == 0 || cs[0] == '\n' || cs[0] == '\r');
    busy_ms(100);
    int c2 = *ctr;
    busy_ms(100);
    int c3 = *ctr;
    int wa = wr("/tmp/cgcp/A/cpuset.cpus", "0\n") > 0;
    memset(cs,0,sizeof(cs)); rd("/tmp/cgcp/A/cpuset.cpus", cs, sizeof(cs));
    int read_zero = (cs[0] == '0');
    usleep(120000);
    int c4 = *ctr;
    kill(pid, SIGKILL); int wst = 0; waitpid(pid, &wst, 0);
    int ok = (m == 0 && moved && w0 && c1 > 0 && wd && read_empty && c2 == c3 &&
              wa && read_zero && c4 > c3);
    printf("CPUSET m=%ld moved=%d w=%d/%d/%d c=%d,%d,%d,%d cpus=%s/%s ok=%d\n",
           m, moved, w0, wd, wa, c1, c2, c3, c4, read_empty ? "empty" : cs, read_zero ? "0" : cs, ok);
    printf(ok ? "CPUSET OK\n" : "CPUSET FAIL\n");
    return 0;
}
