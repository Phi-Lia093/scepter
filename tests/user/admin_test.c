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
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/socket.h>

static int total, fails;
static void check(const char *name, int ok)
{
    total++;
    if (!ok) fails++;
    printf("AT %-36s %s\n", name, ok ? "ok" : "FAIL");
}

/* ---- raw Linux constants/structs not in musl headers ---- */
struct caphdr { uint32_t version; int32_t pid; };
struct capdata {
    uint32_t eff0, prm0, inh0, eff1, prm1, inh1;
};
static int capget_x(struct capdata *d)
{
    struct caphdr h = {0x20080522u, 0};
    return (int)syscall(184, &h, d);
}
static int capset_x(struct capdata *d)
{
    struct caphdr h = {0x20080522u, 0};
    return (int)syscall(185, &h, d);
}
static int capset_drop(int bit)
{
    struct capdata d; memset(&d, 0, sizeof(d));
    if (capget_x(&d) < 0) return -1;
    d.eff0 &= ~(1u << bit); d.prm0 &= ~(1u << bit);
    return capset_x(&d);
}
static int capset_all(void)
{
    struct capdata d;
    memset(&d, 0, sizeof(d));
    d.eff0 = d.eff1 = d.prm0 = d.prm1 = 0xffffffffu;
    d.inh0 = d.inh1 = 0xffffffffu;
    return capset_x(&d);
}

struct seccomp_insn { uint16_t code; uint8_t jt, jf; uint32_t k; };
struct seccomp_fprog_x { uint16_t len; uint16_t pad; struct seccomp_insn *filter; };
struct seccomp_data_x { int32_t nr; uint32_t arch; uint64_t ip; uint64_t args[6]; };

struct bpf_insn_x { uint8_t code; uint8_t dst:4; uint8_t src:4; int16_t off; int32_t imm; };

static int perf_open(uint32_t type, uint64_t config, uint64_t sample_period,
                     uint64_t sample_type, uint64_t read_format,
                     uint64_t flags_bits, int group_fd)
{
    uint8_t attr[128];
    memset(attr, 0, sizeof(attr));
    uint32_t sz = 64;
    memcpy(attr + 0, &type, 4);
    memcpy(attr + 4, &sz, 4);
    memcpy(attr + 8, &config, 8);
    memcpy(attr + 16, &sample_period, 8);
    memcpy(attr + 24, &sample_type, 8);
    memcpy(attr + 32, &read_format, 8);
    memcpy(attr + 40, &flags_bits, 8);
    return (int)syscall(336, attr, 0, -1, group_fd, 0);
}

struct keyctl_attr { uint8_t b[64]; };
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

static int test_syslog(void)
{
    char buf[8192];
    long sz = syscall(103, 10, 0, 0);
    long un = syscall(103, 9, 0, 0);
    long ra = syscall(103, 3, buf, sizeof(buf));
    int ok = (sz == 8192 && un >= 0 && ra >= 0);
    check("syslog size/read_all", ok);
    int inv = (int)syscall(103, 99, 0, 0);
    check("syslog invalid type EINVAL", inv == -1 && errno == EINVAL);
    int c8 = (int)syscall(103, 8, 0, 1);
    syscall(9999, 0, 0, 0, 0, 0);  /* unknown syscall -> printk */
    int c7 = (int)syscall(103, 7, 0, 0);
    check("syslog console level", c8 == 0 && c7 == 0);
    int clr = (int)syscall(103, 5, 0, 0);
    long un2 = syscall(103, 9, 0, 0);
    check("syslog clear", clr == 0 && un2 <= 0);
    return 0;
}

