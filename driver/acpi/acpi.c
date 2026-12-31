/* ============================================================================
 * ACPI core: initialization, FADT parsing, sleep states, power button,
 * reboot/shutdown, timer-tick event polling and the APM compatibility device.
 * ============================================================================ */

#include "driver/acpi/acpi.h"
#include "driver/acpi/tables.h"
#include "driver/acpi/aml.h"
#include "driver/char/char.h"
#include "fs/devfs.h"
#include "io.h"
#include "cpu.h"
#include "lib/printk.h"
#include "lib/string.h"
#include "mm/slab.h"
#include "mm/vmalloc.h"
#include "errno.h"

acpi_pm_info_t g_acpi_pm;
static acpi_rsdp_t *g_rsdp;
acpi_madt_t *g_madt;   /* exposed for kernel/irq.c */
static int g_acpi_available;

/* FADT 5.0+ sleep control/status GAS (optional) */
static acpi_gas_t g_sleep_ctrl;
static acpi_gas_t g_sleep_stat;
static int g_has_sleep_regs;

/* ---------------- power event queue (APM events) ---------------- */
#define ACPI_EVENT_QUEUE 32
static uint8_t evq[ACPI_EVENT_QUEUE];
static int evq_head, evq_tail, evq_count;
static uint32_t g_tick_counter;

static void event_push(uint8_t ev)
{
    if (evq_count >= ACPI_EVENT_QUEUE) return;
    evq[evq_tail] = ev;
    evq_tail = (evq_tail + 1) % ACPI_EVENT_QUEUE;
    evq_count++;
}

int acpi_event_pop(void)
{
    if (evq_count <= 0) return -1;
    uint8_t ev = evq[evq_head];
    evq_head = (evq_head + 1) % ACPI_EVENT_QUEUE;
    evq_count--;
    return ev;
}

/* ---------------- FADT parsing ---------------- */
static uint64_t pick_block(uint32_t legacy, const acpi_gas_t *gas, int have_gas)
{
    if (have_gas && gas->address) return gas->address;
    return legacy;
}

