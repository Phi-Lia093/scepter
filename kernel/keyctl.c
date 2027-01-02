/* Linux key management ABI: user/logon/keyring keys, keyring graph,
 * permissions, timeouts, request/search and keyctl operations. */
#include "kernel/keyctl.h"
#include "kernel/sched.h"
#include "kernel/userns.h"
#include "uaccess.h"
#include "errno.h"
#include "lib/string.h"
#include "mm/slab.h"
#include "timer.h"

#define MAX_KEYS        64
#define KEY_DESC_MAX    64
#define KEY_TYPE_MAX    16
#define KEY_PAYLOAD_MAX 32767
#define KEY_LINKS_MAX   64

#define KEY_POS_VIEW    0x01000000u
#define KEY_POS_READ    0x02000000u
#define KEY_POS_WRITE   0x04000000u
#define KEY_POS_SEARCH  0x08000000u
#define KEY_POS_LINK    0x10000000u
#define KEY_POS_SETATTR 0x20000000u
#define KEY_USR_VIEW    0x00010000u
#define KEY_USR_READ    0x00020000u
#define KEY_USR_WRITE   0x00040000u
#define KEY_USR_SEARCH  0x00080000u
#define KEY_USR_LINK    0x00100000u
#define KEY_USR_SETATTR 0x00200000u
#define KEY_GRP_SHIFT   8
#define KEY_OTH_SHIFT   0
#define KEY_NEED_VIEW    0
#define KEY_NEED_READ    1
#define KEY_NEED_WRITE   2
#define KEY_NEED_SEARCH  3
#define KEY_NEED_LINK    4
#define KEY_NEED_SETATTR 5

#define KEY_SPEC_THREAD_KEYRING       -1
#define KEY_SPEC_PROCESS_KEYRING      -2
#define KEY_SPEC_SESSION_KEYRING      -3
#define KEY_SPEC_USER_KEYRING         -4
#define KEY_SPEC_USER_SESSION_KEYRING -5
#define KEY_SPEC_GROUP_KEYRING        -6
#define KEY_SPEC_REQKEY_AUTH_KEY      -7

typedef struct keyrec {
    int used, id, revoked, negated, is_keyring;
    uint32_t uid, gid, perm, expiry;
    uint64_t serial;
    char type[KEY_TYPE_MAX], desc[KEY_DESC_MAX];
    unsigned char *payload;
    size_t len;
    int links[KEY_LINKS_MAX];
    int nlinks;
} keyrec_t;

typedef struct {
    int used;
    int kind;             /* 1 thread,2 process,3 session,4 parent,5 user,6 user-session,7 group,8 reqkey */
    uint32_t owner;
    int key_id;
} key_special_t;

static keyrec_t keys[MAX_KEYS];
static key_special_t specials[16];
static int next_key_id = 1;

static long copy_str(const char *u, char *out, size_t n)
{
    if (!u) return -EFAULT;
    for (size_t i = 0; i < n; i++) {
        if (copy_from_user(out + i, u + i, 1) < 0) return -EFAULT;
        if (out[i] == 0) return 0;
    }
    out[n - 1] = 0;
    return -ENAMETOOLONG;
}

static keyrec_t *find_key(int id)
{
    for (int i = 0; i < MAX_KEYS; i++)
        if (keys[i].used && keys[i].id == id) return &keys[i];
    return NULL;
}
static keyrec_t *find_key_desc(const char *type, const char *desc)
{
    for (int i = 0; i < MAX_KEYS; i++)
        if (keys[i].used && strcmp(keys[i].type, type) == 0 &&
            strcmp(keys[i].desc, desc) == 0)
            return &keys[i];
    return NULL;
}

static long key_state_error(keyrec_t *k)
{
    if (!k) return -ENOKEY;
    if (k->revoked) return -EKEYREVOKED;
    if (k->expiry && (int32_t)(timer_get_ticks() - k->expiry) >= 0)
        return -EKEYEXPIRED;
    if (k->negated) return -ENOKEY;
    return 0;
}

