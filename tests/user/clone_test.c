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
#include <sched.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/syscall.h>
#include <sys/socket.h>

static int total, fails;
static void check(const char *name, int ok)
{
    total++;
    if (!ok) fails++;
    printf("CT %-38s %s\n", name, ok ? "ok" : "FAIL");
}
static uint64_t now_ms(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

struct clone_args_x {
    uint64_t flags, pidfd, child_tid, parent_tid, exit_signal;
    uint64_t stack, stack_size, tls, set_tid, set_tid_size, cgroup;
};

#ifndef CLONE_PIDFD
#define CLONE_PIDFD 0x1000
#endif
#ifndef CLONE_NEWPID
#define CLONE_NEWPID 0x20000000
#endif
#ifndef __WALL
#define __WALL 0x40000000
#endif
#ifndef __WCLONE
#define __WCLONE 0x80000000
#endif
#ifndef P_PIDFD
#define P_PIDFD 3
#endif
#define CLONE_INTO_CGROUP (1ULL << 33)

static volatile sig_atomic_t got_usr1;

static void usr1_handler(int s) { (void)s; got_usr1 = 1; }

static int test_exit_signal(void)
{
    struct sigaction sa; memset(&sa, 0, sizeof(sa));
    sa.sa_handler = usr1_handler; sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR1, &sa, NULL);
    got_usr1 = 0;
    struct clone_args_x a; memset(&a, 0, sizeof(a));
    a.exit_signal = SIGUSR1;
    long r = syscall(435, &a, 88);
    if (r == 0) _exit(5);
    uint64_t end = now_ms() + 1000;
    while (!got_usr1 && now_ms() < end) usleep(2000);
    errno = 0;
    long wplain = wait4(-1, NULL, WNOHANG, NULL);
    int eplain = errno;
    int st = 0;
    long wwall = wait4(-1, &st, __WALL, NULL);
    check("clone3 exit_signal=custom + __WALL wait",
          r > 0 && got_usr1 && wplain == -1 && eplain == ECHILD &&
          wwall == r && WIFEXITED(st) && WEXITSTATUS(st) == 5);
    return 0;
}

static int test_pidfd(void)
{
    int pfd = -1;
    struct clone_args_x a; memset(&a, 0, sizeof(a));
    a.flags = CLONE_PIDFD;
    a.exit_signal = SIGCHLD;
    a.pidfd = (uint64_t)(uintptr_t)&pfd;
    long r = syscall(435, &a, 88);
    if (r == 0) {
        usleep(50000);
        _exit(3);
    }
    if (r <= 0) { check("clone3 CLONE_PIDFD + waitid(P_PIDFD)", 0); return 0; }
    int fdflags = fcntl(pfd, F_GETFD);
    unsigned char info[128]; memset(info, 0, sizeof(info));
    long wi = syscall(284, P_PIDFD, pfd, info, WEXITED, NULL);
    int code = 0, status = -1, cpid = 0;
    memcpy(&code, info + 8, 4);
    memcpy(&cpid, info + 12, 4);
    memcpy(&status, info + 20, 4);
    check("clone3 CLONE_PIDFD + waitid(P_PIDFD)",
          pfd >= 0 && (fdflags & FD_CLOEXEC) && wi == 0 &&
          code == 1 && cpid == r && status == 3);
    if (pfd >= 0) close(pfd);
    return 0;
}

