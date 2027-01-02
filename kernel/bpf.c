/* ============================================================================
 * bpf(2): BPF maps, program loading and a compact eBPF socket-filter runtime.
 * ============================================================================ */
#include "kernel/bpf.h"
#include "kernel/event.h"
#include "kernel/sched.h"
#include "fs/fs.h"
#include "uaccess.h"
#include "errno.h"
#include "lib/string.h"
#include "lib/printk.h"
#include "mm/slab.h"

#define BPF_MAGIC_MAP   0xB1F0A001u
#define BPF_MAGIC_PROG  0xB1F0A002u
#define BPF_MAX_MAPS    32
#define BPF_MAX_PROGS   32
#define BPF_MAX_INSNS   4096
#define BPF_STACK_SIZE  512
#define BPF_MSIZE(code) ((code) & 0x18)
#define BPF_CLASS(code) ((code) & 0x07)
#define BPF_OP(code)    ((code) & 0xf0)
#define BPF_SRC(code)   ((code) & 0x08)
#define BPF_MODE(code)  ((code) & 0xe0)

typedef struct bpf_map {
    uint32_t magic;
    uint32_t map_type, key_size, value_size, max_entries, map_flags, id;
    uint8_t *keys;
    uint8_t *values;
    uint8_t *present;
    uint32_t count;
    char name[16];
} bpf_map_t;

typedef struct bpf_prog {
    uint32_t magic;
    uint32_t prog_type, id, insn_cnt, prog_flags;
    struct bpf_insn *insns;
    char name[16];
    char license[16];
} bpf_prog_t;

static bpf_map_t *g_maps[BPF_MAX_MAPS];
static bpf_prog_t *g_progs[BPF_MAX_PROGS];
static uint32_t g_next_bpf_id = 1;

static uint64_t bpf_now_ns(void)
{
    uint64_t ns = 0;
    extern void timer_now_ns(uint64_t *out);
    /* Clock helper is not exported; use monotonic tick approximation. */
    extern uint32_t timer_get_ticks(void);
    ns = (uint64_t)timer_get_ticks() * 10000000ULL;
    return ns;
}

static int bpf_copy_str(const char *u, char *out, size_t n)
{
    if (!u) return -EFAULT;
    for (size_t i = 0; i < n; i++) {
        if (copy_from_user(out + i, u + i, 1) < 0) return -EFAULT;
        if (out[i] == 0) return 0;
    }
    out[n - 1] = 0;
    return -ENAMETOOLONG;
}

static bpf_map_t *bpf_find_map_id(uint32_t id)
{
    for (int i = 0; i < BPF_MAX_MAPS; i++)
        if (g_maps[i] && g_maps[i]->id == id) return g_maps[i];
    return NULL;
}
static bpf_prog_t *bpf_find_prog_id(uint32_t id)
{
    for (int i = 0; i < BPF_MAX_PROGS; i++)
        if (g_progs[i] && g_progs[i]->id == id) return g_progs[i];
    return NULL;
}

void *bpf_map_from_fd(int fd)
{
    int type = 0;
    void *o = fs_get_event_object(fd, &type);
    if (!o || type != EVENT_TYPE_BPF) return NULL;
    if (*(uint32_t *)o == BPF_MAGIC_MAP) return o;
    return NULL;
}
void *bpf_prog_from_fd(int fd)
{
    int type = 0;
    void *o = fs_get_event_object(fd, &type);
    if (!o || type != EVENT_TYPE_BPF) return NULL;
    if (*(uint32_t *)o == BPF_MAGIC_PROG) return o;
    return NULL;
}
int bpf_obj_is_prog(void *obj)
{
    return obj && *(uint32_t *)obj == BPF_MAGIC_PROG;
}

int bpf_close_obj(void *obj)
{
    if (!obj) return 0;
    uint32_t magic = *(uint32_t *)obj;
    if (magic == BPF_MAGIC_MAP) {
        bpf_map_t *m = (bpf_map_t *)obj;
        for (int i = 0; i < BPF_MAX_MAPS; i++)
            if (g_maps[i] == m) g_maps[i] = NULL;
        if (m->keys) kfree(m->keys);
        if (m->values) kfree(m->values);
        if (m->present) kfree(m->present);
        kfree(m);
    } else if (magic == BPF_MAGIC_PROG) {
        bpf_prog_t *p = (bpf_prog_t *)obj;
        for (int i = 0; i < BPF_MAX_PROGS; i++)
            if (g_progs[i] == p) g_progs[i] = NULL;
        if (p->insns) kfree(p->insns);
        kfree(p);
    }
    return 0;
}

