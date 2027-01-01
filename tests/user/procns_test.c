#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <errno.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#define CLONE_NEWUTS 0x04000000
struct utsname32 { char sysname[65], nodename[65], release[65], version[65], machine[65], domainname[65]; };
static int get_host(char *out)
{
    struct utsname32 u; memset(&u, 0, sizeof(u));
    if (syscall(122, &u) < 0) return -1;
    strcpy(out, u.nodename); return 0;
}
static int set_host(const char *s) { return (int)syscall(74, s, (int)strlen(s)); }

int main(void)
{
    setbuf(stdout, NULL);
    set_host("rootns");
    int rootfd = open("/proc/self/ns/uts", O_RDONLY);
    int pfd[2]; pipe(pfd);
    pid_t pid = fork();
    if (pid == 0) {
        close(pfd[0]);
        syscall(310, CLONE_NEWUTS);
        set_host("childns");
        write(pfd[1], "x", 1);
        for (;;) pause();
    }
    close(pfd[1]);
    char c; read(pfd[0], &c, 1);
    char path[128], buf[128];
    snprintf(path, sizeof(path), "/proc/%d/ns/uts", (int)pid);
    int utsfd = open(path, O_RDONLY);
    snprintf(path, sizeof(path), "/proc/%d/ns", (int)pid);
    int nsdir = open(path, O_RDONLY);
    snprintf(path, sizeof(path), "/proc/%d", (int)pid);
    int pdir = open(path, O_RDONLY | O_DIRECTORY);
    snprintf(path, sizeof(path), "/proc/%d/comm", (int)pid);
    int cfd = open(path, O_RDONLY);
    int cn = cfd >= 0 ? read(cfd, buf, sizeof(buf) - 1) : -1;
    if (cn > 0) buf[cn] = 0;
    long s1 = utsfd >= 0 ? syscall(346, utsfd, CLONE_NEWUTS) : -1;
    char h1[65] = {0}; get_host(h1);
    long s2 = rootfd >= 0 ? syscall(346, rootfd, CLONE_NEWUTS) : -1;
    char h2[65] = {0}; get_host(h2);
    kill(pid, SIGKILL); int st = 0; waitpid(pid, &st, 0);
    int ok = (rootfd >= 0 && utsfd >= 0 && nsdir >= 0 && pdir >= 0 && cfd >= 0 &&
              cn > 0 && !strcmp(buf, "procns_test\n") &&
              s1 == 0 && !strcmp(h1, "childns") &&
              s2 == 0 && !strcmp(h2, "rootns"));
    printf("PROCNS pid=%d fds=%d/%d/%d/%d comm=%s s=%ld/%ld host=%s/%s ok=%d\n",
           (int)pid, utsfd, nsdir, pdir, cfd, cn > 0 ? buf : "ERR", s1, s2, h1, h2, ok);
    printf(ok ? "PROC NS OK\n" : "PROC NS FAIL\n");
    return 0;
}