int acpi_parse_fadt(void)
{
    const acpi_table_entry_t *e = acpi_table_by_sig("FACP");
    if (!e || !e->mapped) {
        printk("[ACPI] WARNING: FADT not found (power management limited)\n");
        return -1;
    }
    acpi_fadt_t *f = (acpi_fadt_t *)e->mapped;
    uint32_t len = f->header.length;
    int have = (len >= 244);
    acpi_pm_info_t *pm = &g_acpi_pm;
    int using_xsdt = pm->using_xsdt;
    uint64_t root_phys = pm->root_table_phys;
    uint32_t root_len = pm->root_table_len;

    memset(pm, 0, sizeof(*pm));
    pm->using_xsdt = using_xsdt;
    pm->root_table_phys = root_phys;
    pm->root_table_len = root_len;
    pm->sci_int = f->sci_int;
    pm->smi_cmd = f->smi_cmd;
    pm->acpi_enable = f->acpi_enable;
    pm->acpi_disable = f->acpi_disable;
    pm->s4bios_req = f->s4bios_req;
    pm->pstate_cnt = f->pstate_cnt;
    pm->flags = f->flags;
    pm->century = f->century;

    pm->pm1a_evt_blk = pick_block(f->pm1a_evt_blk, &f->x_pm1a_evt_blk, have);
    pm->pm1b_evt_blk = pick_block(f->pm1b_evt_blk, &f->x_pm1b_evt_blk, have);
    pm->pm1a_cnt_blk = pick_block(f->pm1a_cnt_blk, &f->x_pm1a_cnt_blk, have);
    pm->pm1b_cnt_blk = pick_block(f->pm1b_cnt_blk, &f->x_pm1b_cnt_blk, have);
    pm->pm2_cnt_blk = pick_block(f->pm2_cnt_blk, &f->x_pm2_cnt_blk, have);
    pm->pm_tmr_blk = pick_block(f->pm_tmr_blk, &f->x_pm_tmr_blk, have);
    pm->gpe0_blk = pick_block(f->gpe0_blk, &f->x_gpe0_blk, have);
    pm->gpe1_blk = pick_block(f->gpe1_blk, &f->x_gpe1_blk, have);
    pm->pm1_evt_len = f->pm1_evt_len;
    pm->pm1_cnt_len = f->pm1_cnt_len;
    pm->pm2_cnt_len = f->pm2_cnt_len;
    pm->pm_tmr_len = f->pm_tmr_len;
    pm->gpe0_blk_len = f->gpe0_blk_len;
    pm->gpe1_blk_len = f->gpe1_blk_len;
    pm->gpe1_base = f->gpe1_base;

    /* DSDT / FACS prefer the 64-bit fields when present. */
    pm->dsdt_phys = (have && f->x_dsdt) ? f->x_dsdt : (uint64_t)f->dsdt;
    pm->facs_phys = (have && f->x_firmware_ctrl) ? f->x_firmware_ctrl
                                                 : (uint64_t)f->firmware_ctrl;

    if (have) {
        pm->reset_reg = f->reset_reg;
        pm->reset_value = f->reset_value;
        pm->is_io = (f->x_pm1a_cnt_blk.address == 0 ||
                     f->x_pm1a_cnt_blk.address_space_id == ACPI_ADDR_SPACE_SYSTEM_IO);
    } else {
        memset(&pm->reset_reg, 0, sizeof(pm->reset_reg));
        pm->reset_value = 0;
        pm->is_io = 1;   /* ACPI 1.0 FADT: PM blocks are legacy I/O ports */
    }
    if (len >= 268) {
        g_sleep_ctrl = f->sleep_control_reg;
        g_sleep_stat = f->sleep_status_reg;
        g_has_sleep_regs = (g_sleep_ctrl.address != 0);
    }
    pm->pm_available = (pm->pm1a_cnt_blk != 0);

    printk("[ACPI] FADT: rev=%u len=%u flags=0x%08x%s%s%s%s\n",
           f->header.revision, len, pm->flags,
           (pm->flags & ACPI_FADT_POWER_BUTTON) ? " PWRBTN" : "",
           (pm->flags & ACPI_FADT_SLEEP_BUTTON) ? " SLPBTN" : "",
           (pm->flags & ACPI_FADT_RESET_REG_SUP) ? " RESET_REG" : "",
           (pm->flags & ACPI_FADT_HW_REDUCED_ACPI) ? " HW_REDUCED" : "");
    printk("[ACPI]   PM1a_EVT=0x%llx(len%u) PM1a_CNT=0x%llx(len%u) PM_TMR=0x%llx(len%u)\n",
           (unsigned long long)pm->pm1a_evt_blk, pm->pm1_evt_len,
           (unsigned long long)pm->pm1a_cnt_blk, pm->pm1_cnt_len,
           (unsigned long long)pm->pm_tmr_blk, pm->pm_tmr_len);
    if (pm->pm1b_cnt_blk || pm->gpe1_blk)
        printk("[ACPI]   PM1b_EVT=0x%llx PM1b_CNT=0x%llx GPE1=0x%llx(base %u,len %u)\n",
               (unsigned long long)pm->pm1b_evt_blk,
               (unsigned long long)pm->pm1b_cnt_blk,
               (unsigned long long)pm->gpe1_blk, pm->gpe1_base,
               pm->gpe1_blk_len);
    if (pm->gpe0_blk)
        printk("[ACPI]   GPE0=0x%llx (len %u)\n",
               (unsigned long long)pm->gpe0_blk, pm->gpe0_blk_len);
    printk("[ACPI]   DSDT=0x%llx FACS=0x%llx SCI_IRQ=%u\n",
           (unsigned long long)pm->dsdt_phys,
           (unsigned long long)pm->facs_phys, pm->sci_int);
    if (pm->flags & ACPI_FADT_RESET_REG_SUP)
        printk("[ACPI]   Reset register: space=%u width=%u addr=0x%llx value=0x%02x\n",
               pm->reset_reg.address_space_id, pm->reset_reg.register_bit_width,
               (unsigned long long)pm->reset_reg.address, pm->reset_value);
    if (g_has_sleep_regs)
        printk("[ACPI]   Sleep control/status registers: 0x%llx / 0x%llx\n",
               (unsigned long long)g_sleep_ctrl.address,
               (unsigned long long)g_sleep_stat.address);
    return 0;
}

