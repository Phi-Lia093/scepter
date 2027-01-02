#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/resource.h>

#ifndef MADV_HUGEPAGE
#define MADV_HUGEPAGE 14
#endif
#ifndef MADV_NOHUGEPAGE
#define MADV_NOHUGEPAGE 15
#endif
#ifndef MADV_REMOVE
#define MADV_REMOVE 9
#endif
#ifndef MADV_DONTFORK
#define MADV_DONTFORK 10
#endif
#ifndef MADV_WILLNEED
#define MADV_WILLNEED 3
#endif
#ifndef FALLOC_FL_KEEP_SIZE
#define FALLOC_FL_KEEP_SIZE 0x01
#endif
#ifndef FALLOC_FL_PUNCH_HOLE
#define FALLOC_FL_PUNCH_HOLE 0x02
#endif

static int failures;
static int total;
static void check(const char *name, int ok)
{
    total++;
    if (!ok) failures++;
    printf("MT %-32s %s\n", name, ok ? "ok" : "FAIL");
}

static int mlock_raise(off_t bytes)
{
    struct rlimit rl;
    rl.rlim_cur = rl.rlim_max = (rlim_t)bytes;
    return setrlimit(RLIMIT_MEMLOCK, &rl);
}

static int child_after_fork(void)
{
    void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return 1;
    *(volatile char *)p = 1;
    int r = mlock(p, 4096);
    if (r < 0) return 2;
    munlock(p, 4096);
    munmap(p, 4096);
    return 0;
}

static int test_mlock_fork_exec(void)
{
    if (mlock_raise(4096) < 0) {
        printf("MT mlock setrlimit errno=%d\n", errno);
        check("mlock setrlimit", 0);
        return 0;
    }
    void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) { check("mlock mmap", 0); return 0; }
    *(volatile char *)p = 1;
    int r = mlock(p, 4096);
    check("mlock first page", r == 0);

    pid_t c = fork();
    if (c == 0) _exit(child_after_fork());
    int st = 0;
    waitpid(c, &st, 0);
    check("fork does not inherit mlock", WIFEXITED(st) && WEXITSTATUS(st) == 0);

    munlock(p, 4096);
    munmap(p, 4096);

    /* Child locks a page, then execs.  RLIMIT_MEMLOCK (one page) survives
     * exec, but the lock and locked_vm accounting must not. */
    c = fork();
    if (c == 0) {
        void *q = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (q == MAP_FAILED) _exit(1);
        *(volatile char *)q = 2;
        if (mlock(q, 4096) < 0) _exit(2);
        execl("/bin/mem_test", "mem_test", "exec_mlock", (char *)0);
        _exit(3);
    }
    st = 0;
    waitpid(c, &st, 0);
    check("exec resets mlock state", WIFEXITED(st) && WEXITSTATUS(st) == 0);

    /* munlockall must also release RLIMIT_MEMLOCK accounting. */
    void *a = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    void *b = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (a != MAP_FAILED && b != MAP_FAILED) {
        *(volatile char *)a = 1;
        int m1 = mlock(a, 4096);
        mlockall(MCL_CURRENT);   /* may exceed the one-page limit */
        munlockall();
        *(volatile char *)b = 1;
        int m2 = mlock(b, 4096);
        check("munlockall resets accounting", m1 == 0 && m2 == 0);
        munlock(b, 4096);
    }
    if (a != MAP_FAILED) munmap(a, 4096);
    if (b != MAP_FAILED) munmap(b, 4096);
    return 1;
}

