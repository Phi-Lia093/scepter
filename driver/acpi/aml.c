/* ============================================================================
 * Minimal AML (ACPI Machine Language) interpreter
 *
 * Parses DSDT/SSDT DefinitionBlock term lists into a flat namespace and
 * evaluates namespace objects/methods.  Covers the subset needed for power
 * management and device discovery: _Sx sleep types, _TMP/_CRT/_PSV/_HOT,
 * _BIF/_BIX/_BST, _PSR, _FAN/_FST, _STA, _HID/_CID, OperationRegion fields
 * (SystemMemory, SystemIO, EmbeddedControl), common AML arithmetic/logic and
 * control flow.
 * ============================================================================ */

#include "driver/acpi/aml.h"
#include "driver/acpi/acpi.h"
#include "driver/acpi/tables.h"
#include "lib/printk.h"
#include "lib/string.h"
#include "mm/slab.h"
#include "mm/vmalloc.h"
#include "io.h"
#include "errno.h"

#define PATH_MAX 96

static int has_sub(const char *s, const char *sub)
{
    size_t sl = strlen(sub);
    if (!sl) return 1;
    for (; *s; s++) {
        size_t i = 0;
        while (i < sl && s[i] == sub[i]) i++;
        if (i == sl) return 1;
    }
    return 0;
}
#define AML_MAX_NODES 640

#define AV_INT 0
#define AV_STR 1
#define AV_BUF 2
#define AV_PKG 3
#define AV_REF 4

typedef struct aval aval_t;
struct aval {
    uint8_t type;
    int64_t ival;
    char   *str;
    uint32_t slen;
    uint8_t *buf;
    uint32_t blen;
    aval_t *pkg;
    int npkg;
};

typedef struct {
    char path[PATH_MAX];
    uint8_t type;
    uint8_t argc;
    const uint8_t *mcode;
    uint32_t mlen;
    aval_t val;                 /* VALUE */
    char region[PATH_MAX];      /* FIELD */
    uint32_t bit_off, bit_len;
    uint8_t space;              /* REGION */
    uint64_t addr, rlen;
} anode_t;

static anode_t nodes[AML_MAX_NODES];
static int nnodes;

typedef struct { const uint8_t *code; uint32_t pos, end; } cur_t;

/* ---------------- small helpers ---------------- */
static void av_init(aval_t *v, uint8_t type)
{
    memset(v, 0, sizeof(*v));
    v->type = type;
}

static void av_free(aval_t *v)
{
    if (!v) return;
    if (v->str) kfree(v->str);
    if (v->buf) kfree(v->buf);
    if (v->pkg) {
        for (int i = 0; i < v->npkg; i++) av_free(&v->pkg[i]);
        kfree(v->pkg);
    }
    memset(v, 0, sizeof(*v));
}

static void av_copy(aval_t *d, const aval_t *s)
{
    memset(d, 0, sizeof(*d));
    d->type = s->type;
    d->ival = s->ival;
    d->slen = s->slen;
    d->blen = s->blen;
    if (s->str) {
        d->str = (char *)kalloc(s->slen + 1);
        if (d->str) { memcpy(d->str, s->str, s->slen); d->str[s->slen] = '\0'; }
    }
    if (s->buf && s->blen) {
        d->buf = (uint8_t *)kalloc(s->blen);
        if (d->buf) memcpy(d->buf, s->buf, s->blen);
    }
    if (s->pkg && s->npkg) {
        d->pkg = (aval_t *)kalloc(sizeof(aval_t) * s->npkg);
        if (d->pkg) {
            d->npkg = s->npkg;
            for (int i = 0; i < s->npkg; i++) av_copy(&d->pkg[i], &s->pkg[i]);
        }
    }
}

static aval_t av_int(int64_t x)
{
    aval_t v; av_init(&v, AV_INT); v.ival = x; return v;
}

static aval_t av_str(const char *s)
{
    aval_t v; av_init(&v, AV_STR);
    v.slen = (uint32_t)strlen(s);
    v.str = (char *)kalloc(v.slen + 1);
    if (v.str) memcpy(v.str, s, v.slen + 1);
    return v;
}

static int64_t av_to_int(const aval_t *v, int *ok)
{
    if (ok) *ok = 1;
    if (v->type == AV_INT) return v->ival;
    if (v->type == AV_STR && v->str) {
        /* numeric string */
        int64_t n = 0; const char *p = v->str; int neg = 0;
        if (*p == '-') { neg = 1; p++; }
        while (*p >= '0' && *p <= '9') { n = n * 10 + (*p - '0'); p++; }
        return neg ? -n : n;
    }
    if (ok) *ok = 0;
    return 0;
}

static int is_lead(uint8_t c) { return (c >= 'A' && c <= 'Z') || c == '_'; }
static int is_name_start(uint8_t c)
{
    return is_lead(c) || c == '\\' || c == '^' || c == 0x2E || c == 0x2F;
}

static int read_byte(cur_t *c)
{
    if (c->pos >= c->end) return 0;
    return c->code[c->pos++];
}

static uint32_t read_pkglen(cur_t *c)
{
    uint32_t start = c->pos;
    uint8_t b = (uint8_t)read_byte(c);
    int n = b >> 6;
    uint32_t len = b & (n ? 0x0F : 0x3F);
    for (int i = 0; i < n; i++)
        len |= (uint32_t)read_byte(c) << (4 + 8 * i);
    return len ? (start + len - start) : 0;   /* length includes length bytes */
}

/* advance cursor to end of a PkgLength-delimited body that starts at c->pos */
static uint32_t pkg_end(cur_t *c)
{
    uint32_t start = c->pos;
    uint32_t len = read_pkglen(c);
    uint32_t end = start + len;
    if (end > c->end || end < c->pos) end = c->end;
    return end;
}

static void skip_pkg(cur_t *c)
{
    uint32_t end = pkg_end(c);
    c->pos = end;
}

/* Read an AML NameString, producing an absolute path relative to scope.
 * Returns 0 on success, -1 if malformed. */
static int read_name(cur_t *c, const char *scope, char *out, size_t osz)
{
    int rooted = 0;
    int up = 0;
    if (c->pos < c->end && c->code[c->pos] == '\\') { rooted = 1; c->pos++; }
    else while (c->pos < c->end && c->code[c->pos] == '^') { up++; c->pos++; }

    char base[PATH_MAX];
    if (rooted || up) {
        strncpy(base, scope ? scope : "\\", sizeof(base) - 1);
        base[sizeof(base) - 1] = '\0';
        for (int i = 0; i < up; i++) {
            char *dot = strrchr(base, '.');
            if (dot && dot > base) *dot = '\0';
            else { strcpy(base, "\\"); break; }
        }
    } else {
        strncpy(base, scope ? scope : "\\", sizeof(base) - 1);
        base[sizeof(base) - 1] = '\0';
    }
    if (c->pos >= c->end) return -1;
    uint8_t f = c->code[c->pos];
    char segs[16][5];
    int nseg = 0;
    if (f == 0x00) {
        c->pos++;
    } else if (f == 0x2E) {
        c->pos++;
        nseg = 2;
    } else if (f == 0x2F) {
        c->pos++;
        nseg = read_byte(c);
        if (nseg > 15) nseg = 15;
    } else {
        nseg = 1;
    }
    if (f != 0x00) {
        for (int i = 0; i < nseg; i++) {
            if (c->pos + 4 > c->end) return -1;
            for (int j = 0; j < 4; j++) segs[i][j] = (char)c->code[c->pos++];
            segs[i][4] = '\0';
        }
    }
    /* build path: base may be "\" or "\_SB_.PCI0" */
    size_t bl = strlen(base);
    if (bl >= osz) return -1;
    strcpy(out, base);
    size_t pos = bl;
    for (int i = 0; i < nseg; i++) {
        if (pos + 5 >= osz) return -1;
        if (pos == 0 || out[pos - 1] != '\\') out[pos++] = '.';
        memcpy(out + pos, segs[i], 4);
        pos += 4;
        out[pos] = '\0';
    }
    return 0;
}

