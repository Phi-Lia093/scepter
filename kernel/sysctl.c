/* ============================================================================
 * sysctl table: /proc/sys and the legacy _sysctl(2) syscall.
 * ============================================================================ */
#include "kernel/sysctl.h"
#include "kernel/sched.h"
#include "kernel/userns.h"
#include "kernel/kmsg.h"
#include "uaccess.h"
#include "errno.h"
#include "lib/string.h"
#include "lib/printk.h"

extern int net_ip_forward_get(void);
extern void net_ip_forward_set(int on);

enum {
    K_STR = 0, K_HOSTNAME, K_DOMAINNAME, K_PRINTK, K_IPFORWARD,
    K_INT, K_UUID, K_WRITE_ONLY, K_HOTPLUG, K_COREPATTERN
};

typedef struct {
    const char *path;
    const char *val;
    int mode;
    int writable;
    int kind;
    int *store;
} ctl_t;

static int g_overcommit = 0;
static int g_overcommit_ratio = 50;
static int g_max_map_count = 65530;
static int g_mmap_min_addr = 4096;
static int g_swappiness = 60;
static int g_dirty_ratio = 20;
static int g_dirty_bg_ratio = 10;
static int g_vfs_cache_pressure = 100;
static int g_pid_max = 32768;
static int g_threads_max = 4096;
static int g_panic = 0;
static int g_panic_on_oops = 0;
static int g_sysrq = 1;
static int g_suid_dumpable = 0;
static int g_ip_default_ttl = 64;
static int g_somaxconn = 128;
static char g_hotplug[128] = "";
static char g_core_pattern[128] = "core";

static ctl_t g_ctl[] = {
    { "kernel/hostname", "", 0644, 1, K_HOSTNAME, NULL },
    { "kernel/domainname", "", 0644, 1, K_DOMAINNAME, NULL },
    { "kernel/osrelease", "2.6.32-scepter\n", 0444, 0, K_STR, NULL },
    { "kernel/ostype", "Linux\n", 0444, 0, K_STR, NULL },
    { "kernel/version", "#1 SMP Scepter\n", 0444, 0, K_STR, NULL },
    { "kernel/printk", "", 0644, 1, K_PRINTK, NULL },
    { "kernel/pid_max", "", 0644, 1, K_INT, &g_pid_max },
    { "kernel/threads-max", "", 0644, 1, K_INT, &g_threads_max },
    { "kernel/panic", "", 0644, 1, K_INT, &g_panic },
    { "kernel/panic_on_oops", "", 0644, 1, K_INT, &g_panic_on_oops },
    { "kernel/sysrq", "", 0644, 1, K_INT, &g_sysrq },
    { "kernel/suid_dumpable", "", 0644, 1, K_INT, &g_suid_dumpable },
    { "kernel/core_pattern", "", 0644, 1, K_COREPATTERN, NULL },
    { "kernel/hotplug", "", 0644, 1, K_HOTPLUG, NULL },
    { "kernel/random/boot_id", "5ceb2a4e-6a9f-4b7b-9d5e-2f1c7d0a9e11\n", 0444, 0, K_STR, NULL },
    { "kernel/random/uuid", "3b6f4c2a-9d1e-4f5a-8b7c-1e2d3c4b5a69\n", 0444, 0, K_STR, NULL },
    { "kernel/random/entropy_avail", "256\n", 0444, 0, K_STR, NULL },
    { "kernel/random/poolsize", "4096\n", 0444, 0, K_STR, NULL },
    { "vm/overcommit_memory", "", 0644, 1, K_INT, &g_overcommit },
    { "vm/overcommit_ratio", "", 0644, 1, K_INT, &g_overcommit_ratio },
    { "vm/max_map_count", "", 0644, 1, K_INT, &g_max_map_count },
    { "vm/mmap_min_addr", "", 0644, 1, K_INT, &g_mmap_min_addr },
    { "vm/swappiness", "", 0644, 1, K_INT, &g_swappiness },
    { "vm/dirty_ratio", "", 0644, 1, K_INT, &g_dirty_ratio },
    { "vm/dirty_background_ratio", "", 0644, 1, K_INT, &g_dirty_bg_ratio },
    { "vm/vfs_cache_pressure", "", 0644, 1, K_INT, &g_vfs_cache_pressure },
    { "vm/drop_caches", "", 0200, 1, K_WRITE_ONLY, NULL },
    { "fs/file-max", "65536\n", 0444, 0, K_STR, NULL },
    { "fs/nr_open", "1048576\n", 0444, 0, K_STR, NULL },
    { "fs/pipe-max-size", "65536\n", 0444, 0, K_STR, NULL },
    { "fs/protected_hardlinks", "1\n", 0444, 0, K_STR, NULL },
    { "fs/protected_symlinks", "1\n", 0444, 0, K_STR, NULL },
    { "net/ipv4/ip_forward", "", 0644, 1, K_IPFORWARD, NULL },
    { "net/ipv4/ip_default_ttl", "", 0644, 1, K_INT, &g_ip_default_ttl },
    { "net/ipv4/ip_local_port_range", "32768 60999\n", 0644, 0, K_STR, NULL },
    { "net/core/somaxconn", "", 0644, 1, K_INT, &g_somaxconn },
    { "dev/cdrom/info", "drive name: sr0\n", 0444, 0, K_STR, NULL },
};