static int test_ioperm_vhangup(void)
{
    int pr = fork();
    if (pr == 0) {
        setgid(1000); setuid(1000);
        errno = 0; long a = syscall(101, 0x80, 1, 1); int e1 = errno;
        errno = 0; long b = syscall(110, 1); int e2 = errno;
        long c = syscall(110, 0);
        errno = 0; long d = syscall(111); int e3 = errno;
        long bad = syscall(110, 4);
        _exit(a == -1 && e1 == EPERM && b == -1 && e2 == EPERM &&
              c == 0 && d == -1 && e3 == EPERM && bad == -1 ? 0 : 3);
    }
    int st = 0; waitpid(pr, &st, 0);
    check("ioperm/iopl/vhangup unprivileged", WIFEXITED(st) && WEXITSTATUS(st) == 0);
    long a = syscall(101, 0x80, 1, 1);
    long b = syscall(101, 0x80, 1, 0);
    long bad = syscall(101, 0xffff, 2, 1);
    long p = syscall(110, 3);
    long p0 = syscall(110, 0);
    check("ioperm/iopl privileged", a == 0 && b == 0 && bad == -1 &&
          p == 0 && p0 == 0);
    return 0;
}

static int test_getcpu_ldt(void)
{
    uint32_t cpu = 99, node = 99;
    long r = syscall(318, &cpu, &node, 0);
    check("getcpu", r == 0 && cpu == 0 && node == 0);
    errno = 0;
    long m = syscall(123, 0, NULL, 0);
    int me = errno;
    errno = 0;
    long v1 = syscall(113, NULL);
    int e1 = errno;
    errno = 0;
    long v2 = syscall(166, 0, NULL);
    int e2 = errno;
    check("modify_ldt/vm86 ENOSYS", m == -1 && me == ENOSYS &&
          v1 == -1 && e1 == ENOSYS && v2 == -1 && e2 == ENOSYS);
    return 0;
}

static int test_misc(void)
{
    char nm[32];
    long a = syscall(135, 1, "ext2");
    long b = syscall(135, 2, 0, nm);
    long c = syscall(135, 1, "no-such-fs");
    check("sysfs legacy type", a == 0 && b == 0 && strcmp(nm, "ext2") == 0 && c < 0);
    long bd = syscall(134, 1, 0);
    check("bdflush", bd == 0);
    long q = syscall(167, NULL, 0, NULL, 0, NULL);
    check("query_module names", q == 0);
    /* non-root kexec/pivot_root denied */
    int pr = fork();
    if (pr == 0) {
        setgid(1000); setuid(1000);
        errno = 0; long k = syscall(283, 0, 0, 0, 0); int ek = errno;
        errno = 0; long pv = syscall(217, "/tmp", "/tmp"); int ep = errno;
        _exit(k == -1 && ek == EPERM && pv == -1 && ep == EPERM ? 0 : 4);
    }
    int st = 0; waitpid(pr, &st, 0);
    check("kexec/pivot_root permission", WIFEXITED(st) && WEXITSTATUS(st) == 0);
    long kbad = syscall(283, 0x1000, 0, NULL, 0);
    check("kexec invalid segments", kbad == -1 && errno == EINVAL);
    return 0;
}

