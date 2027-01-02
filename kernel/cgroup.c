/* ============================================================================
 * cgroup hierarchy, cgroupfs and cgroup namespace identity
 * ============================================================================ */

#include "kernel/cgroup.h"
#include "kernel/sched.h"
#include "kernel/pidns.h"
#include "fs/fs.h"
#include "errno.h"
#include "lib/string.h"
#include "lib/printk.h"
#include "mm/slab.h"
#include <stdint.h>
#include <stddef.h>

#define CG_MAX 64
#define CGNS_MAX 64
#define CGDEV_MAX 32
typedef struct {
    char type;       /* 'c', 'b' or 'a' */
    int major;       /* -1 == * */
    int minor;
    int perm;        /* r=4 w=2 m=1 */
} cgdev_rule_t;

typedef struct {
    int used;
    uint32_t id;
    uint32_t parent;
    char name[64];
    int clone_children;
    int notify_on_release;
    char release_agent[128];
    uint32_t cpu_shares;
    uint64_t memory_limit;
    uint64_t mem_charged_pages;
    int frozen;
    uint32_t cpuset_cpus;
    uint32_t cpuset_mems;
    int dev_count;
    cgdev_rule_t dev_rules[CGDEV_MAX];
} cg_node_t;

typedef struct {
    int used;
    uint32_t id;
    uint32_t parent_ns;
    uint32_t root_cg;
} cgns_entry_t;

static cg_node_t cg_nodes[CG_MAX];
static int cg_ready;
static int g_cgfs_id = -1;
static uint32_t cg_next_id = 2;
static cgns_entry_t cgns_table[CGNS_MAX];
static uint32_t cgns_next_id = 0x52000001u;
static uint32_t cgns_root_id;

uint32_t cgroup_root_id(void)
{
    if (!cg_ready) {
        memset(cg_nodes, 0, sizeof(cg_nodes));
        cg_nodes[0].used = 1;
        cg_nodes[0].id = 1;
        cg_nodes[0].parent = 0;
        strcpy(cg_nodes[0].name, "/");
        cg_nodes[0].cpu_shares = 1024;
        cg_nodes[0].memory_limit = 0x7FFFFFFFFFFFFFFFULL;
        cg_nodes[0].cpuset_cpus = 1;
        cg_nodes[0].cpuset_mems = 1;
        cg_ready = 1;
    }
    return 1;
}

uint32_t cgroup_ns_root_id(void)
{
    if (!cgns_root_id) {
        cgroup_root_id();
        cgns_root_id = cgns_next_id++;
        cgns_table[0].used = 1;
        cgns_table[0].id = cgns_root_id;
        cgns_table[0].parent_ns = 0;
        cgns_table[0].root_cg = 1;
    }
    return cgns_root_id;
}

uint32_t cgroup_ns_create(uint32_t parent_ns, uint32_t root_cg)
{
    cgroup_ns_root_id();
    if (!root_cg || root_cg >= CG_MAX || !cg_nodes[root_cg].used)
        root_cg = 1;
    for (int i = 0; i < CGNS_MAX; i++) {
        if (!cgns_table[i].used) {
            cgns_table[i].used = 1;
            cgns_table[i].id = cgns_next_id++;
            cgns_table[i].parent_ns = parent_ns;
            cgns_table[i].root_cg = root_cg;
            return cgns_table[i].id;
        }
    }
    return cgns_root_id;
}

static uint32_t cgns_root_for(uint32_t id)
{
    for (int i = 0; i < CGNS_MAX; i++)
        if (cgns_table[i].used && cgns_table[i].id == id)
            return cgns_table[i].root_cg;
    return 1;
}

uint32_t cgroup_ns_root(uint32_t cgns_id)
{
    return cgns_root_for(cgns_id);
}

static cg_node_t *cg_find_base(uint32_t id)
{
    if (!cg_ready) cgroup_root_id();
    for (int i = 0; i < CG_MAX; i++)
        if (cg_nodes[i].used && cg_nodes[i].id == id)
            return &cg_nodes[i];
    return NULL;
}

static cg_node_t *cg_find_child(uint32_t parent, const char *name)
{
    for (int i = 0; i < CG_MAX; i++)
        if (cg_nodes[i].used && cg_nodes[i].parent == parent &&
            strcmp(cg_nodes[i].name, name) == 0)
            return &cg_nodes[i];
    return NULL;
}

