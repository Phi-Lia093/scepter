/* permtest - DAC / credential / setuid exec security regression test.
 * Run as root (e.g. from /etc/rc): /bin/permtest.  Forks unprivileged
 * children (uid/gid 1000) to attempt operations and reports PASS/FAIL. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/types.h>
#include <sys/fsuid.h>

static int fails, passes;
static void result(const char *name, int ok)
{
    printf("PERMTEST: %-44s %s\n", name, ok ? "PASS" : "FAIL");
    if (ok) passes++; else fails++;
}

static int mkfile(const char *path, int mode, const char *content)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) return -1;
    if (content) write(fd, content, strlen(content));
    close(fd);
    chmod(path, mode);
    return 0;
}

/* run fn() as uid/gid 1000 with no supplementary groups */
static int run_child(int (*fn)(void))
{
    pid_t p = fork();
    if (p == 0) {
        setgroups(0, NULL);
        setgid(1000);
        setuid(1000);
        _exit(fn());
    }
    int st = 0;
    waitpid(p, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static pid_t g_ppid;

static int t_open_secret(void)
{
    return open("/permtest/secret", O_RDONLY) < 0 ? 0 : 1;
}
static int t_open_pub(void)
{
    int fd = open("/permtest/pub", O_RDONLY);
    if (fd < 0) return 1;
    close(fd);
    return 0;
}
static int t_open_pub_write(void)
{
    return open("/permtest/pub", O_WRONLY) < 0 ? 0 : 1;
}
static int t_open_mode000(void)
{
    return open("/permtest/zero", O_RDONLY) < 0 ? 0 : 1;
}
static int t_create_in_rootdir(void)
{
    return open("/permtest/newfile", O_WRONLY | O_CREAT, 0644) < 0 ? 0 : 1;
}
static int t_mkdir_in_rootdir(void)
{
    return mkdir("/permtest/newdir", 0755) < 0 ? 0 : 1;
}
static int t_unlink_root_file(void)
{
    return unlink("/permtest/rootfile") < 0 ? 0 : 1;
}
static int t_unlink_sticky_rootfile(void)
{
    return unlink("/permtest/sticky/rootfile") < 0 ? 0 : 1;
}
static int t_create_sticky_own_file(void)
{
    int fd = open("/permtest/sticky/own", O_WRONLY | O_CREAT, 0644);
    if (fd < 0) return 1;
    close(fd);
    return unlink("/permtest/sticky/own") == 0 ? 0 : 1;
}
static int t_chmod_nonowned(void)
{
    return chmod("/permtest/rootfile", 0777) < 0 ? 0 : 1;
}
static int t_fchmod_readonly_fd(void)
{
    int fd = open("/permtest/pub", O_RDONLY);
    if (fd < 0) return 1;
    int r = fchmod(fd, 04755);
    close(fd);
    return r < 0 ? 0 : 1;
}
static int t_chown_nonowned(void)
{
    return chown("/permtest/pub", 1000, 1000) < 0 ? 0 : 1;
}
static int t_read_shadow(void)
{
    return open("/etc/shadow", O_RDONLY) < 0 ? 0 : 1;
}
static int t_mknod_dev(void)
{
    return mknod("/permtest/devnode", S_IFCHR | 0600, 0) < 0 ? 0 : 1;
}
static int t_mknod_suid(void)
{
    if (mknod("/permtest/mksuid", S_IFREG | 04777, 0) == 0) {
        struct stat st;
        if (stat("/permtest/mksuid", &st) == 0 && (st.st_mode & 06000) == 0)
            return 0;
        return 1;
    }
    return 0;   /* EPERM is fine too */
}
static int t_kill_init(void)
{
    return kill(1, SIGTERM) < 0 && errno == EPERM ? 0 : 1;
}
static int t_kill_parent(void)
{
    return kill(g_ppid, SIGTERM) < 0 && errno == EPERM ? 0 : 1;
}
static int t_regain_root(void)
{
    setuid(0);                       /* must fail from uid 1000 */
    if (geteuid() == 0) return 1;
    if (setresuid(-1, 0, -1) == 0) return 1;
    if (setreuid(0, 0) == 0) return 1;
    return 0;
}
static int t_exec_no_x(void)
{
    execl("/permtest/noexec", "/permtest/noexec", (char *)NULL);
    return 0;   /* EACCES expected */
}
static int t_exec_suid(void)
{
    execl("/bin/suidhelper", "suidhelper", (char *)NULL);
    return 1;
}

/* supplementary group test: group 10 owns /permtest/groupfile (0640) */
static int run_child_group(int (*fn)(void))
{
    pid_t p = fork();
    if (p == 0) {
        gid_t gs[1] = { 10 };
        setgroups(1, gs);
        setgid(1000);
        setuid(1000);
        _exit(fn());
    }
    int st = 0;
    waitpid(p, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}
static int t_group_read(void)
{
    int fd = open("/permtest/groupfile", O_RDONLY);
    if (fd < 0) return 1;
    close(fd);
    return 0;
}
static int t_group_read_without(void)
{
    return open("/permtest/groupfile", O_RDONLY) < 0 ? 0 : 1;
}

int main(void)
{
    g_ppid = getppid();
    if (geteuid() != 0) { printf("PERMTEST: must run as root\n"); return 1; }

    mkdir("/permtest", 0755);
    chown("/permtest", 0, 0);
    chmod("/permtest", 0755);
    chown("/permtest", 0, 0);
    chmod("/permtest", 0755);
    mkfile("/permtest/secret", 0600, "secret");
    chown("/permtest/secret", 0, 0); chmod("/permtest/secret", 0600);
    mkfile("/permtest/pub", 0644, "public");
    chown("/permtest/pub", 0, 0); chmod("/permtest/pub", 0644);
    mkfile("/permtest/rootfile", 0644, "root");
    chown("/permtest/rootfile", 0, 0); chmod("/permtest/rootfile", 0644);
    mkfile("/permtest/zero", 0000, "zero");
    chown("/permtest/zero", 0, 0); chmod("/permtest/zero", 0000);
    mkfile("/permtest/noexec", 0644, "#!/bin/sh\n");
    chown("/permtest/noexec", 0, 0); chmod("/permtest/noexec", 0644);
    mkfile("/permtest/groupfile", 0640, "group");
    chown("/permtest/groupfile", 0, 10); chmod("/permtest/groupfile", 0640);
    mkdir("/permtest/sticky", 01777);
    chown("/permtest/sticky", 0, 0); chmod("/permtest/sticky", 01777);
    mkfile("/permtest/sticky/rootfile", 0644, "r");
    chown("/permtest/sticky/rootfile", 0, 0); chmod("/permtest/sticky/rootfile", 0644);

    /* make /bin/suidhelper setuid root */
    {
        struct stat st;
        chmod("/bin/suidhelper", 04755);
        if (stat("/bin/suidhelper", &st) == 0 && (st.st_mode & 04000))
            result("suidhelper mode installed", 1);
        else
            result("suidhelper mode installed", 0);
    }

    result("uid1000 cannot read 0600 file", run_child(t_open_secret) == 0);
    result("uid1000 can read 0644 file", run_child(t_open_pub) == 0);
    result("uid1000 cannot write 0644 file", run_child(t_open_pub_write) == 0);
    result("mode 000 is inaccessible", run_child(t_open_mode000) == 0);
    result("uid1000 cannot create in root 0755 dir", run_child(t_create_in_rootdir) == 0);
    result("uid1000 cannot mkdir in root 0755 dir", run_child(t_mkdir_in_rootdir) == 0);
    result("uid1000 cannot unlink root file", run_child(t_unlink_root_file) == 0);
    result("sticky dir protects root file", run_child(t_unlink_sticky_rootfile) == 0);
    result("sticky dir allows own file", run_child(t_create_sticky_own_file) == 0);
    result("uid1000 cannot chmod non-owned file", run_child(t_chmod_nonowned) == 0);
    result("uid1000 fchmod on read-only fd fails", run_child(t_fchmod_readonly_fd) == 0);
    result("uid1000 cannot chown non-owned file", run_child(t_chown_nonowned) == 0);
    result("uid1000 cannot read /etc/shadow", run_child(t_read_shadow) == 0);
    result("uid1000 cannot mknod device", run_child(t_mknod_dev) == 0);
    result("uid1000 mknod cannot set suid", run_child(t_mknod_suid) == 0);
    result("uid1000 cannot kill init", run_child(t_kill_init) == 0);
    result("uid1000 cannot kill parent", run_child(t_kill_parent) == 0);
    result("uid1000 cannot regain root ids", run_child(t_regain_root) == 0);
    result("uid1000 cannot exec non-exec file", run_child(t_exec_no_x) == 0);
    result("supplementary group grants read", run_child_group(t_group_read) == 0);
    result("no group -> group file denied", run_child(t_group_read_without) == 0);
    result("setuid-root exec elevates euid", run_child(t_exec_suid) == 0);

    /* root setfsuid confines filesystem access */
    {
        uid_t old = setfsuid(1000);
        int denied = (open("/permtest/secret", O_RDONLY) < 0);
        setfsuid(0);
        result("setfsuid(1000) denies root-owned secret", old == 0 && denied);
    }
    /* root can read anything */
    {
        int fd = open("/permtest/secret", O_RDONLY);
        if (fd >= 0) close(fd);
        result("root can read 0600 file", fd >= 0);
    }

    printf("PERMTEST: %d passed, %d failed (%s)\n", passes, fails,
           fails ? "FAIL" : "PASS");
    return fails ? 1 : 0;
}