/* ---------------- ACPI mode / SCI enable ---------------- */
static void acpi_enable_mode(void)
{
    acpi_pm_info_t *pm = &g_acpi_pm;
    if (!pm->pm_available || !pm->is_io) return;
    if (!pm->pm1a_cnt_blk) return;
    if (inw((uint16_t)pm->pm1a_cnt_blk) & ACPI_PM1_SCI_EN) return;
    printk("[ACPI] Enabling ACPI mode (SMI_CMD=0x%x ACPI_ENABLE=0x%x PM1_CNT=0x%04x)\n",
           pm->smi_cmd, pm->acpi_enable, inw((uint16_t)pm->pm1a_cnt_blk));
    if (pm->smi_cmd && pm->acpi_enable) {
        outb((uint16_t)pm->smi_cmd, pm->acpi_enable);
        for (int i = 0; i < 100000; i++) {
            if (inw((uint16_t)pm->pm1a_cnt_blk) & ACPI_PM1_SCI_EN) break;
        }
    }
    if (inw((uint16_t)pm->pm1a_cnt_blk) & ACPI_PM1_SCI_EN)
        pm->acpi_mode_enabled = 1;
    printk("[ACPI] ACPI mode %s (PM1_CNT=0x%04x)\n",
           pm->acpi_mode_enabled ? "enabled" : "NOT enabled",
           inw((uint16_t)pm->pm1a_cnt_blk));
}

/* Enable PM1 power/sleep button events and GPEs so the firmware latches
 * them in the status registers (QEMU only raises PWRBTN_STS when enabled). */
static void acpi_enable_events(void)
{
    acpi_pm_info_t *pm = &g_acpi_pm;
    if (!pm->pm_available || !pm->is_io) return;
    if (pm->pm1a_evt_blk && pm->pm1a_evt_blk <= 0xFFFF) {
        uint16_t en = (uint16_t)(ACPI_PM1_PWRBTN_STS | ACPI_PM1_SLPBTN_STS |
                                 ACPI_PM1_RTC_STS);
        /* PM1_EVT block is status (16) + enable (16) when length >= 4. */
        outw((uint16_t)(pm->pm1a_evt_blk + 2), en);
    }
    if (pm->gpe0_blk && pm->gpe0_blk <= 0xFFFF && pm->gpe0_blk_len >= 4) {
        int half = pm->gpe0_blk_len / 2;
        if (half > 16) half = 16;
        for (int i = 0; i < half; i += 2)
            outw((uint16_t)(pm->gpe0_blk + half + i), 0xFFFF);
    }
    printk("[ACPI] PM1/GPE event enables programmed\n");
}

/* ---------------- sleep states from AML (\_Sx) ---------------- */
/* AML name segments are always four characters: _S5 is stored as "_S5_". */
static const char *sleep_obj_path(int state)
{
    static char buf[8];
    if (state < 1 || state > 5 || state == 2) return NULL;
    buf[0] = '\\'; buf[1] = '_'; buf[2] = 'S';
    buf[3] = (char)('0' + state); buf[4] = '_'; buf[5] = 0;
    return buf;
}

int acpi_eval_sleep_types(int state, acpi_sleep_type_t *out)
{
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    if (state < 1 || state > 5 || state == 2) return -1;
    const char *cands[3];
    char p1[20], p2[24];
    cands[0] = sleep_obj_path(state);
    if (!cands[0]) return -1;
    /* Common alternate placements: \_SB_._S5_ and \_SB_._SB_._S5_ */
    strcpy(p1, "\\_SB_._S");
    p1[9] = (char)('0' + state); p1[10] = '_'; p1[11] = '\0';
    strcpy(p2, "\\_SB_._SB_._S");
    p2[14] = (char)('0' + state); p2[15] = '_'; p2[16] = '\0';
    cands[1] = p1;
    cands[2] = p2;
    for (int i = 0; i < 3; i++) {
        aml_result_t r;
        if (aml_eval(cands[i], &r) < 0) continue;
        if (r.type == AML_R_PKG && r.count >= 1) {
            out->typa = (uint32_t)r.items[0].ival & 0x7;
            out->typb = (r.count >= 2) ? ((uint32_t)r.items[1].ival & 0x7)
                                       : out->typa;
            out->valid = 1;
            return 0;
        }
        if (r.type == AML_R_INT) {
            out->typa = out->typb = (uint32_t)r.ival & 0x7;
            out->valid = 1;
            return 0;
        }
    }
    return -1;
}