/* ---------------- namespace ---------------- */
static anode_t *node_find_exact(const char *path)
{
    for (int i = 0; i < nnodes; i++)
        if (strcmp(nodes[i].path, path) == 0) return &nodes[i];
    return NULL;
}

/* ACPI name search: exact, then parent scopes. */
static anode_t *node_lookup(const char *path)
{
    char p[PATH_MAX];
    strncpy(p, path, sizeof(p) - 1);
    p[sizeof(p) - 1] = '\0';
    for (;;) {
        anode_t *n = node_find_exact(p);
        if (n) return n;
        char *dot = strrchr(p, '.');
        if (!dot || dot == p) break;
        *dot = '\0';
        if (p[0] == '\0') break;
    }
    return NULL;
}

static anode_t *node_add(const char *path, uint8_t type)
{
    anode_t *n = node_find_exact(path);
    if (n) return n;
    if (nnodes >= AML_MAX_NODES) return NULL;
    n = &nodes[nnodes++];
    memset(n, 0, sizeof(*n));
    strncpy(n->path, path, sizeof(n->path) - 1);
    n->type = type;
    return n;
}

static int node_is_under(const char *path, const char *prefix)
{
    size_t l = strlen(prefix);
    return strncmp(path, prefix, l) == 0 && (path[l] == '.' || path[l] == '\0');
}

/* ---------------- region access ---------------- */
uint8_t acpi_ec_read(uint8_t addr);
void acpi_ec_write(uint8_t addr, uint8_t val);

static int region_io_rw(anode_t *reg, uint32_t off, void *buf, int len, int write)
{
    uint8_t *p = (uint8_t *)buf;
    uint64_t a = reg->addr + off;
    if (reg->space == ACPI_ADDR_SPACE_EMBEDDED_CTRL) {
        for (int i = 0; i < len; i++) {
            if (write) acpi_ec_write((uint8_t)(a + i), p[i]);
            else p[i] = acpi_ec_read((uint8_t)(a + i));
        }
        return 0;
    }
    if (reg->space == ACPI_ADDR_SPACE_SYSTEM_IO) {
        if (a > 0xFFFF) return -1;
        for (int i = 0; i < len; i++) {
            if (write) outb((uint16_t)(a + i), p[i]);
            else p[i] = inb((uint16_t)(a + i));
        }
        return 0;
    }
    if (reg->space == ACPI_ADDR_SPACE_SYSTEM_MEMORY) {
        if (a + len > 0xFFFFFFFFULL) return -1;
        uint8_t *m = (uint8_t *)ioremap((uintptr_t)a, (uintptr_t)len);
        if (!m) return -1;
        if (write) memcpy(m, p, (size_t)len);
        else memcpy(p, m, (size_t)len);
        iounmap(m);
        return 0;
    }
    return -1;
}

static int field_read(anode_t *f, int64_t *out)
{
    anode_t *reg = node_find_exact(f->region);
    if (!reg || reg->type != AML_N_REGION) return -1;
    uint32_t bits = f->bit_len;
    if (bits == 0 || bits > 64) return -1;
    uint32_t boff = f->bit_off / 8, shift = f->bit_off % 8;
    uint32_t nbytes = (shift + bits + 7) / 8;
    uint8_t b[8];
    memset(b, 0, sizeof(b));
    if (nbytes > 8) return -1;
    if (region_io_rw(reg, boff, b, (int)nbytes, 0) < 0) return -1;
    uint64_t v = 0;
    for (uint32_t i = 0; i < nbytes; i++) v |= (uint64_t)b[i] << (8 * i);
    v >>= shift;
    if (bits < 64) v &= ((uint64_t)1 << bits) - 1;
    *out = (int64_t)v;
    return 0;
}

static int field_write(anode_t *f, uint64_t val)
{
    anode_t *reg = node_find_exact(f->region);
    if (!reg || reg->type != AML_N_REGION) return -1;
    uint32_t bits = f->bit_len;
    if (bits == 0 || bits > 32) return -1;
    uint32_t boff = f->bit_off / 8, shift = f->bit_off % 8;
    uint32_t nbytes = (shift + bits + 7) / 8;
    uint8_t b[8];
    memset(b, 0, sizeof(b));
    if (nbytes > 8) return -1;
    if (region_io_rw(reg, boff, b, (int)nbytes, 0) < 0) return -1;
    uint64_t v = 0;
    for (uint32_t i = 0; i < nbytes; i++) v |= (uint64_t)b[i] << (8 * i);
    uint64_t mask = (((uint64_t)1 << bits) - 1) << shift;
    v = (v & ~mask) | (((uint64_t)val << shift) & mask);
    for (uint32_t i = 0; i < nbytes; i++) b[i] = (uint8_t)(v >> (8 * i));
    return region_io_rw(reg, boff, b, (int)nbytes, 1);
}

/* ---------------- forward declarations ---------------- */
static int parse_termlist(cur_t *c, const char *scope, int depth);

static void parse_container(cur_t *c, uint32_t end, const char *scope, int depth)
{
    uint32_t save = c->end;
    if (end < c->end) c->end = end;
    parse_termlist(c, scope, depth);
    c->end = save;
    c->pos = end;
}

static aval_t ev_expr(void *ectx, int *err);
static aval_t ev_method(anode_t *m, aval_t *args, int nargs, int depth);