#define NCTL ((int)(sizeof(g_ctl) / sizeof(g_ctl[0])))

static ctl_t *ctl_find(const char *path)
{
    if (!path) return NULL;
    while (*path == '/') path++;
    for (int i = 0; i < NCTL; i++)
        if (strcmp(g_ctl[i].path, path) == 0) return &g_ctl[i];
    return NULL;
}

int sysctl_is_dir(const char *path)
{
    if (!path || !*path) return 1;
    while (*path == '/') path++;
    size_t pl = strlen(path);
    for (int i = 0; i < NCTL; i++) {
        if (strncmp(g_ctl[i].path, path, pl) == 0 &&
            g_ctl[i].path[pl] == '/')
            return 1;
    }
    return 0;
}

int sysctl_exists(const char *path)
{
    return ctl_find(path) || sysctl_is_dir(path);
}

int sysctl_mode(const char *path)
{
    ctl_t *c = ctl_find(path);
    if (c) return c->mode;
    return 0555;
}

static int parse_int(const char *buf, int len, int *out)
{
    int i = 0;
    while (i < len && (buf[i] == ' ' || buf[i] == '\t' || buf[i] == '\n'))
        i++;
    int neg = 0;
    if (i < len && buf[i] == '-') { neg = 1; i++; }
    if (i >= len || buf[i] < '0' || buf[i] > '9') return -EINVAL;
    long long v = 0;
    while (i < len && buf[i] >= '0' && buf[i] <= '9') {
        v = v * 10 + (buf[i] - '0');
        if (v > 2147483647LL) return -EINVAL;
        i++;
    }
    while (i < len && (buf[i] == ' ' || buf[i] == '\t' || buf[i] == '\n')) i++;
    if (i != len) return -EINVAL;
    *out = (int)(neg ? -v : v);
    return 0;
}

static int uts_writable(uint32_t owner)
{
    return userns_ns_capable(current, owner, CAP_SYS_ADMIN);
}

int sysctl_read(const char *path, char *buf, int cap)
{
    ctl_t *c = ctl_find(path);
    if (!c) return sysctl_is_dir(path) ? -EISDIR : -ENOENT;
    if (!buf || cap <= 0) return 0;
    char tmp[256];
    int n = 0;
    if (c->kind == K_STR) {
        strncpy(tmp, c->val, sizeof(tmp) - 1);
        tmp[sizeof(tmp) - 1] = 0;
        n = (int)strlen(tmp);
    } else if (c->kind == K_HOSTNAME || c->kind == K_DOMAINNAME) {
        const char *s = "";
        if (current && current->ns && current->ns->uts)
            s = (c->kind == K_HOSTNAME) ? current->ns->uts->nodename
                                         : current->ns->uts->domainname;
        size_t sl = strlen(s);
        if (sl > sizeof(tmp) - 2) sl = sizeof(tmp) - 2;
        memcpy(tmp, s, sl); tmp[sl] = '\n'; n = (int)sl + 1;
    } else if (c->kind == K_PRINTK) {
        n = 0;
        char num[8]; int t = 0, v = kmsg_console_level;
        if (!v) num[t++] = '0';
        else { char r[8]; int k = 0; while (v) { r[k++] = (char)('0' + v % 10); v /= 10; } while (k) num[t++] = r[--k]; }
        for (int i = 0; i < t; i++) tmp[n++] = num[i];
        const char *tail = " 4 1 7\n";
        for (int i = 0; tail[i]; i++) tmp[n++] = tail[i];
    } else if (c->kind == K_IPFORWARD) {
        tmp[0] = net_ip_forward_get() ? '1' : '0';
        tmp[1] = '\n'; n = 2;
    } else if (c->kind == K_INT) {
        int v = c->store ? *c->store : 0;
        char r[16]; int k = 0, t = 0;
        if (!v) r[t++] = '0';
        else { char q[16]; int j = 0; while (v) { q[j++] = (char)('0' + v % 10); v /= 10; } while (j) r[t++] = q[--j]; }
        for (int i = 0; i < t; i++) tmp[k++] = r[i];
        tmp[k++] = '\n'; n = k;
    } else if (c->kind == K_HOTPLUG) {
        n = (int)strlen(g_hotplug);
        if (n > cap - 1) n = cap - 1;
        memcpy(buf, g_hotplug, n);
        return n;
    } else if (c->kind == K_COREPATTERN) {
        n = (int)strlen(g_core_pattern);
        if (n > cap - 1) n = cap - 1;
        memcpy(buf, g_core_pattern, n);
        return n;
    } else if (c->kind == K_WRITE_ONLY) {
        return -EACCES;
    }
    if (n > cap) n = cap;
    memcpy(buf, tmp, (size_t)n);
    return n;
}

