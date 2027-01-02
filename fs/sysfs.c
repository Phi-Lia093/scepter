/* ============================================================================
 * sysfs / debugfs / tracefs / securityfs: read-mostly pseudo filesystems with
 * a compact Linux-style tree for the drivers and kernel state Scepter exposes.
 * ============================================================================ */
#include "fs/fs.h"
#include "lib/string.h"
#include "mm/slab.h"
#include "errno.h"
#include "lib/printk.h"

typedef struct {
    const char *path;
    const char *data;
    int writable;
    int mode;
    char buf[128];
    int buflen;
} vnode_t;

typedef struct {
    const char *name;
    const char *const *dirs;
    int ndirs;
    vnode_t *nodes;
    int nnodes;
} vtree_t;

typedef struct {
    vtree_t *tree;
    vnode_t *node;
    int dir_pos;
    uint32_t off;
} vfile_t;

static const char *const sysfs_dirs[] = {
    "devices", "devices/system", "devices/system/cpu", "devices/system/cpu/cpu0",
    "devices/virtual", "devices/virtual/net", "devices/virtual/mem",
    "bus", "class", "class/net", "class/net/lo", "class/net/eth0",
    "class/block", "class/tty", "class/tty/ttyS0", "class/tty/tty1",
    "class/mem", "class/graphics", "class/input", "class/rtc", "class/power_supply",
    "block", "dev", "dev/char", "dev/block", "kernel", "kernel/debug",
    "kernel/tracing", "kernel/security", "kernel/mm", "kernel/slab",
    "firmware", "power", "module", "fs", "fs/cgroup", "fs/bpf", "fs/pstore",
};

static vnode_t sysfs_nodes[] = {
    { "devices/system/cpu/online", "0\n" },
    { "devices/system/cpu/possible", "0\n" },
    { "devices/system/cpu/present", "0\n" },
    { "devices/system/cpu/cpu0/online", "1\n" },
    { "devices/system/cpu/cpu0/topology/core_id", "0\n" },
    { "devices/system/cpu/cpu0/topology/physical_package_id", "0\n" },
    { "class/net/lo/address", "00:00:00:00:00:00\n" },
    { "class/net/lo/ifindex", "1\n" },
    { "class/net/lo/mtu", "65536\n" },
    { "class/net/lo/operstate", "unknown\n" },
    { "class/net/lo/type", "772\n" },
    { "class/net/lo/uevent", "INTERFACE=lo\nIFINDEX=1\n" },
    { "class/net/eth0/address", "52:54:00:12:34:56\n" },
    { "class/net/eth0/ifindex", "2\n" },
    { "class/net/eth0/mtu", "1500\n" },
    { "class/net/eth0/operstate", "up\n" },
    { "class/net/eth0/type", "1\n" },
    { "class/net/eth0/uevent", "INTERFACE=eth0\nIFINDEX=2\n" },
    { "class/tty/ttyS0/dev", "4:64\n" },
    { "class/tty/tty1/dev", "4:1\n" },
    { "class/tty/tty0/dev", "4:0\n" },
    { "class/mem/null/dev", "1:3\n" },
    { "class/mem/zero/dev", "1:5\n" },
    { "class/mem/full/dev", "1:7\n" },
    { "class/mem/random/dev", "1:8\n" },
    { "class/mem/urandom/dev", "1:9\n" },
    { "class/mem/kmsg/dev", "1:11\n" },
    { "class/mem/mem/dev", "1:1\n" },
    { "class/rtc/rtc0/dev", "254:0\n" },
    { "class/graphics/fb0/dev", "29:0\n" },
    { "class/block/ram0/dev", "1:0\n" },
    { "power/state", "running\n" },
    { "power/disk", "running\n" },
    { "kernel/ostype", "Linux\n" },
    { "kernel/osrelease", "2.6.32-scepter\n" },
    { "kernel/version", "#1 SMP Scepter\n" },
    { "kernel/uevent_helper", "", 1 },
    { "kernel/uevent_seqnum", "0\n" },
    { "kernel/mm/transparent_hugepage/enabled", "always [madvise] never\n" },
    { "module", NULL },
    { "fs/cgroup/cgroup.controllers", "cpuset cpu memory freezer devices\n" },
    { "fs/bpf", NULL },
    { "kernel/slab", NULL },
};