static cg_node_t *cg_lookup_rel(uint32_t root, const char *path)
{
    cg_node_t *cur = cg_find_base(root);
    if (!cur) return NULL;
    const char *p = path;
    while (*p == '/') p++;
    while (*p) {
        char comp[64];
        int n = 0;
        while (*p && *p != '/') {
            if (n >= 63) return NULL;
            if (p[0] == '.' && p[1] == '.' && (p[2] == '/' || p[2] == 0))
                return NULL;
            comp[n++] = *p++;
        }
        comp[n] = 0;
        while (*p == '/') p++;
        if (n == 0) continue;
        cg_node_t *ch = cg_find_child(cur->id, comp);
        if (!ch) return NULL;
        cur = ch;
    }
    return cur;
}

static int cg_has_children(uint32_t id)
{
    for (int i = 0; i < CG_MAX; i++)
        if (cg_nodes[i].used && cg_nodes[i].parent == id)
            return 1;
    return 0;
}

static int cg_has_tasks(uint32_t id)
{
    int found = 0;
    unsigned long tl_flags = tasklist_lock_irqsave();
    list_head_t *pos, *tl = task_list_head();
    list_for_each(pos, tl) {
        task_struct_t *t = list_entry(pos, task_struct_t, task_list);
        if (t->pid != 0 && t->cgroup_id == id) { found = 1; break; }
    }
    tasklist_unlock_irqrestore(tl_flags);
    return found;
}

/* ---- small string helpers ---- */
typedef struct { char *data; size_t len, cap; int oom; } cgbuf_t;
static void cg_reserve(cgbuf_t *b, size_t extra)
{
    if (b->oom) return;
    if (b->len + extra + 1 <= b->cap) return;
    size_t ncap = b->cap ? b->cap : 128;
    while (ncap < b->len + extra + 1) ncap *= 2;
    char *nd = (char *)kalloc(ncap);
    if (!nd) { b->oom = 1; return; }
    if (b->data && b->len) memcpy(nd, b->data, b->len);
    if (b->data) kfree(b->data);
    b->data = nd; b->cap = ncap;
}
static void cg_puts(cgbuf_t *b, const char *s)
{
    size_t n = strlen(s);
    cg_reserve(b, n);
    if (b->oom) return;
    memcpy(b->data + b->len, s, n);
    b->len += n; b->data[b->len] = 0;
}
static void cg_putu(cgbuf_t *b, uint64_t v)
{
    char tmp[24]; int n = 0;
    if (v == 0) { cg_puts(b, "0"); return; }
    while (v && n < 20) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
    char out[24];
    for (int i = 0; i < n; i++) out[i] = tmp[n - 1 - i];
    out[n] = 0; cg_puts(b, out);
}
static uint64_t cg_parse_u64(const char *s)
{
    uint64_t v = 0;
    while (*s >= '0' && *s <= '9') { v = v * 10 + (uint64_t)(*s - '0'); s++; }
    return v;
}

/* ---- file types ---- */
enum {
    CG_FILE_TASKS = 1,
    CG_FILE_PROCS,
    CG_FILE_CLONE_CHILDREN,
    CG_FILE_NOTIFY,
    CG_FILE_RELEASE_AGENT,
    CG_FILE_CPU_SHARES,
    CG_FILE_MEM_LIMIT,
    CG_FILE_MEM_USAGE,
    CG_FILE_FREEZER,
    CG_FILE_CPUSET_CPUS,
    CG_FILE_CPUSET_MEMS,
    CG_FILE_CPUSET_EFF_CPUS,
    CG_FILE_CPUSET_EFF_MEMS,
    CG_FILE_DEV_ALLOW,
    CG_FILE_DEV_DENY,
    CG_FILE_DEV_LIST,
};

typedef struct {
    uint32_t node;
    int ftype;
    int is_dir;
    char *data;
    uint32_t len, off;
    int dirpos;
} cgfile_t;

