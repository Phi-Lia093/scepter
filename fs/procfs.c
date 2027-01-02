/* ============================================================================
 * procfs - process/statistics filesystem
 *
 * A read-only pseudo filesystem mounted at /proc.  Every entry is generated
 * on open() into a freshly allocated buffer, so the content always reflects
 * the system state at the time the file is opened (Linux-style procfs
 * semantics).
 *
 * Files:
 *   /proc/version   - kernel identity
 *   /proc/uptime    - seconds since boot
 *   /proc/meminfo   - memory totals (buddy allocator)
 *   /proc/cpuinfo   - CPU description
 *   /proc/loadavg   - load average (always 0: single CPU, no load tracking)
 *   /proc/stat      - process counts
 *   /proc/tasks     - one line per task (pid ppid state name prio uticks stics)
 * ============================================================================ */

#include "fs/procfs.h"
#include "fs/fs.h"
#include "errno.h"
#include "kernel/sched.h"
#include "kernel/process.h"
#include "kernel/pidns.h"
#include "kernel/syscall.h"
#include "kernel/kallsyms.h"
#include "kernel/kmod.h"
#include "kernel/nsfs.h"
#include "kernel/userns.h"
#include "kernel/sysctl.h"
#include "mm/buddy.h"
#include "mm/hugepage.h"
#include "mm/pagecache.h"
#include "mm/slab.h"
#include "lib/string.h"
#include "lib/printk.h"
#include <stdarg.h>
#include <stdint.h>
#include <stddef.h>

/* ============================================================================
 * Growable string buffer used to build proc file contents
 * ============================================================================ */

#define PROC_BUF_INIT 512

typedef struct {
    char   *data;
    size_t  len;
    size_t  cap;
    int     oom;
} procbuf_t;

static void pb_reserve(procbuf_t *pb, size_t extra)
{
    if (pb->oom) return;
    if (pb->len + extra + 1 <= pb->cap) return;

    size_t ncap = pb->cap ? pb->cap : PROC_BUF_INIT;
    while (ncap < pb->len + extra + 1)
        ncap *= 2;

    char *nd = (char *)kalloc(ncap);
    if (!nd) {
        pb->oom = 1;
        return;
    }
    if (pb->data && pb->len) {
        memcpy(nd, pb->data, pb->len);
        kfree(pb->data);
    }
    pb->data = nd;
    pb->cap  = ncap;
}

static void pb_putc(procbuf_t *pb, char c)
{
    pb_reserve(pb, 1);
    if (pb->oom) return;
    pb->data[pb->len++] = c;
    pb->data[pb->len]   = '\0';
}

static void pb_puts(procbuf_t *pb, const char *s)
{
    while (*s)
        pb_putc(pb, *s++);
}

/* Minimal printf for procfs content: supports %s %u %d %x %c %% and
 * right-aligned widths with optional '0' padding, e.g. %8u %02d. */
static void pb_printf(procbuf_t *pb, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);

    for (const char *p = fmt; *p; p++) {
        if (*p != '%') {
            pb_putc(pb, *p);
            continue;
        }
        p++;

        int zero = 0, width = 0;
        if (*p == '0') { zero = 1; p++; }
        while (*p >= '0' && *p <= '9') {
            width = width * 10 + (*p - '0');
            p++;
        }

        switch (*p) {
            case 's': {
                const char *s = va_arg(ap, const char *);
                if (!s) s = "(null)";
                pb_puts(pb, s);
                break;
            }
            case 'c':
                pb_putc(pb, (char)va_arg(ap, int));
                break;
            case 'u':
            case 'd':
            case 'x': {
                int is_signed = (*p == 'd');
                unsigned long v;
                char tmp[32];
                int  ti = 0;
                if (is_signed) {
                    int sv = va_arg(ap, int);
                    if (sv < 0) {
                        pb_putc(pb, '-');
                        v = (unsigned long)(-(long)sv);
                    } else {
                        v = (unsigned long)sv;
                    }
                } else {
                    v = (unsigned long)va_arg(ap, unsigned int);
                }
                if (v == 0) {
                    tmp[ti++] = '0';
                } else if (*p == 'x') {
                    static const char hex[] = "0123456789abcdef";
                    while (v) { tmp[ti++] = hex[v & 0xF]; v >>= 4; }
                } else {
                    while (v) { tmp[ti++] = (char)('0' + (v % 10)); v /= 10; }
                }
                /* right-align to width with spaces or zeros */
                while (ti < width) {
                    pb_putc(pb, zero ? '0' : ' ');
                    width--;
                }
                while (ti > 0)
                    pb_putc(pb, tmp[--ti]);
                break;
            }
            case '%':
                pb_putc(pb, '%');
                break;
            case '\0':
                pb_putc(pb, '%');
                p--;
                break;
            default:
                pb_putc(pb, '%');
                if (*p) pb_putc(pb, *p);
                break;
        }
    }
    va_end(ap);
}