/* parse a constant/data value appearing in namespace definitions */
static int parse_data(cur_t *c, const char *scope, aval_t *out, int depth)
{
    memset(out, 0, sizeof(*out));
    if (c->pos >= c->end) { out->type = AV_INT; return 0; }
    uint8_t op = c->code[c->pos];
    switch (op) {
    case 0x00: c->pos++; av_init(out, AV_INT); out->ival = 0; return 0;
    case 0x01: c->pos++; av_init(out, AV_INT); out->ival = 1; return 0;
    case 0xFF: c->pos++; av_init(out, AV_INT); out->ival = -1; return 0;
    case 0x0A: c->pos++; av_init(out, AV_INT); out->ival = (int8_t)read_byte(c); return 0;
    case 0x0B: c->pos++; { uint16_t v = read_byte(c); v |= (uint16_t)read_byte(c) << 8; av_init(out, AV_INT); out->ival = v; } return 0;
    case 0x0C: c->pos++; { uint32_t v = read_byte(c); v |= (uint32_t)read_byte(c) << 8; v |= (uint32_t)read_byte(c) << 16; v |= (uint32_t)read_byte(c) << 24; av_init(out, AV_INT); out->ival = v; } return 0;
    case 0x0E: c->pos++; { uint64_t v = 0; for (int i = 0; i < 8; i++) v |= (uint64_t)read_byte(c) << (8*i); av_init(out, AV_INT); out->ival = (int64_t)v; } return 0;
    case 0x0D: {
        c->pos++;
        uint32_t start = c->pos;
        while (c->pos < c->end && c->code[c->pos]) c->pos++;
        uint32_t len = c->pos - start;
        if (c->pos < c->end) c->pos++;
        av_init(out, AV_STR);
        out->str = (char *)kalloc(len + 1);
        if (out->str) { memcpy(out->str, c->code + start, len); out->str[len] = '\0'; }
        out->slen = len;
        return 0;
    }
    case 0x11: {   /* Buffer */
        c->pos++;
        uint32_t end = pkg_end(c);
        aval_t sz; parse_data(c, scope, &sz, depth + 1);
        int ok; int64_t n = av_to_int(&sz, &ok); av_free(&sz);
        if (n < 0) n = 0;
        if (n > 65536) n = 65536;
        av_init(out, AV_BUF);
        out->blen = (uint32_t)n;
        out->buf = (uint8_t *)kalloc((size_t)n ? (size_t)n : 1);
        if (out->buf) memset(out->buf, 0, (size_t)n);
        uint32_t avail = end > c->pos ? end - c->pos : 0;
        if (avail > (uint32_t)n) avail = (uint32_t)n;
        if (out->buf && avail) memcpy(out->buf, c->code + c->pos, avail);
        c->pos = end;
        return 0;
    }
    case 0x12: case 0x13: {   /* Package / VarPackage */
        c->pos++;
        uint32_t end = pkg_end(c);
        uint32_t count;
        if (op == 0x12) count = (uint32_t)read_byte(c);
        else {
            aval_t cv; parse_data(c, scope, &cv, depth + 1);
            int ok; count = (uint32_t)av_to_int(&cv, &ok); av_free(&cv);
        }
        if (count > AML_MAX_PKG) count = AML_MAX_PKG;
        av_init(out, AV_PKG);
        out->pkg = (aval_t *)kalloc(sizeof(aval_t) * (count ? count : 1));
        if (out->pkg) memset(out->pkg, 0, sizeof(aval_t) * (count ? count : 1));
        for (uint32_t i = 0; i < count && c->pos < end; i++) {
            if (c->pos < c->end && is_name_start(c->code[c->pos])) {
                char np[PATH_MAX];
                if (read_name(c, scope, np, sizeof(np)) == 0) {
                    av_init(&out->pkg[i], AV_REF);
                    out->pkg[i].slen = (uint32_t)strlen(np);
                    out->pkg[i].str = (char *)kalloc(out->pkg[i].slen + 1);
                    if (out->pkg[i].str) strcpy(out->pkg[i].str, np);
                    out->npkg = (int)i + 1;
                    continue;
                }
            }
            parse_data(c, scope, &out->pkg[i], depth + 1);
            out->npkg = (int)i + 1;
        }
        c->pos = end;
        return 0;
    }
    default:
        if (is_name_start(op)) {
            char np[PATH_MAX];
            if (read_name(c, scope, np, sizeof(np)) == 0) {
                av_init(out, AV_REF);
                out->slen = (uint32_t)strlen(np);
                out->str = (char *)kalloc(out->slen + 1);
                if (out->str) strcpy(out->str, np);
                return 0;
            }
        }
        c->pos++;
        av_init(out, AV_INT);
        return 0;
    }
}

static int64_t parse_const(cur_t *c, const char *scope)
{
    aval_t v;
    memset(&v, 0, sizeof(v));
    if (c->pos < c->end && is_name_start(c->code[c->pos])) {
        char np[PATH_MAX];
        if (read_name(c, scope, np, sizeof(np)) == 0) {
            anode_t *n = node_lookup(np);
            if (n && n->type == AML_N_VALUE) return n->val.ival;
        }
        return 0;
    }
    parse_data(c, scope, &v, 0);
    int ok; int64_t r = av_to_int(&v, &ok); av_free(&v);
    return r;
}

static void parse_fieldlist(cur_t *c, uint32_t end, const char *scope,
                            const char *region)
{
    uint32_t bit = 0;
    while (c->pos < end) {
        uint8_t op = c->code[c->pos];
        if (op == 0x00) {           /* ReservedField */
            c->pos++;
            bit += read_pkglen(c);
        } else if (op == 0x01) {    /* AccessField */
            c->pos += 3;
        } else if (op == 0x02) {    /* ConnectField */
            c->pos++;
            if (c->pos < end && is_name_start(c->code[c->pos])) {
                char tmp[PATH_MAX];
                read_name(c, scope, tmp, sizeof(tmp));
            } else {
                skip_pkg(c);
            }
        } else if (op == 0x03) {    /* ExtendedAccessField */
            c->pos += 4;
        } else if (is_lead(op)) {
            if (c->pos + 4 > end) break;
            char seg[5];
            for (int i = 0; i < 4; i++) seg[i] = (char)c->code[c->pos++];
            seg[4] = '\0';
            uint32_t len = read_pkglen(c);
            char path[PATH_MAX];
            if (strlen(scope) + 5 >= sizeof(path)) { bit += len; continue; }
            strcpy(path, scope);
            size_t sl = strlen(path);
            if (sl == 0 || path[sl - 1] != '\\') path[sl++] = '.';
            strcpy(path + sl, seg);
            anode_t *n = node_add(path, AML_N_FIELD);
            if (n) {
                n->bit_off = bit;
                n->bit_len = len;
                strncpy(n->region, region, sizeof(n->region) - 1);
            }
            bit += len;
        } else {
            c->pos++;
        }
    }
    c->pos = end;
}

