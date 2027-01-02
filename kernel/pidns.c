/* ============================================================================
 * PID namespace translation
 *
 * Every task stores its PID/TGID number in its own PID namespace and in each
 * ancestor namespace (up to PID_NS_MAX_DEPTH).  The global task->pid/tgid
 * remains the root-namespace number, so existing scheduler/ID machinery keeps
 * working; user-visible APIs translate through these tables.
 * ============================================================================ */

#include "kernel/pidns.h"
#include "kernel/sched.h"
#include "kernel/process.h"
#include "lib/string.h"
#include "kernel/signal.h"
#include "kernel/spinlock.h"
#include "kernel/lockdep.h"

#define PIDNS_MAX 64
#define PIDNS_MAX_DEPTH 8

typedef struct {
    uint32_t id;
    uint32_t parent;
    uint32_t next_nr;
    int used;
    int dead;
} pidns_entry_t;

static pidns_entry_t pidns_table[PIDNS_MAX];
static uint32_t next_pidns_id = 0x51000001u;
static uint32_t root_pidns_id;
static spinlock_t pidns_lock = SPINLOCK_INITIALIZER("pidns", LOCK_CLASS_PIDNS);

uint32_t pidns_root_id(void)
{
    if (!root_pidns_id) {
        unsigned long flags = spin_lock_irqsave(&pidns_lock);
        if (!root_pidns_id) {
            uint32_t id = next_pidns_id++;
            pidns_table[0].used = 1;
            pidns_table[0].id = id;
            pidns_table[0].parent = 0;
            pidns_table[0].next_nr = 1;
            root_pidns_id = id;   /* publish after table entry is initialized */
        }
        spin_unlock_irqrestore(&pidns_lock, flags);
    }
    return root_pidns_id;
}

uint32_t pidns_create(uint32_t parent_ns)
{
    pidns_root_id();
    unsigned long flags = spin_lock_irqsave(&pidns_lock);
    for (int i = 0; i < PIDNS_MAX; i++) {
        if (!pidns_table[i].used) {
            pidns_table[i].used = 1;
            pidns_table[i].id = next_pidns_id++;
            pidns_table[i].parent = parent_ns;
            pidns_table[i].next_nr = 1;
            uint32_t id = pidns_table[i].id;
            spin_unlock_irqrestore(&pidns_lock, flags);
            return id;
        }
    }
    spin_unlock_irqrestore(&pidns_lock, flags);
    return 0;
}

static uint32_t pidns_parent(uint32_t ns)
{
    unsigned long flags = spin_lock_irqsave(&pidns_lock);
    uint32_t parent = 0;
    for (int i = 0; i < PIDNS_MAX; i++)
        if (pidns_table[i].used && pidns_table[i].id == ns) {
            parent = pidns_table[i].parent;
            break;
        }
    spin_unlock_irqrestore(&pidns_lock, flags);
    return parent;
}

int pidns_is_ancestor(uint32_t anc_ns, uint32_t ns)
{
    uint32_t root = pidns_root_id();
    if (anc_ns == root) return 1;
    for (int depth = 0; depth < 128; depth++) {
        if (ns == anc_ns) return 1;
        if (ns == root || ns == 0) return 0;
        uint32_t p = pidns_parent(ns);
        if (!p || p == ns) return 0;
        ns = p;
    }
    return 0;
}

static uint32_t pidns_alloc_nr(uint32_t ns)
{
    unsigned long flags = spin_lock_irqsave(&pidns_lock);
    uint32_t nr = 1;
    for (int i = 0; i < PIDNS_MAX; i++) {
        if (pidns_table[i].used && pidns_table[i].id == ns) {
            nr = pidns_table[i].next_nr++;
            break;
        }
    }
    spin_unlock_irqrestore(&pidns_lock, flags);
    return nr;
}

void pidns_init_task(task_struct_t *t)
{
    uint32_t root = pidns_root_id();
    t->pid_ns = root;
    t->pid_ns_depth = 1;
    t->pid_ns_ids[0] = root;
    t->pid_nrs[0] = t->pid;
    t->tgid_nrs[0] = t->tgid ? t->tgid : t->pid;
}

static int build_ns_chain(uint32_t own_ns, uint32_t out_ids[PIDNS_MAX_DEPTH])
{
    uint32_t root = pidns_root_id();
    int d = 0;
    uint32_t ns = own_ns;
    if (ns == 0) ns = root;
    while (d < PIDNS_MAX_DEPTH) {
        out_ids[d++] = ns;
        if (ns == root) break;
        uint32_t p = pidns_parent(ns);
        if (!p || p == ns) {
            if (d < PIDNS_MAX_DEPTH) out_ids[d++] = root;
            break;
        }
        ns = p;
    }
    return d;
}

