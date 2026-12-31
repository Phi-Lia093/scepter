/* ============================================================================
 * ACPI power devices: Embedded Controller transport, thermal zones,
 * batteries, AC adapters, fans, and the /proc/acpi summary.
 * ============================================================================ */

#include "driver/acpi/acpi.h"
#include "driver/acpi/tables.h"
#include "driver/acpi/aml.h"
#include "io.h"
#include "lib/printk.h"
#include "lib/string.h"
#include "errno.h"

int g_acpi_battery_count;
int g_acpi_ac_count;
int g_acpi_thermal_count;
int g_acpi_fan_count;
acpi_battery_t g_acpi_batteries[ACPI_MAX_BATTERIES];
acpi_ac_t       g_acpi_acs[ACPI_MAX_ACS];
acpi_thermal_t  g_acpi_thermals[ACPI_MAX_THERMALS];
acpi_fan_t      g_acpi_fans[ACPI_MAX_FANS];

/* ---------------- Embedded Controller ---------------- */
#define EC_SC   0x62
#define EC_DATA 0x66
#define EC_IBF  0x02
#define EC_OBF  0x01
#define EC_CMD_RD 0x80
#define EC_CMD_WR 0x81
#define EC_CMD_QUERY 0x84

int g_acpi_ec_present;

static int ec_wait_set(uint8_t mask, int timeout)
{
    for (int i = 0; i < timeout; i++) {
        if (inb(EC_SC) & mask) return 0;
    }
    return -1;
}

static int ec_wait_clear(uint8_t mask, int timeout)
{
    for (int i = 0; i < timeout; i++) {
        if (!(inb(EC_SC) & mask)) return 0;
    }
    return -1;
}

uint8_t acpi_ec_read(uint8_t addr)
{
    if (!g_acpi_ec_present) return 0xFF;
    if (ec_wait_clear(EC_IBF, 20000) < 0) return 0xFF;
    outb(EC_SC, EC_CMD_RD);
    if (ec_wait_clear(EC_IBF, 20000) < 0) return 0xFF;
    outb(EC_DATA, addr);
    if (ec_wait_set(EC_OBF, 20000) < 0) return 0xFF;
    return inb(EC_DATA);
}

void acpi_ec_write(uint8_t addr, uint8_t val)
{
    if (!g_acpi_ec_present) return;
    if (ec_wait_clear(EC_IBF, 20000) < 0) return;
    outb(EC_SC, EC_CMD_WR);
    if (ec_wait_clear(EC_IBF, 20000) < 0) return;
    outb(EC_DATA, addr);
    if (ec_wait_clear(EC_IBF, 20000) < 0) return;
    outb(EC_DATA, val);
}

static uint8_t ec_query(void)
{
    if (!g_acpi_ec_present) return 0;
    if (ec_wait_clear(EC_IBF, 20000) < 0) return 0;
    outb(EC_SC, EC_CMD_QUERY);
    if (ec_wait_set(EC_OBF, 20000) < 0) return 0;
    return inb(EC_DATA);
}

/* ---------------- helpers ---------------- */
static int eval_int(const char *path, int64_t *out)
{
    return aml_eval_int(path, out);
}

static void path_child(const char *dev, const char *name4, char *out, size_t n)
{
    size_t l = strlen(dev);
    if (l + 6 >= n) { out[0] = 0; return; }
    strcpy(out, dev);
    out[l] = '.';
    memcpy(out + l + 1, name4, 4);
    out[l + 5] = '\0';
}

static const char *find_terminal_method(const char *name4, char *buf, size_t n)
{
    for (int i = 0; i < aml_node_count(); i++) {
        if (aml_node_type(i) != AML_N_METHOD) continue;
        const char *p = aml_node_path(i);
        size_t l = strlen(p);
        if (l >= 4 && memcmp(p + l - 4, name4, 4) == 0) {
            strncpy(buf, p, n - 1);
            buf[n - 1] = 0;
            return buf;
        }
    }
    return NULL;
}

static int eval_switch_handler(const char *path)
{
    aml_result_t r;
    if (aml_eval(path, &r) < 0) return -1;
    return 0;
}