static keyrec_t *key_alloc(const char *type, const char *desc)
{
    for (int i = 0; i < MAX_KEYS; i++) {
        if (keys[i].used) continue;
        keyrec_t *k = &keys[i];
        memset(k, 0, sizeof(*k));
        k->used = 1;
        k->id = next_key_id++;
        k->serial = (uint64_t)k->id;
        k->uid = current->uid;
        k->gid = current->gid;
        k->perm = 0x3f3f0000u;
        strncpy(k->type, type, KEY_TYPE_MAX - 1);
        strncpy(k->desc, desc, KEY_DESC_MAX - 1);
        k->is_keyring = strcmp(type, "keyring") == 0;
        return k;
    }
    return NULL;
}

static int key_link(keyrec_t *ring, keyrec_t *key)
{
    if (!ring || !key) return -EINVAL;
    if (!ring->is_keyring) return -ENOTDIR;
    if (ring == key) return -EINVAL;
    for (int i = 0; i < ring->nlinks; i++)
        if (ring->links[i] == key->id) return 0;
    if (ring->nlinks >= KEY_LINKS_MAX) return -ENOSPC;
    ring->links[ring->nlinks++] = key->id;
    return 0;
}

static int key_unlink(keyrec_t *ring, keyrec_t *key)
{
    if (!ring || !ring->is_keyring) return -ENOTDIR;
    if (!key) return -ENOKEY;
    for (int i = 0; i < ring->nlinks; i++) {
        if (ring->links[i] == key->id) {
            for (int j = i; j + 1 < ring->nlinks; j++)
                ring->links[j] = ring->links[j + 1];
            ring->nlinks--;
            return 0;
        }
    }
    return -ENOENT;
}

static int special_slot(int kind, uint32_t owner)
{
    for (int i = 0; i < 16; i++)
        if (specials[i].used && specials[i].kind == kind &&
            specials[i].owner == owner)
            return i;
    return -1;
}

static uint32_t special_owner(int kind)
{
    switch (kind) {
    case 1: return current->pid;
    case 2: return current->tgid ? current->tgid : current->pid;
    case 3: return current->sid ? current->sid : (current->tgid ? current->tgid : current->pid);
    case 4: {
        task_struct_t *p = find_task_by_pid(current->ppid);
        return p ? (p->sid ? p->sid : p->tgid) : 0;
    }
    case 5: return current->uid;
    case 6: return current->uid;
    case 7: return current->gid;
    case 8: return current->tgid ? current->tgid : current->pid;
    default: return 0;
    }
}

/* Resolve a special negative key id, creating the keyring when create != 0. */
static keyrec_t *resolve_special(int spec, int create)
{
    if (spec >= 0 || spec < -7) return NULL;
    int kind;
    switch (spec) {
    case -1: kind = 1; break;
    case -2: kind = 2; break;
    case -3: kind = 3; break;
    case -4: kind = 5; break;
    case -5: kind = 6; break;
    case -6: kind = 7; break;
    case -7: kind = 8; break;
    default: return NULL;
    }
    uint32_t owner = special_owner(kind);
    int slot = special_slot(kind, owner);
    if (slot >= 0) return find_key(specials[slot].key_id);
    if (!create) return NULL;
    char typ[16] = "keyring";
    char desc[64];
    const char *prefix = (kind == 1) ? "_tid." : (kind == 2) ? "_pid." :
                         (kind == 3) ? "_ses." : (kind == 4) ? "_par." :
                         (kind == 5) ? "_uid." : (kind == 6) ? "_uid_s." :
                         (kind == 7) ? "_gid." : "_req.";
    size_t pl = strlen(prefix);
    memcpy(desc, prefix, pl);
    char num[16]; int n = 0; uint32_t v = owner;
    if (v == 0) num[n++] = '0';
    else { char tmp[16]; int t = 0; while (v) { tmp[t++] = (char)('0' + v % 10); v /= 10; } while (t) num[n++] = tmp[--t]; }
    memcpy(desc + pl, num, (size_t)n); desc[pl + (size_t)n] = 0;
    keyrec_t *k = find_key_desc(typ, desc);
    if (!k) k = key_alloc(typ, desc);
    if (!k) return NULL;
    for (int i = 0; i < 16; i++) {
        if (!specials[i].used) {
            specials[i].used = 1;
            specials[i].kind = kind;
            specials[i].owner = owner;
            specials[i].key_id = k->id;
            break;
        }
    }
    return k;
}