static bpf_map_t *bpf_map_lookup_ptr(bpf_map_t *m, const uint8_t *key)
{
    if (!m || !key) return NULL;
    if (m->map_type == BPF_MAP_TYPE_ARRAY) {
        uint32_t idx;
        memcpy(&idx, key, 4);
        if (idx >= m->max_entries) return NULL;
        return (bpf_map_t *)(m->values + (size_t)idx * m->value_size);
    }
    for (uint32_t i = 0; i < m->max_entries; i++) {
        if (m->present[i] && memcmp(m->keys + (size_t)i * m->key_size,
                                    key, m->key_size) == 0)
            return (bpf_map_t *)(m->values + (size_t)i * m->value_size);
    }
    return NULL;
}

/* Internal kernel-key lookup returning a raw value pointer. */
static uint8_t *bpf_map_value(bpf_map_t *m, const uint8_t *key)
{
    if (!m || !key) return NULL;
    if (m->map_type == BPF_MAP_TYPE_ARRAY) {
        uint32_t idx;
        memcpy(&idx, key, 4);
        if (idx >= m->max_entries) return NULL;
        return m->values + (size_t)idx * m->value_size;
    }
    for (uint32_t i = 0; i < m->max_entries; i++) {
        if (m->present[i] && memcmp(m->keys + (size_t)i * m->key_size,
                                    key, m->key_size) == 0)
            return m->values + (size_t)i * m->value_size;
    }
    return NULL;
}

static int bpf_map_update(bpf_map_t *m, const uint8_t *key,
                          const uint8_t *value, uint64_t flags)
{
    if (!m || !key || !value) return -EINVAL;
    if (m->map_type == BPF_MAP_TYPE_ARRAY) {
        uint32_t idx;
        memcpy(&idx, key, 4);
        if (idx >= m->max_entries) return -E2BIG;
        memcpy(m->values + (size_t)idx * m->value_size, value, m->value_size);
        m->present[idx] = 1;
        return 0;
    }
    int free_slot = -1;
    for (uint32_t i = 0; i < m->max_entries; i++) {
        if (m->present[i] && memcmp(m->keys + (size_t)i * m->key_size,
                                    key, m->key_size) == 0) {
            if (flags == BPF_NOEXIST) return -EEXIST;
            memcpy(m->values + (size_t)i * m->value_size, value, m->value_size);
            return 0;
        }
        if (!m->present[i] && free_slot < 0) free_slot = (int)i;
    }
    if (flags == BPF_EXIST) return -ENOENT;
    if (free_slot < 0) return -E2BIG;
    memcpy(m->keys + (size_t)free_slot * m->key_size, key, m->key_size);
    memcpy(m->values + (size_t)free_slot * m->value_size, value, m->value_size);
    m->present[free_slot] = 1;
    m->count++;
    return 0;
}

static int bpf_map_delete(bpf_map_t *m, const uint8_t *key)
{
    if (!m || !key) return -EINVAL;
    if (m->map_type == BPF_MAP_TYPE_ARRAY) return -EINVAL;
    for (uint32_t i = 0; i < m->max_entries; i++) {
        if (m->present[i] && memcmp(m->keys + (size_t)i * m->key_size,
                                    key, m->key_size) == 0) {
            m->present[i] = 0;
            m->count--;
            return 0;
        }
    }
    return -ENOENT;
}