/* ---------------- battery ---------------- */
static int battery_read_bif(acpi_battery_t *b)
{
    char p[96];
    aml_result_t r;
    path_child(b->path, "_BIX", p, sizeof(p));
    int bix = (aml_eval(p, &r) == 0 && r.type == AML_R_PKG && r.count >= 16);
    if (bix) {
        if (r.items[0].type == AML_R_INT) { /* revision */ }
        if (r.items[1].type == AML_R_INT) b->power_unit = (int)r.items[1].ival;
        if (r.items[2].type == AML_R_INT) b->design_cap = (int)r.items[2].ival;
        if (r.items[3].type == AML_R_INT) b->last_full_cap = (int)r.items[3].ival;
        if (r.items[4].type == AML_R_INT) b->technology = (int)r.items[4].ival;
        if (r.items[5].type == AML_R_INT) b->design_voltage = (int)r.items[5].ival;
        if (r.items[6].type == AML_R_INT) b->warn_cap = (int)r.items[6].ival;
        if (r.items[7].type == AML_R_INT) b->low_cap = (int)r.items[7].ival;
        if (r.items[8].type == AML_R_INT) b->cycle_count = (int)r.items[8].ival;
        if (r.items[14].type == AML_R_INT) b->granularity1 = (int)r.items[14].ival;
        if (r.items[15].type == AML_R_INT) b->granularity2 = (int)r.items[15].ival;
        if (r.items[16].type == AML_R_STR) strncpy(b->model, r.items[16].str, sizeof(b->model) - 1);
        if (r.items[17].type == AML_R_STR) strncpy(b->serial, r.items[17].str, sizeof(b->serial) - 1);
        if (r.items[18].type == AML_R_STR) strncpy(b->type, r.items[18].str, sizeof(b->type) - 1);
        if (r.items[19].type == AML_R_STR) strncpy(b->oem, r.items[19].str, sizeof(b->oem) - 1);
        b->valid_bif = 1;
        return 0;
    }
    path_child(b->path, "_BIF", p, sizeof(p));
    if (aml_eval(p, &r) < 0 || r.type != AML_R_PKG || r.count < 9) return -1;
    if (r.items[0].type == AML_R_INT) b->power_unit = (int)r.items[0].ival;
    if (r.items[1].type == AML_R_INT) b->design_cap = (int)r.items[1].ival;
    if (r.items[2].type == AML_R_INT) b->last_full_cap = (int)r.items[2].ival;
    if (r.items[3].type == AML_R_INT) b->technology = (int)r.items[3].ival;
    if (r.items[4].type == AML_R_INT) b->design_voltage = (int)r.items[4].ival;
    if (r.items[5].type == AML_R_INT) b->warn_cap = (int)r.items[5].ival;
    if (r.items[6].type == AML_R_INT) b->low_cap = (int)r.items[6].ival;
    if (r.items[7].type == AML_R_INT) b->granularity1 = (int)r.items[7].ival;
    if (r.items[8].type == AML_R_INT) b->granularity2 = (int)r.items[8].ival;
    if (r.count > 9 && r.items[9].type == AML_R_STR) strncpy(b->model, r.items[9].str, sizeof(b->model) - 1);
    if (r.count > 10 && r.items[10].type == AML_R_STR) strncpy(b->serial, r.items[10].str, sizeof(b->serial) - 1);
    if (r.count > 11 && r.items[11].type == AML_R_STR) strncpy(b->type, r.items[11].str, sizeof(b->type) - 1);
    if (r.count > 12 && r.items[12].type == AML_R_STR) strncpy(b->oem, r.items[12].str, sizeof(b->oem) - 1);
    b->valid_bif = 1;
    return 0;
}

static void battery_refresh(acpi_battery_t *b)
{
    char p[96];
    aml_result_t r;
    path_child(b->path, "_BST", p, sizeof(p));
    if (aml_eval(p, &r) == 0 && r.type == AML_R_PKG && r.count >= 4) {
        if (r.items[0].type == AML_R_INT) b->state = (int)r.items[0].ival;
        if (r.items[1].type == AML_R_INT) b->rate = (int)r.items[1].ival;
        if (r.items[2].type == AML_R_INT) b->remaining = (int)r.items[2].ival;
        if (r.items[3].type == AML_R_INT) b->voltage = (int)r.items[3].ival;
        b->valid_bst = 1;
    }
    if (!b->valid_bif)
        battery_read_bif(b);
}

/* ---------------- discovery ---------------- */
static int device_present(const char *path)
{
    char p[96];
    aml_result_t r;
    path_child(path, "_STA", p, sizeof(p));
    if (aml_eval(p, &r) < 0) return 1;   /* no _STA: assume present */
    if (r.type == AML_R_INT)
        return (r.ival & 0x01) ? 1 : 0; /* present */
    return 1;
}