/* ============================================================================
 * File table
 * ============================================================================ */

enum {
    PROC_VERSION,
    PROC_UPTIME,
    PROC_MEMINFO,
    PROC_CPUINFO,
    PROC_LOADAVG,
    PROC_STAT,
    PROC_TASKS,
    PROC_MOUNTS,
    PROC_KALLSYMS,
    PROC_MODULES,
    PROC_ACPI,
    PROC_ACPI_SLEEP,
    PROC_NFILES
};

static const char *proc_names[PROC_NFILES] = {
    "version", "uptime", "meminfo", "cpuinfo",
    "loadavg", "stat", "tasks", "mounts", "kallsyms", "modules",
    "acpi", "acpi_sleep"
};

static const char *state_name(task_state_t s)
{
    switch (s) {
        case TASK_RUNNING: return "RUNNING";
        case TASK_READY:   return "READY";
        case TASK_BLOCKED: return "BLOCKED";
        case TASK_ZOMBIE:  return "ZOMBIE";
        case TASK_STOPPED: return "STOPPED";
        default:           return "UNKNOWN";
    }
}

static void gen_version(procbuf_t *pb)
{
    extern struct utsname sys_utsname;
    pb_printf(pb, "Scepter version %s (%s) %s\n",
              sys_utsname.release[0] ? sys_utsname.release : "0.1",
              sys_utsname.version[0] ? sys_utsname.version : "unknown",
              sys_utsname.machine);
}

static void gen_uptime(procbuf_t *pb)
{
    extern uint32_t timer_get_ticks(void);
    pb_printf(pb, "%u 0\n", timer_get_ticks() / 100);
}

static void gen_meminfo(procbuf_t *pb)
{
    uint32_t total_kb = buddy_total_pages() * 4;
    uint32_t free_kb  = buddy_free_pages() * 4;

    pb_printf(pb, "MemTotal:      %8u kB\n", total_kb);
    pb_printf(pb, "MemFree:       %8u kB\n", free_kb);
    pb_printf(pb, "MemAvailable:  %8u kB\n", free_kb);
    pb_printf(pb, "Buffers:       %8u kB\n", 0);
    pb_printf(pb, "Cached:        %8u kB\n",
              pagecache_pages() * 4);
    pb_printf(pb, "AnonHugePages: %8u kB\n",
              hugepage_total_pages() * 4);
    pb_printf(pb, "Hugepagesize:  %8u kB\n",
              hugepage_size() / 1024);
    pb_printf(pb, "SwapTotal:     %8u kB\n", 0);
    pb_printf(pb, "SwapFree:      %8u kB\n", 0);
}

static void gen_cpuinfo(procbuf_t *pb)
{
    pb_printf(pb, "processor\t: 0\n");
    pb_printf(pb, "vendor_id\t: GenuineIntel\n");
    pb_printf(pb, "model name\t: Scepter (i386)\n");
    pb_printf(pb, "cpu MHz\t\t: 0.000\n");
    pb_printf(pb, "flags\t\t: fpu tsc\n");
}

static void gen_loadavg(procbuf_t *pb)
{
    /* Single CPU, no load-average tracking yet. */
    pb_printf(pb, "0.00 0.00 0.00 1/1 0\n");
}

static void gen_stat(procbuf_t *pb)
{
    int total = 0, running = 0;
    list_head_t *head = task_list_head();
    list_head_t *pos;
    list_for_each(pos, head) {
        task_struct_t *t = list_entry(pos, task_struct_t, task_list);
        total++;
        if (t->state == TASK_RUNNING || t->state == TASK_READY)
            running++;
    }
    pb_printf(pb, "processes %u\n", total);
    pb_printf(pb, "procs_running %u\n", running);
}

