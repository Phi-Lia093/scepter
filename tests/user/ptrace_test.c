#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <errno.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#define PTRACE_TRACEME 0
#define PTRACE_PEEKDATA 2
#define PTRACE_POKEDATA 5
#define PTRACE_PEEKUSR 3
#define PTRACE_POKEUSR 6
#define PTRACE_CONT 7
#define PTRACE_SINGLESTEP 9
#define PTRACE_GETREGS 12
#define PTRACE_SETREGS 13
#define PTRACE_ATTACH 16
#define PTRACE_DETACH 17
#define PTRACE_SYSCALL 24
#define PTRACE_SETOPTIONS 0x4200
#define PTRACE_GETSIGINFO 0x4202
#define PTRACE_SETSIGINFO 0x4203
#define PTRACE_GETEVENTMSG 0x4201
#define PTRACE_GETFPREGS 14
#define PTRACE_SETFPREGS 15
#define PTRACE_O_TRACEFORK 2
#define PTRACE_O_TRACEEXEC 0x10
#define PTRACE_O_TRACEEXIT 0x40
#define PTRACE_O_TRACESYSGOOD 1

struct regs32 {
    uint32_t ebx, ecx, edx, esi, edi, ebp, eax;
    uint32_t ds, es, fs, gs, orig_eax, eip, cs, eflags, esp, ss;
};

static volatile uint32_t g_data = 0x11223344u;

static long ptrace_raw(int req, int pid, void *addr, void *data)
{
    return syscall(26, req, pid, addr, data);
}

static int stopped(int st, int sig)
{
    return WIFSTOPPED(st) && WSTOPSIG(st) == sig;
}