static int cg_file_type(const char *name)
{
    if (!strcmp(name, "tasks")) return CG_FILE_TASKS;
    if (!strcmp(name, "cgroup.procs")) return CG_FILE_PROCS;
    if (!strcmp(name, "cgroup.clone_children")) return CG_FILE_CLONE_CHILDREN;
    if (!strcmp(name, "notify_on_release")) return CG_FILE_NOTIFY;
    if (!strcmp(name, "release_agent")) return CG_FILE_RELEASE_AGENT;
    if (!strcmp(name, "cpu.shares")) return CG_FILE_CPU_SHARES;
    if (!strcmp(name, "memory.limit_in_bytes")) return CG_FILE_MEM_LIMIT;
    if (!strcmp(name, "memory.usage_in_bytes")) return CG_FILE_MEM_USAGE;
    if (!strcmp(name, "freezer.state")) return CG_FILE_FREEZER;
    if (!strcmp(name, "cpuset.cpus")) return CG_FILE_CPUSET_CPUS;
    if (!strcmp(name, "cpuset.mems")) return CG_FILE_CPUSET_MEMS;
    if (!strcmp(name, "cpuset.effective_cpus")) return CG_FILE_CPUSET_EFF_CPUS;
    if (!strcmp(name, "cpuset.effective_mems")) return CG_FILE_CPUSET_EFF_MEMS;
    if (!strcmp(name, "devices.allow")) return CG_FILE_DEV_ALLOW;
    if (!strcmp(name, "devices.deny")) return CG_FILE_DEV_DENY;
    if (!strcmp(name, "devices.list")) return CG_FILE_DEV_LIST;
    return 0;
}

static const char *cg_file_name(int t)
{
    switch (t) {
    case CG_FILE_TASKS: return "tasks";
    case CG_FILE_PROCS: return "cgroup.procs";
    case CG_FILE_CLONE_CHILDREN: return "cgroup.clone_children";
    case CG_FILE_NOTIFY: return "notify_on_release";
    case CG_FILE_RELEASE_AGENT: return "release_agent";
    case CG_FILE_CPU_SHARES: return "cpu.shares";
    case CG_FILE_MEM_LIMIT: return "memory.limit_in_bytes";
    case CG_FILE_MEM_USAGE: return "memory.usage_in_bytes";
    case CG_FILE_FREEZER: return "freezer.state";
    case CG_FILE_CPUSET_CPUS: return "cpuset.cpus";
    case CG_FILE_CPUSET_MEMS: return "cpuset.mems";
    case CG_FILE_CPUSET_EFF_CPUS: return "cpuset.effective_cpus";
    case CG_FILE_CPUSET_EFF_MEMS: return "cpuset.effective_mems";
    case CG_FILE_DEV_ALLOW: return "devices.allow";
    case CG_FILE_DEV_DENY: return "devices.deny";
    case CG_FILE_DEV_LIST: return "devices.list";
    }
    return "";
}

static int cg_generate(cg_node_t *n, int ftype, cgbuf_t *b)
{
    switch (ftype) {
    case CG_FILE_TASKS:
    case CG_FILE_PROCS: {
        /* Snapshot ids under the tasklist lock, then format outside it:
         * cg_putu/cg_reserve may kalloc (allocator lock must not nest inside
         * the tasklist lock). */
        uint32_t ids[512];
        int nids = 0;
        unsigned long tl_flags = tasklist_lock_irqsave();
        list_head_t *pos, *tl = task_list_head();
        list_for_each(pos, tl) {
            task_struct_t *t = list_entry(pos, task_struct_t, task_list);
            if (t->pid == 0 || t->cgroup_id != n->id) continue;
            if (ftype == CG_FILE_PROCS && t->pid != t->tgid) continue;
            uint32_t nr = pidns_nr_in(t, current->pid_ns);
            if (!nr) continue;
            if (ftype == CG_FILE_PROCS)
                nr = pidns_tgid_in(t, current->pid_ns);
            if (!nr) continue;
            if (nids < 512)
                ids[nids++] = nr;
        }
        tasklist_unlock_irqrestore(tl_flags);
        for (int i = 0; i < nids; i++) {
            cg_putu(b, ids[i]); cg_puts(b, "\n");
        }
        return 0;
    }
    case CG_FILE_CLONE_CHILDREN:
        cg_puts(b, n->clone_children ? "1\n" : "0\n"); return 0;
    case CG_FILE_NOTIFY:
        cg_puts(b, n->notify_on_release ? "1\n" : "0\n"); return 0;
    case CG_FILE_RELEASE_AGENT:
        if (n->parent == 0) { cg_puts(b, n->release_agent); cg_puts(b, "\n"); }
        return 0;
    case CG_FILE_CPU_SHARES:
        cg_putu(b, n->cpu_shares); cg_puts(b, "\n"); return 0;
    case CG_FILE_MEM_LIMIT:
        cg_putu(b, n->memory_limit); cg_puts(b, "\n"); return 0;
    case CG_FILE_MEM_USAGE:
        cg_putu(b, n->mem_charged_pages * 4096ULL); cg_puts(b, "\n"); return 0;
    case CG_FILE_FREEZER:
        cg_puts(b, n->frozen ? "FROZEN\n" : "THAWED\n"); return 0;
    case CG_FILE_CPUSET_CPUS:
    case CG_FILE_CPUSET_EFF_CPUS:
        cg_puts(b, (n->cpuset_cpus & 1) ? "0\n" : "\n"); return 0;
    case CG_FILE_CPUSET_MEMS:
    case CG_FILE_CPUSET_EFF_MEMS:
        cg_puts(b, (n->cpuset_mems & 1) ? "0\n" : "\n"); return 0;
    case CG_FILE_DEV_ALLOW:
    case CG_FILE_DEV_DENY:
        return 0;
    case CG_FILE_DEV_LIST: {
        for (int i = 0; i < n->dev_count; i++) {
            cgdev_rule_t *r = &n->dev_rules[i];
            char ch[2] = { r->type, 0 };
            cg_puts(b, ch); cg_puts(b, " ");
            if (r->major < 0) cg_puts(b, "*:* ");
            else {
                cg_putu(b, (uint64_t)r->major); cg_puts(b, ":");
                cg_putu(b, (uint64_t)r->minor); cg_puts(b, " ");
            }
            if (r->perm & 4) cg_puts(b, "r");
            if (r->perm & 2) cg_puts(b, "w");
            if (r->perm & 1) cg_puts(b, "m");
            cg_puts(b, "\n");
        }
        return 0;
    }
    }
    return -1;
}