static void gen_tasks(procbuf_t *pb)
{
    list_head_t *head = task_list_head();
    list_head_t *pos;
    list_for_each(pos, head) {
        task_struct_t *t = list_entry(pos, task_struct_t, task_list);
        pb_printf(pb, "%u %u %s %s %d %u %u\n",
                  t->pid, t->ppid, state_name(t->state),
                  t->name[0] ? t->name : "-", t->priority,
                  t->uticks, t->sticks);
    }
}

static void gen_mounts(procbuf_t *pb)
{
    vfs_mount_info_t mi;
    for (int i = 0; vfs_get_mount(i, &mi); i++)
        pb_printf(pb, "%s %s %s\n", mi.m_device, mi.m_path, mi.m_fstype);
}

static void gen_kallsyms(procbuf_t *pb)
{
    for (size_t i = 0; i < kallsyms_count(); i++) {
        const char *name = NULL;
        uintptr_t addr = 0;
        if (kallsyms_at(i, &name, &addr))
            pb_printf(pb, "%08x T %s\n", (uint32_t)addr, name);
    }
}

static void gen_modules(procbuf_t *pb)
{
    for (struct kmod *m = kmod_list_head(); m; m = m->next)
        pb_printf(pb, "%s %u\n", m->name, (uint32_t)m->size);
}

static void gen_acpi(procbuf_t *pb)
{
    extern const char *acpi_proc_summary(void);
    pb_puts(pb, acpi_proc_summary());
}

static void gen_acpi_sleep(procbuf_t *pb)
{
    pb_puts(pb, "Write s1|s3|s4|s5 (or standby/suspend/poweroff) to enter a sleep state.\n"
                "S1 and S5 are supported; S3/S4 resume is not implemented.\n"
                "Example: echo s5 > /proc/acpi_sleep\n");
}

static void (*proc_generators[PROC_NFILES])(procbuf_t *) = {
    gen_version, gen_uptime, gen_meminfo, gen_cpuinfo,
    gen_loadavg, gen_stat,   gen_tasks,   gen_mounts,
    gen_kallsyms, gen_modules,
    gen_acpi, gen_acpi_sleep
};

/* ============================================================================
 * Per-open-file state
 * ============================================================================ */

typedef struct {
    char    *data;     /* generated content (NULL for the directory fd) */
    uint32_t len;
    uint32_t offset;
    int      dir_pos;  /* readdir position for the directory fd */
    int      idx;      /* entry index (-1 for the directory fd) */
    int      special;  /* 0 normal, 1 self dir, 2 ns dir, 3 ns file, 7 pid dir, 8 pid ns dir */
    int      ns_type;
    uint32_t ns_id;
    void    *uts;
    uint32_t pid;
    char     ctl_path[128];
} procfs_file_t;

static void free_procfs_file(procfs_file_t *f)
{
    if (!f) return;
    if (f->data) kfree(f->data);
    kfree(f);
}

/* ============================================================================
 * fs_ops callbacks
 * ============================================================================ */

static int procfs_mount(int dev_id, int part_id, void **fs_private)
{
    (void)dev_id; (void)part_id;
    *fs_private = (void *)1;
    printk("[procfs] mounted at /proc\n");
    return 0;
}

static int procfs_unmount(void *fs_private)
{
    (void)fs_private;
    return 0;
}