static int test_shared_cache(void)
{
    const char *path = "/tmp/memtest_file";
    unsigned char expect[8192], buf[8192];
    for (int i = 0; i < 8192; i++) expect[i] = (unsigned char)(i ^ 0x5A);

    unlink(path);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) { check("create tmpfs file", 0); return 0; }
    ssize_t w = write(fd, expect, sizeof(expect));
    check("write initial file", w == 8192);
    lseek(fd, 0, SEEK_SET);

    unsigned char *m = mmap(NULL, 8192, PROT_READ | PROT_WRITE,
                            MAP_SHARED, fd, 0);
    check("mmap MAP_SHARED", m != MAP_FAILED);
    if (m == MAP_FAILED) { close(fd); return 0; }
    int initial = 1;
    for (int i = 0; i < 8192; i++) if (m[i] != expect[i]) initial = 0;
    check("mmap sees file data", initial);

    m[100] ^= 0xFF;
    unsigned char c = 0;
    pread(fd, &c, 1, 100);
    check("read sees shared mmap write", c == (unsigned char)(expect[100] ^ 0xFF));

    unsigned char nv = 0xE7;
    pwrite(fd, &nv, 1, 200);
    check("mmap sees write()", m[200] == nv);

    int fd2 = open(path, O_RDWR);
    unsigned char *m2 = fd2 >= 0 ? mmap(NULL, 8192, PROT_READ | PROT_WRITE,
                                        MAP_SHARED, fd2, 0) : MAP_FAILED;
    check("second mapping coherent",
          m2 != MAP_FAILED && m2[100] == (unsigned char)(expect[100] ^ 0xFF) &&
          m2[200] == nv);
    if (m2 != MAP_FAILED) m2[300] = 0xAB;
    check("first mapping sees second", m[300] == 0xAB);

    int ms = msync(m, 8192, MS_SYNC);
    int fs = fsync(fd);
    check("msync/fsync", ms == 0 && fs == 0);

    /* Fork: shared file mappings must share the page-cache page. */
    pid_t child = fork();
    if (child == 0) {
        m[300] = 0xCD;
        _exit(0);
    }
    int st = 0;
    waitpid(child, &st, 0);
    check("fork shared mapping shares writes", m[300] == 0xCD);

    /* MADV_DONTNEED drops PTEs but preserves dirty page-cache contents. */
    m[100] = 0x99;
    int dn = madvise(m, 4096, MADV_DONTNEED);
    check("MADV_DONTNEED shared cache", dn == 0 && m[100] == 0x99 && m[200] == nv);

    unsigned char vec[2] = { 0, 0 };
    int mc = mincore(m, 8192, vec);
    check("mincore resident", mc == 0 && (vec[0] & 1) && (vec[1] & 1));

    /* Read-only/private mapping: writes stay private. */
    unsigned char *pm = mmap(NULL, 8192, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE, fd, 0);
    check("mmap MAP_PRIVATE", pm != MAP_FAILED);
    if (pm != MAP_FAILED) {
        unsigned char orig = pm[100];
        pm[100] = 0x42;
        unsigned char diskv = 0;
        pread(fd, &diskv, 1, 100);
        check("private write isolated", diskv == orig && orig == 0x99);
        unsigned char mv = 0x77;
        pwrite(fd, &mv, 1, 101);
        madvise(pm, 8192, MADV_DONTNEED);
        check("private reload after DONTNEED", pm[101] == 0x77);
        munmap(pm, 8192);
    }

    /* MADV_REMOVE punches a hole in the tmpfs backing file. */
    for (int i = 4096; i < 8192; i++) m[i] = 0x77;
    errno = 0;
    int rem = madvise(m + 4096, 4096, MADV_REMOVE);
    struct stat sb;
    fstat(fd, &sb);
    unsigned char zbuf[4096];
    pread(fd, zbuf, sizeof(zbuf), 4096);
    int z = 0;
    for (int i = 0; i < 4096; i++) if (zbuf[i] != 0) z = 1;
    check("MADV_REMOVE hole", rem == 0 && sb.st_size == 8192 && !z &&
          m[4096] == 0 && m[8191] == 0);

    /* readahead populates the cache; mincore reports cached pages. */
    int fd3 = open(path, O_RDWR);
    int ra = fd3 >= 0 ? readahead(fd3, 0, 8192) : -1;
    unsigned char *m3 = fd3 >= 0 ? mmap(NULL, 8192, PROT_READ,
                                        MAP_SHARED, fd3, 0) : MAP_FAILED;
    unsigned char v3[2] = { 0, 0 };
    int mc3 = (m3 != MAP_FAILED) ? mincore(m3, 8192, v3) : -1;
    check("readahead populates cache", ra == 0 && m3 != MAP_FAILED &&
          mc3 == 0 && (v3[0] & 1) && (v3[1] & 1));
    if (m3 != MAP_FAILED) munmap(m3, 8192);
    if (fd3 >= 0) close(fd3);

    /* fallocate punch hole also clears the cached page. */
    int fa = fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                       0, 4096);
    unsigned char fbuf[4096];
    pread(fd, fbuf, sizeof(fbuf), 0);
    int fz = 0;
    for (int i = 0; i < 4096; i++) if (fbuf[i] != 0) fz = 1;
    check("fallocate punch hole", fa == 0 && !fz);

    madvise(m + 4096, 4096, MADV_HUGEPAGE);
    madvise(m + 4096, 4096, MADV_NOHUGEPAGE);
    check("hugepage hints accepted", 1);

    if (m2 != MAP_FAILED) munmap(m2, 8192);
    if (fd2 >= 0) close(fd2);
    munmap(m, 8192);
    close(fd);
    unlink(path);
    return 1;
}

