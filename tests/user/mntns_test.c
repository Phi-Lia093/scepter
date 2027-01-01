#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/stat.h>

#define CLONE_NEWNS 0x00020000

static int read_file(const char *path, char *buf, int cap)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    int n = read(fd, buf, cap - 1);
    close(fd);
    if (n < 0) return -1;
    buf[n] = 0;
    return n;
}

int main(void)
{
    setbuf(stdout, NULL);
    mkdir("/tmp/mntns_test", 0777);
    pid_t pid = fork();
    if (pid == 0) {
        long u = syscall(310, CLONE_NEWNS);
        struct stat st;
        int root_ok = (stat("/bin/ns_test", &st) == 0);
        long m = syscall(21, "none", "/tmp/mntns_test", "tmpfs", 0, 0);
        int fd = open("/tmp/mntns_test/childfile", O_CREAT | O_RDWR, 0600);
        int w = (fd >= 0 && write(fd, "C", 1) == 1);
        if (fd >= 0) close(fd);
        _exit(u == 0 && root_ok && m == 0 && w ? 0 : 5);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    int child_ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;

    int pfd = open("/tmp/mntns_test/childfile", O_RDONLY);
    int child_hidden = (pfd < 0 && errno == ENOENT);
    if (pfd >= 0) close(pfd);

    char mounts[4096]; memset(mounts, 0, sizeof(mounts));
    int before_ok = read_file("/proc/mounts", mounts, sizeof(mounts)) > 0;
    int before_hidden = (strstr(mounts, "mntns_test") == NULL);

    long pm = syscall(21, "none", "/tmp/mntns_test", "tmpfs", 0, 0);
    int pfd2 = open("/tmp/mntns_test/parentfile", O_CREAT | O_RDWR, 0600);
    int pw = (pfd2 >= 0 && write(pfd2, "P", 1) == 1);
    if (pfd2 >= 0) close(pfd2);
    memset(mounts, 0, sizeof(mounts));
    read_file("/proc/mounts", mounts, sizeof(mounts));
    int after_seen = (strstr(mounts, "mntns_test") != NULL);

    printf("MNT child=%d hidden=%d parent_mount=%ld write=%d mounts_seen=%d before_hidden=%d\n",
           child_ok, child_hidden, pm, pw, after_seen, before_ok && before_hidden);
    printf(child_ok && child_hidden && pm == 0 && pw && after_seen && before_ok && before_hidden ?
           "MNT NS OK\n" : "MNT NS FAIL\n");
    return 0;
}