int cgroup_mem_charge(task_struct_t *t)
{
    if (!t) return 0;
    cg_node_t *n = cg_find_base(t->cgroup_id ? t->cgroup_id : 1);
    if (!n) return 0;
    if (!(n->cpuset_mems & 1)) return -ENOMEM;
    if (n->memory_limit != 0x7FFFFFFFFFFFFFFFULL &&
        (n->mem_charged_pages + 1) * 4096ULL > n->memory_limit)
        return -ENOMEM;
    n->mem_charged_pages++;
    t->cg_mem_pages++;
    return 0;
}

void cgroup_mem_uncharge(task_struct_t *t)
{
    if (!t || !t->cg_mem_pages) return;
    cg_node_t *n = cg_find_base(t->cgroup_id ? t->cgroup_id : 1);
    if (n) {
        if (n->mem_charged_pages >= t->cg_mem_pages)
            n->mem_charged_pages -= t->cg_mem_pages;
        else
            n->mem_charged_pages = 0;
    }
    t->cg_mem_pages = 0;
}

int cgroup_task_frozen(task_struct_t *t)
{
    if (!t || !cg_ready) return 0;
    cg_node_t *n = cg_find_base(t->cgroup_id ? t->cgroup_id : 1);
    return n ? n->frozen : 0;
}

int cgroup_task_cpus_allowed(task_struct_t *t)
{
    if (!t || !cg_ready) return 1;
    cg_node_t *n = cg_find_base(t->cgroup_id ? t->cgroup_id : 1);
    return n ? (n->cpuset_cpus & 1) != 0 : 1;
}

uint32_t cgroup_task_cpu_shares(task_struct_t *t)
{
    if (!t || !cg_ready) return 1024;
    cg_node_t *n = cg_find_base(t->cgroup_id ? t->cgroup_id : 1);
    uint32_t s = n ? n->cpu_shares : 1024;
    if (s < 2) s = 2;
    if (s > 262144) s = 262144;
    return s;
}

int cgroup_task_mems_allowed(task_struct_t *t)
{
    if (!t || !cg_ready) return 1;
    cg_node_t *n = cg_find_base(t->cgroup_id ? t->cgroup_id : 1);
    return n ? (n->cpuset_mems & 1) != 0 : 1;
}

int cgroup_device_check(char type, int major, int minor, int perm)
{
    if (!current || !cg_ready) return 1;
    cg_node_t *n = cg_find_base(current->cgroup_id ? current->cgroup_id : 1);
    if (!n) return 1;
    for (int i = n->dev_count - 1; i >= 0; i--) {
        cgdev_rule_t *r = &n->dev_rules[i];
        if (r->type != 'a' && r->type != type) continue;
        if (r->major >= 0 && r->major != major) continue;
        if (r->minor >= 0 && r->minor != minor) continue;
        if ((r->perm & perm) != perm) continue;
        return (r->perm & 0x100) ? 1 : 0;
    }
    return 1;
}

