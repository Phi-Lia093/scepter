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
#include <sys/time.h>
#include <sys/resource.h>
#include <sys/uio.h>
#include <sys/syscall.h>

static int total, fails;
static void check(const char *name, int ok)
{
    total++;
    if (!ok) fails++;
    printf("PT %-38s %s\n", name, ok ? "ok" : "FAIL");
}
static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

struct clone_args_x {
    uint64_t flags, pidfd, child_tid, parent_tid, exit_signal;
    uint64_t stack, stack_size, tls, set_tid, set_tid_size, cgroup;
};

static int x_setsched(int pid, int policy, int prio)
{
    struct sched_param sp; sp.sched_priority = prio;
    return (int)syscall(156, pid, policy, &sp);
}
static int x_getsched(int pid) { return (int)syscall(157, pid); }
static int x_setparam(int pid, int prio)
{
    struct sched_param sp; sp.sched_priority = prio;
    return (int)syscall(154, pid, &sp);
}
static int x_getparam(int pid, int *prio)
{
    struct sched_param sp; sp.sched_priority = -1;
    int r = (int)syscall(155, pid, &sp);
    if (prio) *prio = sp.sched_priority;
    return r;
}

static int test_sched_basic(void)
{
    struct rlimit rl;
    getrlimit(RLIMIT_RTPRIO, &rl);
    int ok0 = (rl.rlim_cur == 0);
    int r = x_setsched(0, SCHED_FIFO, 50);
    int gs = x_getsched(0);
    int gp = -1;
    int gpr = x_getparam(0, &gp);
    int ok1 = (r == 0 && gs == SCHED_FIFO && gpr == 0 && gp == 50);
    int ok2 = (x_setparam(0, 60) == 0 && x_getparam(0, &gp) == 0 && gp == 60);
    int ok3 = (x_setparam(0, 100) == -1 && errno == EINVAL &&
               x_setsched(0, 99, 0) == -1 && errno == EINVAL &&
               x_setsched(0, SCHED_OTHER, 0) == 0);
    x_setsched(0, SCHED_OTHER, 0);
    int ok4 = (x_getsched(0) == SCHED_OTHER &&
               x_getparam(0, &gp) == 0 && gp == 0);
    x_setsched(0, SCHED_OTHER, 0);
    check("sched policy/param API + rlimit", ok0 && ok1 && ok2 && ok3 && ok4);

    pid_t p = fork();
    if (p == 0) {
        setgid(1000); setuid(1000);
        struct sched_param x = { 10 };
        errno = 0;
        long a = x_setsched(0, SCHED_FIFO, 10); int ea = errno;
        _exit(a == -1 && ea == EPERM ? 0 : 4);
    }
    int st = 0; waitpid(p, &st, 0);
    check("RT scheduler unprivileged EPERM", WIFEXITED(st) && WEXITSTATUS(st) == 0);

    struct rlimit f0 = { 100u * 512u, RLIM_INFINITY };
    setrlimit(RLIMIT_FSIZE, &f0);
    long ul = syscall(58, 1, 0);
    long us = syscall(58, 2, 512);  /* 512 blocks = 256 KiB */
    struct rlimit f1; getrlimit(RLIMIT_FSIZE, &f1);
    long ul2 = syscall(58, 1, 0);
    struct rlimit inf = { RLIM_INFINITY, RLIM_INFINITY };
    setrlimit(RLIMIT_FSIZE, &inf);
    check("ulimit legacy get/set", ul == 100 && us == 0 &&
          f1.rlim_cur == 512u * 512u && ul2 == 512);

    errno = 0;
    int gp0 = getpriority(PRIO_PROCESS, 0);
    int sp0 = setpriority(PRIO_PROCESS, 0, 5);
    int gp1 = getpriority(PRIO_PROCESS, 0);
    setpriority(PRIO_PROCESS, 0, 0);
    check("nice/getpriority/setpriority", gp0 == 0 && sp0 == 0 && gp1 == 5);
    p = fork();
    if (p == 0) {
        setgid(1000); setuid(1000);
        errno = 0; int a = setpriority(PRIO_PROCESS, 0, -2); int ea = errno;
        int b = setpriority(PRIO_PROCESS, 0, 3);
        _exit(a == -1 && ea == EACCES && b == 0 ? 0 : 5);
    }
    st = 0; waitpid(p, &st, 0);
    check("setpriority unprivileged limits", WIFEXITED(st) && WEXITSTATUS(st) == 0);

    int iop = (2 << 13) | 4;
    long is = syscall(289, 1, 0, iop);
    long ig = syscall(290, 1, 0);
    int badclass = syscall(289, 1, 0, (3 << 13) | 2);
    int nodata = syscall(289, 1, 0, (0 << 13) | 3);
    int e1 = errno;
    errno = 0;
    int badclass2 = syscall(289, 1, 0, (3 << 13) | 2); int e2 = errno;
    errno = 0;
    int nodata2 = syscall(289, 1, 0, (0 << 13) | 3); int e3 = errno;
    errno = 0;
    long rget = syscall(290, 1, 999999); int e4 = errno;
    check("ioprio set/get/validation", is == 0 && ig == iop &&
          badclass2 == -1 && e2 == EINVAL && nodata2 == -1 &&
          e3 == EINVAL && rget == -1 && e4 == ESRCH);
    p = fork();
    if (p == 0) {
        setgid(1000); setuid(1000);
        int a = syscall(289, 1, 0, (1 << 13) | 1); /* RT needs CAP_SYS_ADMIN */
        int b = syscall(289, 1, 0, (2 << 13) | 3);
        _exit(a == -1 && errno == EPERM && b == 0 ? 0 : 6);
    }
    st = 0; waitpid(p, &st, 0);
    check("ioprio RT privilege", WIFEXITED(st) && WEXITSTATUS(st) == 0);
    return 0;
}