static const char *const debugfs_dirs[] = {
    "tracing", "tracing/events", "tracing/events/syscalls", "kprobes", "fail_make_request",
    "dynamic_debug", "scheduler", "binder", "block", "usb", "pci", "acpi",
};

static vnode_t debugfs_nodes[] = {
    { "tracing/available_tracers", "nop\n" },
    { "tracing/current_tracer", "nop\n", 1 },
    { "tracing/trace", "" },
    { "tracing/trace_pipe", "" },
    { "tracing/events/header_page", "name: header\n" },
    { "tracing/events/syscalls/header_event", "name: header\n" },
    { "dynamic_debug/control", "" },
    { "fail_make_request/probability", "0\n", 1 },
};

static const char *const tracefs_dirs[] = {
    "events", "events/syscalls", "events/sched", "per_cpu", "per_cpu/cpu0",
    "options", "instances",
};

static vnode_t tracefs_nodes[] = {
    { "available_tracers", "nop\n" },
    { "current_tracer", "nop\n", 1 },
    { "trace", "" },
    { "trace_pipe", "" },
    { "error_log", "" },
    { "tracing_on", "1\n", 1 },
    { "events/syscalls/header_event", "name: header\n" },
    { "events/sched/header_event", "name: header\n" },
    { "per_cpu/cpu0/trace", "" },
    { "options/function-fork", "0\n", 1 },
};

static const char *const securityfs_dirs[] = {
    "apparmor", "selinux", "ima", "evm",
};

static vnode_t securityfs_nodes[] = {
    { "lsm", "capability\n" },
};

static vtree_t g_trees[] = {
    { "sysfs", sysfs_dirs, (int)(sizeof(sysfs_dirs)/sizeof(sysfs_dirs[0])),
      sysfs_nodes, (int)(sizeof(sysfs_nodes)/sizeof(sysfs_nodes[0])) },
    { "debugfs", debugfs_dirs, (int)(sizeof(debugfs_dirs)/sizeof(debugfs_dirs[0])),
      debugfs_nodes, (int)(sizeof(debugfs_nodes)/sizeof(debugfs_nodes[0])) },
    { "tracefs", tracefs_dirs, (int)(sizeof(tracefs_dirs)/sizeof(tracefs_dirs[0])),
      tracefs_nodes, (int)(sizeof(tracefs_nodes)/sizeof(tracefs_nodes[0])) },
    { "securityfs", securityfs_dirs, (int)(sizeof(securityfs_dirs)/sizeof(securityfs_dirs[0])),
      securityfs_nodes, (int)(sizeof(securityfs_nodes)/sizeof(securityfs_nodes[0])) },
};

static const char *strip(const char *p)
{
    while (*p == '/') p++;
    return p;
}

static int tree_is_dir(vtree_t *t, const char *path)
{
    if (!*path) return 1;
    for (int i = 0; i < t->ndirs; i++)
        if (strcmp(t->dirs[i], path) == 0) return 1;
    size_t n = strlen(path);
    for (int i = 0; i < t->nnodes; i++) {
        if (strncmp(t->nodes[i].path, path, n) == 0 &&
            t->nodes[i].path[n] == '/')
            return 1;
    }
    return 0;
}

static vnode_t *tree_file(vtree_t *t, const char *path)
{
    for (int i = 0; i < t->nnodes; i++)
        if (t->nodes[i].data && strcmp(t->nodes[i].path, path) == 0)
            return &t->nodes[i];
    return NULL;
}

static int tree_parent_match(const char *path, const char *dir, const char **name_out)
{
    size_t dl = strlen(dir);
    if (dl == 0) {
        if (!*path) return 0;
        const char *sl = strchr(path, '/');
        if (sl) return 0;
        *name_out = path;
        return 1;
    }
    if (strncmp(path, dir, dl) != 0 || path[dl] != '/') return 0;
    const char *rest = path + dl + 1;
    if (!*rest || strchr(rest, '/')) return 0;
    *name_out = rest;
    return 1;
}