static int cgfs_mount(int dev_id, int part_id, void **fs_private)
{
    (void)dev_id; (void)part_id;
    uint32_t ns = (current && current->ns) ? current->ns->cgroup_ns : 0;
    *fs_private = (void *)(uintptr_t)cgroup_ns_root(ns);
    return 0;
}
static int cgfs_unmount(void *fs_private) { (void)fs_private; return 0; }

static int cg_split(const char *path, uint32_t root, uint32_t *parent,
                    char *leaf, size_t leafsz)
{
    const char *p = path;
    while (*p == '/') p++;
    if (!*p) { *parent = 0; leaf[0] = 0; return 0; }
    char clean[256]; size_t n = strlen(p);
    if (n >= sizeof(clean)) return -1;
    memcpy(clean, p, n + 1);
    char *slash = strrchr(clean, '/');
    if (slash) {
        *slash = 0;
        cg_node_t *pn = cg_lookup_rel(root, clean);
        if (!pn) return -1;
        *parent = pn->id;
        strncpy(leaf, slash + 1, leafsz - 1); leaf[leafsz - 1] = 0;
    } else {
        *parent = root;
        strncpy(leaf, clean, leafsz - 1); leaf[leafsz - 1] = 0;
    }
    return 0;
}

static int cgfs_open(void *fs_private, const char *path, int flags,
                     uint32_t mode, void **file_private)
{
    (void)mode;
    uint32_t root = (uint32_t)(uintptr_t)fs_private;
    if (!root) root = 1;
    const char *p = path;
    while (*p == '/') p++;

    cgfile_t *f = (cgfile_t *)kalloc(sizeof(cgfile_t));
    if (!f) return -1;
    memset(f, 0, sizeof(*f));

    if (!*p) {
        f->node = root; f->is_dir = 1; *file_private = f; return 0;
    }
    cg_node_t *dir = cg_lookup_rel(root, p);
    if (dir) {
        f->node = dir->id; f->is_dir = 1; *file_private = f; return 0;
    }
    uint32_t parent = 0; char leaf[64];
    if (cg_split(path, root, &parent, leaf, sizeof(leaf)) < 0 || !parent) {
        kfree(f); return -1;
    }
    cg_node_t *pn = cg_find_base(parent);
    int ft = cg_file_type(leaf);
    if (!pn || !ft) { kfree(f); return -1; }
    f->node = parent; f->ftype = ft;
    if (ft == CG_FILE_RELEASE_AGENT && pn->parent != 0) {
        /* only the cgroup root has release_agent */
        if (pn->id != root) { kfree(f); return -1; }
    }
    cgbuf_t b = {0};
    if (cg_generate(pn, ft, &b) < 0 || b.oom) {
        if (b.data) kfree(b.data);
        kfree(f); return -1;
    }
    f->data = b.data; f->len = (uint32_t)b.len; f->off = 0;
    *file_private = f;
    return 0;
}

static int cgfs_close(void *fp)
{
    cgfile_t *f = (cgfile_t *)fp;
    if (!f) return 0;
    if (f->data) kfree(f->data);
    kfree(f);
    return 0;
}

static int cgfs_read(void *fp, void *buf, size_t count)
{
    cgfile_t *f = (cgfile_t *)fp;
    if (!f || f->is_dir || !f->data) return f && f->is_dir ? -EISDIR : -1;
    if (f->off >= f->len) return 0;
    size_t n = f->len - f->off;
    if (n > count) n = count;
    memcpy(buf, f->data + f->off, n);
    f->off += (uint32_t)n;
    return (int)n;
}

