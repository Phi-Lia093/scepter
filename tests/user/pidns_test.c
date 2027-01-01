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
        printf("PIDNS child p1=%d t1=%d pp=%d inv=%d/%d gw=%d gst=%x\n",
               p1, t1, pp, (int)inv, errno, (int)gw, gst);
        _exit(child_ok ? 0 : 3);
    }
    int st = 0;
    pid_t w = waitpid(child, &st, 0);
    int ok = (u == 0 && after == outer && child > 1 && w == child &&
              WIFEXITED(st) && WEXITSTATUS(st) == 0);
    printf("PIDNS outer=%d after=%d child=%d wait=%d status=%d u=%ld\n",
           (int)outer, (int)after, (int)child, (int)w, st, u);
    printf(ok ? "PID NS OK\n" : "PID NS FAIL\n");
    return 0;
}