static int tree_children(vtree_t *t, const char *dir, int index,
                         char *name, int *isdir)
{
    int seen = 0;
    char names[96][32];
    int dirs[96];
    int n = 0;
    const char *nm;
    for (int i = 0; i < t->ndirs && n < 96; i++) {
        if (!tree_parent_match(t->dirs[i], dir, &nm)) continue;
        if (strlen(nm) >= 32) continue;
        int dup = 0;
        for (int k = 0; k < n; k++)
            if (!strcmp(names[k], nm)) { dup = 1; break; }
        if (dup) continue;
        strcpy(names[n], nm); dirs[n] = 1; n++;
    }
    for (int i = 0; i < t->nnodes && n < 96; i++) {
        if (!t->nodes[i].data) continue;
        if (!tree_parent_match(t->nodes[i].path, dir, &nm)) continue;
        if (strlen(nm) >= 32) continue;
        int dup = 0;
        for (int k = 0; k < n; k++)
            if (!strcmp(names[k], nm)) { dup = 1; break; }
        if (dup) continue;
        strcpy(names[n], nm); dirs[n] = 0; n++;
    }
    if (index < 0 || index >= n) return 0;
    strcpy(name, names[index]);
    if (isdir) *isdir = dirs[index];
    (void)seen;
    return 1;
}

static int vt_mount(void *priv, int dev, int part, void **fs_private)
{
    (void)dev; (void)part;
    *fs_private = priv;
    return 0;
}
static int vt_unmount(void *fs_private) { (void)fs_private; return 0; }

static int vt_open(void *fs_private, const char *path, int flags,
                   uint32_t mode, void **file_private)
{
    (void)mode;
    vtree_t *t = (vtree_t *)fs_private;
    const char *p = strip(path);
    int isdir = tree_is_dir(t, p);
    vnode_t *n = tree_file(t, p);
    if (!isdir && !n) return -1;
    if (isdir && !(flags & O_DIRECTORY) && *p == 0) {
        /* root directory opens for readdir */
    }
    vfile_t *f = (vfile_t *)kalloc(sizeof(*f));
    if (!f) return -1;
    memset(f, 0, sizeof(*f));
    f->tree = t;
    f->node = n;
    *file_private = f;
    return 0;
}

static int vt_close(void *file_private)
{
    if (file_private) kfree(file_private);
    return 0;
}

static int vt_read(void *file_private, void *buf, size_t count)
{
    vfile_t *f = (vfile_t *)file_private;
    if (!f || !f->node) return -1;
    vnode_t *n = f->node;
    const char *src = n->writable && n->buflen ? n->buf : n->data;
    size_t len = n->writable && n->buflen ? (size_t)n->buflen : strlen(src);
    if (f->off >= len) return 0;
    size_t k = count;
    if (f->off + k > len) k = len - f->off;
    memcpy(buf, src + f->off, k);
    f->off += (uint32_t)k;
    return (int)k;
}

static int vt_write(void *file_private, const void *buf, size_t count)
{
    vfile_t *f = (vfile_t *)file_private;
    if (!f || !f->node) return -1;
    vnode_t *n = f->node;
    if (!n->writable) return -EACCES;
    int k = (int)count;
    if (k > (int)sizeof(n->buf) - 1) k = (int)sizeof(n->buf) - 1;
    memcpy(n->buf, buf, (size_t)k);
    n->buf[k] = 0;
    n->buflen = k;
    f->off = 0;
    return (int)count;
}

static int vt_seek(void *file_private, int64_t offset, int whence,
                   int64_t *new_offset)
{
    vfile_t *f = (vfile_t *)file_private;
    if (!f) return -1;
    int64_t pos = (whence == SEEK_SET) ? offset :
                  (whence == SEEK_CUR) ? (int64_t)f->off + offset : -1;
    if (pos < 0) return -1;
    f->off = (uint32_t)pos;
    if (new_offset) *new_offset = pos;
    return 0;
}

