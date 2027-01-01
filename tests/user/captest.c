#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#define CLONE_NEWUSER 0x10000000
#define CLONE_NEWUTS  0x04000000
struct caphdr { uint32_t version; int32_t pid; };
struct capdata { uint32_t eff0, prm0, inh0, eff1, prm1, inh1; };
static int cap_get(struct capdata *d)
{
    struct caphdr h = {0x20080522u, 0};
    return (int)syscall(184, &h, d);
}
static int cap_set(struct capdata *d)
{
    struct caphdr h = {0x20080522u, 0};
    return (int)syscall(185, &h, d);
}
static int wr(const char *p, const char *s)
{
    int fd = open(p, O_WRONLY); if (fd < 0) return -1;
    int r = write(fd, s, strlen(s)); close(fd); return r;
}
static int set_host(const char *s) { return (int)syscall(74, s, (int)strlen(s)); }

int main(void)
{
    setbuf(stdout, NULL);
    pid_t pid = fork();
    if (pid == 0) {
        setgid(1000); setuid(1000);
        errno = 0;
        int h0 = set_host("denied");
        int denied = (h0 < 0 && errno == EPERM);
        long u = syscall(310, CLONE_NEWUSER | CLONE_NEWUTS);
        int w1 = wr("/proc/self/uid_map", "0 1000 1\n");
        int w2 = wr("/proc/self/gid_map", "0 1000 1\n");
        int su = setuid(0);
        int h1 = set_host("userroot");
        int ok = (denied && u == 0 && w1 > 0 && w2 > 0 && su == 0 && h1 == 0 && getuid() == 0);
        printf("CAP child denied=%d u=%ld maps=%d/%d su=%d host=%d uid=%d ok=%d\n",
               denied, u, w1, w2, su, h1, getuid(), ok);
        _exit(ok ? 0 : 7);
    }
    int st = 0; waitpid(pid, &st, 0);
    int child_ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;

    set_host("caproot");
    struct capdata d; memset(&d, 0, sizeof(d)); cap_get(&d);
    d.eff0 &= ~(1u << 21); d.prm0 &= ~(1u << 21);
    int cs = cap_set(&d);
    errno = 0;
    int hdrop = set_host("dropped");
    int dropped = (hdrop < 0 && errno == EPERM);
    memset(&d, 0, sizeof(d));
    d.eff0 = d.prm0 = d.inh0 = d.eff1 = d.prm1 = d.inh1 = 0xFFFFFFFFu;
    int cr = cap_set(&d);
    int hrestore = set_host("restored");
    int ok = (cs == 0 && dropped && cr == 0 && hrestore == 0 && child_ok);
    printf("CAP parent cs=%d dropped=%d cr=%d restore=%d child=%d st=%x\n",
           cs, dropped, cr, hrestore, child_ok, st);
    printf(ok ? "CAP ENFORCE OK\n" : "CAP ENFORCE FAIL\n");
    return 0;
}