static const char *const ns_names[] = {
    "uts", "ipc", "mnt", "pid", "net", "user", "cgroup"
};
static const int ns_types[] = {
    CLONE_NEWUTS, CLONE_NEWIPC, CLONE_NEWNS, CLONE_NEWPID,
    CLONE_NEWNET, CLONE_NEWUSER, CLONE_NEWCGROUP
};
static int ns_type_index(int type)
{
    for (int i = 0; i < 7; i++) if (ns_types[i] == type) return i;
    return -1;
}
static int procfs_ns_snapshot_for(procfs_file_t *f, int type,
                                  struct task_struct *task)
{
    f->special = 3; f->ns_type = type;
    if (!task || !task->ns) return -1;
    if (type == CLONE_NEWUTS) {
        f->uts = task->ns->uts;
        if (f->uts) { ((uts_namespace_t *)f->uts)->refcount++; f->ns_id = ((uts_namespace_t *)f->uts)->id; }
    } else if (type == CLONE_NEWIPC) f->ns_id = task->ns->ipc_ns;
    else if (type == CLONE_NEWNS) f->ns_id = task->ns->mnt_ns;
    else if (type == CLONE_NEWPID) f->ns_id = task->ns->pid_ns;
    else if (type == CLONE_NEWNET) f->ns_id = task->ns->net_ns;
    else if (type == CLONE_NEWUSER) f->ns_id = task->ns->user_ns;
    else if (type == CLONE_NEWCGROUP) f->ns_id = task->ns->cgroup_ns;
    else return -1;
    return 0;
}
static int procfs_ns_snapshot(procfs_file_t *f, int type)
{
    return procfs_ns_snapshot_for(f, type, current);
}
static struct task_struct *procfs_find_pid(int pid)
{
    if (!current) return NULL;
    return pidns_find_tgid(pidns_own_ns(current), pid);
}
static int procfs_pid_path(const char *name, int *pid_out, const char **rest)
{
    const char *p = name;
    if (*p < '0' || *p > '9') return 0;
    uint64_t v = 0;
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (uint64_t)(*p - '0');
        if (v > 999999) return 0;
        p++;
    }
    if (*p == '\0') { *rest = p; *pid_out = (int)v; return 1; }
    if (*p != '/') return 0;
    *rest = p + 1; *pid_out = (int)v;
    return 1;
}

static const char *strip_slash(const char *path)
{
    while (*path == '/') path++;
    return path;
}

static int procfs_open(void *fs_private, const char *path, int flags,
                       uint32_t mode, void **file_private)
{
    (void)fs_private; (void)mode;

    const char *name = strip_slash(path);

    procfs_file_t *f = (procfs_file_t *)kalloc(sizeof(procfs_file_t));
    if (!f) return -1;
    f->data    = NULL;
    f->len     = 0;
    f->offset  = 0;
    f->dir_pos = 0;
    f->idx     = -1;

    /* /proc/self and /proc/thread-self namespace handles. */
    if (!strcmp(name, "self") || !strcmp(name, "thread-self")) {
        f->special = 1; *file_private = f; return 0;
    }
    if (!strncmp(name, "self/ns", 7) || !strncmp(name, "thread-self/ns", 14)) {
        const char *rest = !strncmp(name, "self/ns", 7) ? name + 7 : name + 14;
        if (*rest == 0) { f->special = 2; *file_private = f; return 0; }
        if (*rest != '/') { kfree(f); return -1; }
        rest++;
        for (int i = 0; i < 7; i++) {
            if (!strcmp(rest, ns_names[i])) {
                if (procfs_ns_snapshot(f, ns_types[i]) < 0) { kfree(f); return -1; }
                *file_private = f; return 0;
            }
        }
        kfree(f); return -1;
    }

    if (!strcmp(name, "self/uid_map") || !strcmp(name, "thread-self/uid_map") ||
        !strcmp(name, "self/gid_map") || !strcmp(name, "thread-self/gid_map") ||
        !strcmp(name, "self/setgroups") || !strcmp(name, "thread-self/setgroups")) {
        int is_gid = strchr(name, 'g') != NULL;
        int is_sg = (strlen(name) >= 9 && !strcmp(name + strlen(name) - 9, "setgroups"));
        f->special = is_sg ? 6 : (is_gid ? 5 : 4);
        char tmp[1024];
        int n;
        if (is_sg)
            n = 0; /* generated dynamically in read */
        else
            n = userns_map_format(current->ns->user_ns, is_gid, tmp, sizeof(tmp));
        if (!is_sg) {
            f->data = (char *)kalloc((size_t)n + 1);
            if (!f->data) { kfree(f); return -1; }
            memcpy(f->data, tmp, (size_t)n);
            f->data[n] = 0; f->len = (uint32_t)n;
        }
        *file_private = f;
        return 0;
    }

    /* /proc/sys: sysctl table exported through the procfs view. */
    if (!strncmp(name, "sys", 3) && (name[3] == '\0' || name[3] == '/')) {
        const char *sp = name + 3;
        while (*sp == '/') sp++;
        if (*sp == '\0' || sysctl_is_dir(sp)) {
            f->special = 12;
            strncpy(f->ctl_path, sp, sizeof(f->ctl_path) - 1);
            *file_private = f;
            return 0;
        }
        if (!sysctl_exists(sp)) { kfree(f); return -1; }
        char tmp[512];
        int n = sysctl_read(sp, tmp, sizeof(tmp));
        if (n < 0) { kfree(f); return -1; }
        f->data = (char *)kalloc((size_t)n + 1);
        if (!f->data) { kfree(f); return -1; }
        memcpy(f->data, tmp, (size_t)n);
        f->data[n] = 0;
        f->len = (uint32_t)n;
        f->special = 11;
        strncpy(f->ctl_path, sp, sizeof(f->ctl_path) - 1);
        *file_private = f;
        return 0;
    }

    int ppid = 0; const char *prest = NULL;
    if (procfs_pid_path(name, &ppid, &prest)) {
        struct task_struct *pt = procfs_find_pid(ppid);
        if (!pt) { kfree(f); return -1; }
        f->pid = (uint32_t)ppid;
        if (*prest == 0) { f->special = 7; *file_private = f; return 0; }
        if (!strcmp(prest, "ns")) {
            if (flags & O_DIRECTORY) { f->special = 8; }
            else { f->special = 8; }
            *file_private = f; return 0;
        }
        if (!strncmp(prest, "ns/", 3)) {
            const char *leaf = prest + 3;
            for (int i = 0; i < 7; i++) {
                if (!strcmp(leaf, ns_names[i])) {
                    if (procfs_ns_snapshot_for(f, ns_types[i], pt) < 0) { kfree(f); return -1; }
                    *file_private = f; return 0;
                }
            }
            kfree(f); return -1;
        }
        if (!strcmp(prest, "comm")) {
            size_t n = strlen(pt->name);
            f->data = (char *)kalloc(n + 2);
            if (!f->data) { kfree(f); return -1; }
            memcpy(f->data, pt->name, n);
            f->data[n] = '\n'; f->data[n + 1] = 0; f->len = (uint32_t)(n + 1);
            *file_private = f; return 0;
        }
        kfree(f); return -1;
    }

    /* Opening the directory itself. */
    if (*name == '\0') {
        *file_private = f;
        return 0;
    }

    if (flags & O_DIRECTORY) {
        kfree(f);
        return -1;
    }

    int idx = -1;
    for (int i = 0; i < PROC_NFILES; i++) {
        if (strcmp(proc_names[i], name) == 0) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        kfree(f);
        return -1;
    }

    f->idx = idx;
    /* Generate the content into a buffer. */
    procbuf_t pb = { NULL, 0, 0, 0 };
    proc_generators[idx](&pb);
    if (pb.oom || !pb.data) {
        if (pb.data) kfree(pb.data);
        kfree(f);
        return -1;
    }

    f->data = pb.data;
    f->len  = (uint32_t)pb.len;
    *file_private = f;
    return 0;
}

