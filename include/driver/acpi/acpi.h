#ifndef ACPI_H
#define ACPI_H

#include <stdint.h>
#include <stddef.h>

/* ============================================================================
 * ACPI (Advanced Configuration and Power Interface)
 *
 * ACPI 1.0 .. 6.x table discovery (RSDP rev 0/2, RSDT/XSDT), full FADT
 * parsing, DSDT/SSDT AML namespace evaluation, sleep states, power button,
 * GPE/EC handling, thermal zones, batteries, AC adapters, fans and an APM
 * compatibility device backed by ACPI.
 * ============================================================================ */

typedef char acpi_sig_t[4];

/* ---------------- RSDP ---------------- */
typedef struct {
    char signature[8];          /* "RSD PTR " */
    uint8_t checksum;           /* first 20 bytes */
    char oem_id[6];
    uint8_t revision;           /* 0 = ACPI 1.0, 2 = ACPI 2.0+ */
    uint32_t rsdt_address;
} __attribute__((packed)) acpi_rsdp_t;

typedef struct {
    acpi_rsdp_t rsdp;
    uint32_t length;
    uint64_t xsdt_address;
    uint8_t extended_checksum;
    uint8_t reserved[3];
} __attribute__((packed)) acpi_xrsdp_t;

/* ---------------- SDT ---------------- */
typedef struct {
    acpi_sig_t signature;
    uint32_t length;
    uint8_t revision;
    uint8_t checksum;
    char oem_id[6];
    char oem_table_id[8];
    uint32_t oem_revision;
    uint32_t creator_id;
    uint32_t creator_revision;
} __attribute__((packed)) acpi_sdt_header_t;

typedef struct {
    acpi_sdt_header_t header;
    uint32_t entries[];
} __attribute__((packed)) acpi_rsdt_t;

typedef struct {
    acpi_sdt_header_t header;
    uint64_t entries[];
} __attribute__((packed)) acpi_xsdt_t;

/* Generic Address Structure */
typedef struct {
    uint8_t  address_space_id;
    uint8_t  register_bit_width;
    uint8_t  register_bit_offset;
    uint8_t  access_width;
    uint64_t address;
} __attribute__((packed)) acpi_gas_t;

#define ACPI_ADDR_SPACE_SYSTEM_MEMORY   0
#define ACPI_ADDR_SPACE_SYSTEM_IO       1
#define ACPI_ADDR_SPACE_PCI_CONFIG      2
#define ACPI_ADDR_SPACE_EMBEDDED_CTRL   3
#define ACPI_ADDR_SPACE_SMBUS           4
#define ACPI_ADDR_SPACE_SYSTEM_CMOS     5
#define ACPI_ADDR_SPACE_PCI_BAR_TARGET  6

/* ---------------- Table registry ---------------- */
#define ACPI_MAX_TABLES 64
#define ACPI_MAX_AML_TABLES 8

typedef struct {
    char     signature[5];
    uint64_t phys;
    uint32_t length;
    uint8_t  revision;
    uint8_t  checksum_ok;
    void    *mapped;
} acpi_table_entry_t;

/* ---------------- Power management state ---------------- */
typedef struct {
    acpi_rsdp_t *rsdp;
    acpi_xrsdp_t *xrsdp;         /* valid when rev >= 2 */
    int      using_xsdt;         /* 1 = XSDT, 0 = RSDT */
    uint64_t root_table_phys;
    uint32_t root_table_len;

    uint64_t dsdt_phys;
    uint64_t facs_phys;

    uint16_t sci_int;
    uint32_t smi_cmd;
    uint8_t  acpi_enable, acpi_disable, s4bios_req, pstate_cnt;

    uint64_t pm1a_evt_blk, pm1b_evt_blk;
    uint64_t pm1a_cnt_blk, pm1b_cnt_blk;
    uint64_t pm2_cnt_blk, pm_tmr_blk;
    uint64_t gpe0_blk, gpe1_blk;
    uint8_t  pm1_evt_len, pm1_cnt_len, pm2_cnt_len, pm_tmr_len;
    uint8_t  gpe0_blk_len, gpe1_blk_len, gpe1_base;
    uint8_t  century;
    uint32_t flags;
    int      is_io;              /* PM blocks are SystemIO (not MMIO) */

    acpi_gas_t reset_reg;
    uint8_t  reset_value;
    uint8_t  sleep_control_reg;  /* GAS space for SLP_TYP in FADT 5.0+ */
    uint8_t  sleep_status_reg;

    int      pm_available;
    int      acpi_mode_enabled;
} acpi_pm_info_t;

extern acpi_pm_info_t g_acpi_pm;

/* Sleep state description from AML \_Sx */
typedef struct {
    int      valid;
    uint32_t typa;
    uint32_t typb;
} acpi_sleep_type_t;

#define ACPI_SLEEP_S1 1
#define ACPI_SLEEP_S3 3
#define ACPI_SLEEP_S4 4
#define ACPI_SLEEP_S5 5

