#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#define CLONE_NEWNS 0x00020000
#define MS_BIND 4096
static int rd(const char *p, char *b, int cap)
{ int fd=open(p,O_RDONLY); if(fd<0)return -1; int n=read(fd,b,cap-1); close(fd); if(n<0)return -1; b[n]=0; return n; }
static int wr(const char *p, const char *s)
{ int fd=open(p,O_CREAT|O_WRONLY|O_TRUNC,0600); if(fd<0)return -1; int r=write(fd,s,strlen(s)); close(fd); return r; }
int main(void)
{
    setbuf(stdout, NULL);
    mkdir("/tmp/bsrc", 0777); mkdir("/tmp/bdst", 0777); mkdir("/tmp/bdst2", 0777);
    wr("/tmp/bsrc/hello", "bind");
    long m = syscall(21, "/tmp/bsrc", "/tmp/bdst", "none", MS_BIND, 0);
    char b[64]; memset(b,0,sizeof(b));
    int r1 = rd("/tmp/bdst/hello", b, sizeof(b));
    int w = wr("/tmp/bdst/newfile", "new");
    memset(b,0,sizeof(b)); int r2 = rd("/tmp/bsrc/newfile", b, sizeof(b));
    struct stat st; int isdir = (stat("/tmp/bdst", &st) == 0 && S_ISDIR(st.st_mode));
    char mb[4096]; memset(mb,0,sizeof(mb)); rd("/proc/mounts", mb, sizeof(mb));
    int listed = strstr(mb, "bdst") != NULL;
    long u = syscall(22, "/tmp/bdst");
    errno = 0; int gone = (open("/tmp/bdst/hello", O_RDONLY) < 0 && errno == ENOENT);

    pid_t pid = fork();
    if (pid == 0) {
        long um = syscall(310, CLONE_NEWNS);
        long cm = syscall(21, "/tmp/bsrc", "/tmp/bdst2", "none", MS_BIND, 0);
        char h[64]; memset(h,0,sizeof(h)); int cr = rd("/tmp/bdst2/hello", h, sizeof(h));
        _exit(um == 0 && cm == 0 && cr == 4 && !strcmp(h, "bind") ? 0 : 6);
    }
    int cst = 0; waitpid(pid, &cst, 0);
    int cok = WIFEXITED(cst) && WEXITSTATUS(cst) == 0;
    errno = 0;
    int child_hidden = (open("/tmp/bdst2/hello", O_RDONLY) < 0 && errno == ENOENT);
    int ok = (m == 0 && r1 == 4 && !strcmp(b, "new") && w == 3 && r2 == 3 &&
              isdir && listed && u == 0 && gone && cok && child_hidden);
    printf("BIND m=%ld r1=%d w=%d r2=%d isdir=%d listed=%d u=%ld gone=%d child=%d hidden=%d st=%x\n",
           m, r1, w, r2, isdir, listed, u, gone, cok, child_hidden, cst);
    printf(ok ? "BIND MOUNT OK\n" : "BIND MOUNT FAIL\n");
    return 0;
}