static int procfs_close(void *file_private)
{
    procfs_file_t *f = (procfs_file_t *)file_private;
    if (f && f->special == 3 && f->uts) {
        uts_namespace_t *u = (uts_namespace_t *)f->uts;
        if (u->refcount > 1) u->refcount--; else kfree(u);
    }
    free_procfs_file(f);
    return 0;
}

static int procfs_read(void *file_private, void *buf, size_t count)
{
    procfs_file_t *f = (procfs_file_t *)file_private;
    if (f && f->special == 3) return 0;
    if (f && f->special == 6) {
        const char *s = userns_setgroups_allowed(current->ns->user_ns) ? "allow\n" : "deny\n";
        if (f->offset) return 0;
        size_t n = strlen(s);
        if (count < n) n = count;
        memcpy(buf, s, n); f->offset = (uint32_t)n; return (int)n;
    }
    if (!f || !f->data) return -1;

    if (f->offset >= f->len)
        return 0;   /* EOF */

    size_t n = count;
    if (f->offset + n > f->len)
        n = f->len - f->offset;

    memcpy(buf, f->data + f->offset, n);
    f->offset += (uint32_t)n;
    return (int)n;
}

static int procfs_seek(void *file_private, int64_t offset, int whence,
                       int64_t *new_offset)
{
    procfs_file_t *f = (procfs_file_t *)file_private;
    if (!f || !f->data) return -1;

    int64_t pos;
    switch (whence) {
        case SEEK_SET:
            pos = offset;
            break;
        case SEEK_CUR:
            pos = (int64_t)f->offset + offset;
            break;
        default:
            return -1;
    }
    if (pos < 0) return -1;
    f->offset = (uint32_t)pos;
    *new_offset = pos;
    return 0;
}

