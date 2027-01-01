#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <errno.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#define CLONE_NEWPID 0x20000000

int main(void)
{
    setbuf(stdout, NULL);
    pid_t outer = getpid();
    syscall(172, 36, 1, 0, 0); /* PR_SET_CHILD_SUBREAPER */
    long u = syscall(310, CLONE_NEWPID);
    pid_t after = getpid();
    pid_t child = fork();
    if (child == 0) {
        int p1 = getpid(), t1 = (int)syscall(224), pp = getppid();
        errno = 0;
        long inv = kill(outer, SIGUSR1);
        int inv_esrch = (inv < 0 && errno == ESRCH);
        pid_t g = fork();
        if (g == 0) {
            int gp = getpid(), gpp = getppid();
            _exit(gp == 2 && gpp == 1 ? 42 : 21);
        }
        int gst = 0;
        pid_t gw = waitpid(g, &gst, 0);
        int child_ok = (p1 == 1 && t1 == 1 && pp == 0 && inv_esrch &&
                        gw == 2 && WIFEXITED(gst) && WEXITSTATUS(gst) == 42);
        pid_t b = fork();
        if (b == 0) {
            for (;;) pause();
        }
        for (volatile int i = 0; i < 50000000; i++) { }
        printf("PIDNS child p1=%d t1=%d pp=%d b=%d ok=%d\n", p1, t1, pp, (int)b, child_ok);
        _exit(child_ok && b > 1 ? 0 : 3);
    }
    usleep(20000);
    kill(child, SIGUSR1); /* ignored by PID-namespace init */
    int st = 0;
    pid_t w = waitpid(child, &st, 0);
    int bst = 0;
    pid_t bw = waitpid(-1, &bst, 0);
    int b_killed = (bw > 0 && WIFSIGNALED(bst) && WTERMSIG(bst) == SIGKILL);
    int ok = (u == 0 && after == outer && child > 1 && w == child &&
              WIFEXITED(st) && WEXITSTATUS(st) == 0 && b_killed);
    printf("PIDNS outer=%d after=%d child=%d wait=%d status=%d bwait=%d bst=%x u=%ld\n",
           (int)outer, (int)after, (int)child, (int)w, st, (int)bw, bst, u);
    printf(ok ? "PID NS OK\n" : "PID NS FAIL\n");
    return 0;
}
