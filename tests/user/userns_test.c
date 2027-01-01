#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#define CLONE_NEWUSER 0x10000000

static int rd(const char *p, char *b, int cap)
{
    int fd = open(p, O_RDONLY); if (fd < 0) return -1;
    int n = read(fd, b, cap - 1); close(fd); if (n < 0) return -1; b[n] = 0; return n;
}
static int wr(const char *p, const char *s)
{
    int fd = open(p, O_WRONLY); if (fd < 0) return -1;
    int r = write(fd, s, strlen(s)); close(fd); return r;
}

int main(void)
{
    setbuf(stdout, NULL);
    pid_t pid = fork();
    if (pid == 0) {
        int setg = setgid(1000);
        int setu = setuid(1000);
        int before_uid = getuid(), before_gid = getgid();
        long u = syscall(310, CLONE_NEWUSER);
        int unmapped_uid = getuid();
        int sg = wr("/proc/self/setgroups", "deny");
        int um = wr("/proc/self/uid_map", "0 1000 1\n");
        int gm = wr("/proc/self/gid_map", "0 1000 1\n");
        int mapped_uid = getuid(), mapped_gid = getgid();
        char umap[128]; memset(umap, 0, sizeof(umap));
        int urn = rd("/proc/self/uid_map", umap, sizeof(umap));
        int su = setuid(0);
        int after_suid = getuid();
        int ok = (setg == 0 && setu == 0 && before_uid == 1000 && before_gid == 1000 &&
                  u == 0 && unmapped_uid == 65534 && sg > 0 && um > 0 && gm > 0 &&
                  mapped_uid == 0 && mapped_gid == 0 && su == 0 && after_suid == 0 &&
                  urn > 0 && !strncmp(umap, "0 1000 1", 8));
        printf("UNS child before=%d/%d u=%ld unmapped=%d sg=%d um=%d gm=%d mapped=%d/%d umap=%s su=%d after=%d ok=%d\n",
               before_uid, before_gid, u, unmapped_uid, sg, um, gm, mapped_uid, mapped_gid,
               urn > 0 ? umap : "ERR", su, after_suid, ok);
        _exit(ok ? 0 : 4);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    int child_ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
    /* Root identity mapping in a fresh user namespace. */
    long u = syscall(310, CLONE_NEWUSER);
    char b[128]; memset(b, 0, sizeof(b));
    int r0 = rd("/proc/self/uid_map", b, sizeof(b));
    int w1 = wr("/proc/self/uid_map", "0 0 1\n");
    int w2 = wr("/proc/self/gid_map", "0 0 1\n");
    int uid0 = getuid(), gid0 = getgid();
    int ok = (u == 0 && r0 == 0 && w1 > 0 && w2 > 0 && uid0 == 0 && gid0 == 0);
    printf("UNS parent u=%ld empty=%d w=%d/%d ids=%d/%d child=%d st=%x\n",
           u, r0, w1, w2, uid0, gid0, child_ok, st);
    printf(ok && child_ok ? "USERNS OK\n" : "USERNS FAIL\n");
    return 0;
}