static int procfs_readdir(void *file_private, dirent_t *dirent)
{
    procfs_file_t *f = (procfs_file_t *)file_private;
    if (!f || f->data) return -1;   /* only the directory fd supports readdir */
    if (f->special == 1) {
        static const char *self_names[] = { "ns", "uid_map", "gid_map", "setgroups" };
        if (f->dir_pos < 4) {
            strcpy(dirent->name, self_names[f->dir_pos]);
            dirent->inode = 9001 + (uint32_t)f->dir_pos;
            dirent->type = (f->dir_pos == 0) ? DT_DIR : DT_REG;
            f->dir_pos++;
            return 1;
        }
        return 0;
    }
    if (f->special == 2) {
        if (f->dir_pos >= 7) return 0;
        strncpy(dirent->name, ns_names[f->dir_pos], 255);
        dirent->name[255] = '\0';
        dirent->inode = 9100 + (uint32_t)f->dir_pos;
        dirent->type = DT_REG;
        f->dir_pos++;
        return 1;
    }
    if (f->special == 3) return 0;
    if (f->special == 7) {
        static const char *pd[] = { "ns", "comm" };
        if (f->dir_pos < 2) {
            strcpy(dirent->name, pd[f->dir_pos]);
            dirent->inode = 9500 + (uint32_t)f->dir_pos;
            dirent->type = (f->dir_pos == 0) ? DT_DIR : DT_REG;
            f->dir_pos++; return 1;
        }
        return 0;
    }
    if (f->special == 8) {
        if (f->dir_pos >= 7) return 0;
        strncpy(dirent->name, ns_names[f->dir_pos], 255);
        dirent->name[255] = '\0';
        dirent->inode = 9100 + (uint32_t)f->dir_pos;
        dirent->type = DT_REG;
        f->dir_pos++; return 1;
    }
    if (f->dir_pos < PROC_NFILES) {
        strncpy(dirent->name, proc_names[f->dir_pos], 255);
        dirent->name[255] = '\0';
        dirent->inode     = (uint32_t)f->dir_pos + 1;
        dirent->type      = DT_REG;
        f->dir_pos++;
        return 1;
    }
    if (f->special == 12) {
        char nm[32]; int isdir = 0;
        if (!sysctl_readdir(f->ctl_path, f->dir_pos, nm, &isdir)) return 0;
        strncpy(dirent->name, nm, 255);
        dirent->name[255] = '\0';
        dirent->inode = 9700 + (uint32_t)f->dir_pos;
        dirent->type = isdir ? DT_DIR : DT_REG;
        f->dir_pos++;
        return 1;
    }
    int extra = f->dir_pos - PROC_NFILES;
    if (extra < 3) {
        const char *dn = (extra == 0) ? "sys" : (extra == 1 ? "self" : "thread-self");
        strcpy(dirent->name, dn);
        dirent->inode = (extra == 0) ? (uint32_t)(PROC_NFILES + 1) :
                        (9000 + (uint32_t)(extra - 1));
        dirent->type = DT_DIR;
        f->dir_pos++;
        return 1;
    }
    int want = extra - 3;
    list_head_t *pos, *tl = task_list_head();
    uint32_t ns = current ? pidns_own_ns(current) : 0;
    list_for_each(pos, tl) {
        task_struct_t *t = list_entry(pos, task_struct_t, task_list);
        if (t->pid == 0 || t->pid != t->tgid) continue;
        uint32_t nr = pidns_nr_in(t, ns);
        if (!nr) continue;
        if (want-- == 0) {
            /* decimal name */
            char nm[16]; int n = 0; uint32_t v = nr;
            char tmp[16]; while (v) { tmp[n++] = (char)('0' + v % 10); v /= 10; }
            for (int i = 0; i < n; i++) nm[i] = tmp[n - 1 - i];
            nm[n] = 0;
            strcpy(dirent->name, nm);
            dirent->inode = 9600 + (uint32_t)t->pid;
            dirent->type = DT_DIR;
            f->dir_pos++;
            return 1;
        }
    }
    return 0;
}