static int device_matches(const char *path, const char *id)
{
    char p[96];
    aml_result_t r;
    path_child(path, "_HID", p, sizeof(p));
    if (aml_eval(p, &r) == 0 && aml_result_matches_id(&r, id)) return 1;
    path_child(path, "_CID", p, sizeof(p));
    if (aml_eval(p, &r) == 0 && aml_result_matches_id(&r, id)) return 1;
    return 0;
}

void acpi_power_refresh(void)
{
    for (int i = 0; i < g_acpi_battery_count; i++)
        battery_refresh(&g_acpi_batteries[i]);
    for (int i = 0; i < g_acpi_ac_count; i++) {
        char p[96]; int64_t v = 0;
        path_child(g_acpi_acs[i].path, "_PSR", p, sizeof(p));
        if (eval_int(p, &v) == 0) g_acpi_acs[i].online = (v != 0);
    }
    for (int i = 0; i < g_acpi_thermal_count; i++) {
        acpi_thermal_t *t = &g_acpi_thermals[i];
        char p[96]; int64_t v;
        path_child(t->path, "_TMP", p, sizeof(p));
        if (eval_int(p, &v) == 0) { t->temp_tenths_k = (int)v; t->has_tmp = 1; }
    }
    for (int i = 0; i < g_acpi_fan_count; i++) {
        acpi_fan_t *f = &g_acpi_fans[i];
        char p[96]; int64_t v; aml_result_t r;
        path_child(f->path, "_FST", p, sizeof(p));
        if (eval_int(p, &v) == 0) { f->state = (int)v; f->has_fst = 1; }
        path_child(f->path, "_FAN", p, sizeof(p));
        if (aml_eval(p, &r) == 0) {
            if (r.type == AML_R_INT) { f->speed = (int)r.ival; f->has_fan = 1; }
            else if (r.type == AML_R_PKG) { f->speed = r.count; f->has_fan = 1; }
        }
    }
}