static int bpf_map_next_key(bpf_map_t *m, const uint8_t *key, uint8_t *next)
{
    if (!m || !next) return -EINVAL;
    if (m->map_type == BPF_MAP_TYPE_ARRAY) {
        if (!key) {
            uint32_t z = 0;
            memcpy(next, &z, 4);
            return 0;
        }
        uint32_t idx;
        memcpy(&idx, key, 4);
        idx++;
        if (idx >= m->max_entries) return -ENOENT;
        memcpy(next, &idx, 4);
        return 0;
    }
    int start = 0;
    if (key) {
        start = -1;
        for (uint32_t i = 0; i < m->max_entries; i++) {
            if (m->present[i] && memcmp(m->keys + (size_t)i * m->key_size,
                                        key, m->key_size) == 0) {
                start = (int)i + 1;
                break;
            }
        }
        if (start < 0) return -ENOENT;
    }
    for (uint32_t i = (uint32_t)start; i < m->max_entries; i++) {
        if (m->present[i]) {
            memcpy(next, m->keys + (size_t)i * m->key_size, m->key_size);
            return 0;
        }
    }
    return -ENOENT;
}

static int bpf_memory_ok(uintptr_t addr, uint32_t len, int write,
                         uint8_t *stack, uintptr_t sp)
{
    if (len == 0) return 1;
    if (addr >= (uintptr_t)stack && addr + len <= sp) return 1;
    for (int i = 0; i < BPF_MAX_MAPS; i++) {
        bpf_map_t *m = g_maps[i];
        if (!m || !m->values) continue;
        uintptr_t base = (uintptr_t)m->values;
        uintptr_t end = base + (uintptr_t)m->max_entries * m->value_size;
        if (addr >= base && addr + len <= end) return 1;
        (void)write;
    }
    return 0;
}

static uint64_t bpf_load_mem(uintptr_t addr, uint32_t n)
{
    uint64_t v = 0;
    if (n == 1) v = *(const uint8_t *)addr;
    else if (n == 2) v = *(const uint16_t *)addr;
    else if (n == 4) v = *(const uint32_t *)addr;
    else memcpy(&v, (const void *)addr, 8);
    return v;
}
static void bpf_store_mem(uintptr_t addr, uint32_t n, uint64_t v)
{
    if (n == 1) *(uint8_t *)addr = (uint8_t)v;
    else if (n == 2) *(uint16_t *)addr = (uint16_t)v;
    else if (n == 4) *(uint32_t *)addr = (uint32_t)v;
    else memcpy((void *)addr, &v, 8);
}

static uint64_t bpf_helper_call(int id, uint64_t *r)
{
    switch (id) {
    case 1: { /* map_lookup_elem */
        bpf_map_t *m = (bpf_map_t *)(uintptr_t)r[1];
        if (!m || m->magic != BPF_MAGIC_MAP) return 0;
        uint8_t *v = bpf_map_value(m, (const uint8_t *)(uintptr_t)r[2]);
        return (uint64_t)(uintptr_t)v;
    }
    case 2: { /* map_update_elem */
        bpf_map_t *m = (bpf_map_t *)(uintptr_t)r[1];
        if (!m || m->magic != BPF_MAGIC_MAP) return (uint64_t)(int64_t)-EINVAL;
        int rc = bpf_map_update(m, (const uint8_t *)(uintptr_t)r[2],
                                (const uint8_t *)(uintptr_t)r[3], r[4]);
        return (uint64_t)(int64_t)rc;
    }
    case 3: { /* map_delete_elem */
        bpf_map_t *m = (bpf_map_t *)(uintptr_t)r[1];
        if (!m || m->magic != BPF_MAGIC_MAP) return (uint64_t)(int64_t)-EINVAL;
        int rc = bpf_map_delete(m, (const uint8_t *)(uintptr_t)r[2]);
        return (uint64_t)(int64_t)rc;
    }
    case 5: return bpf_now_ns();                  /* ktime_get_ns */
    case 7: { /* get_prandom_u32 */
        static uint32_t seed = 0x12345678u;
        seed = seed * 1664525u + 1013904223u;
        return seed;
    }
    default: return 0;
    }
}

