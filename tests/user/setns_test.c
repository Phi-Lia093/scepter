#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/syscall.h>

#define CLONE_NEWNS 0x00020000
#define CLONE_NEWUTS 0x04000000
#define CLONE_NEWIPC 0x08000000

struct utsname32 { char sysname[65], nodename[65], release[65], version[65], machine[65], domainname[65]; };
static int get_host(char *out)
{
    struct utsname32 u; memset(&u, 0, sizeof(u));
    if (syscall(122, &u) < 0) return -1;
    strcpy(out, u.nodename);
    return 0;
}
static int set_host(const char *s) { return (int)syscall(74, s, (int)strlen(s)); }
static long ipc_call(int call, long a, long b, long c, void *ptr, long e)
{ return syscall(117, call, a, b, c, ptr, e); }

int main(void)
{
    setbuf(stdout, NULL);
    set_host("rootns");
    char h[65]; get_host(h); strcpy(h, h);
    int utsfd = open("/proc/self/ns/uts", O_RDONLY);
    int ipcfd = open("/proc/self/ns/ipc", O_RDONLY);
    int nsdir = open("/proc/self/ns", O_RDONLY | O_DIRECTORY);
    int bad = open("/proc/self/ns/bogus", O_RDONLY);
    int root_before = (utsfd >= 0 && ipcfd >= 0 && nsdir >= 0 && bad < 0);

    long u1 = syscall(310, CLONE_NEWUTS);
    set_host("newns");
    char n1[65]; get_host(n1);
    long s1 = syscall(346, utsfd, CLONE_NEWUTS);
    char n2[65]; get_host(n2);
    int uts_ok = (u1 == 0 && !strcmp(n1, "newns") && s1 == 0 && !strcmp(n2, "rootns"));

    long u2 = syscall(310, CLONE_NEWIPC);
    long key = 0x23456789;
    long q_new = ipc_call(13, key, 0, 01000 | 0600, 0, 0);
    long q_before = ipc_call(13, key, 0, 0, 0, 0);
    long s2 = syscall(346, ipcfd, CLONE_NEWIPC);
    errno = 0;
    long q_root = ipc_call(13, key, 0, 0, 0, 0);
    int root_missing = (q_root < 0);
    long s3 = syscall(346, ipcfd, CLONE_NEWIPC); /* still root view */
    int ns_ok = (u2 == 0 && q_new >= 0 && q_before == q_new && s2 == 0 &&
                 root_missing && s3 == 0);

    errno = 0;
    long mismatch = syscall(346, utsfd, CLONE_NEWIPC);
    int mismatch_ok = (mismatch < 0 && errno == EINVAL);
    errno = 0;
    long badfd = syscall(346, 999, CLONE_NEWUTS);
    int badfd_ok = (badfd < 0 && errno == EBADF);

    close(utsfd); close(ipcfd); close(nsdir);
    int ok = root_before && uts_ok && ns_ok && mismatch_ok && badfd_ok;
    printf("SETNS root=%d uts=%d ipc=%d mismatch=%d badfd=%d host=%s\n",
           root_before, uts_ok, ns_ok, mismatch_ok, badfd_ok, n2);
    printf(ok ? "SETNS OK\n" : "SETNS FAIL\n");
    return 0;
}