static int cgfs_write(void *fp, const void *buf, size_t count)
{
    cgfile_t *f = (cgfile_t *)fp;
    if (!f || f->is_dir) return -1;
    cg_node_t *n = cg_find_base(f->node);
    if (!n) return -1;
    char tmp[256];
    size_t ncopy = count < sizeof(tmp) - 1 ? count : sizeof(tmp) - 1;
    memcpy(tmp, buf, ncopy); tmp[ncopy] = 0;
    while (ncopy && (tmp[ncopy - 1] == '\n' || tmp[ncopy - 1] == '\r' ||
                     tmp[ncopy - 1] == ' ' || tmp[ncopy - 1] == '\t'))
        tmp[--ncopy] = 0;

    if (f->ftype == CG_FILE_TASKS || f->ftype == CG_FILE_PROCS) {
        char *s = tmp;
        while (*s) {
            while (*s == ' ' || *s == '\t' || *s == '\n') s++;
            if (!*s) break;
            uint64_t v = 0;
            while (*s >= '0' && *s <= '9') { v = v * 10 + (uint64_t)(*s - '0'); s++; }
            if (!v) return -EINVAL;
            if (f->ftype == CG_FILE_TASKS) {
                task_struct_t *t = pidns_find_tid(current->pid_ns, (int)v);
                if (!t) return -ESRCH;
                t->cgroup_id = n->id;
            } else {
                task_struct_t *leader = pidns_find_tgid(current->pid_ns, (int)v);
                if (!leader) return -ESRCH;
                unsigned long tl_flags = tasklist_lock_irqsave();
                list_head_t *pos, *tl = task_list_head();
                list_for_each(pos, tl) {
                    task_struct_t *t = list_entry(pos, task_struct_t, task_list);
                    if (t->pid != 0 && t->tgid == leader->tgid)
                        t->cgroup_id = n->id;
                }
                tasklist_unlock_irqrestore(tl_flags);
            }
        }
        return (int)count;
    }
    if (f->ftype == CG_FILE_CLONE_CHILDREN) { n->clone_children = (int)cg_parse_u64(tmp) ? 1 : 0; return (int)count; }
    if (f->ftype == CG_FILE_NOTIFY) { n->notify_on_release = (int)cg_parse_u64(tmp) ? 1 : 0; return (int)count; }
    if (f->ftype == CG_FILE_RELEASE_AGENT) {
        if (n->id != ((current->ns && current->ns->cgroup_ns) ? cgroup_ns_root(current->ns->cgroup_ns) : 1))
            return -EACCES;
        strncpy(n->release_agent, tmp, sizeof(n->release_agent) - 1);
        n->release_agent[sizeof(n->release_agent) - 1] = 0;
        return (int)count;
    }
    if (f->ftype == CG_FILE_CPU_SHARES) {
        uint64_t v = cg_parse_u64(tmp);
        if (v < 2 || v > 262144) return -EINVAL;
        n->cpu_shares = (uint32_t)v; return (int)count;
    }
    if (f->ftype == CG_FILE_MEM_LIMIT) { n->memory_limit = cg_parse_u64(tmp); return (int)count; }
    if (f->ftype == CG_FILE_DEV_ALLOW || f->ftype == CG_FILE_DEV_DENY) {
        if (n->dev_count >= CGDEV_MAX) return -ENOSPC;
        cgdev_rule_t r; memset(&r, 0, sizeof(r));
        r.type = tmp[0];
        r.major = -1; r.minor = -1; r.perm = 0;
        if (r.type == 'a') {
            r.perm = 7;
        } else if (r.type == 'c' || r.type == 'b') {
            char *p2 = tmp + 1;
            while (*p2 == ' ') p2++;
            if (*p2 == '*') { p2++; if (*p2 == ':') p2++; if (*p2 == '*') p2++; }
            else {
                int maj = 0, min = 0;
                while (*p2 >= '0' && *p2 <= '9') { maj = maj * 10 + (*p2 - '0'); p2++; }
                if (*p2 != ':') return -EINVAL;
                p2++;
                if (*p2 == '*') { p2++; }
                else {
                    while (*p2 >= '0' && *p2 <= '9') { min = min * 10 + (*p2 - '0'); p2++; }
                    r.minor = min;
                }
                r.major = maj;
            }
            while (*p2 == ' ') p2++;
            while (*p2 == 'r' || *p2 == 'w' || *p2 == 'm') {
                if (*p2 == 'r') r.perm |= 4;
                else if (*p2 == 'w') r.perm |= 2;
                else r.perm |= 1;
                p2++;
            }
        } else return -EINVAL;
        if (f->ftype == CG_FILE_DEV_ALLOW) r.perm |= 0x100;
        n->dev_rules[n->dev_count++] = r;
        return (int)count;
    }
    if (f->ftype == CG_FILE_CPUSET_CPUS || f->ftype == CG_FILE_CPUSET_MEMS) {
        uint32_t mask;
        if (tmp[0] == 0) mask = 0;
        else if (!strcmp(tmp, "0") || !strcmp(tmp, "0-0")) mask = 1;
        else return -EINVAL;
        if (f->ftype == CG_FILE_CPUSET_CPUS) n->cpuset_cpus = mask;
        else n->cpuset_mems = mask;
        return (int)count;
    }
    if (f->ftype == CG_FILE_FREEZER) {
        if (!strncmp(tmp, "FROZEN", 6)) {
            n->frozen = 1;
            unsigned long tl_flags = tasklist_lock_irqsave();
            list_head_t *pos, *tl = task_list_head();
            list_for_each(pos, tl) {
                task_struct_t *t = list_entry(pos, task_struct_t, task_list);
                if (t->pid != 0 && t->cgroup_id == n->id)
                    t->wait_ticks = 0;
            }
            tasklist_unlock_irqrestore(tl_flags);
        } else if (!strncmp(tmp, "THAWED", 6)) {
            n->frozen = 0;
            unsigned long tl_flags = tasklist_lock_irqsave();
            list_head_t *pos, *tl = task_list_head();
            list_for_each(pos, tl) {
                task_struct_t *t = list_entry(pos, task_struct_t, task_list);
                if (t->pid != 0 && t->cgroup_id == n->id)
                    t->wait_ticks = 0;
            }
            tasklist_unlock_irqrestore(tl_flags);
        } else return -EINVAL;
        return (int)count;
    }
    return -EACCES;
}