static void *perf_ring;
static int test_sysctl_procfs(void)
{
    char b[256]; memset(b, 0, sizeof(b));
    int fd = open("/proc/sys/kernel/hostname", O_RDONLY);
    int n = fd >= 0 ? (int)read(fd, b, sizeof(b) - 1) : -1;
    if (fd >= 0) close(fd);
    int ok1 = (n > 0 && strstr(b, "scepter"));
    fd = open("/proc/sys/kernel/hostname", O_WRONLY);
    int w = fd >= 0 ? (int)write(fd, "admhost\n", 8) : -1;
    if (fd >= 0) close(fd);
    memset(b, 0, sizeof(b));
    fd = open("/proc/sys/kernel/hostname", O_RDONLY);
    n = fd >= 0 ? (int)read(fd, b, sizeof(b) - 1) : -1;
    if (fd >= 0) close(fd);
    int ok2 = (w == 8 && strstr(b, "admhost"));
    fd = open("/proc/sys/kernel/hostname", O_WRONLY);
    if (fd >= 0) { write(fd, "scepter\n", 8); close(fd); }

    fd = open("/proc/sys/kernel/printk", O_RDONLY);
    memset(b, 0, sizeof(b));
    n = fd >= 0 ? (int)read(fd, b, sizeof(b) - 1) : -1;
    if (fd >= 0) close(fd);
    int ok3 = (n > 0 && b[0] >= '0' && b[0] <= '8');
    fd = open("/proc/sys/net/ipv4/ip_forward", O_RDWR);
    memset(b, 0, sizeof(b));
    int rr = fd >= 0 ? (int)read(fd, b, sizeof(b) - 1) : -1;
    int wr = fd >= 0 ? (int)write(fd, "1\n", 2) : -1;
    if (fd >= 0) close(fd);
    int ok4 = (rr > 0 && b[0] == '0' && wr == 2);
    fd = open("/proc/sys/net/ipv4/ip_forward", O_WRONLY);
    if (fd >= 0) { write(fd, "0\n", 2); close(fd); }
    errno = 0;
    fd = open("/proc/sys/kernel/no-such-knob", O_RDONLY);
    int ok5 = (fd < 0 && errno == ENOENT);
    check("procfs /proc/sys read/write", ok1 && ok2 && ok3 && ok4 && ok5);

    /* legacy _sysctl(2) get hostname */
    int name[2] = { 1, 10 };
    char sb[64]; size_t sl = sizeof(sb);
    struct { int *name; int nlen; void *oldval; size_t *oldlenp;
             void *newval; size_t newlen; unsigned long unused[4]; } a;
    memset(&a, 0, sizeof(a));
    a.name = name; a.nlen = 2; a.oldval = sb; a.oldlenp = &sl;
    memset(sb, 0, sizeof(sb));
    long sr = syscall(149, &a);
    check("_sysctl get hostname", sr == 0 && sl > 0 && strstr(sb, "scepter"));
    return 0;
}

