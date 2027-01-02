#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <fcntl.h>
#include <sys/time.h>
#include <sys/timex.h>
#include <sys/timerfd.h>
#include <sys/signalfd.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/syscall.h>

#ifndef SYS_clock_gettime64
#define SYS_clock_gettime64 403
#endif
#ifndef SYS_clock_settime64
#define SYS_clock_settime64 404
#endif
#ifndef SYS_clock_adjtime64
#define SYS_clock_adjtime64 405
#endif
#ifndef SYS_clock_nanosleep_time64
#define SYS_clock_nanosleep_time64 407
#endif
#ifndef SYS_timer_gettime64
#define SYS_timer_gettime64 408
#endif
#ifndef SYS_timer_settime64
#define SYS_timer_settime64 409
#endif
#ifndef SYS_timerfd_gettime64
#define SYS_timerfd_gettime64 410
#endif
#ifndef SYS_timerfd_settime64
#define SYS_timerfd_settime64 411
#endif
#ifndef SYS_utimensat_time64
#define SYS_utimensat_time64 412
#endif
#ifndef SYS_pselect6_time64
#define SYS_pselect6_time64 413
#endif
#ifndef SYS_ppoll_time64
#define SYS_ppoll_time64 414
#endif
#ifndef SYS_futex_time64
#define SYS_futex_time64 422
#endif
#ifndef SYS_sched_rr_get_interval_time64
#define SYS_sched_rr_get_interval_time64 423
#endif

#define SYS_rt_sigprocmask 175
#define SYS_rt_sigqueueinfo 178
#define SYS_timer_create 259
#define SYS_timer_settime 260
#define SYS_timer_gettime 261
#define SYS_tkill_RAW 238

#define SIGEV_THREAD_ID_RAW 4
#define TIMER_ABSTIME_RAW 1
#define FUTEX_WAIT_RAW 0
#define ETIMEDOUT_RAW 110

struct ts64 { int64_t sec, nsec; };
struct its64 { struct ts64 interval, value; };
struct ts32 { int32_t sec, nsec; };
struct its32 { struct ts32 interval, value; };
struct sev_raw { int32_t value, signo, notify, tid; };
struct siginfo_raw { int32_t signo, err, code; uint32_t fx[29]; };

static int failures;
static int total;
static void check(const char *name, int ok)
{
    total++;
    if (!ok) failures++;
    printf("ST %-30s %s\n", name, ok ? "ok" : "FAIL");
}

static uint64_t bit(int sig) { return 1ULL << (sig - 1); }
static inline unsigned long long rdtsc(void)
{
    unsigned long long t;
    __asm__ volatile("rdtsc" : "=A"(t));
    return t;
}
static int set_mask(uint64_t m)
{
    return (int)syscall(SYS_rt_sigprocmask, 2 /* SIG_SETMASK */, &m, 0, 8);
}

static volatile sig_atomic_t alarm_got;
static void alarm_handler(int sig) { alarm_got = sig; }

static int test_pure_loop(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = alarm_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, 0);
    alarm_got = 0;
    struct itimerval it;
    memset(&it, 0, sizeof(it));
    it.it_value.tv_usec = 30000;
    setitimer(ITIMER_REAL, &it, 0);
    unsigned long long start = rdtsc();
    unsigned long long spin;
    while (!alarm_got && (spin = rdtsc() - start) < 2000000000ULL) {
        for (volatile int i = 0; i < 1000; i++) { }
    }
    memset(&it, 0, sizeof(it));
    setitimer(ITIMER_REAL, &it, 0);
    check("pure-loop IRQ signal", alarm_got == SIGALRM);
    return alarm_got == SIGALRM;
}

static long raw_sigqueue(pid_t pid, int sig, uint32_t value)
{
    struct siginfo_raw si;
    memset(&si, 0, sizeof(si));
    si.signo = sig;
    si.code = -1;          /* SI_QUEUE */
    si.fx[0] = (uint32_t)getpid();
    si.fx[1] = (uint32_t)getuid();
    si.fx[2] = value;
    return syscall(SYS_rt_sigqueueinfo, (int)pid, sig, &si);
}