static int cgfs_seek(void *fp, int64_t offset, int whence, int64_t *new_offset)
{
    cgfile_t *f = (cgfile_t *)fp;
    if (!f || f->is_dir) return -1;
    int64_t pos;
    if (whence == SEEK_SET) pos = offset;
    else if (whence == SEEK_CUR) pos = (int64_t)f->off + offset;
    else return -1;
    if (pos < 0) return -1;
    f->off = (uint32_t)pos; *new_offset = pos; return 0;
}

static int cgfs_readdir(void *fp, dirent_t *d)
{
    cgfile_t *f = (cgfile_t *)fp;
    if (!f || !f->is_dir) return -1;
    int pos = f->dirpos;
    for (int i = 0; i < CG_MAX; i++) {
        if (cg_nodes[i].used && cg_nodes[i].parent == f->node) {
            if (pos-- == 0) {
                strncpy(d->name, cg_nodes[i].name, 255); d->name[255] = 0;
                d->inode = cg_nodes[i].id + 1000; d->type = DT_DIR;
                f->dirpos++;
                return 1;
            }
        }
    }
    static const int files[] = {
        CG_FILE_TASKS, CG_FILE_PROCS, CG_FILE_CLONE_CHILDREN, CG_FILE_NOTIFY,
        CG_FILE_RELEASE_AGENT, CG_FILE_CPU_SHARES, CG_FILE_MEM_LIMIT,
        CG_FILE_MEM_USAGE
    };
    int nf = (int)(sizeof(files) / sizeof(files[0]));
    for (int i = 0; i < nf; i++) {
        if (files[i] == CG_FILE_RELEASE_AGENT && f->node !=
            ((current->ns && current->ns->cgroup_ns) ? cgroup_ns_root(current->ns->cgroup_ns) : 1))
            continue;
        if (pos-- == 0) {
            strncpy(d->name, cg_file_name(files[i]), 255); d->name[255] = 0;
            d->inode = 2000 + (uint32_t)i; d->type = DT_REG;
            f->dirpos++;
            return 1;
        }
    }
    return 0;
}

static int cgfs_stat(void *fs_private, const char *path, stat_t *st)
{
    uint32_t root = (uint32_t)(uintptr_t)fs_private;
    if (!root) root = 1;
    memset(st, 0, sizeof(*st));
    const char *p = path;
    while (*p == '/') p++;
    cg_node_t *n = *p ? cg_lookup_rel(root, p) : cg_find_base(root);
    if (n) {
        st->type = DT_DIR; st->inode = n->id + 1000; st->mode = 0755;
        return 0;
    }
    uint32_t parent = 0; char leaf[64];
    if (cg_split(path, root, &parent, leaf, sizeof(leaf)) < 0 || !parent) return -1;
    int ft = cg_file_type(leaf);
    if (!ft || !cg_find_base(parent)) return -1;
    st->type = DT_REG; st->inode = 2000 + (uint32_t)ft;
    st->mode = (ft == CG_FILE_TASKS || ft == CG_FILE_PROCS ||
                ft == CG_FILE_CPU_SHARES || ft == CG_FILE_MEM_LIMIT ||
                ft == CG_FILE_CLONE_CHILDREN || ft == CG_FILE_NOTIFY ||
                ft == CG_FILE_RELEASE_AGENT || ft == CG_FILE_FREEZER ||
                ft == CG_FILE_CPUSET_CPUS || ft == CG_FILE_CPUSET_MEMS ||
                ft == CG_FILE_DEV_ALLOW || ft == CG_FILE_DEV_DENY) ? 0644 : 0444;
    return 0;
}