static int test_set_tid(void)
{
    uint32_t tid = 4242;
    struct clone_args_x a; memset(&a, 0, sizeof(a));
    a.exit_signal = SIGCHLD;
    a.set_tid = (uint64_t)(uintptr_t)&tid;
    a.set_tid_size = 1;
    long r = syscall(435, &a, 88);
    if (r == 0) {
        if (getpid() != 4242) _exit(9);
        _exit(0);
    }
    int st = 0;
    long w = (r > 0) ? waitpid((pid_t)r, &st, 0) : -1;
    int ok1 = (r == 4242 && w == 4242 && WIFEXITED(st) && WEXITSTATUS(st) == 0);

    /* duplicate requested tid while first is alive */
    uint32_t tid2 = 4300;
    memset(&a, 0, sizeof(a));
    a.exit_signal = SIGCHLD;
    a.set_tid = (uint64_t)(uintptr_t)&tid2;
    a.set_tid_size = 1;
    long first = syscall(435, &a, 88);
    if (first == 0) { usleep(300000); _exit(0); }
    long second = syscall(435, &a, 88);
    int esecond = errno;
    if (first > 0) kill((pid_t)first, SIGKILL);
    if (first > 0) waitpid((pid_t)first, NULL, 0);
    int ok2 = (first == 4300 && second == -1 && esecond == EEXIST);

    /* CLONE_NEWPID with set_tid={1}: getpid() in the child is 1 */
    uint32_t t1 = 1;
    memset(&a, 0, sizeof(a));
    a.flags = CLONE_NEWPID;
    a.exit_signal = SIGCHLD;
    a.set_tid = (uint64_t)(uintptr_t)&t1;
    a.set_tid_size = 1;
    r = syscall(435, &a, 88);
    if (r == 0) {
        if (getpid() != 1) _exit(8);
        _exit(0);
    }
    st = 0;
    w = (r > 0) ? waitpid((pid_t)r, &st, 0) : -1;
    int ok3 = (r > 0 && w == r && WIFEXITED(st) && WEXITSTATUS(st) == 0);

    /* invalid set_tid combinations */
    memset(&a, 0, sizeof(a));
    a.exit_signal = SIGCHLD;
    a.set_tid_size = 1;
    long e1 = syscall(435, &a, 88); /* set_tid=0 with size1 */
    int v1 = errno;
    memset(&a, 0, sizeof(a));
    a.exit_signal = SIGCHLD;
    a.set_tid = (uint64_t)(uintptr_t)&t1;
    a.set_tid_size = 1;
    long e2 = syscall(435, &a, 88); /* root pid 1 exists -> EEXIST */
    int v2 = errno;
    memset(&a, 0, sizeof(a));
    a.exit_signal = SIGCHLD;
    a.set_tid = (uint64_t)(uintptr_t)&t1;
    long e3 = syscall(435, &a, 88);
    int v3 = errno;
    int ok4 = (e1 == -1 && v1 == EFAULT && e2 == -1 && v2 == EEXIST &&
               e3 == -1 && v3 == EINVAL);
    check("clone3 set_tid root/newpid/errors", ok1 && ok2 && ok3 && ok4);

    /* unprivileged set_tid -> EPERM */
    pid_t p = fork();
    if (p == 0) {
        setgid(1000); setuid(1000);
        uint32_t t = 4400;
        struct clone_args_x b; memset(&b, 0, sizeof(b));
        b.exit_signal = SIGCHLD;
        b.set_tid = (uint64_t)(uintptr_t)&t;
        b.set_tid_size = 1;
        errno = 0;
        long x = syscall(435, &b, 88);
        _exit(x == -1 && errno == EPERM ? 0 : 7);
    }
    st = 0; waitpid(p, &st, 0);
    check("clone3 set_tid unprivileged EPERM",
          WIFEXITED(st) && WEXITSTATUS(st) == 0);
    return 0;
}

static int test_cgroup_clone(void)
{
    mkdir("/tmp/cg", 0755);
    long m = syscall(21, "cgroup", "/tmp/cg", "cgroup", 0, NULL);
    mkdir("/tmp/cg/sub", 0755);
    int dfd = open("/tmp/cg/sub", O_RDONLY | O_DIRECTORY);
    if (m != 0 && m != -16) { check("clone3 CLONE_INTO_CGROUP", 0); return 0; }
    struct clone_args_x a; memset(&a, 0, sizeof(a));
    a.flags = CLONE_INTO_CGROUP;
    a.exit_signal = SIGCHLD;
    a.cgroup = (uint64_t)(uintptr_t)dfd;
    long r = syscall(435, &a, 88);
    if (r == 0) { usleep(100000); _exit(0); }
    char procs[256]; memset(procs, 0, sizeof(procs));
    int fd = open("/tmp/cg/sub/cgroup.procs", O_RDONLY);
    int n = fd >= 0 ? (int)read(fd, procs, sizeof(procs) - 1) : -1;
    if (fd >= 0) close(fd);
    char want[32]; snprintf(want, sizeof(want), "%ld", r);
    int st = 0; if (r > 0) waitpid((pid_t)r, &st, 0);
    check("clone3 CLONE_INTO_CGROUP membership",
          dfd >= 0 && r > 0 && n > 0 && strstr(procs, want));
    if (dfd >= 0) close(dfd);
    rmdir("/tmp/cg/sub");
    return 0;
}

