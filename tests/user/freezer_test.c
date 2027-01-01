#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>

static int rd(const char *p, char *b, int cap)
{ int fd=open(p,O_RDONLY); if(fd<0)return -1; int n=read(fd,b,cap-1); close(fd); if(n<0)return -1; b[n]=0; return n; }
static int wr(const char *p, const char *s)
{ int fd=open(p,O_WRONLY); if(fd<0)return -1; int r=write(fd,s,strlen(s)); close(fd); return r; }
static void busy_ms(int ms)
{
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (;;) {
        clock_gettime(CLOCK_MONOTONIC, &b);
        long d = (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000;
        if (d >= ms) break;
    }
}
int main(void)
{
    setbuf(stdout, NULL);
    mkdir("/tmp/cgf", 0777);
    long m = syscall(21, "cgroup", "/tmp/cgf", "cgroup", 0, 0);
    mkdir("/tmp/cgf/A", 0777);
    volatile int *ctr = mmap(0, 4096, PROT_READ|PROT_WRITE, MAP_SHARED|MAP_ANONYMOUS, -1, 0);
    if (ctr == MAP_FAILED) return 1;
    *ctr = 0;
    int pfd[2]; pipe(pfd);
    pid_t pid = fork();
    if (pid == 0) {
        close(pfd[1]);
        char c; read(pfd[0], &c, 1);
        for (;;) { (*ctr)++; syscall(SYS_getpid); }
    }
    close(pfd[0]);
    char b[32]; snprintf(b, sizeof(b), "%d", (int)pid);
    int moved = wr("/tmp/cgf/A/tasks", b) > 0;
    int fz1 = wr("/tmp/cgf/A/freezer.state", "FROZEN\n") > 0;
    char st[32]; memset(st,0,sizeof(st)); rd("/tmp/cgf/A/freezer.state", st, sizeof(st));
    int read_frozen = !strncmp(st, "FROZEN", 6);
    write(pfd[1], "x", 1);
    busy_ms(80);
    int c0 = *ctr;
    int tw = wr("/tmp/cgf/A/freezer.state", "THAWED\n") > 0;
    usleep(150000);
    int c1 = *ctr;
    int fz2 = wr("/tmp/cgf/A/freezer.state", "FROZEN\n") > 0;
    busy_ms(80);
    int c2 = *ctr;
    busy_ms(80);
    int c3 = *ctr;
    int th2 = wr("/tmp/cgf/A/freezer.state", "THAWED\n") > 0;
    usleep(50000);
    int c4 = *ctr;
    kill(pid, SIGKILL); int wst = 0; waitpid(pid, &wst, 0);
    int ok = (m == 0 && moved && fz1 && read_frozen && c0 == 0 && tw && c1 > 0 &&
              fz2 && th2 && c2 == c3 && c4 > c3);
    printf("FREEZER m=%ld moved=%d fz=%d/%d c0=%d c1=%d c2=%d c3=%d c4=%d th=%d ok=%d\n",
           m, moved, fz1, read_frozen, c0, c1, c2, c3, c4, th2, ok);
    printf(ok ? "FREEZER OK\n" : "FREEZER FAIL\n");
    return 0;
}
