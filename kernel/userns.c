/* User namespace identity and UID/GID mapping tables. */
#include "kernel/userns.h"
#include "kernel/sched.h"
#include "lib/string.h"
#include "errno.h"

#define UNS_MAX 32
#define UNS_MAP_MAX 5
#define UID_OVERFLOW 65534u

typedef struct {
    uint32_t inside_start;
    uint32_t outside_start;
    uint32_t len;
} userns_map_t;

typedef struct {
    int used;
    uint32_t id;
    uint32_t parent;
    uint32_t owner_uid, owner_gid;
    int uid_count, gid_count;
    userns_map_t uid_map[UNS_MAP_MAX];
    userns_map_t gid_map[UNS_MAP_MAX];
    int setgroups_allow; /* 1 allow, 0 deny */
} userns_t;

static userns_t uns_table[UNS_MAX];
static uint32_t next_uns_id = 0x53000001u;

uint32_t userns_root_id(void)
{
    if (!uns_table[0].used) {
        memset(uns_table, 0, sizeof(uns_table));
        uns_table[0].used = 1;
        uns_table[0].id = next_uns_id++;
        uns_table[0].parent = 0;
        uns_table[0].setgroups_allow = 1;
    }
    return uns_table[0].id;
}

static userns_t *uns_find(uint32_t id)
{
    if (!id) id = userns_root_id();
    for (int i = 0; i < UNS_MAX; i++)
        if (uns_table[i].used && uns_table[i].id == id)
            return &uns_table[i];
    return &uns_table[0];
}

uint32_t userns_create(uint32_t parent_ns, uint32_t uid, uint32_t gid)
{
    userns_root_id();
    userns_t *p = uns_find(parent_ns);
    for (int i = 0; i < UNS_MAX; i++) {
        if (!uns_table[i].used) {
            memset(&uns_table[i], 0, sizeof(uns_table[i]));
            uns_table[i].used = 1;
            uns_table[i].id = next_uns_id++;
            uns_table[i].parent = p->id;
            uns_table[i].owner_uid = uid;
            uns_table[i].owner_gid = gid;
            uns_table[i].setgroups_allow = 0;
            return uns_table[i].id;
        }
    }
    return p->id;
}

int userns_setgroups_allowed(uint32_t ns)
{
    return uns_find(ns)->setgroups_allow;
}
int userns_setgroups_set(uint32_t ns, int allow)
{
    uns_find(ns)->setgroups_allow = allow ? 1 : 0;
    return 0;
}

static uint32_t map_out(const userns_t *u, const userns_map_t *m, int count,
                        uint32_t kid)
{
    for (int i = 0; i < count; i++) {
        if (kid >= m[i].outside_start &&
            kid - m[i].outside_start < m[i].len)
            return m[i].inside_start + (kid - m[i].outside_start);
    }
    return UID_OVERFLOW;
}

static uint32_t map_in(const userns_t *u, const userns_map_t *m, int count,
                       uint32_t inside)
{
    for (int i = 0; i < count; i++) {
        if (inside >= m[i].inside_start &&
            inside - m[i].inside_start < m[i].len)
            return m[i].outside_start + (inside - m[i].inside_start);
    }
    return UID_OVERFLOW;
}

uint32_t userns_uid_out(uint32_t ns, uint32_t kuid)
{
    userns_t *u = uns_find(ns);
    if (u == &uns_table[0]) return kuid;
    return map_out(u, u->uid_map, u->uid_count, kuid);
}
uint32_t userns_gid_out(uint32_t ns, uint32_t kgid)
{
    userns_t *u = uns_find(ns);
    if (u == &uns_table[0]) return kgid;
    return map_out(u, u->gid_map, u->gid_count, kgid);
}
uint32_t userns_uid_in(uint32_t ns, uint32_t uid)
{
    userns_t *u = uns_find(ns);
    if (u == &uns_table[0]) return uid;
    return map_in(u, u->uid_map, u->uid_count, uid);
}
uint32_t userns_gid_in(uint32_t ns, uint32_t gid)
{
    userns_t *u = uns_find(ns);
    if (u == &uns_table[0]) return gid;
    return map_in(u, u->gid_map, u->gid_count, gid);
}