static int procfs_stat(void *fs_private, const char *path, stat_t *st)
{
    (void)fs_private;

    const char *name = strip_slash(path);
    if (*name == '\0') {
        st->type  = DT_DIR;
        st->size  = 0;
        st->inode = 1;
        st->mode  = 0555;
    st->uid = 0;
    st->gid = 0;
        return 0;
    }
    if (!strcmp(name, "self") || !strcmp(name, "thread-self") ||
        !strcmp(name, "self/ns") || !strcmp(name, "thread-self/ns")) {
        st->type = DT_DIR; st->inode = 9001; st->mode = 0555;
        st->uid = 0; st->gid = 0; return 0;
    }
    if (!strcmp(name, "self/uid_map") || !strcmp(name, "thread-self/uid_map") ||
        !strcmp(name, "self/gid_map") || !strcmp(name, "thread-self/gid_map") ||
        !strcmp(name, "self/setgroups") || !strcmp(name, "thread-self/setgroups")) {
        st->type = DT_REG; st->inode = 9200; st->mode = 0644;
        st->uid = current ? current->uid : 0;
        st->gid = current ? current->gid : 0; return 0;
    }
    if (name[0] >= '0' && name[0] <= '9') {
        int ppid = 0; const char *rest = NULL;
        if (procfs_pid_path(name, &ppid, &rest) && procfs_find_pid(ppid)) {
            if (*rest == 0 || !strcmp(rest, "ns")) {
                st->type = DT_DIR; st->mode = 0555; st->inode = 9500;
                st->uid = 0; st->gid = 0; return 0;
            }
            if (!strncmp(rest, "ns/", 3)) {
                for (int i = 0; i < 7; i++)
                    if (!strcmp(rest + 3, ns_names[i])) {
                        st->type = DT_REG; st->mode = 0444; st->inode = 9100 + (uint32_t)i;
                        st->uid = 0; st->gid = 0; return 0;
                    }
            }
            if (!strcmp(rest, "comm")) {
                st->type = DT_REG; st->mode = 0444; st->inode = 9501;
                st->uid = 0; st->gid = 0; return 0;
            }
        }
    }
    if (!strncmp(name, "self/ns/", 8) || !strncmp(name, "thread-self/ns/", 15)) {
        const char *leaf = !strncmp(name, "self/ns/", 8) ? name + 8 : name + 15;
        for (int i = 0; i < 7; i++) {
            if (!strcmp(leaf, ns_names[i])) {
                st->type = DT_REG; st->inode = 9100 + (uint32_t)i;
                st->mode = 0444; st->uid = 0; st->gid = 0; return 0;
            }
        }
        return -1;
    }

    if (!strncmp(name, "sys", 3) && (name[3] == '\0' || name[3] == '/')) {
        const char *sp = name + 3;
        while (*sp == '/') sp++;
        if (*sp == '\0' || sysctl_is_dir(sp)) {
            st->type = DT_DIR; st->inode = 9700; st->mode = 0555;
        } else if (sysctl_exists(sp)) {
            st->type = DT_REG; st->inode = 9701;
            st->mode = (uint16_t)sysctl_mode(sp);
            st->size = 0;
        } else return -1;
        st->uid = 0; st->gid = 0;
        return 0;
    }
    for (int i = 0; i < PROC_NFILES; i++) {
        if (strcmp(proc_names[i], name) == 0) {
            st->type  = DT_REG;
            st->size  = 0;   /* generated on open */
            st->inode = (uint32_t)i + 1;
            /* Kernel symbol addresses are root-only (KASLR/gadget defense). */
            st->mode  = (strcmp(name, "kallsyms") == 0) ? 0400 :
                        (strcmp(name, "acpi_sleep") == 0) ? 0644 : 0444;
    st->uid = 0;
    st->gid = 0;
            return 0;
        }
    }
    return -1;
}