int sysctl_write(const char *path, const char *buf, int len)
{
    ctl_t *c = ctl_find(path);
    if (!c) return sysctl_is_dir(path) ? -EISDIR : -ENOENT;
    if (!c->writable) return -EACCES;
    if (len <= 0 || !buf) return -EINVAL;
    if (len > 255) len = 255;
    if (c->kind == K_HOSTNAME || c->kind == K_DOMAINNAME) {
        uint32_t owner = (current && current->ns && current->ns->uts) ?
                         current->ns->uts->user_ns : 0;
        if (!uts_writable(owner)) return -EPERM;
        int n = len;
        while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) n--;
        if (n <= 0 || n > 64) return -EINVAL;
        char tmp[65];
        memcpy(tmp, buf, (size_t)n); tmp[n] = 0;
        for (int i = 0; i < n; i++) if (tmp[i] == '\n') return -EINVAL;
        char *dst = (c->kind == K_HOSTNAME) ? current->ns->uts->nodename
                                            : current->ns->uts->domainname;
        memset(dst, 0, 65);
        memcpy(dst, tmp, (size_t)n);
        return len;
    }
    if (c->kind == K_PRINTK) {
        if (!userns_root_capable(current, CAP_SYS_ADMIN)) return -EPERM;
        int v = 0;
        if (parse_int(buf, len, &v) < 0 || v < 0 || v > 8) {
            /* Accept "level ..." formats; only the first integer matters. */
            int end = 0; while (end < len && buf[end] != ' ' && buf[end] != '\n') end++;
            if (parse_int(buf, end, &v) < 0 || v < 0 || v > 8) return -EINVAL;
        }
        kmsg_console_set(v);
        return len;
    }
    if (c->kind == K_IPFORWARD) {
        if (!task_capable(current, CAP_NET_ADMIN)) return -EPERM;
        int v = 0;
        if (parse_int(buf, len, &v) < 0 || (v != 0 && v != 1)) return -EINVAL;
        net_ip_forward_set(v);
        return len;
    }
    if (c->kind == K_INT) {
        if (!userns_root_capable(current, CAP_SYS_ADMIN) &&
            !(strncmp(path, "net/", 4) == 0 && task_capable(current, CAP_NET_ADMIN)))
            return -EPERM;
        int v = 0;
        if (parse_int(buf, len, &v) < 0) return -EINVAL;
        if (c->store == &g_pid_max && (v < 1 || v > 0x7fffffff)) return -EINVAL;
        if (c->store == &g_overcommit && (v < 0 || v > 2)) return -EINVAL;
        if (c->store == &g_sysrq && (v < 0 || v > 1)) return -EINVAL;
        if (c->store) *c->store = v;
        return len;
    }
    if (c->kind == K_WRITE_ONLY) {
        if (!userns_root_capable(current, CAP_SYS_ADMIN)) return -EPERM;
        return len;
    }
    if (c->kind == K_HOTPLUG) {
        if (!userns_root_capable(current, CAP_SYS_ADMIN)) return -EPERM;
        int n = len;
        while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) n--;
        if (n >= (int)sizeof(g_hotplug)) n = (int)sizeof(g_hotplug) - 1;
        memcpy(g_hotplug, buf, (size_t)n); g_hotplug[n] = 0;
        return len;
    }
    if (c->kind == K_COREPATTERN) {
        if (!userns_root_capable(current, CAP_SYS_ADMIN)) return -EPERM;
        int n = len;
        while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) n--;
        if (n >= (int)sizeof(g_core_pattern)) n = (int)sizeof(g_core_pattern) - 1;
        memcpy(g_core_pattern, buf, (size_t)n); g_core_pattern[n] = 0;
        return len;
    }
    return -EINVAL;
}