int bpf_prog_run(void *prog_obj, const uint8_t *data, uint32_t len)
{
    bpf_prog_t *p = (bpf_prog_t *)prog_obj;
    if (!p || p->magic != BPF_MAGIC_PROG) return 0;
    uint64_t r[11];
    uint8_t stack[BPF_STACK_SIZE];
    memset(r, 0, sizeof(r));
    memset(stack, 0, sizeof(stack));
    r[10] = (uint64_t)(uintptr_t)(stack + sizeof(stack));
    int pc = 0;
    while (pc < (int)p->insn_cnt) {
        struct bpf_insn in = p->insns[pc];
        if (in.code == 0x06) return in.imm;
        if (in.code == 0x16) return (int)r[0];
        uint8_t cls = BPF_CLASS(in.code);
        uint8_t op = BPF_OP(in.code);
        uint8_t size = BPF_MSIZE(in.code);
        uint8_t mode = BPF_MODE(in.code);
        int64_t sv = (BPF_SRC(in.code)) ? (int64_t)r[in.src_reg] : (int64_t)in.imm;
        uint64_t uv = (BPF_SRC(in.code)) ? r[in.src_reg] : (uint64_t)(uint32_t)in.imm;
        if (cls == 0x00) {                    /* LD */
            if (in.code == 0x18) {            /* LD_IMM64 / map fd */
                if (in.src_reg == 1) {        /* BPF_PSEUDO_MAP_FD */
                    r[in.dst_reg] = (uint64_t)(uintptr_t)bpf_map_from_fd(in.imm);
                } else {
                    r[in.dst_reg] = (uint64_t)(uint32_t)in.imm;
                }
                pc += 2;
                continue;
            }
            if (mode == 0x20 || mode == 0x40 || mode == 0x60) {
                uint32_t off = (uint32_t)in.imm;
                if (mode == 0x40 || mode == 0x60)
                    off += (uint32_t)r[in.src_reg];
                uint32_t n = (size == 0x00) ? 4 : (size == 0x08) ? 2 :
                             (size == 0x10) ? 1 : 8;
                if (off > len || n > len - off) return 0;
                uint64_t v = 0;
                if (n == 1) v = data[off];
                else if (n == 2) v = (uint16_t)(data[off] | (data[off + 1] << 8));
                else if (n == 4) v = (uint32_t)(data[off] | (data[off + 1] << 8) |
                                                (data[off + 2] << 16) |
                                                (data[off + 3] << 24));
                else memcpy(&v, data + off, 8);
                r[in.dst_reg] = v;
                pc++;
                continue;
            }
            r[in.dst_reg] = (uint64_t)(uint32_t)in.imm;
            if (in.code == 0x00) { r[in.dst_reg] = (uint64_t)(int64_t)in.imm; }
            pc++;
            continue;
        }
        if (cls == 0x01) {                    /* LDX MEM */
            uintptr_t addr = (uintptr_t)(r[in.src_reg] + (int64_t)in.off);
            uint32_t n = (size == 0x00) ? 4 : (size == 0x08) ? 2 :
                         (size == 0x10) ? 1 : 8;
            if (!bpf_memory_ok(addr, n, 0, stack, (uintptr_t)(stack + sizeof(stack)))) {
                r[in.dst_reg] = 0;
            } else {
                r[in.dst_reg] = bpf_load_mem(addr, n);
            }
            pc++; continue;
        }
        if (cls == 0x02 || cls == 0x03) {    /* ST / STX MEM */
            uintptr_t addr = (uintptr_t)(r[in.dst_reg] + (int64_t)in.off);
            uint32_t n = (size == 0x00) ? 4 : (size == 0x08) ? 2 :
                         (size == 0x10) ? 1 : 8;
            uint64_t v = (cls == 0x02) ? (uint64_t)(int64_t)in.imm : r[in.src_reg];
            if (bpf_memory_ok(addr, n, 1, stack, (uintptr_t)(stack + sizeof(stack))))
                bpf_store_mem(addr, n, v);
            pc++; continue;
        }
        if (cls == 0x04 || cls == 0x07) {    /* ALU / ALU64 */
            uint64_t a = r[in.dst_reg];
            uint64_t b = (BPF_SRC(in.code)) ? r[in.src_reg] : (uint64_t)(int64_t)in.imm;
            if (op == 0x00) a += b;
            else if (op == 0x10) a -= b;
            else if (op == 0x20) a *= b;
            else if (op == 0x30) a = b ? a / b : 0;
            else if (op == 0x40) a |= b;
            else if (op == 0x50) a &= b;
            else if (op == 0x60) a <<= (b & 63);
            else if (op == 0x70) a >>= (b & 63);
            else if (op == 0x80) a = (uint64_t)-(int64_t)a;
            else if (op == 0x90) a = b ? a % b : 0;
            else if (op == 0xa0) a ^= b;
            else if (op == 0xc0) a = (uint64_t)((int64_t)a >> (b & 63));
            else if (op == 0xb0) a = b;
            else if (op == 0xd0) {             /* byteswap */
                uint64_t tmp = 0;
                if (in.imm == 16) tmp = (uint16_t)((a & 0xff) << 8 | (a >> 8) & 0xff);
                else if (in.imm == 32) tmp = (uint32_t)(((a & 0xff) << 24) | ((a & 0xff00) << 8) | ((a >> 8) & 0xff00) | ((a >> 24) & 0xff));
                else tmp = __builtin_bswap64(a);
                a = tmp;
            }
            r[in.dst_reg] = (cls == 0x04) ? (uint32_t)a : a;
            pc++; continue;
        }
        if (cls == 0x05 || cls == 0x06) {    /* JMP / JMP32 */
            if (op == 0x90) return (int)(r[0] & 0x7fffffff);
            if (op == 0x80) {                /* CALL */
                r[0] = bpf_helper_call((int)in.imm, r);
                pc++; continue;
            }
            if (op == 0x00) { pc += 1 + in.off; continue; } /* JA */
            uint64_t a = r[in.dst_reg];
            uint64_t b = (BPF_SRC(in.code)) ? r[in.src_reg] : (uint64_t)(int64_t)in.imm;
            int take = 0;
            switch (op) {
            case 0x10: take = a == b; break;            /* JEQ */
            case 0x20: take = a > b; break;             /* JGT */
            case 0x30: take = a >= b; break;            /* JGE */
            case 0x40: take = (a & b) != 0; break;      /* JSET */
            case 0x50: take = a != b; break;            /* JNE */
            case 0x60: take = (int64_t)a > (int64_t)b; break;
            case 0x70: take = (int64_t)a >= (int64_t)b; break;
            case 0xa0: take = a < b; break;             /* JLT */
            case 0xb0: take = a <= b; break;            /* JLE */
            case 0xc0: take = (int64_t)a < (int64_t)b; break;
            case 0xd0: take = (int64_t)a <= (int64_t)b; break;
            default: take = 0; break;
            }
            pc += 1 + (take ? in.off : 0);
            if (pc <= 0 || pc > (int)p->insn_cnt) return 0;
            continue;
        }
        if (in.code == 0x06) return in.imm;  /* classic RET K compatibility */
        if (in.code == 0x16) return (int)r[0]; /* classic RET A */
        return 0;
    }
    return 0;
}