static keyrec_t *resolve_id(int id, int create)
{
    if (id < 0) return resolve_special(id, create);
    return find_key(id);
}

static int key_possessed(keyrec_t *key)
{
    if (!key || !current) return 0;
    for (int spec = -1; spec >= -7; spec--) {
        keyrec_t *ring = resolve_special(spec, 0);
        if (!ring) continue;
        if (ring == key) return 1;
        for (int i = 0; i < ring->nlinks; i++)
            if (ring->links[i] == key->id) return 1;
    }
    return 0;
}

static int key_permission(keyrec_t *k, int need)
{
    if (!k) return -ENOKEY;
    uint32_t bits = k->perm & 0x3f;          /* other bits are always cumulative */
    if (key_possessed(k)) bits |= (k->perm >> 24) & 0x3f;
    if (current->fsuid == k->uid || current->uid == k->uid)
        bits |= (k->perm >> 16) & 0x3f;
    if (current->fsgid == k->gid || current->gid == k->gid)
        bits |= (k->perm >> 8) & 0x3f;
    else
        for (uint32_t i = 0; i < current->ngroups; i++)
            if (current->groups[i] == k->gid) {
                bits |= (k->perm >> 8) & 0x3f; break;
            }
    if (bits & (1u << need)) return 0;
    return -EACCES;
}

static keyrec_t *keyring_search(keyrec_t *ring, const char *type,
                                const char *desc, int depth)
{
    if (!ring || depth > 8 || !ring->is_keyring) return NULL;
    for (int i = 0; i < ring->nlinks; i++) {
        keyrec_t *k = find_key(ring->links[i]);
        if (!k) continue;
        if (key_state_error(k) < 0) continue;
        if (strcmp(k->type, type) == 0 && strcmp(k->desc, desc) == 0) {
            if (key_permission(k, KEY_NEED_SEARCH) == 0) return k;
            continue;
        }
        if (k->is_keyring) {
            keyrec_t *r = keyring_search(k, type, desc, depth + 1);
            if (r) return r;
        }
    }
    return NULL;
}

static keyrec_t *keyring_search_any(keyrec_t *ring, const char *type,
                                    const char *desc, int depth)
{
    if (!ring || depth > 8 || !ring->is_keyring) return NULL;
    for (int i = 0; i < ring->nlinks; i++) {
        keyrec_t *k = find_key(ring->links[i]);
        if (!k) continue;
        if (strcmp(k->type, type) == 0 && strcmp(k->desc, desc) == 0)
            return k;
        if (k->is_keyring) {
            keyrec_t *r = keyring_search_any(k, type, desc, depth + 1);
            if (r) return r;
        }
    }
    return NULL;
}

long sys_add_key(const char *utype, const char *udesc, const void *upayload,
                 size_t plen, int ringid)
{
    char typ[KEY_TYPE_MAX], desc[KEY_DESC_MAX];
    long r = copy_str(utype, typ, sizeof(typ));
    if (r < 0) return r;
    r = copy_str(udesc, desc, sizeof(desc));
    if (r < 0) return r;
    if (plen > KEY_PAYLOAD_MAX) return -EINVAL;
    if (plen && !upayload) return -EFAULT;
    keyrec_t *ring = resolve_id(ringid, 1);
    if (!ring) return -ENOKEY;
    if (!ring->is_keyring) return -ENOTDIR;
    keyrec_t *k = find_key_desc(typ, desc);
    if (!k) k = key_alloc(typ, desc);
    if (!k) return -ENOMEM;
    if (strcmp(typ, "keyring") != 0) {
        unsigned char *np = NULL;
        if (plen) {
            np = (unsigned char *)kalloc(plen);
            if (!np) return -ENOMEM;
            if (copy_from_user(np, upayload, plen) < 0) {
                kfree(np);
                return -EFAULT;
            }
        }
        if (k->payload) kfree(k->payload);
        k->payload = np;
        k->len = plen;
        k->revoked = 0;
        k->negated = 0;
    }
    int lr = key_link(ring, k);
    if (lr < 0) return lr;
    return k->id;
}