/* Parse a term list, registering named objects into the namespace. */
static int parse_termlist(cur_t *c, const char *scope, int depth)
{
    if (depth > 24) return -1;
    uint32_t guard = 0;
    while (c->pos < c->end) {
        if (++guard > 50000) {
            printk("[AML] guard hit scope=%s pos=%u end=%u op=%02x\n",
                   scope, c->pos, c->end, c->code[c->pos]);
            break;
        }
        uint8_t op = c->code[c->pos];
        uint32_t op_start = c->pos;
        if (op == 0x10) {                   /* Scope */
            c->pos++;
            uint32_t end = pkg_end(c);
            char np[PATH_MAX];
            if (read_name(c, scope, np, sizeof(np)) != 0) { c->pos = end; continue; }
            node_add(np, AML_N_SCOPE);
            parse_container(c, end, np, depth + 1);
        } else if (op == 0x5B) {            /* ExtOpPrefix */
            if (c->pos + 1 >= c->end) { c->pos++; continue; }
            uint8_t e = c->code[c->pos + 1];
            c->pos += 2;
            switch (e) {
            case 0x82: {                    /* Device */
                uint32_t end = pkg_end(c);
                char np[PATH_MAX];
                if (read_name(c, scope, np, sizeof(np)) != 0) { c->pos = end; continue; }
                node_add(np, AML_N_DEVICE);
                parse_container(c, end, np, depth + 1);
                break;
            }
            case 0x83: {                    /* Processor */
                uint32_t end = pkg_end(c);
                char np[PATH_MAX];
                if (read_name(c, scope, np, sizeof(np)) != 0) { c->pos = end; continue; }
                node_add(np, AML_N_PROCESSOR);
                c->pos += 6;                /* ProcID + PblkAddr + PblkLen */
                parse_container(c, end, np, depth + 1);
                break;
            }
            case 0x84: {                    /* PowerResource */
                uint32_t end = pkg_end(c);
                char np[PATH_MAX];
                if (read_name(c, scope, np, sizeof(np)) != 0) { c->pos = end; continue; }
                node_add(np, AML_N_POWER);
                c->pos += 3;                /* SystemLevel + ResourceOrder */
                parse_container(c, end, np, depth + 1);
                break;
            }
            case 0x85: {                    /* ThermalZone */
                uint32_t end = pkg_end(c);
                char np[PATH_MAX];
                if (read_name(c, scope, np, sizeof(np)) != 0) { c->pos = end; continue; }
                node_add(np, AML_N_THERMAL);
                parse_container(c, end, np, depth + 1);
                break;
            }
            case 0x80: {                    /* OpRegion */
                char np[PATH_MAX];
                if (read_name(c, scope, np, sizeof(np)) != 0) break;
                uint8_t space = (uint8_t)read_byte(c);
                int64_t off = parse_const(c, scope);
                int64_t len = parse_const(c, scope);
                anode_t *n = node_add(np, AML_N_REGION);
                if (n) { n->space = space; n->addr = (uint64_t)off; n->rlen = (uint64_t)len; }
                break;
            }
            case 0x81: {                    /* Field */
                uint32_t end = pkg_end(c);
                char rname[PATH_MAX], rpath[PATH_MAX];
                if (read_name(c, scope, rname, sizeof(rname)) != 0) { c->pos = end; continue; }
                anode_t *rn = node_lookup(rname);
                if (rn) strcpy(rpath, rn->path); else strcpy(rpath, rname);
                c->pos++;                   /* FieldFlags */
                parse_fieldlist(c, end, scope, rpath);
                c->pos = end;
                break;
            }
            case 0x86:                      /* IndexField */
            case 0x87: {                    /* BankField */
                skip_pkg(c);
                break;
            }
            case 0x01:                      /* Mutex */
                { char tmp[PATH_MAX]; read_name(c, scope, tmp, sizeof(tmp)); c->pos++; }
                break;
            case 0x02: {                    /* Event */
                char tmp[PATH_MAX]; read_name(c, scope, tmp, sizeof(tmp));
                break;
            }
            case 0x88: {                    /* DataTableRegion */
                char tmp[PATH_MAX];
                read_name(c, scope, tmp, sizeof(tmp));
                (void)parse_const(c, scope);
                (void)parse_const(c, scope);
                (void)parse_const(c, scope);
                break;
            }
            default:
                break;
            }
        } else if (op == 0x08) {            /* Name */
            c->pos++;
            char np[PATH_MAX];
            if (read_name(c, scope, np, sizeof(np)) != 0) break;
            aval_t v;
            parse_data(c, scope, &v, depth + 1);
            anode_t *n = node_add(np, AML_N_VALUE);
            if (n) { av_free(&n->val); n->val = v; }
            else av_free(&v);
        } else if (op == 0x06) {            /* Alias */
            c->pos++;
            char np[PATH_MAX], src[PATH_MAX];
            if (read_name(c, scope, np, sizeof(np)) == 0 &&
                read_name(c, scope, src, sizeof(src)) == 0) {
                anode_t *s = node_lookup(src);
                anode_t *n = node_add(np, AML_N_ALIAS);
                if (n && s) {
                    n->type = s->type;
                    if (s->type == AML_N_VALUE) av_copy(&n->val, &s->val);
                    n->bit_off = s->bit_off;
                    n->bit_len = s->bit_len;
                    strncpy(n->region, s->region, sizeof(n->region) - 1);
                    n->mcode = s->mcode; n->mlen = s->mlen; n->argc = s->argc;
                }
            }
        } else if (op == 0x14) {            /* Method */
            c->pos++;
            uint32_t end = pkg_end(c);
            char np[PATH_MAX];
            if (read_name(c, scope, np, sizeof(np)) != 0) { c->pos = end; continue; }
            uint8_t flags = (uint8_t)read_byte(c);
            anode_t *n = node_add(np, AML_N_METHOD);
            if (n) {
                n->argc = flags & 7;
                n->mcode = c->code + c->pos;
                n->mlen = end > c->pos ? end - c->pos : 0;
            }
            c->pos = end;
        } else if (op == 0x15) {            /* External */
            c->pos++;
            char tmp[PATH_MAX];
            read_name(c, scope, tmp, sizeof(tmp));
            c->pos += 2;
        } else if (op == 0xA0 || op == 0xA2) {  /* If / Else: skip at namespace level */
            c->pos++;
            skip_pkg(c);
        } else if (op == 0xA3 || op == 0xCC) {
            c->pos++;
        } else if (op == 0x00) {
            c->pos++;
        } else {
            /* Unknown top-level object: advance one byte to stay robust. */
            if (c->pos == op_start) c->pos++;
        }
        if (c->pos <= op_start) {
            printk("[AML] no progress at %u op=%02x scope=%s\n", op_start, op, scope);
            c->pos = op_start + 1;
        }
        if (depth == 0 && guard < 25)
            printk("[AML] root op %02x @%u -> %u\n", op, op_start, c->pos);
    }
    c->pos = c->end;
    return 0;
}

/* ---------------- evaluator ---------------- */
typedef struct {
    const uint8_t *code;
    uint32_t pos, end;
    char scope[PATH_MAX];
    aval_t locals[8];
    aval_t args[8];
    int nargs;
    int depth;
    int returned;
    aval_t ret;
    int brk, cont;
} ectx_t;

static aval_t ev_expr(void *ectx, int *err);

static aval_t ev_name_lookup(ectx_t *e, const char *path, int depth);

/* Resolve a stored AV_REF value (name reference in a package). */
static aval_t av_resolve(ectx_t *e, const aval_t *v, int depth)
{
    if (v->type == AV_REF && v->str)
        return ev_name_lookup(e, v->str, depth);
    aval_t c; av_copy(&c, v); return c;
}

static aval_t ev_method(anode_t *m, aval_t *args, int nargs, int depth)
{
    aval_t out; av_init(&out, AV_INT);
    if (depth > 16) return out;
    ectx_t *e = (ectx_t *)kalloc(sizeof(ectx_t));
    if (!e) return out;
    memset(e, 0, sizeof(*e));
    e->code = m->mcode;
    e->pos = 0;
    e->end = m->mlen;
    e->depth = depth + 1;
    e->nargs = nargs;
    strncpy(e->scope, m->path, sizeof(e->scope) - 1);
    { char *dot = strrchr(e->scope, '.'); if (dot) *dot = '\0'; else strcpy(e->scope, "\\"); }
    for (int i = 0; i < nargs && i < 8; i++) av_copy(&e->args[i], &args[i]);

    aval_t r; av_init(&r, AV_INT);
    while (e->pos < e->end && !e->returned && !e->brk) {
        uint8_t op = e->code[e->pos];
        if (op == 0xA4) {        /* Return */
            e->pos++;
            av_free(&r);
            r = ev_expr(e, NULL);
            e->returned = 1;
            break;
        }
        aval_t tmp = ev_expr(e, NULL);
        av_free(&tmp);
    }
    out = r;
    for (int i = 0; i < 8; i++) { av_free(&e->locals[i]); av_free(&e->args[i]); }
    kfree(e);
    return out;
}

static aval_t field_read_val(anode_t *f)
{
    int64_t v = 0;
    if (field_read(f, &v) == 0) return av_int(v);
    return av_int(0);
}

/* Resolve a name to its value: values, fields, methods invocation happens in
 * caller (needs arg parsing); this handles non-method values. */
static aval_t ev_name_lookup(ectx_t *e, const char *path, int depth)
{
    anode_t *n = node_lookup(path);
    if (!n) {
        if (strcmp(path, "\\_REV") == 0 || has_sub(path, "_REV") == path)
            return av_int(2);
        return av_int(0);
    }
    if (n->type == AML_N_FIELD) return field_read_val(n);
    if (n->type == AML_N_VALUE) {
        if (n->val.type == AV_REF && n->val.str && depth < 16) {
            /* Forward/reference value names resolve through lookup. */
            anode_t *t = node_lookup(n->val.str);
            if (t && t != n) {
                if (t->type == AML_N_FIELD) return field_read_val(t);
                if (t->type == AML_N_VALUE) { aval_t c; av_copy(&c, &t->val); return c; }
            }
        }
        aval_t c; av_copy(&c, &n->val); return c;
    }
    return av_int(0);
}

/* Builtin methods: _OSI (string arg), _REV */
static aval_t ev_builtin(const char *name, aval_t *args, int nargs)
{
    if (strcmp(name, "_OSI") == 0 && nargs > 0) {
        if (args[0].type == AV_STR && args[0].str) {
            if (has_sub(args[0].str, "Linux")) return av_int(1);
        }
        return av_int(0);
    }
    if (strcmp(name, "_REV") == 0) return av_int(2);
    return av_int(0);
}