static int test_sysfs_fs(void)
{
    mkdir("/sys", 0755);
    long m = syscall(21, "sysfs", "/sys", "sysfs", 0, NULL);
    char b[256]; memset(b, 0, sizeof(b));
    int fd = open("/sys/class/net/lo/address", O_RDONLY);
    int n = fd >= 0 ? (int)read(fd, b, sizeof(b) - 1) : -1;
    if (fd >= 0) close(fd);
    int ok1 = (m == 0 && n > 0 && strstr(b, "00:00:00:00:00:00"));
    memset(b, 0, sizeof(b));
    fd = open("/sys/devices/system/cpu/online", O_RDONLY);
    n = fd >= 0 ? (int)read(fd, b, sizeof(b) - 1) : -1;
    if (fd >= 0) close(fd);
    int ok2 = (n > 0 && strstr(b, "0"));
    fd = open("/sys/kernel/uevent_helper", O_WRONLY);
    int w = fd >= 0 ? (int)write(fd, "/sbin/hotplug", 13) : -1;
    if (fd >= 0) close(fd);
    int ok3 = (w == 13);
    int mkd = mkdir("/sys/newdir", 0755);
    int ok4 = (mkd < 0);
    check("sysfs tree + read-only", ok1 && ok2 && ok3 && ok4);

    long d = syscall(21, "debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
    memset(b, 0, sizeof(b));
    fd = open("/sys/kernel/debug/tracing/current_tracer", O_RDONLY);
    n = fd >= 0 ? (int)read(fd, b, sizeof(b) - 1) : -1;
    if (fd >= 0) close(fd);
    int okd = (d == 0 && n > 0 && strstr(b, "nop"));
    long t = syscall(21, "tracefs", "/sys/kernel/tracing", "tracefs", 0, NULL);
    memset(b, 0, sizeof(b));
    fd = open("/sys/kernel/tracing/available_tracers", O_RDONLY);
    n = fd >= 0 ? (int)read(fd, b, sizeof(b) - 1) : -1;
    if (fd >= 0) close(fd);
    int okt = (t == 0 && n > 0 && strstr(b, "nop"));
    long sec = syscall(21, "securityfs", "/sys/kernel/security", "securityfs", 0, NULL);
    memset(b, 0, sizeof(b));
    fd = open("/sys/kernel/security/lsm", O_RDONLY);
    n = fd >= 0 ? (int)read(fd, b, sizeof(b) - 1) : -1;
    if (fd >= 0) close(fd);
    int oks = (sec == 0 && n > 0 && strstr(b, "capability"));
    check("debugfs/tracefs/securityfs mounts", okd && okt && oks);
    return 0;
}

static int test_perf(void)
{
    int fd = perf_open(1, 0, 0, 0, 0, 0, -1);
    uint64_t v = 0;
    ssize_t r = fd >= 0 ? read(fd, &v, 8) : -1;
    check("perf SW clock read", fd >= 0 && r == 8 && v > 0);
    if (fd >= 0) close(fd);
    int hw = perf_open(0, 0, 0, 0, 0, 0, -1);
    uint64_t hv = 0;
    ssize_t hr = hw >= 0 ? read(hw, &hv, 8) : -1;
    check("perf HW event read", hw >= 0 && hr == 8 && hv > 0);
    if (hw >= 0) close(hw);

    /* group: leader clock, follower page faults */
    int leader = perf_open(1, 0, 0, 0, 15 /* EN|RUN|ID|GROUP */, 0, -1);
    int follower = leader >= 0 ? perf_open(1, 2, 0, 0, 0, 0, leader) : -1;
    uint64_t gv[16];
    memset(gv, 0, sizeof(gv));
    ssize_t gr = leader >= 0 ? read(leader, gv, sizeof(gv)) : -1;
    check("perf group read_format", leader >= 0 && follower >= 0 &&
          gr == 56 && gv[0] == 2);
    uint64_t id = 0;
    int ioc_id = leader >= 0 ? ioctl(leader, 0x2407, &id) : -1;
    check("perf ioctl ID", ioc_id >= 0 && id > 0);
    int ioc_rst = leader >= 0 ? ioctl(leader, 0x2403, 0) : -1;
    int ioc_en = leader >= 0 ? ioctl(leader, 0x2400, 0) : -1;
    int ioc_dis = leader >= 0 ? ioctl(leader, 0x2401, 0) : -1;
    check("perf ioctl reset/enable/disable", ioc_rst == 0 && ioc_en == 0 &&
          ioc_dis == 0);
    if (follower >= 0) close(follower);
    if (leader >= 0) close(leader);

    /* sampling + mmap ring */
    int sfd = perf_open(1, 0, 1, (1ULL<<1)|(1ULL<<2)|(1ULL<<8),
                        0, 0, -1);
    perf_ring = (sfd >= 0) ? mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE,
                                  MAP_SHARED, sfd, 0) : MAP_FAILED;
    int en = (sfd >= 0) ? ioctl(sfd, 0x2400, 0) : -1;
    for (volatile int i = 0; i < 2000000; i++) { }
    usleep(150000);
    uint64_t head = 0, tail = 0;
    if (perf_ring != MAP_FAILED) {
        head = *(uint64_t *)((char *)perf_ring + 1024);
        tail = *(uint64_t *)((char *)perf_ring + 1032);
    }
    int sample_hdr = 0;
    if (perf_ring != MAP_FAILED && head > 0) {
        uint32_t stype; memcpy(&stype, (char *)perf_ring + 4096, 4);
        sample_hdr = (stype == 9);
    }
    check("perf sampling + mmap ring", sfd >= 0 && perf_ring != MAP_FAILED &&
          en == 0 && head > 0 && sample_hdr);
    if (perf_ring != MAP_FAILED) munmap(perf_ring, 3 * 4096);
    if (sfd >= 0) close(sfd);
    return 0;
}

