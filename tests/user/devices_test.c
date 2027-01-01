#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/syscall.h>

static int rd(const char *p, char *b, int cap)
{ int fd=open(p,O_RDONLY); if(fd<0)return -1; int n=read(fd,b,cap-1); close(fd); if(n<0)return -1; b[n]=0; return n; }
static int wr(const char *p, const char *s)
{ int fd=open(p,O_WRONLY); if(fd<0)return -1; int r=write(fd,s,strlen(s)); close(fd); return r?r:1; }
int main(void)
{
    setbuf(stdout, NULL);
    mkdir("/tmp/cgd", 0777);
    long m = syscall(21, "cgroup", "/tmp/cgd", "cgroup", 0, 0);
    mkdir("/tmp/cgd/A", 0777);
    int p1[2], p2[2]; pipe(p1); pipe(p2);
    pid_t pid = fork();
    if (pid == 0) {
        close(p1[0]); close(p2[1]);
        char c; read(p2[0], &c, 1);
        int fd1 = open("/dev/null", O_RDONLY);
        write(p1[1], fd1 >= 0 ? "1" : "0", 1);
        if (fd1 >= 0) close(fd1);
        read(p2[0], &c, 1);
        int fd2 = open("/dev/null", O_RDONLY);
        write(p1[1], fd2 >= 0 ? "1" : "0", 1);
        if (fd2 >= 0) close(fd2);
        read(p2[0], &c, 1);
        int fd3 = open("/dev/null", O_RDONLY);
        write(p1[1], fd3 >= 0 ? "1" : "0", 1);
        if (fd3 >= 0) close(fd3);
        _exit(fd1 >= 0 && fd2 < 0 && fd3 >= 0 ? 0 : 6);
    }
    close(p1[1]); close(p2[0]);
    char b[32]; snprintf(b, sizeof(b), "%d", (int)pid);
    int moved = wr("/tmp/cgd/A/tasks", b) > 0;
    write(p2[1], "x", 1);
    char c1, c2, c3;
    read(p1[0], &c1, 1);
    int root_open1 = open("/dev/null", O_RDONLY) >= 0;
    int wd = wr("/tmp/cgd/A/devices.deny", "c 5:0 rwm\n") > 0;
    write(p2[1], "x", 1);
    read(p1[0], &c2, 1);
    int root_open2 = open("/dev/null", O_RDONLY) >= 0;
    char lst[256]; memset(lst, 0, sizeof(lst));
    int lr = rd("/tmp/cgd/A/devices.list", lst, sizeof(lst));
    int listed = (lr > 0 && strstr(lst, "c 5:0") != NULL);
    int wa = wr("/tmp/cgd/A/devices.allow", "c 5:0 rwm\n") > 0;
    write(p2[1], "x", 1);
    read(p1[0], &c3, 1);
    int wst = 0; waitpid(pid, &wst, 0);
    int ok = (m == 0 && moved && c1 == '1' && root_open1 && wd && c2 == '0' &&
              root_open2 && listed && wa && c3 == '1' && WIFEXITED(wst) && WEXITSTATUS(wst) == 0);
    printf("DEV m=%ld moved=%d c=%c%c%c root=%d/%d deny=%d list=%d allow=%d wst=%x ok=%d\n",
           m, moved, c1, c2, c3, root_open1, root_open2, wd, listed, wa, wst, ok);
    printf(ok ? "DEVICES OK\n" : "DEVICES FAIL\n");
    return 0;
}