static int assign_target(ectx_t *e, aval_t *v)
{
    if (e->pos >= e->end) return -1;
    uint8_t op = e->code[e->pos];
    if (op == 0x00) { e->pos++; return 0; }
    if (op >= 0x60 && op <= 0x67) {
        int i = op - 0x60; e->pos++;
        av_free(&e->locals[i]); av_copy(&e->locals[i], v);
        return 0;
    }
    if (op >= 0x68 && op <= 0x6E) {
        int i = op - 0x68; e->pos++;
        if (i < 8) { av_free(&e->args[i]); av_copy(&e->args[i], v); }
        return 0;
    }
    if (op == 0x71) { /* RefOf target — treat as its operand */
        e->pos++;
        return assign_target(e, v);
    }
    if (is_name_start(op)) {
        char np[PATH_MAX];
        if (read_name((cur_t *)&(cur_t){e->code, e->pos, e->end}, e->scope, np, sizeof(np)) != 0)
            return -1;
        /* read_name needs position update: do it manually via temporary */
        cur_t c = { e->code, e->pos, e->end };
        if (read_name(&c, e->scope, np, sizeof(np)) != 0) return -1;
        e->pos = c.pos;
        anode_t *n = node_lookup(np);
        if (!n) return 0;
        if (n->type == AML_N_FIELD) {
            int ok; int64_t iv = av_to_int(v, &ok);
            field_write(n, (uint64_t)iv);
        } else if (n->type == AML_N_VALUE) {
            av_free(&n->val); av_copy(&n->val, v);
        } else if (n->type == AML_N_ALIAS) {
            av_free(&n->val); av_copy(&n->val, v);
        }
        return 0;
    }
    /* unknown target: consume one byte */
    e->pos++;
    return 0;
}