static int pm1a_control_width(void)
{
    return (g_acpi_pm.pm1_cnt_len >= 4) ? 4 : 2;
}

static void pm1a_write_control(uint16_t value)
{
    if (pm1a_control_width() == 4)
        outl((uint16_t)g_acpi_pm.pm1a_cnt_blk, value);
    else
        outw((uint16_t)g_acpi_pm.pm1a_cnt_blk, value);
}

static int acpi_enter_sleep_state_common(int state)
{
    acpi_pm_info_t *pm = &g_acpi_pm;
    if (!pm->pm_available || !pm->is_io)
        return -ENODEV;
    if (state != 1 && state != 5)
        return -ENOSYS;   /* S3/S4 resume trampoline not implemented */

    acpi_sleep_type_t t;
    int have = (acpi_eval_sleep_types(state, &t) == 0);
    if (state == 5 && !have) {
        /* Legacy fallback: SLP_TYP 0 works on the tested ACPI platforms. */
        t.valid = 1; t.typa = 0; t.typb = 0;
    }
    if (!t.valid)
        return -ENODEV;

    acpi_enable_mode();
    printk("\n[ACPI] Entering S%d sleep state (SLP_TYPa=%u SLP_TYPb=%u)\n",
           state, t.typa, t.typb);
    cli();
    /* Clear any pending wake status bits. */
    if (pm->pm1a_evt_blk)
        outw((uint16_t)pm->pm1a_evt_blk, ACPI_PM1_WAK_STS);

    if (state != 5) {
        /* S1: keep interrupts disabled; wake on any enabled wake event. */
        uint16_t v = (uint16_t)((t.typa << 10) | ACPI_PM1_SLP_EN);
        pm1a_write_control(v);
        if (pm->pm1b_cnt_blk && t.typb)
            outw((uint16_t)pm->pm1b_cnt_blk,
                 (uint16_t)((t.typb << 10) | ACPI_PM1_SLP_EN));
        for (;;) __asm__ volatile("hlt");
    }

    uint16_t va = (uint16_t)((t.typa << 10) | ACPI_PM1_SLP_EN);
    printk("[ACPI] Writing 0x%04x to PM1a_CNT (0x%llx)\n", va,
           (unsigned long long)pm->pm1a_cnt_blk);
    pm1a_write_control(va);
    if (pm->pm1b_cnt_blk) {
        uint16_t vb = (uint16_t)((t.typb << 10) | ACPI_PM1_SLP_EN);
        outw((uint16_t)pm->pm1b_cnt_blk, vb);
    }
    for (volatile int i = 0; i < 10000000; i++);
    printk("[ACPI] WARNING: system did not power off; halting\n");
    for (;;) __asm__ volatile("hlt");
}

void acpi_shutdown(void)
{
    if (!g_acpi_pm.pm_available) {
        printk("[ACPI] Shutdown unavailable; halting\n");
        cli();
        for (;;) __asm__ volatile("hlt");
    }
    acpi_enter_sleep_state_common(5);
}

void acpi_sleep(int state)
{
    int r = acpi_enter_sleep_state_common(state);
    if (r < 0)
        printk("[ACPI] Sleep state S%d not available (err %d)\n", state, r);
}

int acpi_sleep_state(int state) { return acpi_enter_sleep_state_common(state); }
int acpi_sleep_enter(int state) { return acpi_enter_sleep_state_common(state); }

