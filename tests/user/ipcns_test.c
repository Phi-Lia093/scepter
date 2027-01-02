#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>

#define CLONE_NEWIPC 0x08000000
union semun { int val; struct semid_ds *buf; unsigned short *array; };
struct msgbuf_x { long mtype; char mtext[32]; };

static int test_msg(void)
{
    long key = 0x12345678;
    int q1 = msgget(key, IPC_CREAT | 0600);
    if (q1 < 0) return 0;
    pid_t pid = fork();
    if (pid == 0) {
        long u = syscall(310, CLONE_NEWIPC);
        struct msgbuf_x m; memset(&m, 0, sizeof(m)); m.mtype = 1; strcpy(m.mtext, "child");
        errno = 0;
        ssize_t q1_rcv = msgrcv(q1, &m, 5, 0, IPC_NOWAIT);
        int parent_invisible = (q1_rcv < 0);
        errno = 0;
        int q2 = msgget(key, IPC_CREAT | 0600);
        int s = (q2 >= 0) ? msgsnd(q2, &m, 5, 0) : -1;
        struct msgbuf_x r; memset(&r, 0, sizeof(r));
        ssize_t rv = (q2 >= 0) ? msgrcv(q2, &r, 5, 0, 0) : -1;
        int ok = (u == 0 && parent_invisible && q2 >= 0 && q2 != q1 && s == 0 &&
                  rv == 5 && !strcmp(r.mtext, "child"));
        _exit(ok ? 0 : 3);
    }
    int st = 0; waitpid(pid, &st, 0);
    int cok = WIFEXITED(st) && WEXITSTATUS(st) == 3;
    /* WIFEXITED true; expected child 0 */
    cok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
    struct msgbuf_x p; memset(&p, 0, sizeof(p)); p.mtype = 1; strcpy(p.mtext, "parent");
    int ps = msgsnd(q1, &p, 6, 0);
    struct msgbuf_x pr; memset(&pr, 0, sizeof(pr));
    ssize_t prc = msgrcv(q1, &pr, 6, 0, 0);
    int pok = (ps == 0 && prc == 6 && !strcmp(pr.mtext, "parent"));
    msgctl(q1, IPC_RMID, NULL);
    printf("IPC msg child=%d parent=%d\n", cok, pok);
    return cok && pok;
}

static int test_shm(void)
{
    long key = 0x12345679;
    int s1 = shmget(key, 4096, IPC_CREAT | 0600);
    if (s1 < 0) return 0;
    char *pp = shmat(s1, NULL, 0);
    if (pp == (void *)-1) return 0;
    pp[0] = 'P';
    pid_t pid = fork();
    if (pid == 0) {
        long u = syscall(310, CLONE_NEWIPC);
        char *bad = shmat(s1, NULL, 0);
        int s2 = shmget(key, 4096, IPC_CREAT | 0600);
        char *cp = (s2 >= 0) ? shmat(s2, NULL, 0) : (void *)-1;
        int ok = (u == 0 && bad == (void *) -1 && s2 >= 0 && s2 != s1 && cp != (void *) -1);
        if (ok) { cp[0] = 'C'; shmdt(cp); }
        _exit(ok ? 0 : 4);
    }
    int st = 0; waitpid(pid, &st, 0);
    int cok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
    int parent_unaffected = (pp[0] == 'P');
    shmdt(pp);
    shmctl(s1, IPC_RMID, NULL);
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
    int s1 = semget(key, 1, IPC_CREAT | 0600);
    if (s1 < 0) return 0;
    union semun u; u.val = 5;
    semctl(s1, 0, SETVAL, u);
    pid_t pid = fork();
    if (pid == 0) {
        long us = syscall(310, CLONE_NEWIPC);
        long bad = semctl(s1, 0, GETVAL);
        int s2 = semget(key, 1, IPC_CREAT | 0600);
        if (s2 >= 0) semctl(s2, 0, SETVAL, (union semun){.val=7});
        long v2 = (s2 >= 0) ? semctl(s2, 0, GETVAL) : -1;
        _exit(us == 0 && bad < 0 && s2 >= 0 && s2 != s1 && v2 == 7 ? 0 : 6);
    }
    int st = 0; waitpid(pid, &st, 0);
    int cok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
    long v1 = semctl(s1, 0, GETVAL);
    int pok = (v1 == 5);
    semctl(s1, 0, IPC_RMID);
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