static int sfd_read_rec(int fd, uint8_t rec[128])
{
    memset(rec, 0, 128);
    int n = (int)read(fd, rec, 128);
    return n == 128 ? 0 : -1;
}
static uint32_t rec_u32(const uint8_t *r, int off)
{
    uint32_t v; memcpy(&v, r + off, 4); return v;
}
static int32_t rec_i32(const uint8_t *r, int off)
{
    int32_t v; memcpy(&v, r + off, 4); return v;
}
static uint64_t rec_u64(const uint8_t *r, int off)
{
    uint64_t v; memcpy(&v, r + off, 8); return v;
}

static int raw_timer_create(int clockid, struct sev_raw *ev, int *id)
{
    return (int)syscall(SYS_timer_create, clockid, ev, id);
}
static int raw_timer_arm32(int id, int flags, int32_t isec, int32_t insec,
                           int32_t vsec, int32_t vnsec)
{
    struct its32 it;
    it.interval.sec = isec; it.interval.nsec = insec;
    it.value.sec = vsec; it.value.nsec = vnsec;
    return (int)syscall(SYS_timer_settime, id, flags, &it, 0);
}

static int test_signalfd(void)
{
    int ok = 1;
    uint64_t blocked = bit(SIGRTMIN) | bit(SIGUSR1) | bit(SIGUSR2) |
                       bit(SIGCHLD) | bit(SIGALRM);
    set_mask(blocked);

    sigset_t ss;
    sigemptyset(&ss);
    sigaddset(&ss, SIGRTMIN);
    sigaddset(&ss, SIGUSR1);
    sigaddset(&ss, SIGUSR2);
    sigaddset(&ss, SIGCHLD);
    sigaddset(&ss, SIGALRM);
    int sfd = signalfd(-1, &ss, SFD_NONBLOCK | SFD_CLOEXEC);
    check("signalfd create", sfd >= 0);
    if (sfd < 0) return 0;

    int qok = 0;
    for (int i = 0; i < 32; i++)
        if (raw_sigqueue(getpid(), SIGRTMIN, 0x1000u + (uint32_t)i) == 0) qok++;
    errno = 0;
    long q33 = raw_sigqueue(getpid(), SIGRTMIN, 0x9999);
    int q33e = errno;
    check("SIGQUEUE_MAX allows 32", qok == 32);
    check("SIGQUEUE_MAX 33rd EAGAIN", q33 < 0 && q33e == EAGAIN);

    int all = 1, order = 1;
    for (int i = 0; i < 32; i++) {
        uint8_t r[128];
        if (sfd_read_rec(sfd, r) < 0) { all = 0; break; }
        if (rec_u32(r, 0) != (uint32_t)SIGRTMIN ||
            rec_i32(r, 8) != -1 ||
            rec_i32(r, 12) != getpid() ||
            rec_u32(r, 16) != (uint32_t)getuid() ||
            rec_u32(r, 44) != 0x1000u + (uint32_t)i ||
            rec_u64(r, 48) != 0x1000u + (uint32_t)i)
            all = 0;
        if (i && rec_u32(r, 44) != 0x1000u + (uint32_t)i) order = 0;
    }
    check("signalfd SI_QUEUE records", all);
    check("signalfd queue order", order);
    uint8_t r[128];
    errno = 0;
    int empty = (read(sfd, r, 128) < 0 && errno == EAGAIN);
    check("signalfd empty EAGAIN", empty);

    /* Filter update: SIGUSR1 is pending but not in the old mask. */
    sigset_t onlyrt;
    sigemptyset(&onlyrt); sigaddset(&onlyrt, SIGRTMIN);
    int sfd2 = signalfd(-1, &onlyrt, SFD_NONBLOCK | SFD_CLOEXEC);
    raw_sigqueue(getpid(), SIGUSR1, 0x55aa);
    errno = 0;
    int filtered = (read(sfd2, r, 128) < 0 && errno == EAGAIN);
    sigset_t withusr1;
    sigemptyset(&withusr1); sigaddset(&withusr1, SIGUSR1);
    int upd = signalfd(sfd2, &withusr1, 0);
    int got = sfd_read_rec(sfd2, r) == 0;
    int fields = got && rec_i32(r, 8) == -1 &&
                 rec_u32(r, 44) == 0x55aa && rec_u64(r, 48) == 0x55aa;
    check("signalfd mask filter", filtered);
    check("signalfd mask update", upd >= 0 && got && fields);
    if (sfd2 >= 0) close(sfd2);

    /* SI_TKILL. */
    syscall(SYS_tkill_RAW, (int)syscall(SYS_gettid), SIGUSR2);
    uint8_t r2[128];
    got = sfd_read_rec(sfd, r2) == 0;
    check("signalfd SI_TKILL",
          got && rec_i32(r2, 8) == -6 && rec_i32(r2, 12) == (int)syscall(SYS_gettid));

    /* SIGCHLD. */
    pid_t ch = fork();
    if (ch == 0) _exit(7);
    int wst = 0;
    waitpid(ch, &wst, 0);
    got = sfd_read_rec(sfd, r2) == 0;
    check("signalfd SI_CHLD",
          got && rec_u32(r2, 0) == SIGCHLD && rec_i32(r2, 8) == 1 &&
          rec_i32(r2, 12) == (int)ch && rec_i32(r2, 40) == 7);

    /* SI_TIMER and default sigevent (SIGALRM, value = timer id). */
    struct sev_raw ev;
    memset(&ev, 0, sizeof(ev));
    ev.value = 0x1234; ev.signo = SIGUSR1; ev.notify = 0;
    int tid = 0;
    int tc = raw_timer_create(CLOCK_MONOTONIC, &ev, &tid);
    int arm = tc == 0 ? raw_timer_arm32(tid, 0, 0, 0, 0, 20000000) : -1;
    if (arm == 0) usleep(60000);
    got = sfd_read_rec(sfd, r2) == 0;
    int tok = got && tc == 0 && arm == 0 &&
              rec_u32(r2, 0) == SIGUSR1 && rec_i32(r2, 8) == -2 &&
              rec_u32(r2, 24) == (uint32_t)tid &&
              rec_u32(r2, 44) == 0x1234 && rec_u64(r2, 48) == 0x1234;
    check("signalfd SI_TIMER", tok);
    if (tc == 0) syscall(SYS_timer_delete, tid);

    memset(&ev, 0, sizeof(ev));
    ev.signo = SIGUSR1; ev.notify = SIGEV_THREAD_ID_RAW;
    ev.tid = (int32_t)syscall(SYS_gettid);
    int tid2 = 0;
    int tc2 = raw_timer_create(CLOCK_MONOTONIC, &ev, &tid2);
    if (tc2 == 0) raw_timer_arm32(tid2, 0, 0, 0, 0, 15000000);
    if (tc2 == 0) usleep(50000);
    got = sfd_read_rec(sfd, r2) == 0;
    check("SIGEV_THREAD_ID timer", got && rec_i32(r2, 8) == -2 &&
          rec_u32(r2, 0) == SIGUSR1);
    if (tc2 == 0) syscall(SYS_timer_delete, tid2);

    memset(&ev, 0, sizeof(ev));
    ev.signo = SIGUSR1; ev.notify = 2 /* SIGEV_THREAD */;
    int badid = 0;
    errno = 0;
    int tc3 = raw_timer_create(CLOCK_MONOTONIC, &ev, &badid);
    int tc3e = errno;
    check("SIGEV_THREAD EINVAL", tc3 < 0 && tc3e == EINVAL);

    int defid = 0;
    int tdef = raw_timer_create(CLOCK_MONOTONIC, NULL, &defid);
    if (tdef == 0) raw_timer_arm32(defid, 0, 0, 0, 0, 15000000);
    if (tdef == 0) usleep(50000);
    got = sfd_read_rec(sfd, r2) == 0;
    check("timer default event",
          got && rec_u32(r2, 0) == SIGALRM && rec_i32(r2, 8) == -2 &&
          rec_u32(r2, 44) == (uint32_t)defid &&
          rec_u64(r2, 48) == (uint64_t)defid);
    if (tdef == 0) syscall(SYS_timer_delete, defid);

    /* Overrun accounting for a blocked standard timer signal. */
    memset(&ev, 0, sizeof(ev));
    ev.value = 0x2222; ev.signo = SIGUSR1; ev.notify = 0;
    int ovid = 0;
    int tov = raw_timer_create(CLOCK_MONOTONIC, &ev, &ovid);
    if (tov == 0) raw_timer_arm32(ovid, 0, 0, 10000000, 0, 10000000);
    if (tov == 0) usleep(75000);
    int ov = tov == 0 ? (int)syscall(SYS_timer_getoverrun, ovid) : -1;
    check("timer overrun", ov > 0);
    if (tov == 0) syscall(SYS_timer_delete, ovid);

    /* Drain any remaining blocked signal so later tests start clean. */
    while (read(sfd, r, 128) == 128) { }
    close(sfd);
    return ok && failures == 0;
}

