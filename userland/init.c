/* ============================================================================
 * init - PID 1
 * Automounts devfs at /dev, opens the console as stdin/stdout/stderr, then
 * spawns and respawns /bin/sh, reaping each shell as it exits.
 * ============================================================================ */

#define _GNU_SOURCE

#include "stdio.h"
#include "stdlib.h"
#include "unistd.h"
#include "fcntl.h"
#include "sys/wait.h"
#include "sys/stat.h"
#include "sys/mount.h"
#include "sys/ioctl.h"
#include "errno.h"
#include "string.h"

int main(int argc, char *argv[], char *envp[])
{
    (void)argc;
    (void)argv;

    char *sh_argv[] = { "sh", NULL };

    /* BusyBox applets live in /bin, /sbin, /usr/bin and /usr/sbin; keep the
     * previous "/ $ " prompt for busybox ash. */
    setenv("PATH", "/bin:/sbin:/usr/bin:/usr/sbin", 1);
    setenv("PS1", "\\w $ ", 1);

    /* ---- Automount devfs at /dev -------------------------------------
     * The kernel registers the "devfs" filesystem type but does not mount
     * it (like Linux devtmpfs).  We create the mount point and mount it
     * here, before opening any device node.  On a respawn (init is reused
     * after the shell exits) /dev is already mounted and mount() returns
     * EBUSY, which is fine. */
    mkdir("/dev", 0755);
    if (mount("devfs", "/dev", "devfs", 0, NULL) < 0) {
        if (errno != EBUSY)
            printf("init: devfs mount failed (errno=%d)\n", errno);
    }

    /* ---- Automount procfs at /proc and tmpfs at /tmp ---------------- */
    mkdir("/proc", 0755);
    if (mount("procfs", "/proc", "procfs", 0, NULL) < 0) {
        if (errno != EBUSY)
            printf("init: procfs mount failed (errno=%d)\n", errno);
    }
    mkdir("/tmp", 01777);
    if (mount("tmpfs", "/tmp", "tmpfs", 0, NULL) < 0) {
        if (errno != EBUSY)
            printf("init: tmpfs mount failed (errno=%d)\n", errno);
    }

    /* Set up the console as fd 0/1/2.  The boot command line (console=...)
     * reaches us as CONSOLE=; default is the VGA tty0. */
    char console_path[32] = "/dev/tty1";
    {
        const char *con = getenv("CONSOLE");
        if (con && *con && strcmp(con, "tty0") != 0)
            snprintf(console_path, sizeof(console_path), "/dev/%s", con);
    }
    if (open(console_path, O_RDWR) < 0) {
        printf("init: cannot open %s\n", console_path);
        exit(1);
    }
    dup(0);
    dup(0);
    if (ioctl(STDIN_FILENO, TIOCSCTTY, 0) < 0)
        printf("init: TIOCSCTTY failed (errno=%d)\n", errno);
    write(STDOUT_FILENO, "\033[2J\033[H", 7);

    printf("Scepter OS - init running\n");

    /* ---- /etc: hostname + optional boot script ------------------------
     * Create /etc on the root filesystem, seed a default
     * /etc/hostname, apply it to the kernel, and run /etc/rc if present. */
    mkdir("/etc", 0755);

    int hfd = open("/etc/hostname", O_RDONLY);
    if (hfd < 0) {
        hfd = open("/etc/hostname", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (hfd >= 0) {
            write(hfd, "scepter\n", 8);
            close(hfd);
        }
        sethostname("scepter", 7);
    } else {
        char hnbuf[64];
        int n = 0;
        char c;
        while (n < 63 && read(hfd, &c, 1) == 1) {
            if (c == '\n' || c == '\r')
                break;
            hnbuf[n++] = c;
        }
        hnbuf[n] = '\0';
        close(hfd);
        if (n > 0)
            sethostname(hnbuf, (size_t)n);
    }

    if (access("/etc/rc", F_OK) == 0) {
        pid_t rcpid = fork();
        if (rcpid == 0) {
            char *rc_argv[] = { "sh", "/etc/rc", NULL };
            execve("/bin/sh", rc_argv, environ);
            _exit(127);
        }
        int rcstatus;
        waitpid(rcpid, &rcstatus, 0);
    }

    for (;;) {
        pid_t pid = fork();
        if (pid < 0) {
            printf("init: fork failed\n");
            break;
        }
        if (pid == 0) {
            /* Child: become the shell */
            execve("/bin/sh", sh_argv, environ);
            printf("init: failed to exec /bin/sh\n");
            exit(1);
        }
        /* Parent: wait for the shell, then respawn it */
        int status;
        waitpid(pid, &status, 0);
    }

    for (;;) {}
}