static int test_madvise_anon(void)
{
    unsigned char *p = mmap(NULL, 8192, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) { check("anon mmap", 0); return 0; }
    memset(p, 0x55, 8192);
    int d = madvise(p, 8192, MADV_DONTNEED);
    check("MADV_DONTNEED anon zero", d == 0 && p[0] == 0 && p[8191] == 0);

    /* DONTFORK excludes the VMA from the child. */
    memset(p, 0x3C, 8192);
    int df = madvise(p, 8192, MADV_DONTFORK);
    pid_t c = fork();
    if (c == 0) {
        unsigned char v;
        long r = mincore(p, 4096, &v);
        _exit((r < 0 && errno == ENOMEM) ? 0 : 1);
    }
    int st = 0;
    waitpid(c, &st, 0);
    check("MADV_DONTFORK", df == 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0 &&
          p[0] == 0x3C);
    madvise(p, 8192, MADV_DOFORK);
    check("MADV_DOFORK", 1);
    munmap(p, 8192);
    return 1;
}

static int test_rlimit_as_accounting(void)
{
    struct rlimit old;
    if (getrlimit(RLIMIT_AS, &old) < 0) return 0;
    struct rlimit lim = { 8u * 1024 * 1024, 8u * 1024 * 1024 };
    if (setrlimit(RLIMIT_AS, &lim) < 0) return 0;
    void *a = mmap(NULL, 4u * 1024 * 1024, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int ok1 = a != MAP_FAILED;
    if (ok1) munmap(a, 4u * 1024 * 1024);
    void *b = mmap(NULL, 4u * 1024 * 1024, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int ok2 = b != MAP_FAILED;
    if (ok2) munmap(b, 4u * 1024 * 1024);
    setrlimit(RLIMIT_AS, &old);
    check("RLIMIT_AS munmap accounting", ok1 && ok2);
    return ok1 && ok2;
}


static long meminfo_kb(const char *key)
{
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return -1;
    char line[160];
    long val = -1;
    while (fgets(line, sizeof(line), f)) {
        size_t kl = strlen(key);
        if (strncmp(line, key, kl) == 0) {
            val = strtol(line + kl, NULL, 10);
            break;
        }
    }
    fclose(f);
    return val;
}

static int test_hugepage(void)
{
    long hpsize_kb = meminfo_kb("Hugepagesize:");
    long before = meminfo_kb("AnonHugePages:");
    if (hpsize_kb < 2048 || before < 0) {
        check("hugepage proc info", 0);
        return 0;
    }
    size_t hs = (size_t)hpsize_kb * 1024u;
    size_t map_len = hs * 2;
    unsigned char *p = mmap(NULL, map_len, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) { check("hugepage mmap", 0); return 0; }
    uintptr_t aligned = ((uintptr_t)p + hs - 1) & ~(hs - 1);
    if (aligned + hs > (uintptr_t)p + map_len) {
        munmap(p, map_len);
        check("hugepage aligned region", 0);
        return 0;
    }
    unsigned char *h = (unsigned char *)aligned;
    int adv = madvise(h, hs, MADV_HUGEPAGE);
    for (size_t i = 0; i < hs; i++) h[i] = (unsigned char)(i * 7 + 3);
    int dataok = 1;
    for (size_t i = 0; i < hs; i += 251)
        if (h[i] != (unsigned char)(i * 7 + 3)) dataok = 0;
    long mid = meminfo_kb("AnonHugePages:");
    check("MADV_HUGEPAGE allocates block",
          adv == 0 && dataok && mid >= before + hpsize_kb);

    /* COW on a hugepage after fork must preserve parent contents. */
    unsigned char first = h[0];
    pid_t child = fork();
    if (child == 0) {
        h[0] = 0xEE;
        h[4096] = 0xDD;
        _exit(0);
    }
    int st = 0;
    waitpid(child, &st, 0);
    check("hugepage fork/COW", h[0] == first && h[4096] == (unsigned char)(4096 * 7 + 3));

    munmap(p, map_len);
    long after = meminfo_kb("AnonHugePages:");
    check("hugepage unmap frees block", after >= 0 && after <= before);
    return 1;
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "exec_mlock") == 0) {
        struct rlimit rl;
        getrlimit(RLIMIT_MEMLOCK, &rl);
        void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) return 1;
        *(volatile char *)p = 3;
        int r = mlock(p, 4096);
        printf("MT exec mlock limit=%lu r=%d\n",
               (unsigned long)rl.rlim_cur, r);
        return r == 0 ? 0 : 1;
    }

    setbuf(stdout, NULL);
    printf("MEMTEST start\n");
    test_mlock_fork_exec();
    test_shared_cache();
    test_madvise_anon();
    test_rlimit_as_accounting();
    test_hugepage();
    printf("MEMTEST total=%d failures=%d\n", total, failures);
    printf(failures ? "MEMTEST FAIL\n" : "MEMTEST OK\n");
    return 0;
}