void acpi_power_init(void)
{
    g_acpi_battery_count = 0;
    g_acpi_ac_count = 0;
    g_acpi_thermal_count = 0;
    g_acpi_fan_count = 0;
    memset(g_acpi_batteries, 0, sizeof(g_acpi_batteries));
    memset(g_acpi_acs, 0, sizeof(g_acpi_acs));
    memset(g_acpi_thermals, 0, sizeof(g_acpi_thermals));
    memset(g_acpi_fans, 0, sizeof(g_acpi_fans));

    /* EC presence: the standard 0x62/0x66 port pair exists on most laptops. */
    uint8_t st = inb(EC_SC);
    g_acpi_ec_present = (st != 0xFF);
    printk("[ACPI] Embedded Controller: %s\n",
           g_acpi_ec_present ? "present at 0x62/0x66" : "not detected");

    int n = aml_node_count();
    for (int i = 0; i < n; i++) {
        int type = aml_node_type(i);
        const char *path = aml_node_path(i);
        if (!path || !*path) continue;

        if (type == AML_N_THERMAL) {
            if (g_acpi_thermal_count >= ACPI_MAX_THERMALS) continue;
            acpi_thermal_t *t = &g_acpi_thermals[g_acpi_thermal_count++];
            memset(t, 0, sizeof(*t));
            strncpy(t->path, path, sizeof(t->path) - 1);
            t->present = device_present(path);
            char p[96]; int64_t v;
            path_child(path, "_TMP", p, sizeof(p));
            if (eval_int(p, &v) == 0) { t->temp_tenths_k = (int)v; t->has_tmp = 1; }
            path_child(path, "_CRT", p, sizeof(p));
            if (eval_int(p, &v) == 0) { t->crit_tenths_k = (int)v; t->has_crt = 1; }
            path_child(path, "_PSV", p, sizeof(p));
            if (eval_int(p, &v) == 0) { t->passive_tenths_k = (int)v; t->has_psv = 1; }
            path_child(path, "_HOT", p, sizeof(p));
            if (eval_int(p, &v) == 0) { t->hot_tenths_k = (int)v; t->has_hot = 1; }
            printk("[ACPI] Thermal zone %s: present=%d _TMP=%d _CRT=%d\n",
                   path, t->present, t->temp_tenths_k, t->crit_tenths_k);
            continue;
        }
        if (type != AML_N_DEVICE) continue;

        if (device_matches(path, "PNP0C0A")) {
            if (g_acpi_battery_count >= ACPI_MAX_BATTERIES) continue;
            acpi_battery_t *b = &g_acpi_batteries[g_acpi_battery_count++];
            memset(b, 0, sizeof(*b));
            strncpy(b->path, path, sizeof(b->path) - 1);
            b->present = device_present(path);
            battery_read_bif(b);
            battery_refresh(b);
            printk("[ACPI] Battery %s: present=%d state=0x%x remaining=%d voltage=%d model='%s'\n",
                   path, b->present, b->state, b->remaining, b->voltage, b->model);
        } else if (device_matches(path, "ACPI0003")) {
            if (g_acpi_ac_count >= ACPI_MAX_ACS) continue;
            acpi_ac_t *a = &g_acpi_acs[g_acpi_ac_count++];
            memset(a, 0, sizeof(*a));
            strncpy(a->path, path, sizeof(a->path) - 1);
            a->present = device_present(path);
            char p[96]; int64_t v = 0;
            path_child(path, "_PSR", p, sizeof(p));
            if (eval_int(p, &v) == 0) a->online = (v != 0);
            printk("[ACPI] AC adapter %s: present=%d online=%d\n",
                   path, a->present, a->online);
        } else if (device_matches(path, "PNP0C0B")) {
            if (g_acpi_fan_count >= ACPI_MAX_FANS) continue;
            acpi_fan_t *f = &g_acpi_fans[g_acpi_fan_count++];
            memset(f, 0, sizeof(*f));
            strncpy(f->path, path, sizeof(f->path) - 1);
            f->present = device_present(path);
            char p[96]; int64_t v; aml_result_t rr;
            path_child(path, "_FST", p, sizeof(p));
            if (eval_int(p, &v) == 0) { f->state = (int)v; f->has_fst = 1; }
            path_child(path, "_FAN", p, sizeof(p));
            if (aml_eval(p, &rr) == 0) {
                f->speed = (rr.type == AML_R_INT) ? (int)rr.ival : rr.count;
                f->has_fan = 1;
            }
            printk("[ACPI] Fan %s: present=%d state=%d\n", path, f->present, f->state);
        } else if (device_matches(path, "PNP0C09")) {
            g_acpi_ec_present = 1;
        } else if (device_matches(path, "PNP0C0C")) {
            printk("[ACPI] Power button device %s\n", path);
        } else if (device_matches(path, "PNP0C0E")) {
            printk("[ACPI] Sleep button device %s\n", path);
        }
    }
    acpi_power_refresh();
    printk("[ACPI] Power devices: %d battery, %d AC, %d thermal, %d fan\n",
           g_acpi_battery_count, g_acpi_ac_count,
           g_acpi_thermal_count, g_acpi_fan_count);
}

/* ---------------- /proc/acpi summary ---------------- */
static char g_summary[8192];

typedef struct { char *b; int pos; int cap; } obuf_t;