static int test_time64(void)
{
    struct ts64 now, mono_now, old;
    long r = syscall(SYS_clock_gettime64, CLOCK_REALTIME, &now);
    long rmono = syscall(SYS_clock_gettime64, CLOCK_MONOTONIC, &mono_now);
    check("clock_gettime64", r == 0 && rmono == 0 && now.sec > 0 && now.nsec >= 0);
    if (r < 0) return 0;
    old = now;

    /* setting beyond the 32-bit time_t boundary then restoring */
    struct ts64 target = { 4102444800LL, 123456789LL };  /* 2100-01-01 */
    errno = 0;
    long rs = syscall(SYS_clock_settime64, CLOCK_REALTIME, &target);
    struct ts64 got;
    long rg = syscall(SYS_clock_gettime64, CLOCK_REALTIME, &got);
    struct ts64 back = old;
    long rb = syscall(SYS_clock_settime64, CLOCK_REALTIME, &back);
    int t64ok = rs == 0 && rg == 0 && rb == 0 &&
                got.sec >= target.sec && got.sec <= target.sec + 2;
    check("clock_settime64 >2038", t64ok);

    /* relative and absolute clock_nanosleep_time64 */
    struct ts64 slp = { 0, 30000000 }, m1, m2;
    syscall(SYS_clock_gettime64, CLOCK_MONOTONIC, &m1);
    errno = 0;
    long ns = syscall(SYS_clock_nanosleep_time64, CLOCK_MONOTONIC, 0, &slp, 0);
    syscall(SYS_clock_gettime64, CLOCK_MONOTONIC, &m2);
    int64_t el = (m2.sec - m1.sec) * 1000000000LL + (m2.nsec - m1.nsec);
    check("clock_nanosleep_time64", ns == 0 && el >= 15000000LL);
    struct ts64 past = { 0, 0 };
    long nsabs = syscall(SYS_clock_nanosleep_time64, CLOCK_MONOTONIC,
                         TIMER_ABSTIME_RAW, &past, 0);
    check("clock_nanosleep64 past", nsabs == 0);
    errno = 0;
    long nsbad = syscall(SYS_clock_nanosleep_time64, 99, 0, &slp, 0);
    check("clock_nanosleep64 EINVAL", nsbad < 0 && errno == EINVAL);

    /* ppoll_time64 and pselect6_time64. */
    struct ts64 pt = { 0, 25000000 };
    syscall(SYS_clock_gettime64, CLOCK_MONOTONIC, &m1);
    long pr = syscall(SYS_ppoll_time64, 0, 0, &pt, 0, 0);
    syscall(SYS_clock_gettime64, CLOCK_MONOTONIC, &m2);
    el = (m2.sec - m1.sec) * 1000000000LL + (m2.nsec - m1.nsec);
    check("ppoll_time64", pr == 0 && el >= 12000000LL);
    syscall(SYS_clock_gettime64, CLOCK_MONOTONIC, &m1);
    pr = syscall(SYS_pselect6_time64, 0, 0, 0, 0, &pt, 0);
    syscall(SYS_clock_gettime64, CLOCK_MONOTONIC, &m2);
    el = (m2.sec - m1.sec) * 1000000000LL + (m2.nsec - m1.nsec);
    check("pselect6_time64", pr == 0 && el >= 12000000LL);

    /* futex_time64 timeout. */
    static uint32_t fut = 0;
    struct ts64 ft = { 0, 25000000 };
    char *futp = (char *)&fut;
    syscall(SYS_clock_gettime64, CLOCK_MONOTONIC, &m1);
    errno = 0;
    long fr = syscall(SYS_futex_time64, futp, FUTEX_WAIT_RAW, 0, &ft, 0, 0);
    int fe = errno;
    syscall(SYS_clock_gettime64, CLOCK_MONOTONIC, &m2);
    el = (m2.sec - m1.sec) * 1000000000LL + (m2.nsec - m1.nsec);
    check("futex_time64 timeout", fr < 0 && fe == ETIMEDOUT_RAW && el >= 12000000LL);

    struct ts64 rr = { 0, 0 };
    long rrr = syscall(SYS_sched_rr_get_interval_time64, 0, &rr);
    check("sched_rr_interval64", rrr == 0 && rr.sec == 0 && rr.nsec == 10000000);

    /* timer_settime64 / timer_gettime64 */
    uint64_t blocked = bit(SIGUSR1) | bit(SIGRTMIN) | bit(SIGUSR2) |
                       bit(SIGCHLD) | bit(SIGALRM);
    set_mask(blocked);
    sigset_t sm;
    sigemptyset(&sm); sigaddset(&sm, SIGUSR1);
    int sfd = signalfd(-1, &sm, SFD_NONBLOCK | SFD_CLOEXEC);
    struct sev_raw ev;
    memset(&ev, 0, sizeof(ev));
    ev.value = 0x8888; ev.signo = SIGUSR1; ev.notify = 0;
    int tid = 0;
    int tc = raw_timer_create(CLOCK_MONOTONIC, &ev, &tid);
    struct its64 it;
    memset(&it, 0, sizeof(it));
    it.value.nsec = 30000000;
    long tsr = tc == 0 ? syscall(SYS_timer_settime64, tid, 0, &it, 0) : -1;
    struct its64 gt;
    memset(&gt, 0, sizeof(gt));
    long tgr = tc == 0 ? syscall(SYS_timer_gettime64, tid, &gt) : -1;
    if (tsr == 0) usleep(60000);
    uint8_t rec[128];
    int rd = sfd >= 0 ? sfd_read_rec(sfd, rec) : -1;
    check("timer_settime64/gettime64",
          tc == 0 && tsr == 0 && tgr == 0 && gt.value.sec >= 0 &&
          gt.value.nsec > 0 && gt.value.nsec <= 30000000 &&
          rd == 0 && rec_i32(rec, 8) == -2 &&
          rec_u32(rec, 44) == 0x8888 && rec_u64(rec, 48) == 0x8888);
    if (tc == 0) syscall(SYS_timer_delete, tid);
    if (sfd >= 0) { while (read(sfd, rec, 128) == 128) {} close(sfd); }

    /* timerfd_settime64 / timerfd_gettime64 */
    int tfd = timerfd_create(CLOCK_MONOTONIC, 0);
    struct its64 tf;
    memset(&tf, 0, sizeof(tf));
    tf.value.nsec = 30000000;
    syscall(SYS_clock_gettime64, CLOCK_MONOTONIC, &m1);
    long tfs = tfd >= 0 ? syscall(SYS_timerfd_settime64, tfd, 0, &tf, 0) : -1;
    struct its64 tfg;
    memset(&tfg, 0, sizeof(tfg));
    long tfg_r = tfd >= 0 ? syscall(SYS_timerfd_gettime64, tfd, &tfg) : -1;
    uint64_t exp = 0;
    ssize_t tr = tfd >= 0 ? read(tfd, &exp, 8) : -1;
    syscall(SYS_clock_gettime64, CLOCK_MONOTONIC, &m2);
    el = (m2.sec - m1.sec) * 1000000000LL + (m2.nsec - m1.nsec);
    check("timerfd_settime64/gettime64",
          tfd >= 0 && tfs == 0 && tfg_r == 0 && tfg.value.nsec > 0 &&
          tr == 8 && exp >= 1 && el >= 15000000LL);
    if (tfd >= 0) close(tfd);

    return t64ok && failures == 0;
}