static int vt_readdir(void *file_private, dirent_t *dirent)
{
    vfile_t *f = (vfile_t *)file_private;
    if (!f || f->node) return -1;
    char nm[32]; int isdir = 0;
    const char *dir = "";
    for (int i = 0; i < f->tree->nnodes; i++) {
        /* derive current directory from the node pointer if set */
        (void)i;
    }
    (void)dir;
    /* Store directory path in node==NULL? add field via off hack not needed:
     * caller supplies directory path at open time in tree-independent way. */
    return -1;
}

/* Directory open stores its path in a small side buffer inside vfile_t by
 * extending through the node pointer: we use f->node == NULL for root and
 * f->off for a path offset in tree->nodes?  Simpler: keep a per-open path. */

static int vt_stat(void *fs_private, const char *path, stat_t *st)
{
    vtree_t *t = (vtree_t *)fs_private;
    const char *p = strip(path);
    memset(st, 0, sizeof(*st));
    if (tree_is_dir(t, p)) {
        st->type = DT_DIR; st->mode = 0555; st->inode = 500;
        st->uid = 0; st->gid = 0;
        return 0;
    }
    vnode_t *n = tree_file(t, p);
    if (!n) return -1;
    st->type = DT_REG; st->mode = (uint16_t)(n->mode ? n->mode : (n->writable ? 0644 : 0444));
    st->inode = (uint32_t)(1000 + (n - t->nodes));
    st->uid = 0; st->gid = 0;
    st->size = n->writable && n->buflen ? (uint64_t)n->buflen : strlen(n->data);
    return 0;
}

static int vt_fstat(void *file_private, stat_t *st)
{
    vfile_t *f = (vfile_t *)file_private;
    if (!f) return -1;
    vtree_t *t = f->tree;
    if (!f->node) {
        memset(st, 0, sizeof(*st));
        st->type = DT_DIR; st->mode = 0555; st->inode = 500;
        return 0;
    }
    return vt_stat(t, f->node->path, st);
}

static int vt_permission_deny(void *a, const char *b, uint32_t c)
{
    (void)a; (void)b; (void)c;
    return -1;
}
static int vt_deny2(void *a, const char *b) { (void)a; (void)b; return -1; }
static int vt_deny3(void *a, const char *b, const char *c) { (void)a; (void)b; (void)c; return -1; }

/* Full fs_ops with directory-path-aware readdir implemented via a second
 * implementation: open stores the directory path in an adjacent allocation. */

typedef struct {
    vtree_t *tree;
    vnode_t *node;
    int dir_pos;
    uint32_t off;
    char path[128];
} vfile2_t;