/* ---------------- reboot ---------------- */
void acpi_reboot(void)
{
    printk("\n[ACPI] Initiating system reboot...\n");
    cli();

    acpi_pm_info_t *pm = &g_acpi_pm;
    /* Prefer the FADT reset register when firmware declares it. */
    if ((pm->flags & ACPI_FADT_RESET_REG_SUP) && pm->reset_reg.address) {
        printk("[ACPI] Reset via FADT reset register (space=%u addr=0x%llx val=0x%02x)\n",
               pm->reset_reg.address_space_id,
               (unsigned long long)pm->reset_reg.address, pm->reset_value);
        if (pm->reset_reg.address_space_id == ACPI_ADDR_SPACE_SYSTEM_IO &&
            pm->reset_reg.address <= 0xFFFF) {
            outb((uint16_t)pm->reset_reg.address, pm->reset_value);
            for (volatile int i = 0; i < 1000000; i++);
        } else if (pm->reset_reg.address_space_id == ACPI_ADDR_SPACE_SYSTEM_MEMORY &&
                   pm->reset_reg.address <= 0xFFFFFFFFULL) {
            uint8_t *m = (uint8_t *)ioremap((uintptr_t)pm->reset_reg.address, 4);
            if (m) { *m = pm->reset_value; iounmap(m); }
            for (volatile int i = 0; i < 1000000; i++);
        }
    }

    /* PCI reset control register (0xCF9): bit 1 = reset, bit 2 = full reset. */
    outb(0xCF9, 0x06);
    for (volatile int i = 0; i < 1000000; i++);

    /* Keyboard controller reset */
    for (int i = 0; i < 100000; i++) {
        if (!(inb(0x64) & 0x02)) break;
    }
    outb(0x64, 0xFE);
    for (volatile int i = 0; i < 1000000; i++);

    /* Triple fault */
    struct { uint16_t limit; uint32_t base; } __attribute__((packed)) idtr = {0, 0};
    __asm__ volatile("lidt %0" :: "m"(idtr));
    __asm__ volatile("int $0x03");
    for (;;) __asm__ volatile("hlt");
}

/* ---------------- power button / GPE / tick ---------------- */
/* Search namespace for a method whose path ends with the 4-char name. */
static const char *find_method_by_name(const char *name4)
{
    for (int i = 0; i < aml_node_count(); i++) {
        if (aml_node_type(i) != AML_N_METHOD) continue;
        const char *p = aml_node_path(i);
        size_t l = strlen(p);
        if (l >= 4 && memcmp(p + l - 4, name4, 4) == 0) return p;
    }
    return NULL;
}

static void acpi_poll_gpe_and_ec(void)
{
    acpi_pm_info_t *pm = &g_acpi_pm;
    if (!pm->pm_available || !pm->is_io) return;

    if (pm->gpe0_blk && pm->gpe0_blk <= 0xFFFF && pm->gpe0_blk_len >= 4) {
        int nregs = pm->gpe0_blk_len / 2;
        if (nregs > 8) nregs = 8;
        for (int r = 0; r < nregs; r++) {
            uint16_t sts = inw((uint16_t)(pm->gpe0_blk + r * 2));
            if (!sts) continue;
            outw((uint16_t)(pm->gpe0_blk + r * 2), sts);
            for (int b = 0; b < 16; b++) {
                if (!(sts & (1u << b))) continue;
                int gpe = r * 16 + b;
                char name[8];
                name[0] = '_'; name[1] = 'L';
                name[2] = "0123456789ABCDEF"[(gpe >> 4) & 0xF];
                name[3] = "0123456789ABCDEF"[gpe & 0xF];
                name[4] = 0;
                const char *m = find_method_by_name(name);
                if (m) { aml_result_t rr; aml_eval(m, &rr); }
            }
        }
    }
    if (pm->gpe1_blk && pm->gpe1_blk <= 0xFFFF && pm->gpe1_blk_len >= 4) {
        int nregs = pm->gpe1_blk_len / 2;
        if (nregs > 8) nregs = 8;
        for (int r = 0; r < nregs; r++) {
            uint16_t sts = inw((uint16_t)(pm->gpe1_blk + r * 2));
            if (!sts) continue;
            outw((uint16_t)(pm->gpe1_blk + r * 2), sts);
            for (int b = 0; b < 16; b++) {
                if (!(sts & (1u << b))) continue;
                int gpe = pm->gpe1_base + r * 16 + b;
                char name[8];
                name[0] = '_'; name[1] = 'L';
                name[2] = "0123456789ABCDEF"[(gpe >> 4) & 0xF];
                name[3] = "0123456789ABCDEF"[gpe & 0xF];
                name[4] = 0;
                const char *m = find_method_by_name(name);
                if (m) { aml_result_t rr; aml_eval(m, &rr); }
            }
        }
    }
}

