#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <signal.h>

#define CLONE_NEWNS    0x00020000
#define CLONE_NEWUTS   0x04000000
#define CLONE_NEWIPC   0x08000000
#define CLONE_NEWUSER  0x10000000
#define CLONE_NEWPID   0x20000000
#define CLONE_NEWNET   0x40000000
#define CLONE_NEWCGROUP 0x02000000

struct utsname32 { char sysname[65], nodename[65], release[65], version[65], machine[65], domainname[65]; };

static int get_host(char *out)
{
    struct utsname32 u;
    memset(&u, 0, sizeof(u));
    long r = syscall(122, &u);
    if (r < 0) return -1;
    strcpy(out, u.nodename);
    return 0;
}

static int set_host(const char *s)
{
    return (int)syscall(74, s, (int)strlen(s));
}

int main(void)
{
    setbuf(stdout, NULL);
    int p1[2], p2[2];
    if (pipe(p1) || pipe(p2)) return 1;
    if (set_host("host0") != 0) { printf("NS set host0 fail\n"); return 1; }

    pid_t pid = fork();
    if (pid == 0) {
        char c, h[65];
        long u1 = syscall(310, CLONE_NEWUTS);
        set_host("child1");
        get_host(h);
        int ok1 = (u1 == 0 && !strcmp(h, "child1"));
        write(p1[1], ok1 ? "1" : "0", 1);
        read(p2[0], &c, 1);

        long u2 = syscall(310, CLONE_NEWIPC);
        set_host("host2");
        get_host(h);
        int ok2 = (u2 == 0 && !strcmp(h, "host2"));

        pid_t b = fork();
        if (b == 0) {
            get_host(h);
            write(p1[1], !strcmp(h, "host2") ? "1" : "0", 1);
            _exit(!strcmp(h, "host2") ? 0 : 4);
        }
        int bst = 0;
        waitpid(b, &bst, 0);
        write(p1[1], ok2 ? "1" : "0", 1);
        _exit(ok1 && ok2 && WIFEXITED(bst) && WEXITSTATUS(bst) == 0 ? 0 : 3);
    }

    char c, h[65];
    read(p1[0], &c, 1);
    int ok_b = (c == '1');
    get_host(h);
    int ok_parent = !strcmp(h, "host0");
    write(p2[1], "x", 1);
    read(p1[0], &c, 1);
    int ok_a2 = (c == '1');
    read(p1[0], &c, 1);
    int ok_parent3 = (c == '1');
    int st = 0;
    waitpid(pid, &st, 0);
    int ok_exit = WIFEXITED(st) && WEXITSTATUS(st) == 0;

    pid_t p2id = fork();
    if (p2id == 0) {
        long r = syscall(120, CLONE_NEWUTS | SIGCHLD, 0, 0, 0, 0);
        if (r == 0) { set_host("clonehost"); _exit(0); }
        if (r > 0) { int cst = 0; waitpid((pid_t)r, &cst, 0); _exit(WIFEXITED(cst) ? WEXITSTATUS(cst) : 9); }
        _exit(9);
    }
    waitpid(p2id, &st, 0);
    get_host(h);
    int ok_clone = WIFEXITED(st) && WEXITSTATUS(st) == 0 && !strcmp(h, "host0");

    printf("NS parent=%d b=%d a2=%d p3=%d exit=%d clone=%d host=%s\n",
           ok_parent, ok_b, ok_a2, ok_parent3, ok_exit, ok_clone, h);
    printf(ok_parent && ok_b && ok_a2 && ok_parent3 && ok_exit && ok_clone ?
           "NS UTS OK\n" : "NS UTS FAIL\n");
    return 0;
}
