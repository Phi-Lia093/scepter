#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/syscall.h>

static int rd(const char *p, char *b, int cap)
{
    int fd = open(p, O_RDONLY); if (fd < 0) return -1;
    int n = read(fd, b, cap - 1); close(fd); if (n < 0) return -1; b[n] = 0; return n;
}
static int wr(const char *p, const char *s)
{
    int fd = open(p, O_WRONLY); if (fd < 0) return -1;
    int r = write(fd, s, strlen(s)); close(fd); return r;
}
int main(void)
{
    setbuf(stdout, NULL);
    mkdir("/tmp/cgm", 0777);
    long m = syscall(21, "cgroup", "/tmp/cgm", "cgroup", 0, 0);
    mkdir("/tmp/cgm/A", 0777);
    int wl = wr("/tmp/cgm/A/memory.limit_in_bytes", "8192\n");
    int pfd[2]; pipe(pfd);
    pid_t pid = fork();
    if (pid == 0) {
        close(pfd[1]);
        char c; read(pfd[0], &c, 1);
        volatile char *p = mmap(0, 8 * 4096, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) _exit(2);
        for (int i = 0; i < 8; i++) p[i * 4096] = (char)(i + 1);
        _exit(0);
    }
    close(pfd[0]);
    char b[32]; snprintf(b, sizeof(b), "%d", (int)pid);
    int moved = wr("/tmp/cgm/A/tasks", b) > 0;
    write(pfd[1], "x", 1);
    int st = 0; waitpid(pid, &st, 0);
    char u[64]; memset(u, 0, sizeof(u));
    int r = rd("/tmp/cgm/A/memory.usage_in_bytes", u, sizeof(u));
    char l[64]; memset(l, 0, sizeof(l));
    rd("/tmp/cgm/A/memory.limit_in_bytes", l, sizeof(l));
    int killed = WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV;
    int ok = m == 0 && wl > 0 && moved && killed && r > 0 && !strncmp(u, "0", 1) &&
             !strncmp(l, "8192", 4);
    printf("CGMEM m=%ld wl=%d moved=%d st=%x killed=%d usage=%s limit=%s r=%d ok=%d\n",
           m, wl, moved, st, killed, r > 0 ? u : "ERR", l, r, ok);
    printf(ok ? "CGROUP MEM OK\n" : "CGROUP MEM FAIL\n");
    return 0;
}