static int test_adjtimex(void)
{
    struct timex tx;
    memset(&tx, 0, sizeof(tx));
    tx.modes = 0;
    int r = adjtimex(&tx);
    check("adjtimex query", r >= 0 && tx.precision == 1 &&
          tx.tolerance == 500 && tx.tick == 10000 &&
          tx.time.tv_sec > 1500000000);
    int64_t nowsec = 0;
    struct ts64 n64;
    syscall(SYS_clock_gettime64, CLOCK_REALTIME, &n64);
    nowsec = n64.sec;
    check("adjtimex time", tx.time.tv_sec <= nowsec + 2 &&
          tx.time.tv_sec >= nowsec - 2);

    /* Clear UNSYNC and enable PLL with a 100 ppm frequency offset. */
    memset(&tx, 0, sizeof(tx));
    tx.modes = ADJ_STATUS | ADJ_FREQUENCY;
    tx.status = STA_PLL;
    tx.freq = 100 * 65536;       /* 100 scaled ppm */
    errno = 0;
    r = adjtimex(&tx);
    check("adjtimex set PLL/freq", r == 0);
    memset(&tx, 0, sizeof(tx));
    tx.modes = 0;
    r = adjtimex(&tx);
    check("adjtimex readback freq",
          r == 0 && tx.freq == 100 * 65536 &&
          (tx.status & STA_PLL) && !(tx.status & STA_UNSYNC));

    struct ts64 rt1, rt2, mo1, mo2;
    syscall(SYS_clock_gettime64, CLOCK_REALTIME, &rt1);
    syscall(SYS_clock_gettime64, CLOCK_MONOTONIC, &mo1);
    usleep(200000);
    syscall(SYS_clock_gettime64, CLOCK_REALTIME, &rt2);
    syscall(SYS_clock_gettime64, CLOCK_MONOTONIC, &mo2);
    int64_t dr = (rt2.sec - rt1.sec) * 1000000000LL + (rt2.nsec - rt1.nsec);
    int64_t dm = (mo2.sec - mo1.sec) * 1000000000LL + (mo2.nsec - mo1.nsec);
    int64_t skew = dr - dm;
    /* The test allows scheduler/syscall sampling jitter, but requires the
     * 100 ppm offset to move realtime measurably relative to monotonic time. */
    check("adjtimex frequency slew", skew > 5000 && skew < 1000000);

    /* Reset frequency and unsync state. */
    memset(&tx, 0, sizeof(tx));
    tx.modes = ADJ_FREQUENCY | ADJ_STATUS;
    tx.freq = 0;
    tx.status = 0;
    (void)adjtimex(&tx);

    /* A single-shot offset steps the wall clock. */
    struct ts64 b1, b2, b3;
    syscall(SYS_clock_gettime64, CLOCK_REALTIME, &b1);
    memset(&tx, 0, sizeof(tx));
    tx.modes = ADJ_OFFSET_SINGLESHOT;
    tx.offset = 500000;          /* 500 ms in microseconds */
    r = adjtimex(&tx);
    syscall(SYS_clock_gettime64, CLOCK_REALTIME, &b2);
    int64_t step = (b2.sec - b1.sec) * 1000000000LL + (b2.nsec - b1.nsec);
    check("adjtimex single-shot", r >= 0 && step > 400000000LL);
    memset(&tx, 0, sizeof(tx));
    tx.modes = ADJ_OFFSET_SINGLESHOT;
    tx.offset = -500000;
    (void)adjtimex(&tx);
    syscall(SYS_clock_gettime64, CLOCK_REALTIME, &b3);
    check("adjtimex single-shot restore",
          (b3.sec - b1.sec) * 1000000000LL + (b3.nsec - b1.nsec) < 200000000LL &&
          (b3.sec - b1.sec) * 1000000000LL + (b3.nsec - b1.nsec) > -200000000LL);

    /* clock_adjtime (libc uses clock_adjtime64 on this musl build). */
    memset(&tx, 0, sizeof(tx));
    tx.modes = 0;
    errno = 0;
    r = clock_adjtime(CLOCK_REALTIME, &tx);
    check("clock_adjtime query", r >= 0 && tx.tick == 10000 &&
          tx.precision == 1);

    return r >= 0 && failures == 0;
}