/* ---------------- Power devices (thermal / battery / AC / fan) ---------- */
#define ACPI_MAX_BATTERIES 4
#define ACPI_MAX_ACS       4
#define ACPI_MAX_THERMALS  8
#define ACPI_MAX_FANS      8

typedef struct {
    char path[72];
    int  present;
    int  state;             /* bit0 discharging, bit1 charging, bit2 critical */
    int  rate;              /* mW or mA depending on power_unit */
    int  remaining;         /* mWh or mAh */
    int  voltage;           /* mV */
    int  power_unit;        /* 0 = mW/mWh, 1 = mA/mAh */
    int  design_cap;
    int  last_full_cap;
    int  design_voltage;
    int  warn_cap;
    int  low_cap;
    int  granularity1;
    int  granularity2;
    int  technology;
    int  cycle_count;
    char model[36];
    char serial[36];
    char type[24];
    char oem[36];
    int  valid_bif;
    int  valid_bst;
} acpi_battery_t;

typedef struct {
    char path[72];
    int  present;
    int  online;            /* _PSR: 1 = AC online */
} acpi_ac_t;

typedef struct {
    char path[72];
    int  present;
    int  temp_tenths_k;     /* _TMP  (0.1 K) */
    int  has_tmp;
    int  crit_tenths_k;     /* _CRT */
    int  has_crt;
    int  passive_tenths_k;  /* _PSV */
    int  has_psv;
    int  hot_tenths_k;      /* _HOT */
    int  has_hot;
    int  trip_count;        /* _TSP count */
    unsigned int last_update_ms;
} acpi_thermal_t;

typedef struct {
    char path[72];
    int  present;
    int  state;             /* _FST: bit0 on */
    int  has_fst;
    int  speed;             /* _FAN / current level */
    int  has_fan;
} acpi_fan_t;

extern int g_acpi_battery_count;
extern int g_acpi_ac_count;
extern int g_acpi_thermal_count;
extern int g_acpi_fan_count;
extern acpi_battery_t g_acpi_batteries[ACPI_MAX_BATTERIES];
extern acpi_ac_t       g_acpi_acs[ACPI_MAX_ACS];
extern acpi_thermal_t  g_acpi_thermals[ACPI_MAX_THERMALS];
extern acpi_fan_t      g_acpi_fans[ACPI_MAX_FANS];

/* ---------------- Events (APM compatible) ---------------- */
#define ACPI_EV_POWER_BUTTON   0x01
#define ACPI_EV_SLEEP_BUTTON   0x02
#define ACPI_EV_AC_CONNECTED   0x10
#define ACPI_EV_AC_DISCONNECTED 0x11
#define ACPI_EV_BATTERY_LOW    0x12
#define ACPI_EV_BATTERY_HIGH   0x13
#define ACPI_EV_BATTERY_CHARGE  0x80
#define ACPI_EV_BATTERY_LOW_APM 0x81

/* APM compatibility device (/dev/apm_bios) */
#define APM_IOC_STANDBY   0x4101   /* _IO('A', 1) */
#define APM_IOC_SUSPEND   0x4102   /* _IO('A', 2) */
#define APM_IOC_GETINFO   0x80144103 /* _IOR('A', 3, struct apm_bios_info) */

struct apm_bios_info {
    uint16_t version;
    uint16_t cseg;
    uint32_t offset;
    uint16_t cseg_16;
    uint16_t dseg;
    uint16_t flags;
    uint16_t cseg_len;
    uint16_t cseg_16_len;
    uint16_t dseg_len;
} __attribute__((packed));

/* ---------------- Public API ---------------- */
acpi_rsdp_t *acpi_find_rsdp(void);
uint64_t acpi_find_rsdp_phys(void);
void acpi_init(void);
void acpi_enum_devices(void);
int  acpi_is_available(void);
void acpi_shutdown(void);
void acpi_reboot(void);
void acpi_sleep(int state);              /* S1/S3/S4/S5 */
int  acpi_sleep_state(int state);        /* 0 on success */
int  acpi_eval_sleep_types(int state, acpi_sleep_type_t *out);
void acpi_tick(void);                    /* timer tick hook */
uint64_t acpi_find_table_phys(const char *signature);
const acpi_table_entry_t *acpi_table_by_sig(const char *signature);
int  acpi_table_count(void);
const acpi_table_entry_t *acpi_table_get(int index);
const char *acpi_pm_state_name(void);
int  acpi_pm_is_available(void);

/* procfs integration */
const char *acpi_proc_summary(void);
int  acpi_proc_sleep_write(const char *buf, size_t len);
void acpi_proc_apm(char *buf, size_t size);

/* internal (shared between acpi modules) */
void acpi_print_rsdp_info(acpi_rsdp_t *rsdp);
int  acpi_validate_checksum(void *table, uint32_t length);
uint64_t acpi_find_table(acpi_rsdt_t *root, const char *signature);
int  acpi_tables_load(acpi_rsdp_t *rsdp);
int  acpi_parse_fadt(void);
void acpi_pm_register_sci(void);
void acpi_power_init(void);
void acpi_power_refresh(void);
void acpi_power_poll_events(void);
int  acpi_sleep_enter(int state);

#endif /* ACPI_H */