static int procfs_fstat(void *file_private, stat_t *st)
{
    procfs_file_t *f = (procfs_file_t *)file_private;
    if (!f) return -1;
    if (f->special == 1 || f->special == 2) {
        st->type = DT_DIR; st->size = 0; st->mode = 0555; st->inode = 9001;
        st->uid = 0; st->gid = 0; return 0;
    }
    if (f->special == 11 || f->special == 12) {
        st->type = (f->special == 12) ? DT_DIR : DT_REG;
        st->size = (f->special == 12) ? 0 : f->len;
        st->mode = (f->special == 12) ? 0555 : (uint16_t)sysctl_mode(f->ctl_path);
        st->inode = 9700;
        st->uid = 0; st->gid = 0; return 0;
    }
    if (f->special == 3) {
        st->type = DT_REG; st->size = 0; st->mode = 0444; st->inode = 9100;
        st->uid = 0; st->gid = 0; return 0;
    }
    if (f->special == 7 || f->special == 8) {
        st->type = DT_DIR; st->size = 0; st->mode = 0555; st->inode = 9500;
        st->uid = 0; st->gid = 0; return 0;
    }
    if (f->special == 4 || f->special == 5 || f->special == 6) {
        st->type = DT_REG; st->size = f->len; st->mode = 0644; st->inode = 9200;
        st->uid = current ? current->uid : 0;
        st->gid = current ? current->gid : 0; return 0;
    }
    if (f->data) {
        st->type = DT_REG;
        st->size = f->len;
        st->mode = 0444;
    st->uid = 0;
    st->gid = 0;
    } else {
        st->type = DT_DIR;
        st->size = 0;
        st->mode = 0555;
    st->uid = 0;
    st->gid = 0;
    }
    st->inode = 1;
    return 0;
}

static int procfs_write(void *file_private, const void *buf, size_t count)
{
    procfs_file_t *f = (procfs_file_t *)file_private;
    extern int acpi_proc_sleep_write(const char *buf, size_t len);
    if (f && f->special == 11) {
        return sysctl_write(f->ctl_path, (const char *)buf, (int)count);
    }
    if (f && f->special >= 4 && f->special <= 6) {
        if (f->special == 6) {
            if (count >= 4 && !strncmp((const char *)buf, "deny", 4))
                userns_setgroups_set(current->ns->user_ns, 0);
            else if (count >= 5 && !strncmp((const char *)buf, "allow", 5))
                userns_setgroups_set(current->ns->user_ns, 1);
            else
                return -EINVAL;
            return (int)count;
        }
        int r = userns_map_write(current->ns->user_ns, f->special == 5,
                                 (const char *)buf, (int)count);
        return r;
    }
    if (!f || f->idx != PROC_ACPI_SLEEP)
        return -1;   /* read-only */
    return acpi_proc_sleep_write((const char *)buf, count);
}

static int procfs_ioctl(void *file_private, uint32_t cmd, uint32_t arg)
{
    (void)file_private; (void)cmd; (void)arg;
    return -ENOTTY;
}

static int procfs_truncate(void *file_private, uint32_t length)
{
    (void)file_private; (void)length;
    return -1;
}

static int procfs_mkdir(void *fs_private, const char *path, uint32_t mode)
{
    (void)fs_private; (void)path; (void)mode;
    return -1;
}

static int procfs_rmdir(void *fs_private, const char *path)
{
    (void)fs_private; (void)path;
    return -1;
}

static int procfs_unlink(void *fs_private, const char *path)
{
    (void)fs_private; (void)path;
    return -1;
}

static int procfs_rename(void *fs_private, const char *old_path,
                         const char *new_path)
{
    (void)fs_private; (void)old_path; (void)new_path;
    return -1;
}

static fs_ops_t procfs_ops = {
    .mount    = procfs_mount,
    .unmount  = procfs_unmount,
    .open     = procfs_open,
    .close    = procfs_close,
    .read     = procfs_read,
    .write    = procfs_write,
    .seek     = procfs_seek,
    .truncate = procfs_truncate,
    .ioctl    = procfs_ioctl,
    .readdir  = procfs_readdir,
    .mkdir    = procfs_mkdir,
    .rmdir    = procfs_rmdir,
    .unlink   = procfs_unlink,
    .rename   = procfs_rename,
    .stat     = procfs_stat,
    .fstat    = procfs_fstat,
};

void procfs_init(void)
{
    if (register_pseudo_filesystem("procfs", &procfs_ops) < 0) {
        printk("[procfs] FAILED to register filesystem type\n");
        return;
    }
    printk("[procfs] filesystem type registered (%d files)\n", PROC_NFILES);
}


int procfs_ns_file_info(void *file_private, int *type, uint32_t *id, void **uts)
{
    procfs_file_t *f = (procfs_file_t *)file_private;
    if (!f || f->special != 3) return 0;
    if (type) *type = f->ns_type;
    if (id) *id = f->ns_id;
    if (uts) *uts = f->uts;
    return 1;
}