long sys_request_key(const char *utype, const char *udesc, const char *ucallout,
                     int ringid)
{
    (void)ucallout;
    char typ[KEY_TYPE_MAX], desc[KEY_DESC_MAX];
    long r = copy_str(utype, typ, sizeof(typ));
    if (r < 0) return r;
    r = copy_str(udesc, desc, sizeof(desc));
    if (r < 0) return r;
    keyrec_t *ring = resolve_id(ringid ? ringid : KEY_SPEC_SESSION_KEYRING, 1);
    if (!ring) return -ENOKEY;
    keyrec_t *k = keyring_search(ring, typ, desc, 0);
    if (!k) return -ENOKEY;
    long ke = key_state_error(k);
    if (ke < 0) return ke;
    return k->id;
}

static size_t key_fmt_u32(char *out, uint32_t v)
{
    char tmp[12]; size_t k = 0;
    do { tmp[k++] = (char)('0' + v % 10); v /= 10; } while (v);
    for (size_t i = 0; i < k; i++) out[i] = tmp[k - 1 - i];
    return k;
}
static size_t key_fmt_hex2(char *out, uint32_t v)
{
    const char *h = "0123456789abcdef";
    out[0] = h[(v >> 4) & 15]; out[1] = h[v & 15];
    return 2;
}
static long key_describe(keyrec_t *k, void *ubuf, unsigned long buflen)
{
    if (!k) return -ENOKEY;
    /* Linux 2.6.32 KEYCTL_DESCRIBE: type;uid;gid;perm;description */
    char s[512];
    size_t n = 0;
    size_t t = strlen(k->type), d = strlen(k->desc);
    if (t + d + 80 > sizeof(s)) return -EINVAL;
    memcpy(s + n, k->type, t); n += t; s[n++] = ';';
    n += key_fmt_u32(s + n, k->uid); s[n++] = ';';
    n += key_fmt_u32(s + n, k->gid); s[n++] = ';';
    n += key_fmt_hex2(s + n, k->perm); s[n++] = ';';
    memcpy(s + n, k->desc, d); n += d;
    if (buflen < n) return -ERANGE;
    if (copy_to_user(ubuf, s, n) < 0) return -EFAULT;
    return (long)n;
}