static int test_seccomp(void)
{
    /* strict mode in child: getpid must terminate with SIGSYS */
    int pr = fork();
    if (pr == 0) {
        syscall(354, 0, 0, NULL);
        syscall(20);
        _exit(0);
    }
    int st = 0; waitpid(pr, &st, 0);
    check("seccomp strict kills", !(WIFEXITED(st) && WEXITSTATUS(st) == 0));

    long avail = syscall(354, 2, 0, NULL); /* invalid ptr -> EINVAL */
    uint32_t act = 0x7fff0000;
    long av2 = syscall(354, 2, 0, &act);
    check("seccomp get_action_avail", avail == -1 && av2 == 0);

    struct seccomp_insn ins[5] = {
        {0x20, 0, 0, 0}, {0x15, 2, 0, 20}, {0x15, 0, 1, 24},
        {0x06, 0, 0, 0x00050001}, {0x06, 0, 0, 0x7fff0000},
    };
    struct seccomp_fprog_x fp = {5, 0, ins};
    long nn = syscall(172 /* prctl */, 38, 1, 0, 0, 0);
    long sc = syscall(354, 1, 0, &fp);
    long p1 = syscall(20); /* getpid */
    errno = 0;
    long u1 = syscall(24); /* getuid */
    int eu = errno;
    long gp = syscall(172, 21, 0, 0, 0, 0);
    check("seccomp ERRNO filter", nn == 0 && sc == 0 && p1 > 0 &&
          u1 == -1 && eu == EPERM && gp == 2);

    return 0;
}

static int test_bpf(void)
{
    uint8_t attr[128];
    memset(attr, 0, sizeof(attr));
    put32(attr + 0, 1); put32(attr + 4, 4); put32(attr + 8, 4); put32(attr + 12, 8);
    int mfd = (int)syscall(357, 0, attr, 64);
    check("bpf map create hash", mfd >= 0);
    uint32_t k = 7, v = 0x12345678, out = 0, nextk = 0;
    memset(attr, 0, sizeof(attr));
    put32(attr + 0, (uint32_t)mfd); put64(attr + 8, (uint64_t)(uintptr_t)&k);
    put64(attr + 16, (uint64_t)(uintptr_t)&v);
    int ur = (int)syscall(357, 2, attr, 64);
    memset(attr, 0, sizeof(attr));
    put32(attr + 0, (uint32_t)mfd); put64(attr + 8, (uint64_t)(uintptr_t)&k);
    put64(attr + 16, (uint64_t)(uintptr_t)&out);
    int lr = (int)syscall(357, 1, attr, 64);
    check("bpf hash update/lookup", mfd >= 0 && ur == 0 && lr == 0 && out == v);
    memset(attr, 0, sizeof(attr));
    put32(attr + 0, (uint32_t)mfd); put64(attr + 8, 0);
    put64(attr + 16, (uint64_t)(uintptr_t)&nextk);
    int nr = (int)syscall(357, 4, attr, 64);
    check("bpf map get_next_key", nr == 0 && nextk == 7);
    memset(attr, 0, sizeof(attr));
    put32(attr + 0, (uint32_t)mfd); put64(attr + 8, (uint64_t)(uintptr_t)&k);
    int dr = (int)syscall(357, 3, attr, 64);
    check("bpf map delete", dr == 0);
    if (mfd >= 0) close(mfd);

    memset(attr, 0, sizeof(attr));
    put32(attr + 0, 2); put32(attr + 4, 4); put32(attr + 8, 8); put32(attr + 12, 4);
    int afd = (int)syscall(357, 0, attr, 64);
    uint32_t ak = 2; uint64_t av = 0x1122334455667788ULL, ao = 0;
    memset(attr, 0, sizeof(attr));
    put32(attr + 0, (uint32_t)afd); put64(attr + 8, (uint64_t)(uintptr_t)&ak);
    put64(attr + 16, (uint64_t)(uintptr_t)&av);
    int aur = (int)syscall(357, 2, attr, 64);
    memset(attr, 0, sizeof(attr));
    put32(attr + 0, (uint32_t)afd); put64(attr + 8, (uint64_t)(uintptr_t)&ak);
    put64(attr + 16, (uint64_t)(uintptr_t)&ao);
    int alr = (int)syscall(357, 1, attr, 64);
    check("bpf array map", afd >= 0 && aur == 0 && alr == 0 && ao == av);
    if (afd >= 0) close(afd);

    /* tiny eBPF program: mov r0, 42; exit */
    struct bpf_insn_x prog[2];
    memset(prog, 0, sizeof(prog));
    prog[0].code = 0xb7; prog[0].dst = 0; prog[0].imm = 42;
    prog[1].code = 0x95;
    char lic[] = "GPL";
    memset(attr, 0, sizeof(attr));
    put32(attr + 0, 1); put32(attr + 4, 2);
    put64(attr + 8, (uint64_t)(uintptr_t)prog);
    put64(attr + 16, (uint64_t)(uintptr_t)lic);
    int pfd = (int)syscall(357, 5, attr, 64);
    uint32_t rv = 0;
    memset(attr, 0, sizeof(attr));
    put32(attr + 0, (uint32_t)pfd);
    int tr = (int)syscall(357, 10, attr, 64);
    memcpy(&rv, attr + 4, 4);
    check("bpf prog load/test_run", pfd >= 0 && tr == 0 && rv == 42);
    /* attach to a socket */
    int us[2]; int sp = socketpair(AF_UNIX, SOCK_DGRAM, 0, us);
    int att = (pfd >= 0 && sp == 0) ? setsockopt(us[0], SOL_SOCKET, 50,
                                                  &pfd, sizeof(pfd)) : -1;
    check("bpf SO_ATTACH_BPF", att == 0);
    if (sp == 0) { close(us[0]); close(us[1]); }
    if (pfd >= 0) close(pfd);
    return 0;
}