void pidns_init_child_tids(task_struct_t *child, task_struct_t *parent,
                           uint32_t clone_flags, const uint32_t *tids,
                           int ntids)
{
    uint32_t root = pidns_root_id();
    uint32_t cns = (child->ns && child->ns->pid_ns) ? child->ns->pid_ns : root;
    uint32_t ids[PIDNS_MAX_DEPTH];
    int d;

    if (cns == parent->pid_ns && parent->pid_ns_depth > 0) {
        d = parent->pid_ns_depth;
        for (int i = 0; i < d && i < PIDNS_MAX_DEPTH; i++)
            ids[i] = parent->pid_ns_ids[i];
    } else {
        d = build_ns_chain(cns, ids);
    }
    if (d > PIDNS_MAX_DEPTH) d = PIDNS_MAX_DEPTH;
    if (d <= 0) { ids[0] = root; d = 1; }

    child->pid_ns = cns;
    child->pid_ns_depth = (uint8_t)d;
    for (int i = 0; i < d; i++) {
        uint32_t nr;
        int requested = (i < ntids && tids);
        if (requested) nr = tids[i];
        else if (ids[i] == root) nr = child->pid;
        else nr = pidns_alloc_nr(ids[i]);

        if (requested) {
            if (ids[i] == root) {
                child->pid = nr;
                sched_reserve_pid(nr);
            } else {
                unsigned long pflags = spin_lock_irqsave(&pidns_lock);
                for (int k = 0; k < PIDNS_MAX; k++)
                    if (pidns_table[k].used && pidns_table[k].id == ids[i] &&
                        pidns_table[k].next_nr <= nr)
                        pidns_table[k].next_nr = nr + 1;
                spin_unlock_irqrestore(&pidns_lock, pflags);
            }
        }
        child->pid_ns_ids[i] = ids[i];
        child->pid_nrs[i] = nr;
        if (clone_flags & CLONE_THREAD) {
            uint32_t tg = pidns_tgid_in(parent, ids[i]);
            child->tgid_nrs[i] = tg ? tg : nr;
        } else {
            child->tgid_nrs[i] = nr;
        }
    }
    if (ntids > 0 && tids && ids[d - 1] == root && !(clone_flags & CLONE_THREAD))
        child->tgid = child->pid;
    for (int i = d; i < PIDNS_MAX_DEPTH; i++) {
        child->pid_ns_ids[i] = 0;
        child->pid_nrs[i] = 0;
        child->tgid_nrs[i] = 0;
    }
}

void pidns_init_child(task_struct_t *child, task_struct_t *parent,
                      uint32_t clone_flags)
{
    pidns_init_child_tids(child, parent, clone_flags, NULL, 0);
}

uint32_t pidns_nr_in(task_struct_t *t, uint32_t ns)
{
    if (!t) return 0;
    uint32_t root = pidns_root_id();
    if (ns == root) return t->pid;
    for (int i = 0; i < t->pid_ns_depth && i < PIDNS_MAX_DEPTH; i++)
        if (t->pid_ns_ids[i] == ns)
            return t->pid_nrs[i];
    return 0;
}

uint32_t pidns_tgid_in(task_struct_t *t, uint32_t ns)
{
    if (!t) return 0;
    uint32_t root = pidns_root_id();
    if (ns == root) return t->tgid ? t->tgid : t->pid;
    for (int i = 0; i < t->pid_ns_depth && i < PIDNS_MAX_DEPTH; i++)
        if (t->pid_ns_ids[i] == ns)
            return t->tgid_nrs[i];
    return 0;
}

uint32_t pidns_own_ns(task_struct_t *t)
{
    if (!t) return 0;
    return t->pid_ns ? t->pid_ns : pidns_root_id();
}

task_struct_t *pidns_find_tgid(uint32_t ns, int pid)
{
    if (pid <= 0) return NULL;
    uint32_t root = pidns_root_id();
    if (ns == root) {
        task_struct_t *t = find_task_by_pid((uint32_t)pid);
        if (t && t->tgid == (uint32_t)pid) return t;
        return NULL;
    }
    list_head_t *pos, *tl = task_list_head();
    task_struct_t *found = NULL;
    unsigned long flags = tasklist_lock_irqsave();
    list_for_each(pos, tl) {
        task_struct_t *t = list_entry(pos, task_struct_t, task_list);
        if (t->pid != 0 && t->pid == t->tgid &&
            pidns_tgid_in(t, ns) == (uint32_t)pid) {
            found = t;
            break;
        }
    }
    tasklist_unlock_irqrestore(flags);
    return found;
}

task_struct_t *pidns_find_tid(uint32_t ns, int tid)
{
    if (tid <= 0) return NULL;
    uint32_t root = pidns_root_id();
    if (ns == root) return find_task_by_pid((uint32_t)tid);
    list_head_t *pos, *tl = task_list_head();
    task_struct_t *found = NULL;
    unsigned long flags = tasklist_lock_irqsave();
    list_for_each(pos, tl) {
        task_struct_t *t = list_entry(pos, task_struct_t, task_list);
        if (t->pid != 0 && pidns_nr_in(t, ns) == (uint32_t)tid) {
            found = t;
            break;
        }
    }
    tasklist_unlock_irqrestore(flags);
    return found;
}


int pidns_is_dead(uint32_t ns)
{
    int dead = 0;
    unsigned long flags = spin_lock_irqsave(&pidns_lock);
    for (int i = 0; i < PIDNS_MAX; i++)
        if (pidns_table[i].used && pidns_table[i].id == ns) {
            dead = pidns_table[i].dead;
            break;
        }
    spin_unlock_irqrestore(&pidns_lock, flags);
    return dead;
}

void pidns_mark_dead(uint32_t ns)
{
    unsigned long flags = spin_lock_irqsave(&pidns_lock);
    for (int i = 0; i < PIDNS_MAX; i++)
        if (pidns_table[i].used && pidns_table[i].id == ns)
            pidns_table[i].dead = 1;
    spin_unlock_irqrestore(&pidns_lock, flags);
}

void pidns_kill_all(uint32_t ns, task_struct_t *except)
{
    uint32_t targets[1024];
    int n = 0;
    unsigned long flags = tasklist_lock_irqsave();
    list_head_t *pos, *tl = task_list_head();
    list_for_each(pos, tl) {
        task_struct_t *t = list_entry(pos, task_struct_t, task_list);
        if (!t || t == except || t->pid == 0 || t->state == TASK_ZOMBIE)
            continue;
        if (pidns_nr_in(t, ns) == 0)
            continue;
        if (n < 1024)
            targets[n++] = t->pid;
    }
    tasklist_unlock_irqrestore(flags);
    for (int i = 0; i < n; i++)
        (void)send_signal_info(targets[i], SIGKILL, NULL);
}