void userns_grant_new_ns_caps(struct task_struct *t)
{
    if (!t) return;
    t->caps_set = 1;
    t->cap_eff[0] = 0xFFFFFFFFu; t->cap_eff[1] = 0xFFFFFFFFu;
    t->cap_prm[0] = 0xFFFFFFFFu; t->cap_prm[1] = 0xFFFFFFFFu;
    t->cap_inh[0] = 0xFFFFFFFFu; t->cap_inh[1] = 0xFFFFFFFFu;
}

static void app_str(char *buf, int cap, int *pos, const char *s)
{
    while (*s && *pos < cap - 1) buf[(*pos)++] = *s++;
}
static void app_num(char *buf, int cap, int *pos, uint32_t v)
{
    char t[16]; int n = 0;
    if (!v) { app_str(buf, cap, pos, "0"); return; }
    while (v) { t[n++] = (char)('0' + v % 10); v /= 10; }
    while (n && *pos < cap - 1) buf[(*pos)++] = t[--n];
}

int userns_map_format(uint32_t ns, int is_gid, char *buf, int cap)
{
    userns_t *u = uns_find(ns);
    if (u == &uns_table[0]) {
        if (cap < 3) return 0;
        strcpy(buf, "0 0 4294967295\n");
        return (int)strlen(buf);
    }
    int pos = 0;
    const userns_map_t *m = is_gid ? u->gid_map : u->uid_map;
    int count = is_gid ? u->gid_count : u->uid_count;
    for (int i = 0; i < count; i++) {
        app_num(buf, cap, &pos, m[i].inside_start); app_str(buf, cap, &pos, " ");
        app_num(buf, cap, &pos, m[i].outside_start); app_str(buf, cap, &pos, " ");
        app_num(buf, cap, &pos, m[i].len); app_str(buf, cap, &pos, "\n");
    }
    if (pos < cap) buf[pos] = 0;
    return pos;
}

int userns_map_write(uint32_t ns, int is_gid, const char *buf, int len)
{
    userns_t *u = uns_find(ns);
    if (u == &uns_table[0]) return -EPERM;
    if (len <= 0) return -EINVAL;
    const char *p = buf;
    const char *end = buf + len;
    userns_map_t tmp[UNS_MAP_MAX];
    int n = 0;
    while (p < end && n < UNS_MAP_MAX) {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n')) p++;
        if (p >= end) break;
        uint32_t vals[3] = {0, 0, 0};
        for (int k = 0; k < 3; k++) {
            if (p >= end || *p < '0' || *p > '9') return -EINVAL;
            while (p < end && *p >= '0' && *p <= '9') {
                vals[k] = vals[k] * 10 + (uint32_t)(*p - '0'); p++;
            }
            if (k < 2) { if (p >= end || *p != ' ') return -EINVAL; while (p < end && *p == ' ') p++; }
        }
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\r')) p++;
        if (p < end && *p != '\n') return -EINVAL;
        if (p < end && *p == '\n') p++;
        if (vals[2] == 0) return -EINVAL;
        if (vals[0] > 0xFFFFFFFFu - vals[2] || vals[1] > 0xFFFFFFFFu - vals[2])
            return -EINVAL;
        tmp[n++] = (userns_map_t){ vals[0], vals[1], vals[2] };
    }
    if (n == 0) return -EINVAL;
    /* An unprivileged writer may only map its own uid/gid. */
    if (current && !task_priv(current)) {
        uint32_t own = is_gid ? current->gid : current->uid;
        int ok = 0;
        for (int i = 0; i < n; i++)
            if (own >= tmp[i].outside_start &&
                own - tmp[i].outside_start < tmp[i].len)
                ok = 1;
        if (ok && (n != 1 || tmp[0].len != 1 || tmp[0].inside_start != 0)) ok = 0;
        if (!ok) return -EPERM;
    }
    if (is_gid) {
        u->gid_count = n; memcpy(u->gid_map, tmp, sizeof(tmp));
    } else {
        u->uid_count = n; memcpy(u->uid_map, tmp, sizeof(tmp));
    }
    return len;
}