static int test_keyctl(void)
{
    long sid = syscall(288, 0, -3, 1); /* GET_KEYRING_ID(session, create) */
    long k = syscall(286, "user", "adm-key", "hello", 5, sid);
    char buf[128]; memset(buf, 0, sizeof(buf));
    long r = syscall(288, 11, k, buf, sizeof(buf));
    check("keyctl add/read", sid > 0 && k > 0 && r == 5 && !memcmp(buf, "hello", 5));
    memset(buf, 0, sizeof(buf));
    long d = syscall(288, 6, k, buf, sizeof(buf));
    check("keyctl describe", d > 0 && !strncmp(buf, "user;0;0;", 9) && strstr(buf, ";adm-key"));
    long up = syscall(288, 2, k, "updated!", 8);
    memset(buf, 0, sizeof(buf));
    long r2 = syscall(288, 11, k, buf, sizeof(buf));
    check("keyctl update", up == 0 && r2 == 8 && !memcmp(buf, "updated!", 8));

    long ring = syscall(286, "keyring", "adm-ring", NULL, 0, sid);
    long lk = syscall(288, 8, k, ring);
    long sk = syscall(288, 10, ring, "user", "adm-key", 0);
    long rq = syscall(287, "user", "adm-key", NULL, ring);
    long rq2 = syscall(287, "user", "adm-key", NULL, sid);
    long uk = syscall(288, 9, k, ring);
    check("keyctl keyring link/search/unlink", ring > 0 && lk == 0 &&
          sk == k && uk == 0);
    check("request_key in keyring", rq == k && rq2 == k);

    long perm = syscall(288, 5, k, 0);
    int pr = fork();
    if (pr == 0) {
        setgid(1000); setuid(1000);
        errno = 0;
        long rr = syscall(288, 11, k, buf, sizeof(buf));
        _exit(rr == -1 && errno == EACCES ? 0 : 5);
    }
    int st = 0; waitpid(pr, &st, 0);
    check("keyctl permission enforcement", perm == 0 &&
          WIFEXITED(st) && WEXITSTATUS(st) == 0);
    syscall(288, 5, k, 0x3f3f0000);
    long rev = syscall(288, 3, k);
    long rr = syscall(288, 11, k, buf, sizeof(buf));
    check("keyctl revoke", rev == 0 && rr == -1 && errno == EKEYREVOKED);
    return 0;
}

static int write_file(const char *p, const char *s)
{
    int fd = open(p, O_WRONLY);
    if (fd < 0) return -1;
    int r = (int)write(fd, s, strlen(s));
    close(fd);
    return r;
}

