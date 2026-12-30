/* ============================================================================
 * initramfs /init - first userspace process while the initramfs is root.
 *
 * The kernel mounts the gzip-cpio initramfs at "/", and the disk root (if
 * any) at "/mnt".  This program mounts the pseudo filesystems in the
 * initramfs, reads /etc/initramfs.conf (chroot=yes|no|/mnt, default /mnt
 * when /mnt is a mount point), chroots into the disk root and execs its
 * /init.  If the disk root has no init or chroot=no, it falls back to an
 * interactive shell inside the initramfs.
 * ============================================================================ */

#define _GNU_SOURCE
#include "stdio.h"
#include "stdlib.h"
#include "unistd.h"
#include "string.h"
#include "fcntl.h"
#include "sys/stat.h"
#include "sys/mount.h"
#include "sys/wait.h"
#include "errno.h"
#include <sys/syscall.h>

static void do_mount(const char *src, const char *tgt, const char *type)
{
    mkdir(tgt, 0755);
    if (mount(src, tgt, type, 0, NULL) < 0 && errno != EBUSY)
        fprintf(stderr, "initramfs/init: mount %s at %s failed (%d)\n",
                type, tgt, errno);
}

/* Find "key=<value>" on one line of the config text; copies the value into
 * out (size outsz). Returns 1 if found. */
static int cfg_value(const char *cfg, const char *key, char *out, size_t outsz)
{
    size_t klen = strlen(key);
    const char *p = cfg;
    while (*p == ' ' || *p == '\t')
        p++;
    if (strncmp(p, key, klen) != 0)
        return 0;
    p += klen;
    size_t n = 0;
    while (*p && *p != '\n' && *p != '\r' && *p != ' ' && *p != '\t' &&
           n + 1 < outsz)
        out[n++] = *p++;
    out[n] = 0;
    return n > 0;
}

static int path_exists(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0;
}

int main(int argc, char *argv[], char *envp[])
{
    int chroot_to_disk = 0;
    char cfg[256];
    char *sh_argv[] = { "sh", NULL };
    char *disk_init_argv[] = { "/init", NULL };

    (void)argc; (void)argv;

    do_mount("devfs", "/dev", "devfs");
    do_mount("procfs", "/proc", "procfs");
    do_mount("tmpfs", "/tmp", "tmpfs");

    /* Default: chroot into the disk root mounted at /mnt if it has /init. */
    if (path_exists("/mnt/init"))
        chroot_to_disk = 1;

    int fd = open("/etc/initramfs.conf", O_RDONLY);
    if (fd >= 0) {
        int n = read(fd, cfg, sizeof(cfg) - 1);
        close(fd);
        if (n > 0) {
            cfg[n] = '\0';
            if (strstr(cfg, "chroot=no") || strstr(cfg, "chroot=none"))
                chroot_to_disk = 0;
            else if (strstr(cfg, "chroot=yes") || strstr(cfg, "chroot=/mnt"))
                chroot_to_disk = path_exists("/mnt/init");
            {
                /* swapon=<path> enables a swap area; insmod=<path> loads a
                 * module; rmmod=<name> unloads it (used by test setups). */
                char val[96];
                const char *p = cfg;
                while (*p) {
                    const char *line = p;
                    while (*p && *p != '\n') p++;
                    size_t llen = (size_t)(p - line);
                    if (*p) p++;
                    (void)llen;
                    if (cfg_value(line, "swapon=", val, sizeof(val))) {
                        long rc = syscall(87, val, 0);
                        printf("initramfs/init: swapon %s -> %ld\n", val, rc);
                    } else if (cfg_value(line, "insmod=", val, sizeof(val))) {
                        long rc = syscall(128, val);
                        printf("initramfs/init: insmod %s -> %ld\n", val, rc);
                    } else if (cfg_value(line, "rmmod=", val, sizeof(val))) {
                        long rc = syscall(129, val);
                        printf("initramfs/init: rmmod %s -> %ld\n", val, rc);
                    }
                }
            }
        }
    }

    if (chroot_to_disk) {
        fflush(stdout);
        fflush(stderr);
        write(1, "initramfs/init: chroot to disk root /mnt\n", 42);
        if (chroot("/mnt") == 0) {
            chdir("/");
            /* Provide /dev, /proc and /tmp inside the disk root so the disk
             * /init and shell can reach the console and pseudo filesystems. */
            do_mount("devfs", "/dev", "devfs");
            do_mount("procfs", "/proc", "procfs");
            do_mount("tmpfs", "/tmp", "tmpfs");
            execve("/init", disk_init_argv, envp);
            fprintf(stderr, "initramfs/init: exec /init in disk root failed "
                    "(errno=%d), dropping to shell\n", errno);
            execve("/bin/sh", sh_argv, envp);
        }
        fprintf(stderr, "initramfs/init: chroot failed (errno=%d)\n", errno);
    }

    printf("initramfs/init: starting initramfs shell\n");
    execve("/bin/sh", sh_argv, envp);
    fprintf(stderr, "initramfs/init: no /bin/sh (errno=%d)\n", errno);
    return 1;
}
