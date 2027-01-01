#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#define CLONE_NEWIPC 0x08000000
#define IPC_CREAT 01000
#define IPC_EXCL 02000
#define IPC_NOWAIT 04000

static long ipc_call(int call, long a, long b, long c, void *ptr, long e)
{
    return syscall(117, call, a, b, c, ptr, e);
}
struct msgbuf_x { long mtype; char mtext[32]; };

static int test_msg(void)
{
    long key = 0x12345678;
    long q1 = ipc_call(13, key, 0, IPC_CREAT | 0600, 0, 0);
    if (q1 < 0) return 0;
    pid_t pid = fork();
    if (pid == 0) {
        long u = syscall(310, CLONE_NEWIPC);
        struct msgbuf_x m; memset(&m, 0, sizeof(m)); m.mtype = 1; strcpy(m.mtext, "child");
        errno = 0;
        long q1_rcv = ipc_call(12, q1, 5, 0, &m, IPC_NOWAIT);
        int parent_invisible = (q1_rcv < 0);
        errno = 0;
        long q2 = ipc_call(13, key, 0, IPC_CREAT | 0600, 0, 0);
        long s = (q2 >= 0) ? ipc_call(11, q2, 5, 0, &m, 0) : -1;
        struct msgbuf_x r; memset(&r, 0, sizeof(r));
        long rv = (q2 >= 0) ? ipc_call(12, q2, 5, 0, &r, 0) : -1;
        int ok = (u == 0 && parent_invisible && q2 >= 0 && q2 != q1 && s == 0 &&
                  rv == 5 && !strcmp(r.mtext, "child"));
        _exit(ok ? 0 : 3);
    }
    int st = 0; waitpid(pid, &st, 0);
    int cok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
    struct msgbuf_x p; memset(&p, 0, sizeof(p)); p.mtype = 1; strcpy(p.mtext, "parent");
    long ps = ipc_call(11, q1, 6, 0, &p, 0);
    struct msgbuf_x pr; memset(&pr, 0, sizeof(pr));
    long prc = ipc_call(12, q1, 6, 0, &pr, 0);
    int pok = (ps == 0 && prc == 6 && !strcmp(pr.mtext, "parent"));
    ipc_call(14, q1, 0, 0, 0, 0);
    printf("IPC msg child=%d parent=%d\n", cok, pok);
    return cok && pok;
}

static int test_shm(void)
{
    long key = 0x12345679;
    long s1 = ipc_call(23, key, 4096, IPC_CREAT | 0600, 0, 0);
    if (s1 < 0) return 0;
    uint32_t paddr = 0;
    long pr = ipc_call(21, s1, 0, 0, &paddr, 0);
    if (pr < 0 || !paddr) return 0;
    char *pp = (char *)(uintptr_t)paddr;
    pp[0] = 'P';
    pid_t pid = fork();
    if (pid == 0) {
        long u = syscall(310, CLONE_NEWIPC);
        uint32_t bad = 0;
        long badr = ipc_call(21, s1, 0, 0, &bad, 0);
        long s2 = ipc_call(23, key, 4096, IPC_CREAT | 0600, 0, 0);
        uint32_t caddr = 0;
        long cr = (s2 >= 0) ? ipc_call(21, s2, 0, 0, &caddr, 0) : -1;
        char *cp = (char *)(uintptr_t)caddr;
        int ok = (u == 0 && badr < 0 && s2 >= 0 && s2 != s1 && cr == 0 && caddr && cp[0] == 0);
        if (caddr) { cp[0] = 'C'; ipc_call(22, caddr, 0, 0, 0, 0); }
        _exit(ok ? 0 : 4);
    }
    int st = 0; waitpid(pid, &st, 0);
    int cok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
    int parent_unaffected = (pp[0] == 'P');
    ipc_call(22, paddr, 0, 0, 0, 0);
    ipc_call(24, s1, 0, 0, 0, 0);
    printf("IPC shm child=%d parent=%d\n", cok, parent_unaffected);
    return cok && parent_unaffected;
}

static int test_mq(void)
{
    long fd1 = syscall(277, "/nsmq", O_CREAT | O_EXCL | O_RDWR | O_NONBLOCK, 0600, 0);
    if (fd1 < 0) return 0;
    pid_t pid = fork();
    if (pid == 0) {
        long u = syscall(310, CLONE_NEWIPC);
        long fd2 = syscall(277, "/nsmq", O_CREAT | O_EXCL | O_RDWR | O_NONBLOCK, 0600, 0);
        int parent_empty = 0;
        char buf[16]; memset(buf, 0, sizeof(buf));
        errno = 0;
        long r0 = syscall(280, fd1, buf, sizeof(buf), 0, 0);
        parent_empty = (r0 < 0 && errno == EAGAIN);
        long s = (fd2 >= 0) ? syscall(279, fd2, "child", 5, 1, 0) : -1;
        long r = (fd2 >= 0) ? syscall(280, fd2, buf, sizeof(buf), 0, 0) : -1;
        int ok = (u == 0 && parent_empty && fd2 >= 0 && s == 0 && r == 5 && !strcmp(buf, "child"));
        _exit(ok ? 0 : 5);
    }
    int st = 0; waitpid(pid, &st, 0);
    int cok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
    long ps = syscall(279, fd1, "parent", 6, 1, 0);
    char buf[16]; memset(buf, 0, sizeof(buf));
    long pr = syscall(280, fd1, buf, sizeof(buf), 0, 0);
    int pok = (ps == 0 && pr == 6 && !strcmp(buf, "parent"));
    syscall(281, fd1, 0, 0, 0, 0, 0);
    close((int)fd1);
    printf("IPC mq child=%d parent=%d\n", cok, pok);
    return cok && pok;
}

static int test_sem(void)
{
    long key = 0x1234567a;
    long s1 = ipc_call(2, key, 1, IPC_CREAT | 0600, 0, 0);
    if (s1 < 0) return 0;
    ipc_call(3, s1, 0, 16, (void *)5, 0);
    pid_t pid = fork();
    if (pid == 0) {
        long u = syscall(310, CLONE_NEWIPC);
        long bad = ipc_call(3, s1, 0, 12, 0, 0);
        long s2 = ipc_call(2, key, 1, IPC_CREAT | 0600, 0, 0);
        if (s2 >= 0) ipc_call(3, s2, 0, 16, (void *)7, 0);
        long v2 = (s2 >= 0) ? ipc_call(3, s2, 0, 12, 0, 0) : -1;
        _exit(u == 0 && bad < 0 && s2 >= 0 && s2 != s1 && v2 == 7 ? 0 : 6);
    }
    int st = 0; waitpid(pid, &st, 0);
    int cok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
    long v1 = ipc_call(3, s1, 0, 12, 0, 0);
    int pok = (v1 == 5);
    ipc_call(3, s1, 0, 0, 0, 0);
    printf("IPC sem child=%d parent=%d\n", cok, pok);
    return cok && pok;
}

int main(void)
{
    setbuf(stdout, NULL);
    int a = test_msg();
    int b = test_shm();
    int c = test_mq();
    int d = test_sem();
    printf("IPC PASS %d/4\n", a + b + c + d);
    printf(a && b && c && d ? "IPC NS OK\n" : "IPC NS FAIL\n");
    return 0;
}