struct sched_shared {
    volatile int start;
    volatile int done[4];
    volatile unsigned long iters[4];
    volatile int seen_pol[4];
    volatile int seen_nice[4];
    volatile int seen_r;
    volatile unsigned long long end_ms;
};

static int run_busy_child(int slot, int policy, int prio, int nicev,
                          struct sched_shared *sh, int fd, uint64_t dur_ms)
{
    pid_t p = fork();
    if (p == 0) {
        if (nicev != 0) setpriority(PRIO_PROCESS, 0, nicev);
        int sr = x_setsched(0, policy, prio);
        if (sr < 0) _exit(2);
        sh->seen_pol[slot] = x_getsched(0);
        sh->seen_nice[slot] = getpriority(PRIO_PROCESS, 0);
        char ch;
        if (read(fd, &ch, 1) != 1) _exit(1);
        uint64_t end = sh->end_ms ? sh->end_ms : now_ms() + dur_ms;
        unsigned long n = 0;
        while (now_ms() < end) n++;
        sh->iters[slot] = n;
        sh->done[slot] = 1;
        _exit(0);
    }
    return p;
}

static int test_sched_policy(void)
{
    struct sched_shared *sh = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                                   MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    int pp[2]; pipe(pp);
    pid_t kids[4];
    kids[0] = run_busy_child(0, SCHED_FIFO, 60, 0, sh, pp[0], 350);
    kids[1] = run_busy_child(1, SCHED_FIFO, 40, 0, sh, pp[0], 350);
    kids[2] = run_busy_child(2, SCHED_OTHER, 0, 0, sh, pp[0], 350);
    char buf[8] = {1,1,1,1,1,1,1,1};
    sh->end_ms = now_ms() + 350;
    close(pp[0]);
    write(pp[1], buf, 3); close(pp[1]);
    for (int i = 0; i < 3; i++) waitpid(kids[i], NULL, 0);
    int rtok = sh->iters[0] > 0 &&
               sh->iters[1] < sh->iters[0] / 8 &&
               sh->iters[2] < sh->iters[0] / 8;
    check("RT FIFO priority ordering", rtok);

    /* RR equal-priority sharing */
    memset((void *)sh, 0, sizeof(*sh));
    pipe(pp);
    kids[0] = run_busy_child(0, SCHED_RR, 50, 0, sh, pp[0], 450);
    kids[1] = run_busy_child(1, SCHED_RR, 50, 0, sh, pp[0], 450);
    sh->end_ms = now_ms() + 450;
    close(pp[0]); write(pp[1], buf, 2); close(pp[1]);
    for (int i = 0; i < 2; i++) waitpid(kids[i], NULL, 0);
    unsigned long a = sh->iters[0], b = sh->iters[1];
    int rrok = a > 0 && b > 0 && a * 3 > b && b * 3 > a;
    check("SCHED_RR round-robin fairness", rrok);

    /* Fair-share nice weighting: nice 0 vs nice 5 (~3:1). */
    memset((void *)sh, 0, sizeof(*sh));
    pipe(pp);
    kids[0] = run_busy_child(0, SCHED_OTHER, 0, 0, sh, pp[0], 600);
    kids[1] = run_busy_child(1, SCHED_OTHER, 0, 5, sh, pp[0], 600);
    sh->end_ms = now_ms() + 600;
    close(pp[0]); write(pp[1], buf, 2); close(pp[1]);
    for (int i = 0; i < 2; i++) waitpid(kids[i], NULL, 0);
    a = sh->iters[0]; b = sh->iters[1];
    int niceok = a > b && a > b * 3 / 2;
    check("nice-weighted fair scheduling", niceok);

    /* sched_yield lets an equal-priority FIFO peer run. */
    memset((void *)sh, 0, sizeof(*sh));
    pipe(pp);
    pid_t y1 = fork();
    if (y1 == 0) {
        char ch; read(pp[0], &ch, 1);
        x_setsched(0, SCHED_FIFO, 30);
        uint64_t end = now_ms() + 120;
        while (now_ms() < end) { sched_yield(); sh->iters[0]++; }
        _exit(0);
    }
    pid_t y2 = fork();
    if (y2 == 0) {
        char ch; read(pp[0], &ch, 1);
        x_setsched(0, SCHED_FIFO, 30);
        uint64_t end = now_ms() + 120;
        while (now_ms() < end) sh->iters[1]++;
        _exit(0);
    }
    close(pp[0]); write(pp[1], buf, 2); close(pp[1]);
    waitpid(y1, NULL, 0); waitpid(y2, NULL, 0);
    check("FIFO sched_yield rotates", sh->iters[1] > 0);
    printf("  yield a=%lu b=%lu\n", sh->iters[0], sh->iters[1]);

    munmap(sh, 4096);
    return 0;
}