void acpi_power_poll_events(void)
{
    acpi_pm_info_t *pm = &g_acpi_pm;
    if (!pm->pm_available || !pm->is_io || !pm->pm1a_evt_blk) return;
    uint16_t sts = inw((uint16_t)pm->pm1a_evt_blk);
    uint16_t handled = 0;
    if (sts & ACPI_PM1_PWRBTN_STS) {
        handled |= ACPI_PM1_PWRBTN_STS;
        printk("[ACPI] Power button pressed\n");
        event_push(ACPI_EV_POWER_BUTTON);
        /* No userspace power daemon: default to a clean S5 poweroff. */
        outw((uint16_t)pm->pm1a_evt_blk, handled);
        acpi_shutdown();
    }
    if (sts & ACPI_PM1_SLPBTN_STS) {
        handled |= ACPI_PM1_SLPBTN_STS;
        printk("[ACPI] Sleep button pressed\n");
        event_push(ACPI_EV_SLEEP_BUTTON);
    }
    if (handled)
        outw((uint16_t)pm->pm1a_evt_blk, handled);
}

static void acpi_sci_handler(uint32_t cs)
{
    (void)cs;
    acpi_power_poll_events();
    acpi_poll_gpe_and_ec();
}

void acpi_tick(void)
{
    if (!g_acpi_available)
        return;
    g_tick_counter++;
    /* Buttons/GPEs polled every ~50 ms for robustness even if SCI is not
     * routed on this platform. */
    if ((g_tick_counter % 5) == 0) {
        acpi_power_poll_events();
        acpi_poll_gpe_and_ec();
    }
    if ((g_tick_counter % 500) == 0) {   /* ~5 s: refresh sensors */
        extern void acpi_power_refresh(void);
        acpi_power_refresh();
    }
}

void acpi_pm_register_sci(void)
{
    acpi_pm_info_t *pm = &g_acpi_pm;
    if (!pm->pm_available || !pm->sci_int) return;
    extern void irq_register_named(int irq, void (*handler)(uint32_t), const char *name);
    if (pm->sci_int < 16) {
        irq_register_named((int)pm->sci_int, acpi_sci_handler, "acpi-sci");
        printk("[ACPI] SCI handler registered on IRQ %u\n", pm->sci_int);
    }
}

/* ---------------- APM compatibility device ---------------- */
static int apm_read(int scnd) { (void)scnd; return acpi_event_pop(); }
static int apm_write(int scnd, char c) { (void)scnd; (void)c; return 0; }
static int apm_ioctl(int prim, int scnd, unsigned int cmd, uint32_t arg)
{
    (void)prim; (void)scnd;
    extern int copy_to_user(void *dst, const void *src, size_t n);
    switch (cmd) {
    case APM_IOC_STANDBY:
        return acpi_enter_sleep_state_common(1) == 0 ? 0 : -1;
    case APM_IOC_SUSPEND:
        return acpi_enter_sleep_state_common(3) == 0 ? 0 : -1;
    case APM_IOC_GETINFO: {
        struct apm_bios_info info;
        memset(&info, 0, sizeof(info));
        info.version = 0x0102;     /* APM 1.2 */
        info.flags = 0x0001;       /* APM_BIOS_INFO? bit0 = 16-bit PM */
        info.cseg = 0;
        return copy_to_user((void *)arg, &info, sizeof(info)) < 0 ? -1 : 0;
    }
    default:
        return -1;
    }
}

static char_ops_t apm_ops = {
    .read = apm_read,
    .write = apm_write,
    .ioctl = apm_ioctl,
};