static void o_ch(obuf_t *o, char c)
{
    if (o->pos + 1 < o->cap) o->b[o->pos++] = c;
}
static void o_s(obuf_t *o, const char *s)
{
    while (*s) o_ch(o, *s++);
}
static void o_u(obuf_t *o, uint64_t v)
{
    char t[24]; int n = 0;
    if (v == 0) { o_ch(o, '0'); return; }
    while (v) { t[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n) o_ch(o, t[--n]);
}
static void o_i(obuf_t *o, int64_t v)
{
    if (v < 0) { o_ch(o, '-'); o_u(o, (uint64_t)(-v)); } else o_u(o, (uint64_t)v);
}
static void o_h(obuf_t *o, uint64_t v)
{
    o_s(o, "0x");
    char t[20]; int n = 0;
    if (!v) t[n++] = '0';
    while (v) { int d = (int)(v & 0xF); t[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10); v >>= 4; }
    while (n) o_ch(o, t[--n]);
}

static void o_temp(obuf_t *o, int tenths_k)
{
    /* tenths Kelvin -> Celsius with one decimal */
    int c10 = tenths_k - 2732;   /* 273.15K -> 2732 */
    if (c10 < 0) { o_ch(o, '-'); c10 = -c10; }
    o_i(o, c10 / 10); o_ch(o, '.'); o_ch(o, (char)('0' + (c10 % 10)));
}

static void summary_apm(obuf_t *o)
{
    o_s(o, "APM: emulation over ACPI, version 1.2 (/dev/apm_bios)\n");
}

void acpi_proc_apm(char *buf, size_t size)
{
    obuf_t o = { buf, 0, (int)size };
    summary_apm(&o);
    o_ch(&o, '\0');
}

const char *acpi_proc_summary(void)
{
    obuf_t o = { g_summary, 0, (int)sizeof(g_summary) };
    memset(g_summary, 0, sizeof(g_summary));
    o_s(&o, "ACPI status: ");
    o_s(&o, acpi_is_available() ? "available" : "unavailable");
    o_s(&o, "\n");
    if (!acpi_is_available()) { o_ch(&o, '\0'); return g_summary; }

    o_s(&o, "Root table: "); o_s(&o, g_acpi_pm.using_xsdt ? "XSDT" : "RSDT");
    o_s(&o, " at "); o_h(&o, g_acpi_pm.root_table_phys);
    o_s(&o, " (length "); o_u(&o, g_acpi_pm.root_table_len); o_s(&o, ")\n");
    o_s(&o, "FADT: DSDT="); o_h(&o, g_acpi_pm.dsdt_phys);
    o_s(&o, " FACS="); o_h(&o, g_acpi_pm.facs_phys);
    o_s(&o, " SCI_IRQ="); o_u(&o, g_acpi_pm.sci_int);
    o_s(&o, " flags="); o_h(&o, g_acpi_pm.flags); o_s(&o, "\n");
    o_s(&o, "PM1a_EVT="); o_h(&o, g_acpi_pm.pm1a_evt_blk);
    o_s(&o, " PM1a_CNT="); o_h(&o, g_acpi_pm.pm1a_cnt_blk);
    o_s(&o, " PM1b_CNT="); o_h(&o, g_acpi_pm.pm1b_cnt_blk);
    o_s(&o, " PM_TMR="); o_h(&o, g_acpi_pm.pm_tmr_blk);
    o_s(&o, " GPE0="); o_h(&o, g_acpi_pm.gpe0_blk);
    o_s(&o, " GPE1="); o_h(&o, g_acpi_pm.gpe1_blk); o_s(&o, "\n");
    o_s(&o, "ACPI mode: "); o_s(&o, g_acpi_pm.acpi_mode_enabled ? "enabled" : "not enabled");
    o_s(&o, "  PM available: "); o_u(&o, g_acpi_pm.pm_available ? 1 : 0);
    if (g_acpi_pm.pm_available && g_acpi_pm.is_io && g_acpi_pm.pm1a_cnt_blk <= 0xFFFF) {
        o_s(&o, "  PM1_CNT="); o_h(&o, inw((uint16_t)g_acpi_pm.pm1a_cnt_blk));
        o_s(&o, " PM1_STS="); o_h(&o, inw((uint16_t)g_acpi_pm.pm1a_evt_blk));
    }
    o_s(&o, "\n");
    if (g_acpi_pm.flags & ACPI_FADT_RESET_REG_SUP) {
        o_s(&o, "Reset: space="); o_u(&o, g_acpi_pm.reset_reg.address_space_id);
        o_s(&o, " addr="); o_h(&o, g_acpi_pm.reset_reg.address);
        o_s(&o, " value="); o_h(&o, g_acpi_pm.reset_value); o_s(&o, "\n");
    }
    o_s(&o, "AML namespace nodes: "); o_u(&o, (uint64_t)aml_node_count());
    o_s(&o, "  EC: "); o_s(&o, g_acpi_ec_present ? "present" : "absent"); o_s(&o, "\n");

    /* sleeping states */
    o_s(&o, "Sleep states:\n");
    for (int s = 1; s <= 5; s++) {
        if (s == 2) continue;
        acpi_sleep_type_t t;
        o_s(&o, "  S"); o_u(&o, (uint64_t)s); o_s(&o, ": ");
        if (acpi_eval_sleep_types(s, &t) == 0) {
            o_s(&o, "supported SLP_TYPa="); o_u(&o, t.typa);
            o_s(&o, " SLP_TYPb="); o_u(&o, t.typb);
        } else o_s(&o, "not present");
        o_s(&o, "\n");
    }

    /* tables */
    o_s(&o, "Tables:");
    for (int i = 0; i < acpi_table_count(); i++) {
        const acpi_table_entry_t *e = acpi_table_get(i);
        if (!e) continue;
        o_s(&o, " "); o_s(&o, e->signature);
    }
    o_s(&o, "\n");
    for (int i = 0; i < acpi_table_count(); i++) {
        const acpi_table_entry_t *e = acpi_table_get(i);
        if (!e) continue;
        o_s(&o, "  "); o_s(&o, e->signature);
        o_s(&o, " phys="); o_h(&o, e->phys);
        o_s(&o, " len="); o_u(&o, e->length);
        o_s(&o, " rev="); o_u(&o, e->revision);
        o_s(&o, " checksum="); o_s(&o, e->checksum_ok ? "ok" : "bad");
        o_s(&o, "\n");
    }

    /* batteries */
    o_s(&o, "Batteries: "); o_u(&o, (uint64_t)g_acpi_battery_count); o_s(&o, "\n");
    for (int i = 0; i < g_acpi_battery_count; i++) {
        acpi_battery_t *b = &g_acpi_batteries[i];
        o_s(&o, "  "); o_s(&o, b->path);
        o_s(&o, " present="); o_u(&o, b->present ? 1 : 0);
        o_s(&o, " state="); o_h(&o, (uint64_t)b->state);
        o_s(&o, " "); o_s(&o, (b->state & 1) ? "discharging" :
                                  (b->state & 2) ? "charging" : "idle");
        o_s(&o, " rate="); o_i(&o, b->rate);
        o_s(&o, b->power_unit ? "mA" : "mW");
        o_s(&o, " remaining="); o_i(&o, b->remaining);
        o_s(&o, b->power_unit ? "mAh" : "mWh");
        o_s(&o, " voltage="); o_i(&o, b->voltage); o_s(&o, "mV");
        o_s(&o, " design="); o_i(&o, b->design_cap);
        o_s(&o, " last_full="); o_i(&o, b->last_full_cap);
        o_s(&o, " model="); o_s(&o, b->model[0] ? b->model : "unknown");
        o_s(&o, " serial="); o_s(&o, b->serial[0] ? b->serial : "unknown");
        o_s(&o, " type="); o_s(&o, b->type[0] ? b->type : "unknown");
        o_s(&o, "\n");
    }
    /* AC adapters */
    o_s(&o, "AC adapters: "); o_u(&o, (uint64_t)g_acpi_ac_count); o_s(&o, "\n");
    for (int i = 0; i < g_acpi_ac_count; i++) {
        acpi_ac_t *a = &g_acpi_acs[i];
        o_s(&o, "  "); o_s(&o, a->path);
        o_s(&o, " present="); o_u(&o, a->present ? 1 : 0);
        o_s(&o, " online="); o_u(&o, a->online ? 1 : 0); o_s(&o, "\n");
    }
    /* thermal */
    o_s(&o, "Thermal zones: "); o_u(&o, (uint64_t)g_acpi_thermal_count); o_s(&o, "\n");
    for (int i = 0; i < g_acpi_thermal_count; i++) {
        acpi_thermal_t *t = &g_acpi_thermals[i];
        o_s(&o, "  "); o_s(&o, t->path);
        o_s(&o, " temp="); o_temp(&o, t->temp_tenths_k); o_s(&o, "C");
        if (t->has_crt) { o_s(&o, " crit="); o_temp(&o, t->crit_tenths_k); o_s(&o, "C"); }
        if (t->has_psv) { o_s(&o, " passive="); o_temp(&o, t->passive_tenths_k); o_s(&o, "C"); }
        if (t->has_hot) { o_s(&o, " hot="); o_temp(&o, t->hot_tenths_k); o_s(&o, "C"); }
        o_s(&o, "\n");
    }
    /* fans */
    o_s(&o, "Fans: "); o_u(&o, (uint64_t)g_acpi_fan_count); o_s(&o, "\n");
    for (int i = 0; i < g_acpi_fan_count; i++) {
        acpi_fan_t *f = &g_acpi_fans[i];
        o_s(&o, "  "); o_s(&o, f->path);
        o_s(&o, " present="); o_u(&o, f->present ? 1 : 0);
        o_s(&o, " state="); o_i(&o, f->state);
        o_s(&o, " speed="); o_i(&o, f->speed); o_s(&o, "\n");
    }
    summary_apm(&o);
    o_ch(&o, '\0');
    return g_summary;
}