static int bpf_map_create(void *attr, unsigned int size)
{
    if (size < 48) return -EINVAL;
    uint8_t raw[64];
    memset(raw, 0, sizeof(raw));
    if (copy_from_user(raw, attr, 48) < 0) return -EFAULT;
    uint32_t map_type, key_size, value_size, max_entries, map_flags;
    memcpy(&map_type, raw + 0, 4);
    memcpy(&key_size, raw + 4, 4);
    memcpy(&value_size, raw + 8, 4);
    memcpy(&max_entries, raw + 12, 4);
    memcpy(&map_flags, raw + 16, 4);
    if (map_type != BPF_MAP_TYPE_HASH && map_type != BPF_MAP_TYPE_ARRAY)
        return -EINVAL;
    if (key_size == 0 || key_size > 64 || value_size == 0 || value_size > 1024)
        return -EINVAL;
    if (max_entries == 0 || max_entries > 4096) return -EINVAL;
    if (map_type == BPF_MAP_TYPE_ARRAY && key_size != 4) return -EINVAL;
    if ((uint64_t)max_entries * value_size > (4u << 20)) return -E2BIG;
    if (map_flags & ~1u) return -EINVAL;
    bpf_map_t *m = (bpf_map_t *)kalloc(sizeof(*m));
    if (!m) return -ENOMEM;
    memset(m, 0, sizeof(*m));
    m->magic = BPF_MAGIC_MAP;
    m->map_type = map_type; m->key_size = key_size; m->value_size = value_size;
    m->max_entries = max_entries; m->map_flags = map_flags;
    m->values = (uint8_t *)kalloc((size_t)max_entries * value_size);
    m->present = (uint8_t *)kalloc(max_entries);
    if (map_type == BPF_MAP_TYPE_HASH)
        m->keys = (uint8_t *)kalloc((size_t)max_entries * key_size);
    if (!m->values || !m->present ||
        (map_type == BPF_MAP_TYPE_HASH && !m->keys)) {
        if (m->values) kfree(m->values);
        if (m->present) kfree(m->present);
        if (m->keys) kfree(m->keys);
        kfree(m);
        return -ENOMEM;
    }
    memset(m->values, 0, (size_t)max_entries * value_size);
    memset(m->present, 0, max_entries);
    if (map_type == BPF_MAP_TYPE_ARRAY) memset(m->present, 1, max_entries);
    m->id = g_next_bpf_id++;
    if (size > 44) {
        uint8_t name[16];
        if (copy_from_user(name, (uint8_t *)attr + 28, 16) == 0) {
            memcpy(m->name, name, 16);
            m->name[15] = 0;
        }
    }
    int slot = -1;
    for (int i = 0; i < BPF_MAX_MAPS; i++) if (!g_maps[i]) { slot = i; break; }
    if (slot < 0) { bpf_close_obj(m); return -ENOMEM; }
    g_maps[slot] = m;
    int fd = fs_alloc_event_fd(m, EVENT_TYPE_BPF, O_RDWR, 0);
    if (fd < 0) { bpf_close_obj(m); return fd; }
    return fd;
}