static int test_caps_userns(void)
{
    const char *fp = "/tmp/adm_cap_file";
    unlink(fp);
    int t = open(fp, O_CREAT | O_RDWR, 0);
    if (t >= 0) close(t);
    chmod(fp, 0);
    capset_all();
    errno = 0;
    int r0 = open(fp, O_RDONLY);
    int ok0 = r0 >= 0;
    if (r0 >= 0) close(r0);
    int drop = capset_drop(1); /* CAP_DAC_OVERRIDE */
    drop |= capset_drop(2);    /* CAP_DAC_READ_SEARCH */
    errno = 0;
    int r1 = open(fp, O_RDONLY);
    int e1 = errno;
    int rest = capset_all();
    int r2 = open(fp, O_RDONLY);
    check("CAP_DAC_OVERRIDE file access", ok0 && drop == 0 && r1 == -1 &&
          (e1 == EACCES) && rest == 0 && r2 >= 0);
    if (r2 >= 0) close(r2);

    chmod(fp, 0644);
    chown(fp, 1000, 1000);
    capset_all();
    int dr = capset_drop(3); /* CAP_FOWNER */
    errno = 0;
    int cr = chmod(fp, 0600);
    int ec = errno;
    int rest2 = capset_all();
    int cr2 = chmod(fp, 0600);
    check("CAP_FOWNER chmod", dr == 0 && cr == -1 && ec == EPERM &&
          rest2 == 0 && cr2 == 0);
    unlink(fp);

    /* user namespace: mapped uid, stat mapping, owned UTS and unowned UTS */
    pid_t ch = fork();
    if (ch == 0) {
        setgid(1000); setuid(1000);
        syscall(310, 0x10000000 | 0x04000000);
        write_file("/proc/self/setgroups", "deny");
        write_file("/proc/self/uid_map", "0 1000 1\n");
        write_file("/proc/self/gid_map", "0 1000 1\n");
        setuid(0);
        int h1 = (int)syscall(74, "admuts", 6);
        const char *f = "/tmp/adm_ns_file";
        unlink(f);
        int fd = open(f, O_CREAT | O_RDWR, 0644);
        struct stat st; memset(&st, 0, sizeof(st));
        int sr = fd >= 0 ? fstat(fd, &st) : -1;
        struct capdata cd; memset(&cd, 0, sizeof(cd));
        int cg = capget_x(&cd);
        int ok = (h1 == 0 && fd >= 0 && sr == 0 && st.st_uid == 0 &&
                  cg == 0 && cd.eff0 == 0xffffffffu);
        if (fd >= 0) close(fd);
        unlink(f);
        _exit(ok ? 0 : 6);
    }
    int st = 0; waitpid(ch, &st, 0);
    int cok = WIFEXITED(st) && WEXITSTATUS(st) == 0;

    ch = fork();
    if (ch == 0) {
        setgid(1000); setuid(1000);
        syscall(310, 0x10000000); /* user ns only: UTS still owned by root ns */
        write_file("/proc/self/setgroups", "deny");
        write_file("/proc/self/uid_map", "0 1000 1\n");
        write_file("/proc/self/gid_map", "0 1000 1\n");
        setuid(0);
        errno = 0;
        int h = (int)syscall(74, "hostile", 7);
        _exit(h == -1 && errno == EPERM ? 0 : 7);
    }
    st = 0; waitpid(ch, &st, 0);
    int cok2 = WIFEXITED(st) && WEXITSTATUS(st) == 0;
    check("userns mapping + UTS capability scoping", cok && cok2);
    return 0;
}

int main(void)
{
    setbuf(stdout, NULL);
    printf("ADMINTEST start\n");
    test_syslog();
    test_ioperm_vhangup();
    test_getcpu_ldt();
    test_misc();
    test_sysctl_procfs();
    test_sysfs_fs();
    test_perf();
    test_bpf();
    test_keyctl();
    test_seccomp();
    test_caps_userns();
    printf("ADMINTEST total=%d failures=%d\n", total, fails);
    printf(fails ? "ADMINTEST FAIL\n" : "ADMINTEST OK\n");
    return 0;
}