void acpi_power_init(void);

/* ---------------- init ---------------- */
void acpi_init(void)
{
    printk("\n========================================\n");
    printk("  ACPI Initialization\n");
    printk("========================================\n");

    g_rsdp = acpi_find_rsdp();
    if (!g_rsdp) {
        printk("[ACPI] RSDP not found; ACPI unavailable\n");
        return;
    }
    acpi_print_rsdp_info(g_rsdp);

    int ntables = acpi_tables_load(g_rsdp);
    if (ntables < 0) {
        printk("[ACPI] Table discovery failed\n");
        return;
    }
    printk("[ACPI] %d ACPI table(s) validated\n", ntables);

    acpi_parse_fadt();

    /* Map MADT for the interrupt controller (existing exported pointer). */
    extern acpi_madt_t *g_madt;
    const acpi_table_entry_t *me = acpi_table_by_sig("APIC");
    g_madt = me ? (acpi_madt_t *)me->mapped : NULL;

    /* Build the AML namespace from DSDT and SSDTs. */
    int aml_ok = 0;
    if (g_acpi_pm.dsdt_phys) {
        int r = aml_init(g_acpi_pm.dsdt_phys, 1);
        aml_ok = (r == 0);
    }
    if (aml_ok) {
        for (int s = 1; s <= 5; s++) {
            if (s == 2) continue;
            acpi_sleep_type_t t;
            if (acpi_eval_sleep_types(s, &t) == 0)
                printk("[ACPI] _S%d: SLP_TYPa=%u SLP_TYPb=%u\n", s, t.typa, t.typb);
            else
                printk("[ACPI] _S%d: not present\n", s);
        }
    }

    acpi_enable_mode();
    acpi_enable_events();
    acpi_pm_register_sci();

    /* Discover thermal/battery/AC/fan devices and register /dev/apm_bios. */
    acpi_power_init();
    if (register_char_device(20, &apm_ops) == 0)
        devfs_register_device("apm_bios", DT_CHRDEV, 20, 0);

    g_acpi_available = 1;
    printk("[ACPI] Initialization complete (%s, %s)\n",
           g_acpi_pm.using_xsdt ? "XSDT" : "RSDT",
           g_acpi_pm.pm_available ? "power management ready" : "limited");
}

void acpi_enum_devices(void)
{
    if (!g_acpi_available) {
        printk("[ACPI] Device enumeration failed: ACPI not initialized\n");
        return;
    }
    extern acpi_madt_t *g_madt;
    if (g_madt)
        acpi_parse_madt(g_madt);
    else
        printk("[ACPI] No MADT available\n");
}

int acpi_is_available(void) { return g_acpi_available; }
int acpi_pm_is_available(void) { return g_acpi_pm.pm_available; }

const char *acpi_pm_state_name(void)
{
    if (!g_acpi_available) return "unavailable";
    return g_acpi_pm.pm_available ? "ready" : "limited";
}

/* Parse "s1"/"s3"/"s4"/"s5"/"standby"/"suspend"/"poweroff" written to
 * /proc/acpi_sleep. */
int acpi_proc_sleep_write(const char *buf, size_t len)
{
    char s[32];
    size_t n = 0;
    while (n < len && n + 1 < sizeof(s) && buf[n] != '\n' &&
           buf[n] != '\r' && buf[n] != ' ') {
        s[n] = buf[n]; n++;
    }
    s[n] = '\0';
    int state = 0;
    if (strcmp(s, "s1") == 0 || strcmp(s, "standby") == 0) state = 1;
    else if (strcmp(s, "s3") == 0 || strcmp(s, "mem") == 0 ||
             strcmp(s, "suspend") == 0) state = 3;
    else if (strcmp(s, "s4") == 0 || strcmp(s, "disk") == 0) state = 4;
    else if (strcmp(s, "s5") == 0 || strcmp(s, "poweroff") == 0 ||
             strcmp(s, "off") == 0) state = 5;
    else return -EINVAL;
    int r = acpi_sleep_state(state);
    return r < 0 ? r : (int)len;
}