static int test_time64_fs(void)
{
    unlink("/tmp/sigtime_tmp");
    int fd = open("/tmp/sigtime_tmp", O_CREAT | O_RDWR, 0600);
    if (fd < 0) {
        check("utimensat_time64 (open)", 0);
        return 0;
    }
    close(fd);
    struct ts64 times[2];
    times[0].sec = 4102444800LL; times[0].nsec = 123456789LL;
    times[1].sec = 4102444800LL; times[1].nsec = 123456789LL;
    long r = syscall(SYS_utimensat_time64, AT_FDCWD, "/tmp/sigtime_tmp", times, 0);
    struct statx stx;
    memset(&stx, 0, sizeof(stx));
    int sr = statx(AT_FDCWD, "/tmp/sigtime_tmp", 0, STATX_MTIME, &stx);
    int ok = r == 0 && sr == 0 && stx.stx_mtime.tv_sec == 4102444800LL &&
             stx.stx_mtime.tv_nsec == 123456789;
    check("utimensat_time64/statx", ok);
    unlink("/tmp/sigtime_tmp");
    return ok;
}

int main(void)
{
    setbuf(stdout, NULL);
    printf("SIGTIME start\n");
    test_pure_loop();
    test_signalfd();
    test_time64();
    test_adjtimex();
    test_time64_fs();
    printf("SIGTIME total=%d failures=%d\n", total, failures);
    printf(failures ? "SIGTIME FAIL\n" : "SIGTIME OK\n");
    return 0;
}
