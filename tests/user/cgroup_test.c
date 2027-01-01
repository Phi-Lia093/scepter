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

#define CLONE_NEWCGROUP 0x02000000

static int rd(const char *path, char *buf, int cap)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    int n = read(fd, buf, cap - 1);
    close(fd);
    if (n < 0) return -1;
    buf[n] = 0;
    return n;
}
static int wr(const char *path, const char *s)
{
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -1;
    int r = write(fd, s, strlen(s));
    close(fd);
    return r;
}
static int has_num(const char *text, int num)
{
    char tmp[32]; snprintf(tmp, sizeof(tmp), "%d", num);
    return strstr(text, tmp) != NULL;
}

int main(void)
{
    setbuf(stdout, NULL);
    mkdir("/tmp/cg", 0777);
    mkdir("/tmp/cg2", 0777);
    long m = syscall(21, "cgroup", "/tmp/cg", "cgroup", 0, 0);
    char buf[4096], buf2[4096];
    int me = getpid();
    int root_has_me = (rd("/tmp/cg/tasks", buf, sizeof(buf)) > 0 && has_num(buf, me));
    long md = syscall(39, "/tmp/cg/A", 0777) == 0 ? 1 : 0;
    long mdb = syscall(39, "/tmp/cg/A/B", 0777) == 0 ? 1 : 0;
    pid_t child = fork();
    if (child == 0) {
        char b[32]; snprintf(b, sizeof(b), "%d", (int)getpid());
        wr("/tmp/cg/A/tasks", b);
        pause();
    }
    usleep(30000);
    char cb[32]; snprintf(cb, sizeof(cb), "%d", (int)child);
    int moved = wr("/tmp/cg/A/tasks", cb) > 0;
    int in_a = (rd("/tmp/cg/A/tasks", buf, sizeof(buf)) > 0 && has_num(buf, child));
    int procs_a = (rd("/tmp/cg/A/cgroup.procs", buf2, sizeof(buf2)) > 0 && has_num(buf2, child));
    int not_in_root = (rd("/tmp/cg/tasks", buf, sizeof(buf)) > 0 && !has_num(buf, child));
    int notify = (wr("/tmp/cg/A/notify_on_release", "1") > 0 &&
                  rd("/tmp/cg/A/notify_on_release", buf, sizeof(buf)) > 0 && buf[0] == '1');
    int shares = (wr("/tmp/cg/A/cpu.shares", "512") > 0 &&
                  rd("/tmp/cg/A/cpu.shares", buf, sizeof(buf)) > 0 && !strncmp(buf, "512", 3));
    int memlim = (wr("/tmp/cg/A/memory.limit_in_bytes", "1048576") > 0 &&
                  rd("/tmp/cg/A/memory.limit_in_bytes", buf, sizeof(buf)) > 0 && !strncmp(buf, "1048576", 7));
    kill(child, SIGKILL); int cst = 0; waitpid(child, &cst, 0);

    char mb[32]; snprintf(mb, sizeof(mb), "%d", me);
    int moved_self = wr("/tmp/cg/A/tasks", mb) > 0;
    long u = syscall(310, CLONE_NEWCGROUP);
    long m2 = syscall(21, "cgroup", "/tmp/cg2", "cgroup", 0, 0);
    int ns_tasks_has_me = (rd("/tmp/cg2/tasks", buf, sizeof(buf)) > 0 && has_num(buf, me));
    int ns_procs_has_me = (rd("/tmp/cg2/cgroup.procs", buf, sizeof(buf)) > 0 && has_num(buf, me));

    int ok = m == 0 && root_has_me && md && mdb && moved && in_a && procs_a &&
             not_in_root && notify && shares && memlim && moved_self &&
             u == 0 && m2 == 0 && ns_tasks_has_me && ns_procs_has_me;
    printf("CG m=%ld rootme=%d md=%ld mdb=%ld moved=%d inA=%d procsA=%d rootnochild=%d notify=%d shares=%d mem=%d self=%d u=%ld m2=%ld nsTasks=%d nsProcs=%d\n",
           m, root_has_me, md, mdb, moved, in_a, procs_a, not_in_root, notify, shares, memlim,
           moved_self, u, m2, ns_tasks_has_me, ns_procs_has_me);
    printf(ok ? "CGROUP FS OK\n" : "CGROUP FS FAIL\n");
    return 0;
}