int sysctl_readdir(const char *dir, int index, char *name, int *is_dir)
{
    if (!dir) dir = "";
    while (*dir == '/') dir++;
    size_t dl = strlen(dir);
    char names[64][32];
    int dirs[64];
    int n = 0;
    for (int i = 0; i < NCTL && n < 64; i++) {
        const char *p = g_ctl[i].path;
        if (dl && (strncmp(p, dir, dl) != 0 || p[dl] != '/')) continue;
        const char *rest = p + (dl ? dl + 1 : 0);
        const char *sl = strchr(rest, '/');
        size_t cl = sl ? (size_t)(sl - rest) : strlen(rest);
        if (cl == 0 || cl >= 32) continue;
        int dup = 0;
        for (int k = 0; k < n; k++) {
            if (strlen(names[k]) == cl && strncmp(names[k], rest, cl) == 0) {
                if (sl) dirs[k] = 1;
                dup = 1; break;
            }
        }
        if (dup) continue;
        memcpy(names[n], rest, cl); names[n][cl] = 0;
        dirs[n] = sl ? 1 : 0;
        n++;
    }
    if (index < 0 || index >= n) return 0;
    strncpy(name, names[index], 31); name[31] = 0;
    if (is_dir) *is_dir = dirs[index];
    return 1;
}

/* _sysctl(2) compatibility mapping. */
struct sysctl_args_x {
    int *name;
    int nlen;
    void *oldval;
    size_t *oldlenp;
    void *newval;
    size_t newlen;
    unsigned long unused[4];
};

static int sysctl_name_path(const int *name, int nlen, char *out, int cap)
{
    /* Common Linux CTL_* / KERN_* IDs. */
    if (nlen == 2 && name[0] == 1) {
        switch (name[1]) {
        case 1: strcpy(out, "kernel/ostype"); return 0;
        case 2: strcpy(out, "kernel/osrelease"); return 0;
        case 3: strcpy(out, "kernel/version"); return 0;
        case 10: strcpy(out, "kernel/hostname"); return 0;
        case 12: strcpy(out, "kernel/domainname"); return 0;
        case 6: strcpy(out, "kernel/printk"); return 0;
        default: return -ENOENT;
        }
    }
    if (nlen == 2 && name[0] == 2) {
        switch (name[1]) {
        case 5: strcpy(out, "vm/overcommit_memory"); return 0;
        case 6: strcpy(out, "vm/overcommit_ratio"); return 0;
        case 7: strcpy(out, "vm/max_map_count"); return 0;
        default: return -ENOENT;
        }
    }
    if (nlen == 3 && name[0] == 3 && name[1] == 2) {
        if (name[2] == 8) { strcpy(out, "net/ipv4/ip_forward"); return 0; }
        if (name[2] == 9) { strcpy(out, "net/ipv4/ip_default_ttl"); return 0; }
    }
    (void)cap;
    return -ENOENT;
}

int sys_sysctl_legacy(void *args)
{
    if (!args || !valid_user_pointer(args, sizeof(struct sysctl_args_x)))
        return -EFAULT;
    struct sysctl_args_x a;
    if (copy_from_user(&a, args, sizeof(a)) < 0) return -EFAULT;
    if (a.nlen <= 0 || a.nlen > 8 || !a.name) return -EINVAL;
    int name[8];
    if (copy_from_user(name, a.name, (size_t)a.nlen * sizeof(int)) < 0)
        return -EFAULT;
    char path[128];
    int pr = sysctl_name_path(name, a.nlen, path, sizeof(path));
    if (pr < 0) return pr;
    if (a.newval) {
        if (!a.newlen || a.newlen > 256) return -EINVAL;
        char nb[256];
        if (copy_from_user(nb, a.newval, a.newlen) < 0) return -EFAULT;
        int w = sysctl_write(path, nb, (int)a.newlen);
        return w < 0 ? w : 0;
    }
    if (!a.oldlenp || !valid_user_pointer(a.oldlenp, sizeof(size_t)))
        return -EFAULT;
    size_t cap = 0;
    if (copy_from_user(&cap, a.oldlenp, sizeof(cap)) < 0) return -EFAULT;
    char rb[512];
    int n = sysctl_read(path, rb, sizeof(rb));
    if (n < 0) return n;
    size_t actual = (size_t)n;
    size_t cp = cap < actual ? cap : actual;
    if (a.oldval && cp && copy_to_user(a.oldval, rb, cp) < 0) return -EFAULT;
    if (copy_to_user(a.oldlenp, &actual, sizeof(actual)) < 0) return -EFAULT;
    return 0;
}