static int test_vfork(void)
{
    static volatile int marker = 11;
    static volatile int pmark = 0;
    pid_t p = vfork();
    if (p == 0) {
        marker = 77;          /* shared address space */
        _exit(7);
    }
    int st = 0;
    int wr = (p > 0) ? waitpid(p, &st, 0) : -1;
    int ok1 = (p > 0 && marker == 77 && wr == p &&
               WIFEXITED(st) && WEXITSTATUS(st) == 7);
    check("literal vfork shared mm + exit block", ok1);

    pmark = 123;
    p = vfork();
    if (p == 0) {
        char *av[] = { "/bin/echo", "VFORK_EXEC", NULL };
        char *ev[] = { NULL };
        execve("/bin/echo", av, ev);
        _exit(99);
    }
    st = 0;
    wr = (p > 0) ? waitpid(p, &st, 0) : -1;
    check("vfork+exec preserves parent image", p > 0 && pmark == 123 &&
          wr == p && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    return 0;
}

static int test_scripts_and_aout(void)
{
    const char *sp = "/tmp/pt_script";
    int fd = open(sp, O_CREAT | O_TRUNC | O_WRONLY, 0755);
    const char *body = "#!/bin/sh\necho SCRIPT_OK \"$@\"\n";
    if (fd >= 0) { write(fd, body, strlen(body)); close(fd); chmod(sp, 0755); }
    int pp[2]; pipe(pp);
    pid_t p = fork();
    if (p == 0) {
        dup2(pp[1], 1); close(pp[0]); close(pp[1]);
        char *av[] = { (char *)sp, "one", "two", NULL };
        char *ev[] = { "PATH=/bin", NULL };
        execve(sp, av, ev);
        _exit(90);
    }
    close(pp[1]);
    char out[256]; memset(out, 0, sizeof(out));
    int n = (int)read(pp[0], out, sizeof(out) - 1);
    close(pp[0]);
    int st = 0; waitpid(p, &st, 0);
    check("shebang script argv propagation", n > 0 &&
          strstr(out, "SCRIPT_OK one two") && WIFEXITED(st) && WEXITSTATUS(st) == 0);

    fd = open("/tmp/pt_script_arg", O_CREAT | O_TRUNC | O_WRONLY, 0755);
    const char *b2 = "#!/bin/sh -e\necho ARG_OK\n";
    if (fd >= 0) { write(fd, b2, strlen(b2)); close(fd); chmod("/tmp/pt_script_arg", 0755); }
    pipe(pp);
    p = fork();
    if (p == 0) {
        dup2(pp[1], 1); close(pp[0]); close(pp[1]);
        char *av[] = { "/tmp/pt_script_arg", NULL };
        char *ev[] = { NULL };
        execve("/tmp/pt_script_arg", av, ev);
        _exit(91);
    }
    close(pp[1]);
    memset(out, 0, sizeof(out));
    n = (int)read(pp[0], out, sizeof(out) - 1); close(pp[0]);
    st = 0; waitpid(p, &st, 0);
    check("shebang optional single argument", n > 0 && strstr(out, "ARG_OK") &&
          WIFEXITED(st) && WEXITSTATUS(st) == 0);

    p = fork();
    if (p == 0) {
        char *av[] = { "/tmp/no-such-interp-script", NULL };
        execve("/tmp/pt_nointerp", av, NULL);
        _exit(errno == ENOENT ? 0 : 1);
    }
    st = 0; waitpid(p, &st, 0);
    check("shebang missing interpreter ENOENT", WIFEXITED(st) && WEXITSTATUS(st) == 0);

    /* QMAGIC a.out: header + mov $1,eax; mov $42,ebx; int 0x80 */
    uint32_t hdr[8] = { 0x00cc, 44, 0, 0, 0, 0x1020, 0, 0 };
    unsigned char code[12] = { 0xb8,1,0,0,0, 0xbb,42,0,0,0, 0xcd,0x80 };
    unsigned char img[44]; memcpy(img, hdr, 32); memcpy(img + 32, code, 12);
    fd = open("/tmp/pt_aout", O_CREAT | O_TRUNC | O_WRONLY, 0755);
    if (fd >= 0) { write(fd, img, 44); close(fd); chmod("/tmp/pt_aout", 0755); }
    p = fork();
    if (p == 0) {
        char *av[] = { "/tmp/pt_aout", NULL };
        char *ev[] = { NULL };
        execve("/tmp/pt_aout", av, ev);
        _exit(99);
    }
    st = 0; waitpid(p, &st, 0);
    check("legacy a.out QMAGIC execution", WIFEXITED(st) && WEXITSTATUS(st) == 42);
    return 0;
}

static int test_process_vm(void)
{
    int go[2], done[2], res[2];
    pipe(go); pipe(done); pipe(res);
    pid_t p = fork();
    if (p == 0) {
        close(go[1]); close(done[0]); close(res[0]);
        char *buf = mmap((void *)0x50000000, 8192, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        char *ro = mmap((void *)0x50004000, 4096, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        strcpy(buf, "CHILD-INITIAL");
        strcpy(ro, "READONLY");
        mprotect(ro, 4096, PROT_READ);
        char c = 1; write(done[1], &c, 1);
        read(go[0], &c, 1);
        int ok = (strcmp(buf, "PARENT-WRITE") == 0);
        write(res[1], &ok, sizeof(ok));
        _exit(0);
    }
    close(go[0]); close(done[1]); close(res[1]);
    char c; read(done[0], &c, 1);
    /* 2 local iovs vs 1 remote iov: streaming cross-process read. */
    char b[64]; memset(b, 0, sizeof(b));
    struct iovec l2[2] = { { b, 5 }, { b + 5, 8 } };
    struct iovec r1 = { (void *)0x50000000, 13 };
    ssize_t r = syscall(347, p, l2, 2, &r1, 1, 0);
    int ok1 = (r == 13 && memcmp(b, "CHILD-INITIAL", 13) == 0);
    /* cross-process write, again mismatched iovec counts */
    char w[16]; strcpy(w, "PARENT-WRITE");
    struct iovec wl2[2] = { { w, 6 }, { w + 6, 7 } };
    ssize_t wr = syscall(348, p, wl2, 2, &r1, 1, 0);
    int ok2 = (wr == 13);
    /* writing a read-only target mapping must fail */
    struct iovec ro = { (void *)0x50004000, 4 };
    struct iovec wl1 = { w, 4 };
    errno = 0;
    ssize_t rw = syscall(348, p, &wl1, 1, &ro, 1, 0);
    int ok3 = (rw == -1 && errno == EFAULT);
    int okflag = (syscall(347, p, l2, 2, &r1, 1, 1) == -1 && errno == EINVAL);
    int okpid = (syscall(347, 999999, l2, 2, &r1, 1, 0) == -1 && errno == ESRCH);
    write(go[1], "x", 1);
    int cres = 0; read(res[0], &cres, sizeof(cres));
    int st = 0; waitpid(p, &st, 0);
    check("process_vm cross-process r/w", ok1 && ok2 && ok3 && cres &&
          WIFEXITED(st) && WEXITSTATUS(st) == 0);
    check("process_vm flags/ESRCH", okflag && okpid);
    return 0;
}

int main(void)
{
    setbuf(stdout, NULL);
    printf("PROCTEST start\n");
    test_sched_basic();
    test_sched_policy();
    test_vfork();
    test_scripts_and_aout();
    test_process_vm();
    printf("PROCTEST total=%d failures=%d\n", total, fails);
    printf(fails ? "PROCTEST FAIL\n" : "PROCTEST OK\n");
    return 0;
}
