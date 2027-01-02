/* P3 waitqueue/scheduler stress: runs as a custom /init in the initramfs.
 * Exercises fork/exit/wait, nanosleep/select timers, pipe blocking, pause
 * signal wakeups and repeated child reaping.  Prints P3STRESS PASS and
 * powers off the machine on success. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <sys/wait.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <sys/select.h>
#include <sys/time.h>
#include <sys/resource.h>
#include <sys/sysinfo.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <fcntl.h>

static volatile sig_atomic_t sig_seen;
static int out_fd = -1;

static void say(const char *s)
{
    if (out_fd >= 0)
        write(out_fd, s, strlen(s));
    write(1, s, strlen(s));
}

static void on_usr1(int sig)
{
    (void)sig;
    sig_seen++;
}

static int wait_status(pid_t pid, int want_code)
{
    int st = 0;
    if (waitpid(pid, &st, 0) != pid)
        return 0;
    if (!WIFEXITED(st))
        return 0;
    return WEXITSTATUS(st) == want_code;
}

int main(void)
{
    int failures = 0;

    mkdir("/dev", 0755);
    mkdir("/proc", 0755);
    mkdir("/tmp", 01777);
    mount("devfs", "/dev", "devfs", 0, NULL);
    mount("procfs", "/proc", "procfs", 0, NULL);
    mount("tmpfs", "/tmp", "tmpfs", 0, NULL);
    int cfd = open("/dev/console", O_RDWR);
    if (cfd >= 0) {
        dup2(cfd, 0);
        dup2(cfd, 1);
        dup2(cfd, 2);
    }
    out_fd = cfd;
    if (out_fd < 0)
        out_fd = open("/dev/serial0", O_WRONLY | O_NOCTTY);
    if (out_fd < 0)
        out_fd = open("/dev/ttyS0", O_WRONLY | O_NOCTTY);

    say("P3STRESS BEGIN\n");
    printf("P3STRESS BEGIN\n");
    fflush(stdout);
    signal(SIGUSR1, on_usr1);

    /* Repeated fork/exit/usleep + wait(): exercises scheduler switch, parent
     * wait queue, timer_wq and zombie reaping. */
    for (int round = 0; round < 12; round++) {
        pid_t kids[8];
        for (int i = 0; i < 8; i++) {
            pid_t p = fork();
            if (p == 0) {
                if (i & 1)
                    usleep((useconds_t)(1000 * (i + 1)));
                _exit((round + i) & 0x7f);
            }
            kids[i] = p;
        }
        for (int i = 0; i < 8; i++) {
            if (kids[i] <= 0 || !wait_status(kids[i], (round + i) & 0x7f))
                failures++;
        }
    }

    /* Blocking pipe read/write: sleep_on/wake_up on pipe read/write queues. */
    for (int round = 0; round < 4; round++) {
        int fds[2];
        if (pipe(fds) != 0) { failures++; continue; }
        pid_t p = fork();
        if (p == 0) {
            close(fds[1]);
            unsigned char buf[256];
            int total = 0, n;
            while ((n = (int)read(fds[0], buf, sizeof(buf))) > 0) {
                for (int j = 0; j < n; j++)
                    if (buf[j] != (unsigned char)((total + j) & 0xff)) _exit(1);
                total += n;
            }
            close(fds[0]);
            _exit(total == 4096 ? 0 : 2);
        }
        close(fds[0]);
        unsigned char out[256];
        for (int sent = 0; sent < 4096; sent += 256) {
            for (int j = 0; j < 256; j++)
                out[j] = (unsigned char)((sent + j) & 0xff);
            if (write(fds[1], out, sizeof(out)) != (ssize_t)sizeof(out)) {
                failures++;
                break;
            }
        }
        close(fds[1]);
        if (!wait_status(p, 0))
            failures++;
    }

    /* pause() woken by signals: signal wakeup on task wait queue. */
    for (int round = 0; round < 8; round++) {
        pid_t p = fork();
        if (p == 0) {
            sig_seen = 0;
            while (sig_seen < 3)
                pause();
            _exit((int)sig_seen);
        }
        for (int j = 0; j < 3; j++) {
            usleep(1000);
            kill(p, SIGUSR1);
        }
        if (!wait_status(p, 3))
            failures++;
    }

    /* ITIMER_REAL expiry is collected in timer_tick() under the tasklist
     * lock and delivered after dropping it; child handles 2 SIGALRMs. */
    signal(SIGALRM, on_usr1);
    for (int round = 0; round < 3; round++) {
        pid_t p = fork();
        if (p == 0) {
            sig_seen = 0;
            struct itimerval it;
            memset(&it, 0, sizeof(it));
            it.it_value.tv_usec = 5000;
            it.it_interval.tv_usec = 2000;
            if (setitimer(ITIMER_REAL, &it, NULL) != 0)
                _exit(99);
            while (sig_seen < 2)
                pause();
            memset(&it, 0, sizeof(it));
            setitimer(ITIMER_REAL, &it, NULL);
            _exit(0);
        }
        if (!wait_status(p, 0))
            failures++;
    }

    /* kill(0) / process-group snapshot path: parent + 4 children receive
     * SIGUSR1; verifies task-list snapshotting and group delivery. */
    for (int round = 0; round < 3; round++) {
        pid_t kids[4];
        for (int i = 0; i < 4; i++) {
            pid_t p = fork();
            if (p == 0) {
                sig_seen = 0;
                while (sig_seen < 1)
                    pause();
                _exit(1);
            }
            kids[i] = p;
        }
        usleep(20000);
        sig_seen = 0;
        if (kill(0, SIGUSR1) != 0)
            failures++;
        for (int i = 0; i < 4; i++)
            if (kids[i] <= 0 || !wait_status(kids[i], 1))
                failures++;
    }

    /* sigtimedwait + queued RT signal (signal_queue_info/dequeue under the
     * signal lock; send_signal_info preallocates the siginfo node before it). */
    for (int round = 0; round < 2; round++) {
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, SIGRTMIN + 1);
        if (sigprocmask(SIG_BLOCK, &set, NULL) != 0)
            failures++;
        pid_t p = fork();
        if (p == 0) {
            usleep(5000);
            kill(getppid(), SIGRTMIN + 1);
            _exit(0);
        }
        struct timespec ts;
        ts.tv_sec = 2;
        ts.tv_nsec = 0;
        siginfo_t si;
        memset(&si, 0, sizeof(si));
        int got = sigtimedwait(&set, &si, &ts);
        if (got != SIGRTMIN + 1 || si.si_signo != SIGRTMIN + 1)
            failures++;
        if (!wait_status(p, 0))
            failures++;
        if (sigprocmask(SIG_UNBLOCK, &set, NULL) != 0)
            failures++;
    }

    /* Task-list reader coverage outside the scheduler: sysinfo procs count,
     * getpriority/setpriority process-group scans. */
    {
        struct sysinfo si;
        memset(&si, 0, sizeof(si));
        if (sysinfo(&si) != 0 || si.procs == 0)
            failures++;
        errno = 0;
        int pr = getpriority(PRIO_PGRP, 0);
        if (pr == -1 && errno != 0)
            failures++;
        if (setpriority(PRIO_PGRP, 0, 5) != 0)
            failures++;
    }

    /* exec path: the child calls execve(/bin/echo); exercises the exec
     * group task-list snapshot and process teardown/exit_group handshake. */
    for (int round = 0; round < 2; round++) {
        pid_t p = fork();
        if (p == 0) {
            execl("/bin/echo", "echo", "P3STRESS-EXEC", (char *)NULL);
            _exit(111);
        }
        int st = 0;
        pid_t wr = waitpid(p, &st, 0);
        if (wr != p || !WIFEXITED(st)) {
            char dbg[96];
            snprintf(dbg, sizeof(dbg), "P3STRESS EXEC-DIAG wr=%d st=%d errno=%d\n",
                     (int)wr, st, errno);
            say(dbg);
            failures++;
        }
    }

    /* Orphan reparent + zombie child auto-reap (exit children handshake). */
    for (int round = 0; round < 2; round++) {
        pid_t p = fork();
        if (p == 0) {
            pid_t g = fork();
            if (g == 0) {
                usleep(5000);
                _exit(42);
            }
            _exit(0);
        }
        if (!wait_status(p, 0))
            failures++;
        int st = 0;
        pid_t w;
        do { w = waitpid(-1, &st, 0); } while (w < 0 && errno == EINTR);
        if (w <= 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 42)
            failures++;
    }
    for (int round = 0; round < 2; round++) {
        pid_t p = fork();
        if (p == 0) {
            pid_t g = fork();
            if (g == 0)
                _exit(43);
            usleep(20000);
            _exit(0);
        }
        if (!wait_status(p, 0))
            failures++;
        int st = 0;
        if (waitpid(-1, &st, WNOHANG) != -1 || errno != ECHILD)
            failures++;
    }

    /* PID namespace table coverage: child unshares CLONE_NEWPID and forks a
     * grandchild (namespace PID 1) which exits; exercises pidns_create,
     * pidns_alloc_nr, pidns_table locking and namespace teardown.  If
     * unshare is denied, skip without failing the rest of the stress. */
    {
        pid_t p = fork();
        if (p == 0) {
            if (syscall(SYS_unshare, 0x20000000u) != 0)
                _exit(0);
            pid_t g = fork();
            if (g == 0) {
                usleep(5000);
                _exit(55);
            }
            int st = 0;
            pid_t w;
            do { w = waitpid(-1, &st, 0); } while (w < 0 && errno == EINTR);
            _exit(w > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 55 ? 0 : 1);
        }
        if (!wait_status(p, 0))
            failures++;
    }

    /* select(0) timer waits and longer nanosleeps. */
    for (int i = 0; i < 8; i++) {
        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 1500;
        if (select(0, NULL, NULL, NULL, &tv) < 0 && errno != EINTR)
            failures++;
    }
    {
        pid_t p = fork();
        if (p == 0) {
            usleep(15000);
            _exit(7);
        }
        if (!wait_status(p, 7))
            failures++;
    }

    char msg[96];
    snprintf(msg, sizeof(msg), "P3STRESS %s (%d failures)\n",
             failures ? "FAIL" : "PASS", failures);
    say(msg);
    printf("%s", msg);
    fflush(stdout);
    sync();
    if (failures == 0) {
        syscall(SYS_reboot, 0xfee1dead, 0x28121969, 0x4321fedc, NULL);
        for (;;) pause();
    }
    for (;;) pause();
}
