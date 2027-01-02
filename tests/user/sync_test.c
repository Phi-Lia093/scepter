#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <setjmp.h>
#include <time.h>
#include <sched.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/resource.h>

static int total, fails;
static void check(const char *name, int ok)
{
    total++;
    if (!ok) fails++;
    printf("ST %-38s %s\n", name, ok ? "ok" : "FAIL");
}
static uint64_t now_ms(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
static uint64_t now_ns(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}
static int x_setsched(int pid, int policy, int prio)
{
    struct sched_param sp; sp.sched_priority = prio;
    return (int)syscall(156, pid, policy, &sp);
}

#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define FUTEX_REQUEUE 3
#define FUTEX_CMP_REQUEUE 4
#define FUTEX_LOCK_PI 6
#define FUTEX_UNLOCK_PI 7
#define FUTEX_TRYLOCK_PI 8
#define FUTEX_WAIT_BITSET 9
#define FUTEX_WAKE_BITSET 10
#define FUTEX_WAIT_REQUEUE_PI 11
#define FUTEX_CMP_REQUEUE_PI 12

struct futex_sh {
    volatile uint32_t a, b, c;
    volatile int flag[8];
    volatile long ret[8];
    volatile uint32_t e0, e1;
};

static int futex_wait_until(volatile int *flag, int val, int ms)
{
    uint64_t end = now_ms() + (uint64_t)ms;
    while (*flag != val && now_ms() < end) usleep(1000);
    return *flag == val;
}

static void test_wait_wake(void)
{
    struct futex_sh *sh = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                               MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    memset(sh, 0, 4096);
    sh->a = 1; sh->b = 1;
    pid_t pa = fork();
    if (pa == 0) {
        sh->ret[0] = syscall(240, &sh->a, FUTEX_WAIT, 1, NULL, NULL, 0);
        sh->flag[0] = 1; _exit(0);
    }
    pid_t pb = fork();
    if (pb == 0) {
        sh->ret[1] = syscall(240, &sh->b, FUTEX_WAIT, 1, NULL, NULL, 0);
        sh->flag[1] = 1; _exit(0);
    }
    usleep(80000);
    int w1 = (int)syscall(240, &sh->a, FUTEX_WAKE, 1, NULL, NULL, 0);
    usleep(80000);
    int ok1 = (w1 == 1 && sh->flag[0] == 1 && sh->ret[0] == 0 &&
               sh->flag[1] == 0);
    int w2 = (int)syscall(240, &sh->b, FUTEX_WAKE, 1, NULL, NULL, 0);
    waitpid(pa, NULL, 0); waitpid(pb, NULL, 0);
    check("futex exact WAIT/WAKE per address", ok1 && w2 == 1 && sh->flag[1]);
    munmap(sh, 4096);
}

static void test_requeue(void)
{
    struct futex_sh *sh = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                               MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    memset(sh, 0, 4096);
    sh->a = 1; sh->b = 0xdeadbeef;
    pid_t p[2];
    for (int i = 0; i < 2; i++) {
        p[i] = fork();
        if (p[i] == 0) {
            sh->ret[i] = syscall(240, &sh->a, FUTEX_WAIT, 1, NULL, NULL, 0);
            sh->flag[i] = 1; _exit(0);
        }
    }
    usleep(80000);
    sh->a = 2;
    long r = syscall(240, &sh->a, FUTEX_CMP_REQUEUE, 0, (void *)2, &sh->b, 2);
    int e = errno;
    usleep(80000);
    int stayed = (sh->flag[0] == 0 && sh->flag[1] == 0);
    syscall(240, &sh->b, FUTEX_WAKE, 1, NULL, NULL, 0);
    usleep(80000);
    int one = sh->flag[0] + sh->flag[1];
    syscall(240, &sh->b, FUTEX_WAKE, 1, NULL, NULL, 0);
    waitpid(p[0], NULL, 0); waitpid(p[1], NULL, 0);
    int both = sh->flag[0] + sh->flag[1];
    check("futex CMP_REQUEUE moves without spurious wake",
          r == 2 && stayed && one == 1 && both == 2 &&
          sh->ret[0] == 0 && sh->ret[1] == 0);
    munmap(sh, 4096);
}

static void test_bitset_timeout(void)
{
    struct futex_sh *sh = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                               MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    memset(sh, 0, 4096);
    sh->a = 5;
    pid_t p1 = fork();
    if (p1 == 0) {
        sh->ret[0] = syscall(240, &sh->a, FUTEX_WAIT_BITSET, 5, NULL, NULL, 1);
        sh->flag[0] = 1; _exit(0);
    }
    pid_t p2 = fork();
    if (p2 == 0) {
        sh->ret[1] = syscall(240, &sh->a, FUTEX_WAIT_BITSET, 5, NULL, NULL, 2);
        sh->flag[1] = 1; _exit(0);
    }
    usleep(80000);
    int w = (int)syscall(240, &sh->a, FUTEX_WAKE_BITSET, 10, NULL, NULL, 1);
    usleep(80000);
    int ok1 = (w == 1 && sh->flag[0] == 1 && sh->flag[1] == 0);
    syscall(240, &sh->a, FUTEX_WAKE_BITSET, 10, NULL, NULL, 2);
    waitpid(p1, NULL, 0); waitpid(p2, NULL, 0);
    check("futex bitset filtering", ok1 && sh->flag[1] == 1);

    struct { int32_t sec, nsec; } rel = { 0, 50000000 };
    uint64_t t0 = now_ms();
    errno = 0;
    long r = syscall(240, &sh->a, FUTEX_WAIT, 5, &rel, NULL, 0);
    int e = errno; uint64_t dt = now_ms() - t0;
    check("futex relative timeout", r == -1 && e == ETIMEDOUT &&
          dt >= 35 && dt < 400);

    struct timespec abs;
    clock_gettime(CLOCK_MONOTONIC, &abs);
    abs.tv_nsec += 50000000;
    if (abs.tv_nsec >= 1000000000) { abs.tv_sec++; abs.tv_nsec -= 1000000000; }
    struct { int32_t sec, nsec; } abs32 = { (int32_t)abs.tv_sec, (int32_t)abs.tv_nsec };
    t0 = now_ms();
    errno = 0;
    r = syscall(240, &sh->a, FUTEX_WAIT_BITSET, 5, &abs32, NULL, 0xffffffffu);
    e = errno; dt = now_ms() - t0;
    check("futex absolute WAIT_BITSET timeout", r == -1 && e == ETIMEDOUT &&
          dt >= 35 && dt < 400);

    /* zero bitset invalid */
    r = syscall(240, &sh->a, FUTEX_WAIT_BITSET, 5, NULL, NULL, 0);
    check("futex zero bitset EINVAL", r == -1 && errno == EINVAL);
    munmap(sh, 4096);
}

struct waitv_x { uint64_t val; uint64_t uaddr; uint32_t flags; uint32_t reserved; };

static void test_waitv(void)
{
    struct futex_sh *sh = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                               MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    memset(sh, 0, 4096);
    sh->a = 2; sh->b = 1;
    uint64_t addrA = (uint64_t)(uintptr_t)&sh->a;
    uint64_t addrB = (uint64_t)(uintptr_t)&sh->b;
    struct waitv_x wv[2] = {
        { 1, addrA, 2, 0 }, { 1, addrB, 2, 0 }
    };
    long r = syscall(449, wv, 2, 0, NULL, 1);
    check("futex_waitv mismatch EAGAIN", r == -1 && errno == EAGAIN);
    sh->a = 2;
    pid_t p = fork();
    if (p == 0) {
        wv[0].val = 2;
        sh->ret[0] = syscall(449, wv, 2, 0, NULL, 1);
        sh->flag[0] = 1; _exit(0);
    }
    usleep(80000);
    int w = (int)syscall(240, &sh->b, FUTEX_WAKE, 1, NULL, NULL, 0);
    waitpid(p, NULL, 0);
    int okw = (w == 1 && sh->flag[0] && sh->ret[0] == 1);
    check("futex_waitv returns woken index", okw);

    /* timeout uses 64-bit absolute timespec */
    struct timespec abs;
    clock_gettime(CLOCK_MONOTONIC, &abs);
    abs.tv_nsec += 60000000;
    if (abs.tv_nsec >= 1000000000) { abs.tv_sec++; abs.tv_nsec -= 1000000000; }
    struct { int64_t sec, nsec; } ts64 = { abs.tv_sec, abs.tv_nsec };
    uint64_t t0 = now_ms();
    sh->a = 1;
    wv[0].val = 1;
    errno = 0;
    r = syscall(449, wv, 2, 0, &ts64, 1);
    int e = errno; uint64_t dt = now_ms() - t0;
    check("futex_waitv 64-bit absolute timeout", r == -1 && e == ETIMEDOUT &&
          dt >= 40 && dt < 400);
    munmap(sh, 4096);
}

static void test_pi_basic(void)
{
    uint32_t word = 0;
    long r = syscall(240, &word, FUTEX_LOCK_PI, 0, NULL, NULL, 0);
    int ok1 = (r == 0 && (word & 0x3fffffff) == (uint32_t)getpid());
    errno = 0;
    long r2 = syscall(240, &word, FUTEX_LOCK_PI, 0, NULL, NULL, 0);
    int ok2 = (r2 == -1 && errno == EDEADLK);
    long r3 = syscall(240, &word, FUTEX_UNLOCK_PI, 0, NULL, NULL, 0);
    int ok3 = (r3 == 0 && word == 0);
    int pp[2]; pipe(pp);
    pid_t p = fork();
    if (p == 0) {
        close(pp[0]);
        errno = 0;
        long others = syscall(240, &word, FUTEX_UNLOCK_PI, 0, NULL, NULL, 0);
        write(pp[1], &others, sizeof(others));
        long a = syscall(240, &word, FUTEX_TRYLOCK_PI, 0, NULL, NULL, 0);
        long b = syscall(240, &word, FUTEX_UNLOCK_PI, 0, NULL, NULL, 0);
        _exit(a == 0 && b == 0 ? 0 : 7);
    }
    close(pp[1]);
    long others = 0; read(pp[0], &others, sizeof(others)); close(pp[0]);
    int st = 0; waitpid(p, &st, 0);
    check("PI lock EDEADLK/EPERM/trylock", ok1 && ok2 && ok3 &&
          others == -1 && WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

struct pi_sh {
    volatile uint32_t lock, mutex, cond;
    volatile int owner_ready, owner_done, high_got, medium_start;
    volatile unsigned long owner_n, medium_n;
    volatile long high_ret;
    volatile uint64_t end_ms;
};

static void test_pi_inherit(void)
{
    struct pi_sh *sh = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                            MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    memset(sh, 0, 4096);
    int ready[2], start[2];
    sh->end_ms = now_ms() + 350;
    pipe(ready); pipe(start);
    pid_t owner = fork();
    if (owner == 0) {
        close(ready[0]); close(start[1]);
        setpriority(PRIO_PROCESS, 0, 10);
        long lr = syscall(240, &sh->lock, FUTEX_LOCK_PI, 0, NULL, NULL, 0);
        if (lr < 0) _exit(3);
        char c = 1; write(ready[1], &c, 1);
        while (now_ms() < sh->end_ms) sh->owner_n++;
        syscall(240, &sh->lock, FUTEX_UNLOCK_PI, 0, NULL, NULL, 0);
        _exit(0);
    }
    close(ready[1]);
    char c; read(ready[0], &c, 1); close(ready[0]);
    /* High-priority RT waiter blocks on the PI lock. */
    pid_t high = fork();
    if (high == 0) {
        close(start[0]);
        x_setsched(0, SCHED_FIFO, 80);
        char ch; read(start[1], &ch, 1);
        sh->high_ret = syscall(240, &sh->lock, FUTEX_LOCK_PI, 0, NULL, NULL, 0);
        sh->high_got = (sh->high_ret == 0);
        syscall(240, &sh->lock, FUTEX_UNLOCK_PI, 0, NULL, NULL, 0);
        _exit(0);
    }
    usleep(30000); /* let high block on the lock (and boost owner) */
    pid_t medium = fork();
    if (medium == 0) {
        close(start[0]);
        setpriority(PRIO_PROCESS, 0, 0);
        char ch; read(start[1], &ch, 1);
        sh->medium_start = 1;
        while (now_ms() < sh->end_ms) sh->medium_n++;
        _exit(0);
    }
    close(start[0]);
    char cs[2] = {1,1};
    write(start[1], cs, 2); close(start[1]);
    waitpid(medium, NULL, 0);
    waitpid(high, NULL, 0);
    waitpid(owner, NULL, 0);
    check("PI priority inheritance + handoff",
          sh->high_got && sh->high_ret == 0 && sh->owner_n > 0 &&
          sh->owner_n > sh->medium_n / 2);
    munmap(sh, 4096);
}

static void test_wait_requeue_pi(void)
{
    struct pi_sh *sh = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                            MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    memset(sh, 0, 4096);
    sh->cond = 1;
    pid_t p = fork();
    if (p == 0) {
        long r = syscall(240, &sh->cond, FUTEX_WAIT_REQUEUE_PI, 1, NULL,
                         &sh->mutex, 0);
        sh->high_ret = r;
        if (r == 0) {
            sh->high_got = 1;
            syscall(240, &sh->mutex, FUTEX_UNLOCK_PI, 0, NULL, NULL, 0);
        }
        _exit(0);
    }
    usleep(100000);
    long r = syscall(240, &sh->cond, FUTEX_CMP_REQUEUE_PI, 1, (void *)1,
                     &sh->mutex, 1);
    int st = 0; waitpid(p, &st, 0);
    check("WAIT_REQUEUE_PI/CMP_REQUEUE_PI proxy lock",
          r == 1 && sh->high_ret == 0 && sh->high_got &&
          WIFEXITED(st) && WEXITSTATUS(st) == 0);
    munmap(sh, 4096);
}

struct robust_sh {
    struct { uint32_t next, word; } entry;
    struct { uint32_t list; int32_t futex_offset; uint32_t list_op_pending; } head;
    volatile uint32_t other_word;
    volatile int ready;
};

static void test_robust(void)
{
    struct robust_sh *sh = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                                MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    memset(sh, 0, 4096);
    pid_t p = fork();
    if (p == 0) {
        uint32_t tid = (uint32_t)syscall(224);
        sh->entry.word = tid;
        sh->entry.next = (uint32_t)(uintptr_t)&sh->head.list;
        sh->head.list = (uint32_t)(uintptr_t)&sh->entry;
        sh->head.futex_offset = 4;
        sh->head.list_op_pending = 0;
        syscall(311, &sh->head, 12);
        sh->other_word = 12345;
        sh->ready = 1;
        usleep(80000);
        _exit(11);
    }
    while (!sh->ready) usleep(1000);
    errno = 0;
    long r = syscall(240, &sh->entry.word, FUTEX_WAIT, (uint32_t)p, NULL, NULL, 0);
    int e = errno;
    int st = 0; waitpid(p, &st, 0);
    check("robust-list exit marks OWNER_DIED + wakes",
          r == 0 && (sh->entry.word & 0x40000000u) && sh->other_word == 12345);
    long bad = syscall(311, &sh->head, 8);
    check("set_robust_list validates len=12", bad == -1 && errno == EINVAL);
    munmap(sh, 4096);
}

/* rseq test */
struct rseq_x {
    uint32_t cpu_id_start, cpu_id;
    uint64_t rseq_cs;
    uint32_t flags, pad[3];
} __attribute__((aligned(32)));
struct rseq_cs_x {
    uint32_t version, flags;
    uint64_t start_ip, post_commit_offset, abort_ip;
} __attribute__((aligned(32)));

static volatile int rseq_abort_hit;
static struct rseq_x *g_rseq;
static struct rseq_cs_x g_cs;
static jmp_buf g_rseq_jmp;

static void rseq_sig_handler(int s) { (void)s; }

static void rseq_abort_fn(void)
{
    rseq_abort_hit = 1;
    if (g_rseq) {
        g_rseq->rseq_cs = 0;
        syscall(386, g_rseq, 32, 1, 0x12345678);
    }
    longjmp(g_rseq_jmp, 1);
}

static void test_rseq(void)
{
    struct rseq_x *rs = NULL;
    if (posix_memalign((void **)&rs, 32, 64) != 0 || !rs) {
        check("rseq register", 0); return;
    }
    memset(rs, 0, 64);
    long r = syscall(386, rs, 32, 0, 0x12345678);
    long r2 = syscall(386, rs, 32, 0, 0x12345678);
    int eb = errno;
    int ok1 = (r == 0 && rs->cpu_id_start == 0 && rs->cpu_id == 0 &&
               r2 == -1 && eb == EBUSY);
    long u = syscall(386, rs, 32, 1, 0x12345678);
    int ok2 = (u == 0 && rs->cpu_id == 0xffffffffu && rs->cpu_id_start == 0);
    check("rseq register/busy/unregister", ok1 && ok2);

    struct sigaction sa; memset(&sa, 0, sizeof(sa));
    sa.sa_handler = rseq_sig_handler; sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR1, &sa, NULL);
    memset(rs, 0, 64);
    syscall(386, rs, 32, 0, 0x12345678);
    g_rseq = rs; rseq_abort_hit = 0;
    void *start = &&cs_start;
    void *end = &&cs_end;
    g_cs.version = 0; g_cs.flags = 0;
    g_cs.start_ip = (uint64_t)(uintptr_t)start;
    g_cs.post_commit_offset = 128; /* covers compiler-generated tail after int80 */
    (void)end;
    g_cs.abort_ip = (uint64_t)(uintptr_t)&rseq_abort_fn;
    if (setjmp(g_rseq_jmp) == 0) {
        rs->rseq_cs = (uint64_t)(uintptr_t)&g_cs;
        asm volatile("" ::: "memory");
cs_start:
        {
            int kpid = (int)getpid();
            long kr;
            asm volatile("int $0x80" : "=a"(kr) : "a"(37), "b"(kpid), "c"(SIGUSR1)
                         : "memory");
        }
        asm volatile("" ::: "memory");
cs_end:
        rs->rseq_cs = 0;
        syscall(386, rs, 32, 1, 0x12345678);
        check("rseq signal abort jumps to abort_ip", 0);
    } else {
        check("rseq signal abort jumps to abort_ip", rseq_abort_hit == 1);
    }
}

int main(void)
{
    setbuf(stdout, NULL);
    printf("SYNCTEST start\n");
    test_wait_wake();
    test_requeue();
    test_bitset_timeout();
    test_waitv();
    test_pi_basic();
    test_pi_inherit();
    test_wait_requeue_pi();
    test_robust();
    test_rseq();
    printf("SYNCTEST total=%d failures=%d\n", total, fails);
    printf(fails ? "SYNCTEST FAIL\n" : "SYNCTEST OK\n");
    return 0;
}