static int cgfs_fstat(void *fp, stat_t *st)
{
    cgfile_t *f = (cgfile_t *)fp;
    if (!f) return -1;
    memset(st, 0, sizeof(*st));
    if (f->is_dir) { st->type = DT_DIR; st->mode = 0755; st->inode = f->node + 1000; }
    else { st->type = DT_REG; st->mode = 0644; st->inode = 2000 + (uint32_t)f->ftype; st->size = f->len; }
    return 0;
}

static int cgfs_mkdir(void *fs_private, const char *path, uint32_t mode)
{
    (void)mode;
    uint32_t root = (uint32_t)(uintptr_t)fs_private;
    if (!root) root = 1;
    uint32_t parent = 0; char leaf[64];
    if (cg_split(path, root, &parent, leaf, sizeof(leaf)) < 0 || !parent || !leaf[0])
        return -EINVAL;
    cg_node_t *pn = cg_find_base(parent);
    if (!pn) return -ENOENT;
    if (cg_find_child(parent, leaf)) return -EEXIST;
    for (int i = 0; i < CG_MAX; i++) {
        if (!cg_nodes[i].used) {
            memset(&cg_nodes[i], 0, sizeof(cg_nodes[i]));
            cg_nodes[i].used = 1;
            cg_nodes[i].id = cg_next_id++;
            cg_nodes[i].parent = parent;
            strncpy(cg_nodes[i].name, leaf, sizeof(cg_nodes[i].name) - 1);
            cg_nodes[i].cpu_shares = 1024;
            cg_nodes[i].memory_limit = pn->memory_limit;
            cg_nodes[i].cpuset_cpus = pn->cpuset_cpus;
            cg_nodes[i].cpuset_mems = pn->cpuset_mems;
            cg_nodes[i].dev_count = pn->dev_count;
            memcpy(cg_nodes[i].dev_rules, pn->dev_rules, sizeof(pn->dev_rules));
            return 0;
        }
    }
    return -ENOSPC;
}

static int cgfs_rmdir(void *fs_private, const char *path)
{
    uint32_t root = (uint32_t)(uintptr_t)fs_private;
    if (!root) root = 1;
    cg_node_t *n = cg_lookup_rel(root, path);
    if (!n) return -ENOENT;
    if (n->id == root || n->id == 1) return -EBUSY;
    if (cg_has_children(n->id) || cg_has_tasks(n->id)) return -EBUSY;
    memset(n, 0, sizeof(*n));
    return 0;
}

static int cgfs_rename(void *fs_private, const char *oldp, const char *newp)
{
    (void)fs_private; (void)oldp; (void)newp;
    return -EINVAL;
}
static int cgfs_unlink(void *fs_private, const char *path)
{
    (void)fs_private; (void)path;
    return -EACCES;
}
static int cgfs_truncate(void *fp, uint32_t length)
{
    (void)fp; (void)length; return -1;
}
static int cgfs_ioctl(void *fp, uint32_t cmd, uint32_t arg)
{
    (void)fp; (void)cmd; (void)arg; return -ENOTTY;
}

static fs_ops_t cgfs_ops = {
    .mount = cgfs_mount, .unmount = cgfs_unmount,
    .open = cgfs_open, .close = cgfs_close,
    .read = cgfs_read, .write = cgfs_write, .seek = cgfs_seek,
    .truncate = cgfs_truncate, .ioctl = cgfs_ioctl, .readdir = cgfs_readdir,
    .mkdir = cgfs_mkdir, .rmdir = cgfs_rmdir, .unlink = cgfs_unlink,
    .rename = cgfs_rename, .stat = cgfs_stat, .fstat = cgfs_fstat,
};

int cgroup_fd_to_id(int fd, uint32_t *id)
{
    if (!current) return -EINVAL;
    open_file_t *of = fs_get_file(fd);
    if (!of) return -EBADF;
    if (g_cgfs_id < 0 || of->fs_id != g_cgfs_id) return -EINVAL;
    cgfile_t *f = (cgfile_t *)of->file_private;
    if (!f || !f->is_dir) return -ENOTDIR;
    if (id) *id = f->node;
    return 0;
}

void cgroup_init(void)
{
    cgroup_root_id();
    cgroup_ns_root_id();
    g_cgfs_id = register_pseudo_filesystem("cgroup", &cgfs_ops);
    if (g_cgfs_id < 0)
        printk("[cgroup] failed to register cgroup filesystem\n");
    else
        printk("[cgroup] filesystem type registered\n");
}