static aval_t ev_expr(void *ectx, int *err)
{
    (void)err;
    ectx_t *e = (ectx_t *)ectx;
    if (e->pos >= e->end) return av_int(0);
    uint8_t op = e->code[e->pos];

    /* name */
    if (is_name_start(op)) {
        char np[PATH_MAX];
        cur_t c = { e->code, e->pos, e->end };
        if (read_name(&c, e->scope, np, sizeof(np)) != 0) { e->pos++; return av_int(0); }
        e->pos = c.pos;
        anode_t *n = node_lookup(np);
        if (!n) {
            if (has_sub(np, "_OSI")) {
                aval_t a = ev_expr(e, NULL);
                aval_t r = ev_builtin("_OSI", &a, 1); av_free(&a); return r;
            }
            return av_int(0);
        }
        if (n->type == AML_N_METHOD) {
            aval_t args[8];
            int na = n->argc;
            memset(args, 0, sizeof(args));
            for (int i = 0; i < na && i < 8; i++) args[i] = ev_expr(e, NULL);
            aval_t r = ev_method(n, args, na, e->depth);
            for (int i = 0; i < na && i < 8; i++) av_free(&args[i]);
            return r;
        }
        if (n->type == AML_N_FIELD) return field_read_val(n);
        if (n->type == AML_N_VALUE) {
            if (n->val.type == AV_REF && n->val.str) {
                anode_t *t = node_lookup(n->val.str);
                if (t && t != n && t->type == AML_N_VALUE) {
                    if (t->val.type == AV_REF && t->val.str && e->depth < 16) {
                        /* avoid self recursion */
                        if (strcmp(t->val.str, n->val.str) == 0) return av_int(0);
                        return ev_name_lookup(e, t->val.str, e->depth + 1);
                    }
                    aval_t cc; av_copy(&cc, &t->val); return cc;
                }
            }
            aval_t cc; av_copy(&cc, &n->val); return cc;
        }
        return av_int(0);
    }

    switch (op) {
    case 0x00: e->pos++; return av_int(0);
    case 0x01: e->pos++; return av_int(1);
    case 0xFF: e->pos++; return av_int(-1);
    case 0x0A: e->pos++; { int8_t v = (int8_t)e->code[e->pos++]; return av_int(v); }
    case 0x0B: e->pos++; { uint16_t v = e->code[e->pos] | (e->code[e->pos+1] << 8); e->pos += 2; return av_int(v); }
    case 0x0C: e->pos++; { uint32_t v = 0; for (int i=0;i<4;i++) v |= (uint32_t)e->code[e->pos++] << (8*i); return av_int((int32_t)v); }
    case 0x0E: e->pos++; { uint64_t v = 0; for (int i=0;i<8;i++) v |= (uint64_t)e->code[e->pos++] << (8*i); return av_int((int64_t)v); }
    case 0x0D: {
        e->pos++;
        uint32_t start = e->pos;
        while (e->pos < e->end && e->code[e->pos]) e->pos++;
        uint32_t len = e->pos - start;
        if (e->pos < e->end) e->pos++;
        aval_t v; av_init(&v, AV_STR);
        v.str = (char *)kalloc(len + 1);
        if (v.str) { memcpy(v.str, e->code + start, len); v.str[len] = '\0'; }
        v.slen = len;
        return v;
    }
    case 0x11: {   /* Buffer */
        e->pos++;
        cur_t cc = { e->code, e->pos, e->end };
        uint32_t end = pkg_end(&cc);
        e->pos = cc.pos;
        aval_t sz = ev_expr(e, NULL);
        int ok; int64_t n = av_to_int(&sz, &ok); av_free(&sz);
        if (n < 0) n = 0;
        if (n > 65536) n = 65536;
        aval_t v; av_init(&v, AV_BUF);
        v.blen = (uint32_t)n;
        v.buf = (uint8_t *)kalloc(n ? (size_t)n : 1);
        if (v.buf) memset(v.buf, 0, n ? (size_t)n : 1);
        uint32_t avail = end > e->pos ? end - e->pos : 0;
        if (avail > (uint32_t)n) avail = (uint32_t)n;
        if (v.buf && avail) memcpy(v.buf, e->code + e->pos, avail);
        e->pos = end;
        return v;
    }
    case 0x12: case 0x13: {   /* Package / VarPackage */
        e->pos++;
        cur_t cc = { e->code, e->pos, e->end };
        uint32_t end = pkg_end(&cc);
        e->pos = cc.pos;
        uint32_t count;
        if (op == 0x12) count = (uint32_t)e->code[e->pos++];
        else { aval_t cv = ev_expr(e, NULL); int ok; count = (uint32_t)av_to_int(&cv, &ok); av_free(&cv); }
        if (count > AML_MAX_PKG) count = AML_MAX_PKG;
        aval_t v; av_init(&v, AV_PKG);
        v.pkg = (aval_t *)kalloc(sizeof(aval_t) * (count ? count : 1));
        if (v.pkg) memset(v.pkg, 0, sizeof(aval_t) * (count ? count : 1));
        for (uint32_t i = 0; i < count && e->pos < end; i++) {
            if (is_name_start(e->code[e->pos])) {
                cur_t c2 = { e->code, e->pos, e->end };
                char np[PATH_MAX];
                if (read_name(&c2, e->scope, np, sizeof(np)) == 0) {
                    e->pos = c2.pos;
                    v.pkg[i] = ev_name_lookup(e, np, e->depth + 1);
                    v.npkg = (int)i + 1;
                    continue;
                }
            }
            v.pkg[i] = ev_expr(e, NULL);
            v.npkg = (int)i + 1;
        }
        e->pos = end;
        return v;
    }
    case 0x60: case 0x61: case 0x62: case 0x63:
    case 0x64: case 0x65: case 0x66: case 0x67: {
        e->pos++;
        aval_t v; av_copy(&v, &e->locals[op - 0x60]); return v;
    }
    case 0x68: case 0x69: case 0x6A: case 0x6B:
    case 0x6C: case 0x6D: case 0x6E: {
        e->pos++;
        aval_t v; av_copy(&v, &e->args[op - 0x68]); return v;
    }
    case 0x70: {   /* Store */
        e->pos++;
        aval_t v = ev_expr(e, NULL);
        assign_target(e, &v);
        return v;
    }
    case 0x71: {   /* RefOf */
        e->pos++;
        if (is_name_start(e->code[e->pos])) {
            char np[PATH_MAX];
            cur_t c2 = { e->code, e->pos, e->end };
            read_name(&c2, e->scope, np, sizeof(np));
            e->pos = c2.pos;
            aval_t v; av_init(&v, AV_REF);
            v.slen = (uint32_t)strlen(np);
            v.str = (char *)kalloc(v.slen + 1);
            if (v.str) strcpy(v.str, np);
            return v;
        }
        return ev_expr(e, NULL);
    }
    case 0x83: {   /* DerefOf */
        e->pos++;
        aval_t v = ev_expr(e, NULL);
        if (v.type == AV_REF && v.str) { aval_t r = ev_name_lookup(e, v.str, e->depth); av_free(&v); return r; }
        if (v.type == AV_PKG && v.npkg > 0) { aval_t r; av_copy(&r, &v.pkg[0]); av_free(&v); return r; }
        return v;
    }
    case 0x72: case 0x73: case 0x74: case 0x77: case 0x79: case 0x7A:
    case 0x7B: case 0x7C: case 0x7D: case 0x7E: case 0x7F: case 0x85: {
        e->pos++;
        aval_t a = ev_expr(e, NULL);
        aval_t b = ev_expr(e, NULL);
        int oa, ob; int64_t x = av_to_int(&a, &oa), y = av_to_int(&b, &ob);
        int64_t r = 0;
        if (op == 0x72) r = x + y;
        else if (op == 0x73) { /* Concat */
            if (a.type == AV_STR && b.type == AV_STR) {
                aval_t v; av_init(&v, AV_STR);
                v.slen = a.slen + b.slen;
                v.str = (char *)kalloc(v.slen + 1);
                if (v.str) { memcpy(v.str, a.str, a.slen); memcpy(v.str + a.slen, b.str, b.slen); v.str[v.slen] = 0; }
                av_free(&a); av_free(&b);
                assign_target(e, &v);
                return v;
            }
            r = x + y;
        }
        else if (op == 0x74) r = x - y;
        else if (op == 0x77) r = x * y;
        else if (op == 0x79) r = (y >= 64 || y < 0) ? 0 : ((uint64_t)x << y);
        else if (op == 0x7A) r = (y >= 64 || y < 0) ? 0 : ((uint64_t)x >> y);
        else if (op == 0x7B) r = x & y;
        else if (op == 0x7C) r = ~(x & y);
        else if (op == 0x7D) r = x | y;
        else if (op == 0x7E) r = ~(x | y);
        else if (op == 0x7F) r = x ^ y;
        else if (op == 0x85) r = (y == 0) ? 0 : (x % y);
        av_free(&a); av_free(&b);
        aval_t res = av_int(r);
        if (op != 0x73) assign_target(e, &res);
        return res;
    }
    case 0x75: case 0x76: {   /* Increment / Decrement */
        e->pos++;
        if (is_name_start(e->code[e->pos])) {
            char np[PATH_MAX];
            cur_t c2 = { e->code, e->pos, e->end };
            read_name(&c2, e->scope, np, sizeof(np));
            e->pos = c2.pos;
            anode_t *n = node_lookup(np);
            aval_t cur = ev_name_lookup(e, np, e->depth);
            int ok; int64_t x = av_to_int(&cur, &ok); av_free(&cur);
            x += (op == 0x75) ? 1 : -1;
            aval_t nv = av_int(x);
            if (n && n->type == AML_N_FIELD) field_write(n, (uint64_t)x);
            else if (n && n->type == AML_N_VALUE) { av_free(&n->val); av_copy(&n->val, &nv); }
            else if (n) { assign_target(e, &nv); }
            return nv;
        }
        /* local/arg */
        uint8_t b = e->code[e->pos];
        aval_t cur = ev_expr(e, NULL);
        int ok; int64_t x = av_to_int(&cur, &ok); av_free(&cur);
        aval_t nv = av_int(x + ((op == 0x75) ? 1 : -1));
        if (b >= 0x60 && b <= 0x67) { int i = b - 0x60; av_free(&e->locals[i]); av_copy(&e->locals[i], &nv); }
        else if (b >= 0x68 && b <= 0x6E) { int i = b - 0x68; av_free(&e->args[i]); av_copy(&e->args[i], &nv); }
        return nv;
    }
    case 0x78: {   /* Divide: dividend, divisor, remainder target, quotient target */
        e->pos++;
        aval_t a = ev_expr(e, NULL);
        aval_t b = ev_expr(e, NULL);
        int oa, ob; int64_t x = av_to_int(&a, &oa), y = av_to_int(&b, &ob);
        av_free(&a); av_free(&b);
        int64_t q = (y == 0) ? 0 : x / y;
        int64_t rem = (y == 0) ? 0 : x % y;
        aval_t rv = av_int(rem);
        assign_target(e, &rv);
        aval_t qv = av_int(q);
        assign_target(e, &qv);
        return qv;
    }
    case 0x80: {   /* Not */
        e->pos++;
        aval_t a = ev_expr(e, NULL); int ok; int64_t x = av_to_int(&a, &ok); av_free(&a);
        aval_t r = av_int(~x);
        assign_target(e, &r);
        return r;
    }
    case 0x87: {   /* SizeOf */
        e->pos++;
        if (is_name_start(e->code[e->pos])) {
            char np[PATH_MAX]; cur_t c2 = { e->code, e->pos, e->end };
            read_name(&c2, e->scope, np, sizeof(np)); e->pos = c2.pos;
            aval_t v = ev_name_lookup(e, np, e->depth);
            int64_t r = (v.type == AV_STR) ? v.slen : (v.type == AV_BUF) ? v.blen
                        : (v.type == AV_PKG) ? v.npkg : 8;
            av_free(&v); return av_int(r);
        }
        aval_t a = ev_expr(e, NULL);
        int64_t r = (a.type == AV_STR) ? a.slen : (a.type == AV_BUF) ? a.blen
                    : (a.type == AV_PKG) ? a.npkg : 8;
        av_free(&a); return av_int(r);
    }
    case 0x88: {   /* Index */
        e->pos++;
        aval_t a = ev_expr(e, NULL);
        aval_t b = ev_expr(e, NULL);
        int ok; int64_t idx = av_to_int(&b, &ok);
        aval_t res = av_int(0);
        if (a.type == AV_PKG && idx >= 0 && idx < a.npkg) {
            av_copy(&res, &a.pkg[idx]);
            if (res.type == AV_REF && res.str) {
                aval_t r2 = ev_name_lookup(e, res.str, e->depth);
                av_free(&res); res = r2;
            }
        }
        av_free(&a); av_free(&b);
        assign_target(e, &res);
        return res;
    }
    case 0x90: case 0x91: case 0x93: case 0x94: case 0x95: {
        e->pos++;
        aval_t a = ev_expr(e, NULL), b = ev_expr(e, NULL);
        int oa, ob; int64_t x = av_to_int(&a, &oa), y = av_to_int(&b, &ob);
        int r;
        if (op == 0x90) r = x && y;
        else if (op == 0x91) r = x || y;
        else if (op == 0x93) r = x == y;
        else if (op == 0x94) r = x > y;
        else r = x < y;
        av_free(&a); av_free(&b);
        return av_int(r);
    }
    case 0x92: {   /* LNot / LNotEqual / LGreaterEqual / LLessEqual */
        e->pos++;
        if (e->pos < e->end && (e->code[e->pos] == 0x93 || e->code[e->pos] == 0x94 || e->code[e->pos] == 0x95)) {
            uint8_t sub = e->code[e->pos++];
            aval_t a = ev_expr(e, NULL), b = ev_expr(e, NULL);
            int oa, ob; int64_t x = av_to_int(&a, &oa), y = av_to_int(&b, &ob);
            int r;
            if (sub == 0x93) r = x != y;
            else if (sub == 0x94) r = x >= y;
            else r = x <= y;
            av_free(&a); av_free(&b);
            return av_int(r);
        }
        aval_t a = ev_expr(e, NULL);
        int ok; int64_t x = av_to_int(&a, &ok); av_free(&a);
        return av_int(!x);
    }
    case 0x96: case 0x97: case 0x98: case 0x99: case 0x9C: { /* conversions */
        e->pos++;
        aval_t a = ev_expr(e, NULL);
        if (op == 0x99) { int ok; int64_t x = av_to_int(&a, &ok); av_free(&a); return av_int(x); }
        if (op == 0x97 || op == 0x98) {
            int ok; int64_t x = av_to_int(&a, &ok); av_free(&a);
            char nb[32]; int p = 0; int neg = x < 0; uint64_t u = neg ? (uint64_t)(-x) : (uint64_t)x;
            if (op == 0x98) { nb[p++] = '0'; nb[p++] = 'x'; }
            char tmp[24]; int t = 0;
            if (u == 0) tmp[t++] = '0';
            while (u) { int d = (int)(u % (op == 0x98 ? 16 : 10)); tmp[t++] = (char)(d < 10 ? '0' + d : 'a' + d - 10); u /= (op == 0x98 ? 16 : 10); }
            if (neg) nb[p++] = '-';
            while (t > 0) nb[p++] = tmp[--t];
            nb[p] = 0;
            return av_str(nb);
        }
        return a;
    }
    case 0x9E: {   /* Mid */
        e->pos++;
        aval_t a = ev_expr(e, NULL), b = ev_expr(e, NULL), c = ev_expr(e, NULL);
        int ob, oc; int64_t idx = av_to_int(&b, &ob), len = av_to_int(&c, &oc);
        aval_t r = av_int(0);
        if (a.type == AV_STR && idx >= 0 && len > 0 && (uint32_t)idx < a.slen) {
            if ((uint32_t)(idx + len) > a.slen) len = a.slen - idx;
            av_init(&r, AV_STR); r.str = (char *)kalloc((size_t)len + 1);
            if (r.str) { memcpy(r.str, a.str + idx, (size_t)len); r.str[len] = 0; r.slen = (uint32_t)len; }
        } else if (a.type == AV_BUF && idx >= 0 && len > 0 && (uint32_t)idx < a.blen) {
            if ((uint32_t)(idx + len) > a.blen) len = a.blen - idx;
            av_init(&r, AV_BUF); r.buf = (uint8_t *)kalloc((size_t)len); r.blen = (uint32_t)len;
            if (r.buf) memcpy(r.buf, a.buf + idx, (size_t)len);
        }
        av_free(&a); av_free(&b); av_free(&c);
        assign_target(e, &r);
        return r;
    }
    case 0xA0: {   /* If */
        e->pos++;
        cur_t cc = { e->code, e->pos, e->end };
        uint32_t end = pkg_end(&cc);
        e->pos = cc.pos;
        aval_t pred = ev_expr(e, NULL);
        int ok; int64_t pv = av_to_int(&pred, &ok); av_free(&pred);
        if (pv) {
            /* execute statements until end of If block */
            uint32_t save = e->end;
            if (end < e->end) e->end = end;
            while (e->pos < end && !e->returned && !e->brk) {
                if (e->code[e->pos] == 0xA4) { e->pos++; av_free(&e->ret); e->ret = ev_expr(e, NULL); e->returned = 1; break; }
                aval_t t = ev_expr(e, NULL); av_free(&t);
            }
            e->end = save;
            e->pos = end;
        } else {
            e->pos = end;
        }
        /* Else immediately following? handled by caller-level: skip here if present */
        if (!e->returned && e->pos < e->end && e->code[e->pos] == 0xA1) {
            e->pos++;
            cur_t ce = { e->code, e->pos, e->end };
            uint32_t eend = pkg_end(&ce);
            e->pos = ce.pos;
            if (!pv) {
                uint32_t save = e->end;
                if (eend < e->end) e->end = eend;
                while (e->pos < eend && !e->returned && !e->brk) {
                    if (e->code[e->pos] == 0xA4) { e->pos++; av_free(&e->ret); e->ret = ev_expr(e, NULL); e->returned = 1; break; }
                    aval_t t = ev_expr(e, NULL); av_free(&t);
                }
                e->end = save;
            }
            e->pos = eend;
        }
        return av_int(0);
    }
    case 0xA2: {   /* stray Else: skip */
        e->pos++;
        cur_t cc = { e->code, e->pos, e->end };
        e->pos = pkg_end(&cc);
        return av_int(0);
    }
    case 0xA4: {   /* Return */
        e->pos++;
        av_free(&e->ret);
        e->ret = ev_expr(e, NULL);
        e->returned = 1;
        return av_int(0);
    }
    case 0xA5: e->pos++; e->brk = 1; return av_int(0);
    case 0x9F: e->pos++; e->cont = 1; return av_int(0);
    case 0xA3: case 0xCC: e->pos++; return av_int(0);
    case 0x86: {   /* Notify */
        e->pos++;
        aval_t a = ev_expr(e, NULL), b = ev_expr(e, NULL);
        av_free(&a); av_free(&b); return av_int(0);
    }
    case 0x5B: {   /* ExtOp */
        if (e->pos + 1 >= e->end) { e->pos++; return av_int(0); }
        uint8_t eop = e->code[e->pos + 1];
        e->pos += 2;
        switch (eop) {
        case 0x30: return av_int(2);              /* Revision */
        case 0x31: return av_int(0);              /* Debug */
        case 0x33: return av_int(0);              /* Timer */
        case 0x22: { aval_t a = ev_expr(e, NULL); av_free(&a); return av_int(0); } /* Sleep */
        case 0x21: { aval_t a = ev_expr(e, NULL); av_free(&a); return av_int(0); } /* Stall */
        case 0x23: { aval_t a = ev_expr(e, NULL); av_free(&a); return av_int(0); } /* Acquire */
        case 0x27: { aval_t a = ev_expr(e, NULL); av_free(&a); return av_int(0); } /* Release */
        case 0x24: { aval_t a = ev_expr(e, NULL); av_free(&a); return av_int(0); } /* Signal */
        case 0x25: { aval_t a = ev_expr(e, NULL); av_free(&a); return av_int(0); } /* Wait */
        case 0x26: return av_int(0);              /* Reset */
        case 0x28: { aval_t a = ev_expr(e, NULL); int ok; int64_t x = av_to_int(&a,&ok); av_free(&a);
                     int64_t r = 0, sh = 0; while (x > 0) { r |= (x & 0xF) << sh; x >>= 4; sh += 4; }
                     aval_t v = av_int(r); assign_target(e, &v); return v; } /* FromBCD */
        case 0x29: { aval_t a = ev_expr(e, NULL); int ok; int64_t x = av_to_int(&a,&ok); av_free(&a);
                     int64_t r = 0, sh = 0; while (x > 0) { r |= (x % 10) << sh; x /= 10; sh += 4; }
                     aval_t v = av_int(r); assign_target(e, &v); return v; } /* ToBCD */
        default: return av_int(0);
        }
    }
    default:
        e->pos++;
        return av_int(0);
    }
}