static int bpf_prog_load(void *attr, unsigned int size)
{
    if (size < 48) return -EINVAL;
    uint8_t raw[128];
    memset(raw, 0, sizeof(raw));
    unsigned int n = size < sizeof(raw) ? size : sizeof(raw);
    if (copy_from_user(raw, attr, n) < 0) return -EFAULT;
    uint32_t prog_type, insn_cnt, log_level = 0, log_size = 0;
    uint64_t insns_u, license_u, log_u = 0;
    memcpy(&prog_type, raw + 0, 4);
    memcpy(&insn_cnt, raw + 4, 4);
    memcpy(&insns_u, raw + 8, 8);
    memcpy(&license_u, raw + 16, 8);
    memcpy(&log_level, raw + 24, 4);
    memcpy(&log_size, raw + 28, 4);
    memcpy(&log_u, raw + 32, 8);
    if (prog_type < 1 || prog_type > 8) return -EINVAL;
    if (insn_cnt == 0 || insn_cnt > BPF_MAX_INSNS) return -EINVAL;
    if (!insns_u || !valid_user_pointer((void *)(uintptr_t)insns_u,
                                        (size_t)insn_cnt * sizeof(struct bpf_insn)))
        return -EFAULT;
    char lic[16];
    if (bpf_copy_str((const char *)(uintptr_t)license_u, lic, sizeof(lic)) < 0)
        return -EINVAL;
    bpf_prog_t *p = (bpf_prog_t *)kalloc(sizeof(*p));
    if (!p) return -ENOMEM;
    memset(p, 0, sizeof(*p));
    p->magic = BPF_MAGIC_PROG;
    p->prog_type = prog_type;
    p->insn_cnt = insn_cnt;
    p->insns = (struct bpf_insn *)kalloc((size_t)insn_cnt * sizeof(struct bpf_insn));
    if (!p->insns) { kfree(p); return -ENOMEM; }
    if (copy_from_user(p->insns, (void *)(uintptr_t)insns_u,
                       (size_t)insn_cnt * sizeof(struct bpf_insn)) < 0) {
        kfree(p->insns); kfree(p);
        return -EFAULT;
    }
    for (uint32_t i = 0; i < insn_cnt; i++) {
        int target = (int)i + 1 + p->insns[i].off;
        uint8_t cls = BPF_CLASS(p->insns[i].code);
        if ((cls == 0x05 || cls == 0x06) && p->insns[i].code != 0x85 &&
            target >= 0 && target > (int)insn_cnt) {
            kfree(p->insns); kfree(p);
            return -EINVAL;
        }
    }
    strncpy(p->license, lic, sizeof(p->license) - 1);
    if (size > 64) {
        uint8_t name[16];
        if (copy_from_user(name, (uint8_t *)attr + 48, 16) == 0) {
            memcpy(p->name, name, 16); p->name[15] = 0;
        }
    }
    if (log_level && log_u && log_size) {
        char *lb = (char *)(uintptr_t)log_u;
        if (log_size > 1) { lb[0] = 0; }
    }
    p->id = g_next_bpf_id++;
    int slot = -1;
    for (int i = 0; i < BPF_MAX_PROGS; i++) if (!g_progs[i]) { slot = i; break; }
    if (slot < 0) { kfree(p->insns); kfree(p); return -ENOMEM; }
    g_progs[slot] = p;
    int fd = fs_alloc_event_fd(p, EVENT_TYPE_BPF, O_RDONLY, 0);
    if (fd < 0) { bpf_close_obj(p); return fd; }
    return fd;
}