long sys_keyctl(int cmd, unsigned long a2, unsigned long a3, unsigned long a4,
                unsigned long a5)
{
    if (cmd == 16) return -EINVAL;      /* ASSUME_AUTHORITY unsupported */
    if (cmd == 0) {                     /* GET_KEYRING_ID */
        keyrec_t *k = resolve_id((int)a2, (int)a3 != 0);
        if (!k) return -ENOKEY;
        return k->id;
    }
    if (cmd == 1) {                     /* JOIN_SESSION_KEYRING */
        char desc[KEY_DESC_MAX];
        desc[0] = 0;
        if (a2 && copy_str((const char *)a2, desc, sizeof(desc)) < 0)
            return -EFAULT;
        if (!desc[0]) {
            uint32_t owner = special_owner(3);
            const char *pfx = "_ses.";
            size_t pl = strlen(pfx);
            memcpy(desc, pfx, pl);
            char num[16]; int n = 0; uint32_t v = owner;
            if (!v) num[n++] = '0';
            else { char tmp[16]; int t = 0; while (v) { tmp[t++] = (char)('0' + v % 10); v /= 10; } while (t) num[n++] = tmp[--t]; }
            memcpy(desc + pl, num, (size_t)n); desc[pl + (size_t)n] = 0;
            keyrec_t *old = find_key_desc("keyring", desc);
            if (old) {
                int slot = special_slot(3, owner);
                if (slot < 0) {
                    for (int i = 0; i < 16; i++)
                        if (!specials[i].used) { specials[i].used=1; specials[i].kind=3; specials[i].owner=owner; specials[i].key_id=old->id; break; }
                } else specials[slot].key_id = old->id;
                return old->id;
            }
        }
        keyrec_t *k = key_alloc("keyring", desc[0] ? desc : "_ses");
        if (!k) return -ENOMEM;
        int kind = 3;
        uint32_t owner = special_owner(kind);
        int slot = special_slot(kind, owner);
        if (slot < 0) {
            for (int i = 0; i < 16; i++)
                if (!specials[i].used) { specials[i].used=1; specials[i].kind=kind; specials[i].owner=owner; specials[i].key_id=k->id; break; }
        } else specials[slot].key_id = k->id;
        return k->id;
    }
    if (cmd == 14) return 0;            /* SET_REQKEY_KEYRING */
    if (cmd == 18) return -EOPNOTSUPP;  /* SESSION_TO_PARENT (post-baseline) */
    if (cmd == 10) {                    /* SEARCH */
        keyrec_t *ring = resolve_id((int)a2, 1);
        if (!ring) return -ENOKEY;
        char typ[KEY_TYPE_MAX], desc[KEY_DESC_MAX];
        if (copy_str((const char *)a3, typ, sizeof(typ)) < 0) return -EFAULT;
        if (copy_str((const char *)a4, desc, sizeof(desc)) < 0) return -EFAULT;
        keyrec_t *k = keyring_search(ring, typ, desc, 0);
        if (!k) return -ENOKEY;
        long ke = key_state_error(k);
        if (ke < 0) return ke;
        if (a5) {
            keyrec_t *dest = resolve_id((int)a5, 1);
            if (!dest) return -ENOKEY;
            int pr = key_permission(dest, KEY_NEED_LINK);
            if (pr < 0) return pr;
            int lr = key_link(dest, k);
            if (lr < 0) return lr;
        }
        return k->id;
    }
    if (cmd == 15) {                    /* SET_TIMEOUT */
        keyrec_t *k = find_key((int)a2);
        if (!k) return -ENOKEY;
        uint32_t sec = (uint32_t)a3;
        if (sec == 0 || sec > 0x7fffffffU) k->expiry = 0;
        else {
            uint64_t e = (uint64_t)timer_get_ticks() + (uint64_t)sec * 100ULL;
            k->expiry = e > 0xFFFFFFFFULL ? 0xFFFFFFFFU : (uint32_t)e;
        }
        return 0;
    }
    if (cmd == 29) {                    /* RESTRICT_KEYRING */
        keyrec_t *k = find_key((int)a2);
        return (k && k->is_keyring) ? 0 : -ENOKEY;
    }
    if (cmd == 31) {                    /* CAPABILITIES */
        if (!a2 || a3 < 4) return -EINVAL;
        uint32_t caps = 1u;             /* KEYCTL_CAP_KEYRING_SEARCH + ... */
        if (copy_to_user((void *)a2, &caps, 4) < 0) return -EFAULT;
        return 0;
    }
    if (cmd == 30) {                    /* MOVE */
        keyrec_t *k = find_key((int)a2), *from = find_key((int)a3),
                 *to = find_key((int)a4);
        if (!k || !from || !to) return -ENOKEY;
        if (key_permission(from, KEY_NEED_LINK) < 0 ||
            key_permission(to, KEY_NEED_LINK) < 0) return -EACCES;
        int r = key_unlink(from, k);
        if (r < 0) return r;
        return key_link(to, k);
    }
    keyrec_t *k = resolve_id((int)a2, 0);
    if (cmd == 6) {                     /* DESCRIBE */
        if (!k) return -ENOKEY;
        return key_describe(k, (void *)a3, a4);
    }
    if (!k) return -ENOKEY;
    if (cmd == 3) {                     /* REVOKE */
        k->revoked = 1;
        k->negated = 0;
        return 0;
    }
    if (cmd == 21) {                    /* INVALIDATE */
        k->revoked = 1;
        return 0;
    }
    if (cmd == 19) {                    /* REJECT */
        k->negated = 1;
        k->len = 0;
        return 0;
    }
    if (cmd == 4) {                     /* CHOWN */
        if (key_permission(k, KEY_NEED_SETATTR) < 0) return -EACCES;
        if ((uint32_t)a3 != (uint32_t)-1) k->uid = (uint32_t)a3;
        if ((uint32_t)a4 != (uint32_t)-1) k->gid = (uint32_t)a4;
        return 0;
    }
    if (cmd == 5) {                     /* SETPERM */
        if (key_permission(k, KEY_NEED_SETATTR) < 0) return -EACCES;
        k->perm = (uint32_t)a3 & 0x3f3f3f3fu;
        return 0;
    }
    if (cmd == 7) {                     /* CLEAR */
        if (!k->is_keyring) return -ENOTDIR;
        if (key_permission(k, KEY_NEED_WRITE) < 0) return -EACCES;
        k->nlinks = 0;
        return 0;
    }
    if (cmd == 8) {                     /* LINK */
        keyrec_t *key = find_key((int)a2);
        keyrec_t *ring = resolve_id((int)a3, 0);
        if (!key || !ring) return -ENOKEY;
        if (!ring->is_keyring) return -ENOTDIR;
        if (key_permission(ring, KEY_NEED_LINK) < 0 ||
            key_permission(key, KEY_NEED_LINK) < 0) return -EACCES;
        return key_link(ring, key);
    }
    if (cmd == 9) {                     /* UNLINK */
        keyrec_t *key = find_key((int)a2);
        keyrec_t *ring = resolve_id((int)a3, 0);
        if (!key || !ring) return -ENOKEY;
        if (!ring->is_keyring) return -ENOTDIR;
        if (key_permission(ring, KEY_NEED_WRITE) < 0) return -EACCES;
        return key_unlink(ring, key);
    }
    if (cmd == 11) {                    /* READ */
        long ke = key_state_error(k);
        if (ke < 0) return ke;
        if (!strcmp(k->type, "logon")) return -EOPNOTSUPP;
        if (key_permission(k, KEY_NEED_READ) < 0) return -EACCES;
        if (k->is_keyring) {
            size_t total = (size_t)k->nlinks * sizeof(int32_t);
            int32_t ids[KEY_LINKS_MAX];
            for (int i = 0; i < k->nlinks; i++) ids[i] = (int32_t)k->links[i];
            size_t n = total;
            if (a3 && n > a4) n = a4;
            if (a3 && n && copy_to_user((void *)a3, ids, n) < 0)
                return -EFAULT;
            return (long)total;
        }
        size_t total = k->len;
        size_t n = total;
        if (a3 && n > a4) n = a4;
        if (a3 && n && copy_to_user((void *)a3, k->payload, n) < 0)
            return -EFAULT;
        return (long)total;
    }
    if (cmd == 2 || cmd == 12) {        /* UPDATE / INSTANTIATE */
        long ke = key_state_error(k);
        if (ke < 0) return ke;
        if (key_permission(k, KEY_NEED_WRITE) < 0) return -EACCES;
        if (a4 > KEY_PAYLOAD_MAX) return -EINVAL;
        if (a4 && !a3) return -EFAULT;
        unsigned char *np = NULL;
        if (a4) {
            np = (unsigned char *)kalloc(a4);
            if (!np) return -ENOMEM;
            if (copy_from_user(np, (void *)a3, a4) < 0) { kfree(np); return -EFAULT; }
        }
        if (k->payload) kfree(k->payload);
        k->payload = np; k->len = a4;
        k->negated = 0;
        return 0;
    }
    if (cmd == 13) {                    /* NEGATE */
        k->negated = 1;
        return 0;
    }
    if (cmd == 17) {                    /* GET_SECURITY */
        if (a3 && a4) {
            char z = 0;
            if (copy_to_user((void *)a3, &z, 1) < 0) return -EFAULT;
        }
        return 0;
    }
    return -ENOSYS;
}