static int test_wait_edges(void)
{
    /* WNOHANG with a live child returns 0; invalid options EINVAL. */
    pid_t p = fork();
    if (p == 0) { usleep(200000); _exit(4); }
    int st = 0;
    long w = waitpid(p, &st, WNOHANG);
    errno = 0;
    long bad = wait4(-1, &st, 0x4000000, NULL);
    int ebad = errno;
    long w2 = waitpid(p, &st, 0);
    check("wait4 WNOHANG/invalid-options", w == 0 && bad == -1 &&
          ebad == EINVAL && w2 == p && WEXITSTATUS(st) == 4);

    /* SIGSTOP -> WUNTRACED, WNOWAIT, SIGCONT -> WCONTINUED. */
    p = fork();
    if (p == 0) {
        raise(SIGSTOP);
        for (;;) usleep(10000);
        _exit(6);
    }
    usleep(100000);
    unsigned char info[128]; memset(info, 0, sizeof(info));
    long si1 = syscall(284, 1, p, info, WSTOPPED | WNOWAIT, NULL);
    long si2 = syscall(284, 1, p, info, WSTOPPED | WNOWAIT, NULL);
    int sicode = 0; memcpy(&sicode, info + 8, 4);
    int wst = 0;
    long s1 = waitpid(p, &wst, WUNTRACED | WNOHANG);
    kill(p, SIGCONT);
    usleep(100000);
    int cst = 0;
    long c1 = waitpid(p, &cst, WCONTINUED);
    kill(p, SIGKILL);
    int kst = 0; waitpid(p, &kst, 0);
    check("wait stop/continue/WNOWAIT", s1 == p && WIFSTOPPED(wst) &&
          si1 == 0 && si2 == 0 && sicode == 5 &&
          c1 == p && (cst & 0xffff) == 0xffff && WIFSIGNALED(kst));

    /* P_PGID pid=0 waits for a child in the caller's process group. */
    p = fork();
    if (p == 0) _exit(7);
    memset(info, 0, sizeof(info));
    long pg = syscall(284, 2, 0, info, WEXITED, NULL);
    int pgcode = 0, pgstatus = -1; memcpy(&pgcode, info + 8, 4); memcpy(&pgstatus, info + 20, 4);
    check("waitid P_PGID pid=0", pg == 0 && pgcode == 1 && pgstatus == 7 && p > 0);

    /* WNOWAIT on a zombie keeps it reapable. */
    p = fork();
    if (p == 0) _exit(8);
    usleep(100000);
    memset(info, 0, sizeof(info));
    long nw = syscall(284, 1, p, info, WEXITED | WNOWAIT, NULL);
    int nwst = 0; long rw = waitpid(p, &nwst, 0);
    check("waitid WNOWAIT keeps zombie", nw == 0 && rw == p &&
          WIFEXITED(nwst) && WEXITSTATUS(nwst) == 8);
    return 0;
}

int main(void)
{
    setbuf(stdout, NULL);
    printf("CLONETEST start\n");
    test_exit_signal();
    test_pidfd();
    test_set_tid();
    test_cgroup_clone();
    test_wait_edges();
    printf("CLONETEST total=%d failures=%d\n", total, fails);
    printf(fails ? "CLONETEST FAIL\n" : "CLONETEST OK\n");
    return 0;
}