int sys_bpf(int cmd, void *attr, unsigned int size)
{
    if (!attr || size < 4) return -EINVAL;
    if (size > 256) return -E2BIG;
    uint8_t raw[256];
    memset(raw, 0, sizeof(raw));
    if (copy_from_user(raw, attr, size) < 0) return -EFAULT;

    if (cmd == BPF_MAP_CREATE) return bpf_map_create(attr, size);
    if (cmd == BPF_PROG_LOAD) return bpf_prog_load(attr, size);
    if (cmd == BPF_MAP_GET_NEXT_ID || cmd == BPF_PROG_GET_NEXT_ID) {
        uint32_t start = 0, next = 0;
        memcpy(&start, raw + 0, 4);
        int find_map = (cmd == BPF_MAP_GET_NEXT_ID);
        uint32_t best = 0xffffffffu;
        for (int i = 0; i < (find_map ? BPF_MAX_MAPS : BPF_MAX_PROGS); i++) {
            uint32_t id = find_map ? (g_maps[i] ? g_maps[i]->id : 0)
                                   : (g_progs[i] ? g_progs[i]->id : 0);
            if (id > start && id < best) best = id;
        }
        if (best == 0xffffffffu) return -ENOENT;
        next = best;
        if (copy_to_user(attr, &next, 4) < 0) return -EFAULT;
        return 0;
    }
    if (cmd == BPF_MAP_GET_FD_BY_ID || cmd == BPF_PROG_GET_FD_BY_ID) {
        uint32_t id = 0;
        memcpy(&id, raw + 0, 4);
        if (cmd == BPF_MAP_GET_FD_BY_ID) {
            bpf_map_t *m = bpf_find_map_id(id);
            if (!m) return -ENOENT;
            return fs_alloc_event_fd(m, EVENT_TYPE_BPF, O_RDWR, 0);
        }
        bpf_prog_t *p = bpf_find_prog_id(id);
        if (!p) return -ENOENT;
        return fs_alloc_event_fd(p, EVENT_TYPE_BPF, O_RDONLY, 0);
    }
    if (cmd == BPF_OBJ_GET_INFO_BY_FD) {
        uint32_t fd, info_len; uint64_t info_u;
        memcpy(&fd, raw + 0, 4); memcpy(&info_len, raw + 4, 4);
        memcpy(&info_u, raw + 8, 8);
        if (!info_u || info_len < 4) return -EINVAL;
        bpf_map_t *m = bpf_map_from_fd((int)fd);
        bpf_prog_t *p = bpf_prog_from_fd((int)fd);
        uint8_t info[128];
        memset(info, 0, sizeof(info));
        int isz = 0;
        if (m) {
            memcpy(info + 0, &m->map_type, 4);
            memcpy(info + 4, &m->id, 4);
            memcpy(info + 8, &m->key_size, 4);
            memcpy(info + 12, &m->value_size, 4);
            memcpy(info + 16, &m->max_entries, 4);
            memcpy(info + 20, &m->map_flags, 4);
            memcpy(info + 24, m->name, 16);
            isz = 48;
        } else if (p) {
            memcpy(info + 0, &p->prog_type, 4);
            memcpy(info + 4, &p->id, 4);
            uint32_t xlen = (uint32_t)(p->insn_cnt * 8);
            memcpy(info + 20, &xlen, 4);
            memcpy(info + 64, p->name, 16);
            isz = 80;
        } else return -EBADF;
        if ((int)info_len > isz) info_len = (uint32_t)isz;
        if (copy_to_user((void *)(uintptr_t)info_u, info, info_len) < 0)
            return -EFAULT;
        if (copy_to_user((uint8_t *)attr + 4, &info_len, 4) < 0) return -EFAULT;
        return 0;
    }
    if (cmd == BPF_PROG_TEST_RUN) {
        uint32_t fd, retval = 0, in_sz, out_sz; uint64_t in_u, out_u;
        memcpy(&fd, raw + 0, 4); memcpy(&in_sz, raw + 8, 4);
        memcpy(&out_sz, raw + 12, 4); memcpy(&in_u, raw + 16, 8);
        memcpy(&out_u, raw + 24, 8);
        bpf_prog_t *p = bpf_prog_from_fd((int)fd);
        if (!p) return -EBADF;
        if (in_sz > 4096) return -EINVAL;
        uint8_t *buf = (uint8_t *)kalloc(in_sz ? in_sz : 1);
        if (!buf) return -ENOMEM;
        if (in_sz && copy_from_user(buf, (void *)(uintptr_t)in_u, in_sz) < 0) {
            kfree(buf); return -EFAULT;
        }
        int rr = bpf_prog_run(p, buf, in_sz);
        retval = (uint32_t)(rr < 0 ? 0 : rr);
        if (out_u && out_sz) {
            uint32_t n = out_sz < in_sz ? out_sz : in_sz;
            if (copy_to_user((void *)(uintptr_t)out_u, buf, n) < 0) {
                kfree(buf); return -EFAULT;
            }
            memcpy(&out_sz, raw + 12, 4);
            if (copy_to_user((uint8_t *)attr + 12, &n, 4) < 0) {
                kfree(buf); return -EFAULT;
            }
            (void)out_sz;
        }
        kfree(buf);
        if (copy_to_user((uint8_t *)attr + 4, &retval, 4) < 0) return -EFAULT;
        return 0;
    }
    if (cmd == BPF_OBJ_PIN || cmd == BPF_OBJ_GET) return -EOPNOTSUPP;
    if (cmd == BPF_PROG_ATTACH || cmd == BPF_PROG_DETACH) return 0;
    if (cmd == BPF_MAP_LOOKUP_ELEM || cmd == BPF_MAP_UPDATE_ELEM ||
        cmd == BPF_MAP_DELETE_ELEM || cmd == BPF_MAP_GET_NEXT_KEY) {
        uint32_t map_fd;
        uint64_t key_u, val_u; uint64_t flags = 0;
        memcpy(&map_fd, raw + 0, 4);
        memcpy(&key_u, raw + 8, 8);
        memcpy(&val_u, raw + 16, 8);
        if (cmd == BPF_MAP_UPDATE_ELEM) memcpy(&flags, raw + 24, 8);
        bpf_map_t *m = bpf_map_from_fd((int)map_fd);
        if (!m) return -EBADF;
        uint8_t key[64], val[1024], next[64];
        memset(key, 0, sizeof(key));
        memset(val, 0, sizeof(val));
        if (key_u && copy_from_user(key, (void *)(uintptr_t)key_u, m->key_size) < 0)
            return -EFAULT;
        if (cmd == BPF_MAP_LOOKUP_ELEM) {
            uint8_t *v = bpf_map_value(m, key);
            if (!v) return -ENOENT;
            if (copy_to_user((void *)(uintptr_t)val_u, v, m->value_size) < 0)
                return -EFAULT;
            return 0;
        }
        if (cmd == BPF_MAP_UPDATE_ELEM) {
            if (flags != BPF_ANY && flags != BPF_NOEXIST && flags != BPF_EXIST)
                return -EINVAL;
            if (copy_from_user(val, (void *)(uintptr_t)val_u, m->value_size) < 0)
                return -EFAULT;
            return bpf_map_update(m, key, val, flags);
        }
        if (cmd == BPF_MAP_DELETE_ELEM)
            return bpf_map_delete(m, key);
        if (cmd == BPF_MAP_GET_NEXT_KEY) {
            if (!val_u) return -EINVAL;
            int r = bpf_map_next_key(m, key_u ? key : NULL, next);
            if (r < 0) return r;
            if (copy_to_user((void *)(uintptr_t)val_u, next, m->key_size) < 0)
                return -EFAULT;
            return 0;
        }
    }
    return -EINVAL;
}