static int test_attach_peek(void)
{
    pid_t pid = fork();
    if (pid == 0) {
        ptrace_raw(PTRACE_TRACEME, 0, 0, 0);
        raise(SIGSTOP);
        _exit(g_data == 0x55667788u ? 0 : 9);
    }
    int st = 0;
    pid_t w = waitpid(pid, &st, 0);
    if (w != pid || !stopped(st, SIGSTOP)) { printf("T1 stop fail st=%x\n", st); return 0; }
    long v = ptrace_raw(PTRACE_PEEKDATA, pid, (void *)&g_data, 0);
    struct regs32 r;
    long g = ptrace_raw(PTRACE_GETREGS, pid, &r, 0);
    long pu = ptrace_raw(PTRACE_PEEKUSR, pid, (void *)(6 * 4), 0);
    long p = ptrace_raw(PTRACE_POKEDATA, pid, (void *)&g_data, (void *)0x55667788u);
    long c = ptrace_raw(PTRACE_CONT, pid, 0, 0);
    w = waitpid(pid, &st, 0);
    printf("T1 peek=%x getregs=%ld eip=%x peekusr=%lx poke=%ld cont=%ld exit=%d st=%x\n",
           (unsigned)v, g, r.eip, pu, p, c, WIFEXITED(st) ? WEXITSTATUS(st) : -1, st);
    return (unsigned)v == 0x11223344u && g == 0 && r.eip != 0 && p == 0 && c == 0 &&
           WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

static int test_syscall_stop(void)
{
    pid_t pid = fork();
    if (pid == 0) {
        ptrace_raw(PTRACE_TRACEME, 0, 0, 0);
        raise(SIGSTOP);
        long x = syscall(SYS_getpid);
        _exit(x == getpid() ? 0 : 7);
    }
    int st = 0;
    pid_t w = waitpid(pid, &st, 0);
    if (w != pid || !stopped(st, SIGSTOP)) { printf("T2 stop fail st=%x\n", st); return 0; }
    long so = ptrace_raw(PTRACE_SETOPTIONS, pid, 0, (void *)PTRACE_O_TRACESYSGOOD);
    long r1 = ptrace_raw(PTRACE_SYSCALL, pid, 0, 0);
    struct regs32 r; uint32_t nr = 0; int entry_ok = 0, exit_ok = 0;
    long g1 = 0, g2 = 0, r2 = 0, c = 0;
    for (int i = 0; i < 16; i++) {
        memset(&r, 0, sizeof(r));
        w = waitpid(pid, &st, 0);
        g1 = ptrace_raw(PTRACE_GETREGS, pid, &r, 0);
        if (!stopped(st, 0x85)) break;
        nr = r.orig_eax;
        if (nr == SYS_getpid) {
            entry_ok = 1;
            r2 = ptrace_raw(PTRACE_SYSCALL, pid, 0, 0);
            w = waitpid(pid, &st, 0);
            memset(&r, 0, sizeof(r));
            g2 = ptrace_raw(PTRACE_GETREGS, pid, &r, 0);
            exit_ok = stopped(st, 0x85) && r.orig_eax == SYS_getpid && r.eax == (uint32_t)pid;
            c = ptrace_raw(PTRACE_CONT, pid, 0, 0);
            w = waitpid(pid, &st, 0);
            break;
        }
        r2 = ptrace_raw(PTRACE_SYSCALL, pid, 0, 0);
    }
    printf("T2 nr=%u setopt=%ld g1=%ld r1=%ld entry=%d r2=%ld g2=%ld eax=%x exit=%d c=%ld st=%x\n",
           nr, so, g1, r1, entry_ok, r2, g2, r.eax, exit_ok, c, st);
    return so == 0 && r1 == 0 && g1 == 0 && entry_ok && r2 == 0 && g2 == 0 && exit_ok &&
           c == 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

static int test_signal_siginfo(void)
{
    pid_t pid = fork();
    if (pid == 0) {
        ptrace_raw(PTRACE_TRACEME, 0, 0, 0);
        kill(getpid(), SIGUSR1);
        _exit(0);
    }
    int st = 0;
    pid_t w = waitpid(pid, &st, 0);
    if (w != pid || !stopped(st, SIGUSR1)) { printf("T3 stop fail st=%x\n", st); return 0; }
    unsigned char si[128]; memset(si, 0, sizeof(si));
    long gi = ptrace_raw(PTRACE_GETSIGINFO, pid, si, 0);
    int signo, code, spid;
    memcpy(&signo, si, 4); memcpy(&code, si + 8, 4); memcpy(&spid, si + 12, 4);
    long c = ptrace_raw(PTRACE_CONT, pid, 0, 0);
    w = waitpid(pid, &st, 0);
    printf("T3 getinfo=%ld signo=%d code=%d pid=%d/%d cont=%ld exit=%d\n",
           gi, signo, code, spid, (int)pid, c, WIFEXITED(st) ? WEXITSTATUS(st) : -1);
    return gi == 0 && signo == SIGUSR1 && code == 0 && spid == (int)pid && c == 0 &&
           WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

static int test_singlestep(void)
{
    pid_t pid = fork();
    if (pid == 0) {
        ptrace_raw(PTRACE_TRACEME, 0, 0, 0);
        raise(SIGSTOP);
        volatile int a = 1; a += 2;
        _exit(a == 3 ? 0 : 5);
    }
    int st = 0;
    pid_t w = waitpid(pid, &st, 0);
    if (w != pid || !stopped(st, SIGSTOP)) { printf("T4 stop fail st=%x\n", st); return 0; }
    struct regs32 r1, r2; memset(&r1, 0, sizeof(r1)); memset(&r2, 0, sizeof(r2));
    long g1 = ptrace_raw(PTRACE_GETREGS, pid, &r1, 0);
    long s = ptrace_raw(PTRACE_SINGLESTEP, pid, 0, 0);
    pid_t w1 = waitpid(pid, &st, 0); int st1 = st;
    long g2 = ptrace_raw(PTRACE_GETREGS, pid, &r2, 0);
    int ok = stopped(st, SIGTRAP) && g1 == 0 && s == 0 && g2 == 0 && r1.eip != r2.eip;
    long c = ptrace_raw(PTRACE_CONT, pid, 0, 0);
    w = waitpid(pid, &st, 0);
    printf("T4 get1=%ld step=%ld eip1=%x eip2=%x stop=%d g2=%ld w1=%d st1=%x cont=%ld exit=%d st=%x\n",
           g1, s, r1.eip, r2.eip, ok, g2, (int)w1, st1, c, WIFEXITED(st) ? WEXITSTATUS(st) : -1, st);
    return ok && c == 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

static int test_traceme_exec(void)
{
    pid_t pid = fork();
    if (pid == 0) {
        ptrace_raw(PTRACE_TRACEME, 0, 0, 0);
        execl("/bin/ptrace_test", "ptrace_test", "child", (char *)0);
        _exit(11);
    }
    int st = 0;
    pid_t w = waitpid(pid, &st, 0);
    if (w != pid || !stopped(st, SIGTRAP)) { printf("T5 exec stop fail st=%x\n", st); return 0; }
    long c = ptrace_raw(PTRACE_CONT, pid, 0, 0);
    w = waitpid(pid, &st, 0);
    printf("T5 cont=%ld exit=%d st=%x\n", c, WIFEXITED(st) ? WEXITSTATUS(st) : -1, st);
    return c == 0 && WIFEXITED(st) && WEXITSTATUS(st) == 42;
}

static int test_attach_detach(void)
{
    pid_t pid = fork();
    if (pid == 0) {
        for (;;) pause();
    }
    usleep(50000);
    long a = ptrace_raw(PTRACE_ATTACH, pid, 0, 0);
    int st = 0;
    pid_t w = waitpid(pid, &st, 0);
    int ok = (a == 0 && w == pid && stopped(st, SIGSTOP));
    long d = ptrace_raw(PTRACE_DETACH, pid, 0, 0);
    kill(pid, SIGKILL);
    w = waitpid(pid, &st, 0);
    int killed = (w == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);
    printf("T6 attach=%ld stop=%d detach=%ld killed=%d st=%x\n", a, ok, d, killed, st);
    return ok && d == 0 && killed;
}


static volatile int usr1_seen_pid;
static void usr1_handler(int sig, siginfo_t *si, void *uc)
{
    (void)sig; (void)uc;
    usr1_seen_pid = si->si_pid;
}

static int test_setsiginfo(void)
{
    pid_t pid = fork();
    if (pid == 0) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = usr1_handler;
        sa.sa_flags = SA_SIGINFO;
        sigaction(SIGUSR1, &sa, 0);
        ptrace_raw(PTRACE_TRACEME, 0, 0, 0);
        kill(getpid(), SIGUSR1);
        _exit(usr1_seen_pid == 999 ? 0 : 3);
    }
    int st = 0;
    pid_t w = waitpid(pid, &st, 0);
    if (w != pid || !stopped(st, SIGUSR1)) { printf("T7 stop fail st=%x\n", st); return 0; }
    unsigned char si[128]; memset(si, 0, sizeof(si));
    long gi = ptrace_raw(PTRACE_GETSIGINFO, pid, si, 0);
    int newpid = 999;
    memcpy(si + 12, &newpid, 4);
    long gs = ptrace_raw(PTRACE_SETSIGINFO, pid, 0, si);
    long c = ptrace_raw(PTRACE_CONT, pid, 0, (void *)SIGUSR1);
    w = waitpid(pid, &st, 0);
    printf("T7 get=%ld set=%ld cont=%ld exit=%d\n", gi, gs, c, WIFEXITED(st) ? WEXITSTATUS(st) : -1);
    return gi == 0 && gs == 0 && c == 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

static int test_setregs(void)
{
    pid_t pid = fork();
    if (pid == 0) {
        ptrace_raw(PTRACE_TRACEME, 0, 0, 0);
        raise(SIGSTOP);
        long x = syscall(SYS_getpid);
        _exit(x == 4242 ? 0 : 7);
    }
    int st = 0;
    pid_t w = waitpid(pid, &st, 0);
    if (w != pid || !stopped(st, SIGSTOP)) { printf("T8 stop fail st=%x\n", st); return 0; }
    ptrace_raw(PTRACE_SETOPTIONS, pid, 0, (void *)PTRACE_O_TRACESYSGOOD);
    ptrace_raw(PTRACE_SYSCALL, pid, 0, 0);
    struct regs32 r; int found = 0; long g2 = -1;
    for (int i = 0; i < 16; i++) {
        memset(&r, 0, sizeof(r));
        w = waitpid(pid, &st, 0);
        if (!stopped(st, 0x85)) break;
        ptrace_raw(PTRACE_GETREGS, pid, &r, 0);
        if (r.orig_eax == SYS_getpid) {
            found = 1;
            ptrace_raw(PTRACE_SYSCALL, pid, 0, 0);
            w = waitpid(pid, &st, 0);
            memset(&r, 0, sizeof(r));
            g2 = ptrace_raw(PTRACE_GETREGS, pid, &r, 0);
            break;
        }
        ptrace_raw(PTRACE_SYSCALL, pid, 0, 0);
    }
    int oldeax = (int)r.eax;
    r.eax = 4242;
    long sr = ptrace_raw(PTRACE_SETREGS, pid, &r, 0);
    long c = ptrace_raw(PTRACE_CONT, pid, 0, 0);
    w = waitpid(pid, &st, 0);
    printf("T8 found=%d g2=%ld oldeax=%d setregs=%ld cont=%ld exit=%d\n",
           found, g2, oldeax, sr, c, WIFEXITED(st) ? WEXITSTATUS(st) : -1);
    return found && g2 == 0 && oldeax == pid && sr == 0 && c == 0 &&
           WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

static int test_tracefork(void)
{
    pid_t a = fork();
    if (a == 0) {
        ptrace_raw(PTRACE_TRACEME, 0, 0, 0);
        raise(SIGSTOP);
        pid_t b = fork();
        if (b == 0) _exit(0);
        _exit(b > 0 ? 0 : 9);
    }
    int st = 0;
    pid_t w = waitpid(a, &st, 0);
    if (w != a || !stopped(st, SIGSTOP)) { printf("T9 initial stop fail st=%x\n", st); return 0; }
    long so = ptrace_raw(PTRACE_SETOPTIONS, a, 0, (void *)PTRACE_O_TRACEFORK);
    ptrace_raw(PTRACE_CONT, a, 0, 0);
    int a_event = 0, b_stop = 0, bpid = -1, a_done = 0, b_done = 0;
    int aest = 0, bst = 0;
    uint32_t msg = 0;
    for (int i = 0; i < 16 && !(a_done && b_done); i++) {
        w = waitpid(-1, &st, 0);
        if (w < 0) break;
        if (w == a) {
            if (WIFSTOPPED(st)) {
                if (WSTOPSIG(st) == SIGTRAP) {
                    a_event = 1;
                    ptrace_raw(PTRACE_GETEVENTMSG, a, &msg, 0);
                    ptrace_raw(PTRACE_CONT, a, 0, 0);
                } else {
                    ptrace_raw(PTRACE_CONT, a, 0, 0);
                }
            } else {
                a_done = 1; aest = st;
            }
        } else {
            if (bpid < 0) bpid = (int)w;
            if (WIFSTOPPED(st)) {
                if (WSTOPSIG(st) == SIGSTOP) b_stop = 1;
                ptrace_raw(PTRACE_CONT, w, 0, 0);
            } else {
                b_done = 1; bst = st;
            }
        }
    }
    printf("T9 setopt=%ld a_event=%d msg=%d bstop=%d/%d aexit=%d bexit=%d\n",
           so, a_event, (int)msg, b_stop, bpid,
           a_done && WIFEXITED(aest) ? WEXITSTATUS(aest) : -1,
           b_done && WIFEXITED(bst) ? WEXITSTATUS(bst) : -1);
    return so == 0 && a_event && (int)msg == bpid && b_stop &&
           bpid > 0 && a_done && WIFEXITED(aest) && WEXITSTATUS(aest) == 0 &&
           b_done && WIFEXITED(bst) && WEXITSTATUS(bst) == 0;
}

static int test_traceexit(void)
{
    pid_t pid = fork();
    if (pid == 0) {
        ptrace_raw(PTRACE_TRACEME, 0, 0, 0);
        raise(SIGSTOP);
        _exit(33);
    }
    int st = 0;
    pid_t w = waitpid(pid, &st, 0);
    if (w != pid || !stopped(st, SIGSTOP)) { printf("T10 stop fail st=%x\n", st); return 0; }
    ptrace_raw(PTRACE_SETOPTIONS, pid, 0, (void *)PTRACE_O_TRACEEXIT);
    ptrace_raw(PTRACE_CONT, pid, 0, 0);
    w = waitpid(pid, &st, 0);
    int ev = stopped(st, SIGTRAP);
    uint32_t msg = 0;
    if (ev) ptrace_raw(PTRACE_GETEVENTMSG, pid, &msg, 0);
    long c = ev ? ptrace_raw(PTRACE_CONT, pid, 0, 0) : -1;
    w = waitpid(pid, &st, 0);
    printf("T10 event=%d msg=%x cont=%ld exit=%d\n", ev, msg, c, WIFEXITED(st) ? WEXITSTATUS(st) : -1);
    return ev && msg == (33u << 8) && c == 0 && w == pid && WIFEXITED(st) && WEXITSTATUS(st) == 33;
}

static int test_exec_event(void)
{
    pid_t pid = fork();
    if (pid == 0) {
        ptrace_raw(PTRACE_TRACEME, 0, 0, 0);
        raise(SIGSTOP);
        execl("/bin/ptrace_test", "ptrace_test", "child", (char *)0);
        _exit(11);
    }
    int st = 0;
    pid_t w = waitpid(pid, &st, 0);
    if (w != pid || !stopped(st, SIGSTOP)) { printf("T11 stop fail st=%x\n", st); return 0; }
    ptrace_raw(PTRACE_SETOPTIONS, pid, 0, (void *)PTRACE_O_TRACEEXEC);
    ptrace_raw(PTRACE_CONT, pid, 0, 0);
    w = waitpid(pid, &st, 0);
    int ev = stopped(st, SIGTRAP);
    uint32_t msg = 0;
    if (ev) ptrace_raw(PTRACE_GETEVENTMSG, pid, &msg, 0);
    long c = ev ? ptrace_raw(PTRACE_CONT, pid, 0, 0) : -1;
    w = waitpid(pid, &st, 0);
    printf("T11 event=%d msg=%d cont=%ld exit=%d\n", ev, (int)msg, c, WIFEXITED(st) ? WEXITSTATUS(st) : -1);
    return ev && msg == (uint32_t)pid && c == 0 && w == pid && WIFEXITED(st) && WEXITSTATUS(st) == 42;
}

int main(int argc, char **argv)
{
    setbuf(stdout, NULL);
    if (argc > 1 && !strcmp(argv[1], "child")) {
        write(1, "PCHILD\n", 7);
        _exit(42);
    }
    int ok = 0;
    ok += test_attach_peek();
    ok += test_syscall_stop();
    ok += test_signal_siginfo();
    ok += test_singlestep();
    ok += test_traceme_exec();
    ok += test_attach_detach();
    ok += test_setsiginfo();
    ok += test_setregs();
    ok += test_tracefork();
    ok += test_traceexit();
    ok += test_exec_event();
    printf("PTRACE PASS %d/11\n", ok);
    printf(ok == 11 ? "PTRACE TESTS OK\n" : "PTRACE TESTS FAIL\n");
    return ok == 11 ? 0 : 1;
}