static aval_t ev_name_value(ectx_t *e, const char *np)
{
    return ev_name_lookup(e, np, e->depth);
}

/* ---------------- public API ---------------- */
static void result_from_val(aml_result_t *out, const aval_t *v, ectx_t *e, int depth)
{
    memset(out, 0, sizeof(*out));
    if (v->type == AV_INT) {
        out->type = AML_R_INT; out->ival = v->ival; return;
    }
    if (v->type == AV_STR) {
        out->type = AML_R_STR;
        if (v->str) {
            strncpy(out->str, v->str, sizeof(out->str) - 1);
            out->str[sizeof(out->str) - 1] = 0;
        }
        return;
    }
    if (v->type == AV_PKG) {
        out->type = AML_R_PKG;
        out->count = v->npkg > AML_MAX_PKG ? AML_MAX_PKG : v->npkg;
        for (int i = 0; i < out->count; i++) {
            aval_t ev = v->pkg[i];
            if (ev.type == AV_REF && ev.str && depth < 16)
                ev = ev_name_lookup(e, ev.str, depth + 1);
            if (ev.type == AV_INT) { out->items[i].type = AML_R_INT; out->items[i].ival = ev.ival; }
            else if (ev.type == AV_STR) {
                out->items[i].type = AML_R_STR;
                if (ev.str) { strncpy(out->items[i].str, ev.str, AML_ITEM_STR - 1); out->items[i].str[AML_ITEM_STR - 1] = 0; }
            } else {
                out->items[i].type = AML_R_OTHER;
                out->items[i].ival = ev.ival;
            }
        }
        return;
    }
    out->type = AML_R_OTHER;
    out->ival = v->ival;
}