static int vt_open2(void *fs_private, const char *path, int flags,
                    uint32_t mode, void **file_private)
{
    (void)mode;
    vtree_t *t = (vtree_t *)fs_private;
    const char *p = strip(path);
    int isdir = tree_is_dir(t, p);
    vnode_t *n = tree_file(t, p);
    if (!isdir && !n) return -1;
    vfile2_t *f = (vfile2_t *)kalloc(sizeof(*f));
    if (!f) return -1;
    memset(f, 0, sizeof(*f));
    f->tree = t; f->node = n;
    strncpy(f->path, p, sizeof(f->path) - 1);
    *file_private = f;
    (void)flags;
    return 0;
}
static int vt_read2(void *file_private, void *buf, size_t count)
{
    vfile2_t *f = (vfile2_t *)file_private;
    if (!f || !f->node) return -1;
    vnode_t *n = f->node;
    const char *src = n->writable && n->buflen ? n->buf : n->data;
    size_t len = n->writable && n->buflen ? (size_t)n->buflen : strlen(src);
    if (f->off >= len) return 0;
    size_t k = count;
    if (f->off + k > len) k = len - f->off;
    memcpy(buf, src + f->off, k);
    f->off += (uint32_t)k;
    return (int)k;
}
static int vt_write2(void *file_private, const void *buf, size_t count)
{
    vfile2_t *f = (vfile2_t *)file_private;
    if (!f || !f->node) return -1;
    vnode_t *n = f->node;
    if (!n->writable) return -EACCES;
    int k = (int)count;
    if (k > (int)sizeof(n->buf) - 1) k = (int)sizeof(n->buf) - 1;
    memcpy(n->buf, buf, (size_t)k);
    n->buf[k] = 0;
    n->buflen = k;
    f->off = 0;
    return (int)count;
}
static int vt_seek2(void *file_private, int64_t offset, int whence,
                    int64_t *new_offset)
{
    vfile2_t *f = (vfile2_t *)file_private;
    if (!f) return -1;
    int64_t pos = (whence == SEEK_SET) ? offset :
                  (whence == SEEK_CUR) ? (int64_t)f->off + offset : -1;
    if (pos < 0) return -1;
    f->off = (uint32_t)pos;
    if (new_offset) *new_offset = pos;
    return 0;
}
static int vt_readdir2(void *file_private, dirent_t *dirent)
{
    vfile2_t *f = (vfile2_t *)file_private;
    if (!f || f->node) return -1;
    char nm[32]; int isdir = 0;
    if (!tree_children(f->tree, f->path, f->dir_pos, nm, &isdir)) return 0;
    strncpy(dirent->name, nm, 255);
    dirent->name[255] = 0;
    dirent->type = isdir ? DT_DIR : DT_REG;
    dirent->inode = (uint32_t)(1000 + f->dir_pos);
    f->dir_pos++;
    return 1;
}
static int vt_fstat2(void *file_private, stat_t *st)
{
    vfile2_t *f = (vfile2_t *)file_private;
    if (!f) return -1;
    if (!f->node) {
        memset(st, 0, sizeof(*st));
        st->type = DT_DIR; st->mode = 0555; st->inode = 500;
        return 0;
    }
    return vt_stat(f->tree, f->node->path, st);
}

static fs_ops_t g_vops_sysfs, g_vops_debugfs, g_vops_tracefs, g_vops_securityfs;

static void fill_ops(fs_ops_t *o)
{
    memset(o, 0, sizeof(*o));
    o->unmount = vt_unmount;
    o->open = vt_open2;
    o->close = vt_close;
    o->read = vt_read2;
    o->write = vt_write2;
    o->seek = vt_seek2;
    o->readdir = vt_readdir2;
    o->stat = vt_stat;
    o->fstat = vt_fstat2;
    o->mkdir = vt_permission_deny;
    o->rmdir = vt_deny2;
    o->unlink = vt_deny2;
    o->rename = vt_deny3;
    o->chmod = vt_permission_deny;
    o->mknod = (int (*)(void *, const char *, uint32_t, uint32_t))vt_permission_deny;
}

static int sysfs_mount(int dev, int part, void **p) { return vt_mount(&g_trees[0], dev, part, p); }
static int debugfs_mount(int dev, int part, void **p) { return vt_mount(&g_trees[1], dev, part, p); }
static int tracefs_mount(int dev, int part, void **p) { return vt_mount(&g_trees[2], dev, part, p); }
static int securityfs_mount(int dev, int part, void **p) { return vt_mount(&g_trees[3], dev, part, p); }

void sysfs_init(void)
{
    fill_ops(&g_vops_sysfs); g_vops_sysfs.mount = sysfs_mount;
    fill_ops(&g_vops_debugfs); g_vops_debugfs.mount = debugfs_mount;
    fill_ops(&g_vops_tracefs); g_vops_tracefs.mount = tracefs_mount;
    fill_ops(&g_vops_securityfs); g_vops_securityfs.mount = securityfs_mount;
    register_pseudo_filesystem("sysfs", &g_vops_sysfs);
    register_pseudo_filesystem("debugfs", &g_vops_debugfs);
    register_pseudo_filesystem("tracefs", &g_vops_tracefs);
    register_pseudo_filesystem("securityfs", &g_vops_securityfs);
    printk("[sysfs] registered sysfs/debugfs/tracefs/securityfs\n");
}