int aml_eval(const char *path, aml_result_t *out)
{
    if (!path || !out) return -EINVAL;
    memset(out, 0, sizeof(*out));
    /* Public API paths are absolute: require an exact node so that lookups
     * for optional methods (e.g. _CRT) do not walk up to the parent device. */
    anode_t *n = node_find_exact(path);
    if (!n) return -ENOENT;
    ectx_t *e = (ectx_t *)kalloc(sizeof(ectx_t));
    if (!e) return -ENOMEM;
    memset(e, 0, sizeof(*e));
    strncpy(e->scope, path, sizeof(e->scope) - 1);
    { char *dot = strrchr(e->scope, '.'); if (dot) *dot = '\0'; else strcpy(e->scope, "\\"); }
    aval_t v;
    if (n->type == AML_N_METHOD) {
        v = ev_method(n, NULL, 0, 0);
    } else if (n->type == AML_N_FIELD) {
        v = field_read_val(n);
    } else if (n->type == AML_N_VALUE) {
        v = ev_name_lookup(e, n->path, 0);
    } else {
        v = av_int(0);
    }
    result_from_val(out, &v, e, 0);
    av_free(&v);
    kfree(e);
    return 0;
}

int aml_eval_int(const char *path, int64_t *out)
{
    aml_result_t r;
    if (aml_eval(path, &r) < 0) return -1;
    if (r.type == AML_R_INT) { if (out) *out = r.ival; return 0; }
    if (r.type == AML_R_STR) { int ok; int64_t v = av_to_int(&(aval_t){.type=AV_STR,.str=r.str}, &ok); if (out) *out = v; return 0; }
    return -1;
}

int aml_eval_str(const char *path, char *buf, size_t n)
{
    aml_result_t r;
    if (!buf || n == 0) return -1;
    buf[0] = 0;
    if (aml_eval(path, &r) < 0) return -1;
    if (r.type == AML_R_STR) { strncpy(buf, r.str, n - 1); buf[n - 1] = 0; return 0; }
    return -1;
}

int aml_namespace_count(void) { return nnodes; }
int aml_node_count(void) { return nnodes; }
const char *aml_node_path(int i) { return (i >= 0 && i < nnodes) ? nodes[i].path : NULL; }
int aml_node_type(int i) { return (i >= 0 && i < nnodes) ? nodes[i].type : AML_N_OTHER; }

static int str_ieq(const char *a, const char *b)
{
    while (*a && *b) {
        char ca = *a, cb = *b;
        if (ca >= 'a' && ca <= 'z') ca -= 32;
        if (cb >= 'a' && cb <= 'z') cb -= 32;
        if (ca != cb) return 0;
        a++; b++;
    }
    return *a == 0 && *b == 0;
}

/* EISA PNP ID encoding: "PNP0C0A" -> 0x0A0CD041 */
static uint32_t eisa_id(const char *s)
{
    if (!s || strlen(s) < 7) return 0;
    uint32_t v = ((uint32_t)(s[0] - '@') << 26) |
                 ((uint32_t)(s[1] - '@') << 21) |
                 ((uint32_t)(s[2] - '@') << 16) |
                 0x0000;
    uint32_t h = 0;
    for (int i = 3; i < 7; i++) {
        char c = s[i];
        uint32_t d = (c >= '0' && c <= '9') ? (uint32_t)(c - '0')
                   : (c >= 'A' && c <= 'F') ? (uint32_t)(c - 'A' + 10)
                   : (c >= 'a' && c <= 'f') ? (uint32_t)(c - 'a' + 10) : 0;
        h = (h << 4) | d;
    }
    v |= h;
    /* byte swap */
    return ((v & 0xFF) << 24) | ((v & 0xFF00) << 8) |
           ((v >> 8) & 0xFF00) | ((v >> 24) & 0xFF);
}

int aml_result_matches_id(const aml_result_t *r, const char *id)
{
    if (!r || !id) return 0;
    if (r->type == AML_R_STR) return str_ieq(r->str, id);
    if (r->type == AML_R_INT) {
        uint32_t want = eisa_id(id);
        return (uint32_t)r->ival == want || (uint32_t)r->ival == 0xFFFFFFFFu;
    }
    if (r->type == AML_R_PKG) {
        for (int i = 0; i < r->count; i++) {
            if (r->items[i].type == AML_R_STR && str_ieq(r->items[i].str, id)) return 1;
            if (r->items[i].type == AML_R_INT && (uint32_t)r->items[i].ival == eisa_id(id)) return 1;
        }
    }
    return 0;
}

int aml_init(uint64_t dsdt_phys, int load_ssdt)
{
    nnodes = 0;
    memset(nodes, 0, sizeof(nodes));
    if (!dsdt_phys) {
        printk("[ACPI] AML: no DSDT address\n");
        return -1;
    }
    int loaded = 0;
    for (int pass = 0; pass < (load_ssdt ? ACPI_MAX_TABLES : 1); pass++) {
        uint64_t phys;
        if (pass == 0) phys = dsdt_phys;
        else {
            const acpi_table_entry_t *e = acpi_table_get(pass - 1);
            if (!e || memcmp(e->signature, "SSDT", 4) != 0) continue;
            phys = e->phys;
        }
        if (phys > 0xFFFFFFFFULL) continue;
        void *tbl = ioremap((uintptr_t)phys, 36);
        if (!tbl) continue;
        uint32_t len = ((acpi_sdt_header_t *)tbl)->length;
        iounmap(tbl);
        if (len < 36 || len > (2u << 20)) continue;
        void *m = ioremap((uintptr_t)phys, len);
        if (!m) continue;
        if (!acpi_validate_checksum(m, len)) {
            printk("[ACPI] AML: table at 0x%08llx checksum bad\n", (unsigned long long)phys);
            iounmap(m);
            continue;
        }
        cur_t c = { (const uint8_t *)m, 36, len };
        char sig[5]; memcpy(sig, ((acpi_sdt_header_t *)m)->signature, 4); sig[4] = 0;
        printk("[ACPI] AML: parsing %s at 0x%08llx (%u bytes)\n",
               sig, (unsigned long long)phys, len);
        parse_termlist(&c, "\\", 0);
        loaded++;
    }
    printk("[ACPI] AML namespace: %d nodes from %d table(s)\n", nnodes, loaded);
    return loaded ? 0 : -1;
}
