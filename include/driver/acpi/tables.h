#ifndef ACPI_TABLES_H
#define ACPI_TABLES_H

#include "driver/acpi/acpi.h"
#include <stdint.h>

/* ============================================================================
 * ACPI fixed tables: FADT (FACP), MADT (APIC) and common helpers
 * ============================================================================ */

/* Full ACPI 1.0..6.x FADT layout (offsets follow ACPI spec Table 5.9). */
typedef struct {
    acpi_sdt_header_t header;        /* 0x00 */
    uint32_t firmware_ctrl;          /* 0x24 FACS (32-bit) */
    uint32_t dsdt;                   /* 0x28 DSDT (32-bit) */
    uint8_t  reserved1;              /* 0x2c */
    uint8_t  preferred_pm_profile;   /* 0x2d */
    uint16_t sci_int;                /* 0x2e */
    uint32_t smi_cmd;                /* 0x30 */
    uint8_t  acpi_enable;            /* 0x34 */
    uint8_t  acpi_disable;           /* 0x35 */
    uint8_t  s4bios_req;             /* 0x36 */
    uint8_t  pstate_cnt;             /* 0x37 */
    uint32_t pm1a_evt_blk;           /* 0x38 */
    uint32_t pm1b_evt_blk;           /* 0x3c */
    uint32_t pm1a_cnt_blk;           /* 0x40 */
    uint32_t pm1b_cnt_blk;           /* 0x44 */
    uint32_t pm2_cnt_blk;            /* 0x48 */
    uint32_t pm_tmr_blk;             /* 0x4c */
    uint32_t gpe0_blk;               /* 0x50 */
    uint32_t gpe1_blk;               /* 0x54 */
    uint8_t  pm1_evt_len;            /* 0x58 */
    uint8_t  pm1_cnt_len;            /* 0x59 */
    uint8_t  pm2_cnt_len;            /* 0x5a */
    uint8_t  pm_tmr_len;             /* 0x5b */
    uint8_t  gpe0_blk_len;           /* 0x5c */
    uint8_t  gpe1_blk_len;           /* 0x5d */
    uint8_t  gpe1_base;              /* 0x5e */
    uint8_t  cst_cnt;                /* 0x5f */
    uint16_t p_lvl2_lat;             /* 0x60 */
    uint16_t p_lvl3_lat;             /* 0x62 */
    uint16_t flush_size;             /* 0x64 */
    uint16_t flush_stride;           /* 0x66 */
    uint8_t  duty_offset;            /* 0x68 */
    uint8_t  duty_width;             /* 0x69 */
    uint8_t  day_alrm;               /* 0x6a */
    uint8_t  mon_alrm;               /* 0x6b */
    uint8_t  century;                /* 0x6c */
    uint16_t iapc_boot_arch;         /* 0x6d */
    uint8_t  reserved2;              /* 0x6f */
    uint32_t flags;                  /* 0x70 */
    acpi_gas_t reset_reg;            /* 0x74 */
    uint8_t  reset_value;            /* 0x80 */
    uint8_t  arm_boot_arch;          /* 0x81 */
    uint8_t  minor_version;          /* 0x82 */
    uint8_t  reserved3;              /* 0x83 */
    uint64_t x_firmware_ctrl;        /* 0x84 */
    uint64_t x_dsdt;                 /* 0x8c */
    acpi_gas_t x_pm1a_evt_blk;       /* 0x94 */
    acpi_gas_t x_pm1b_evt_blk;       /* 0xa0 */
    acpi_gas_t x_pm1a_cnt_blk;       /* 0xac */
    acpi_gas_t x_pm1b_cnt_blk;       /* 0xb8 */
    acpi_gas_t x_pm2_cnt_blk;        /* 0xc4 */
    acpi_gas_t x_pm_tmr_blk;         /* 0xd0 */
    acpi_gas_t x_gpe0_blk;           /* 0xdc */
    acpi_gas_t x_gpe1_blk;           /* 0xe8 */
    acpi_gas_t sleep_control_reg;    /* 0xf4 (FADT 5.0+) */
    acpi_gas_t sleep_status_reg;     /* 0x100 */
    uint64_t hypervisor_id;          /* 0x10c */
} __attribute__((packed)) acpi_fadt_t;

/* FADT flags */
#define ACPI_FADT_WBINVD             (1u << 0)
#define ACPI_FADT_WBINVD_FLUSH       (1u << 1)
#define ACPI_FADT_C1_SUPPORTED       (1u << 2)
#define ACPI_FADT_C2_MP_SUPPORTED    (1u << 3)
#define ACPI_FADT_POWER_BUTTON       (1u << 4)
#define ACPI_FADT_SLEEP_BUTTON       (1u << 5)
#define ACPI_FADT_FIXED_RTC          (1u << 6)
#define ACPI_FADT_RTC_S4             (1u << 7)
#define ACPI_FADT_TMR_VAL_EXT        (1u << 8)
#define ACPI_FADT_DCK_CAP            (1u << 9)
#define ACPI_FADT_RESET_REG_SUP      (1u << 10)
#define ACPI_FADT_SEALED_CASE        (1u << 11)
#define ACPI_FADT_HEADLESS           (1u << 12)
#define ACPI_FADT_CPU_SW_SLP         (1u << 13)
#define ACPI_FADT_PCI_EXP_WAK        (1u << 14)
#define ACPI_FADT_USE_PLATFORM_CLOCK (1u << 15)
#define ACPI_FADT_S4_RTC_VALID       (1u << 16)
#define ACPI_FADT_REMOTE_POWER_ON    (1u << 17)
#define ACPI_FADT_HW_REDUCED_ACPI    (1u << 20)
#define ACPI_FADT_LOW_POWER_S0       (1u << 21)

/* PM1 control register bits */
#define ACPI_PM1_SCI_EN     (1u << 0)
#define ACPI_PM1_BM_RLD     (1u << 1)
#define ACPI_PM1_GBL_RLS    (1u << 2)
#define ACPI_PM1_SLP_TYP(x) ((x) << 10)
#define ACPI_PM1_SLP_EN     (1u << 13)

/* PM1 status bits */
#define ACPI_PM1_TMR_STS    (1u << 0)
#define ACPI_PM1_BM_STS     (1u << 4)
#define ACPI_PM1_GBL_STS    (1u << 5)
#define ACPI_PM1_PWRBTN_STS (1u << 8)
#define ACPI_PM1_SLPBTN_STS (1u << 9)
#define ACPI_PM1_RTC_STS    (1u << 10)
#define ACPI_PM1_WAK_STS    (1u << 15)

/* MADT */
typedef struct {
    acpi_sdt_header_t header;
    uint32_t local_apic_address;
    uint32_t flags;
} __attribute__((packed)) acpi_madt_t;

#define ACPI_MADT_PCAT_COMPAT  (1u << 0)

#define ACPI_MADT_TYPE_LOCAL_APIC           0
#define ACPI_MADT_TYPE_IO_APIC              1
#define ACPI_MADT_TYPE_INTERRUPT_OVERRIDE   2
#define ACPI_MADT_TYPE_NMI_SOURCE           3
#define ACPI_MADT_TYPE_LOCAL_APIC_NMI       4
#define ACPI_MADT_TYPE_LOCAL_APIC_OVERRIDE  5
#define ACPI_MADT_TYPE_IO_SAPIC             6
#define ACPI_MADT_TYPE_LOCAL_SAPIC          7
#define ACPI_MADT_TYPE_PLATFORM_INT_SRC     8
#define ACPI_MADT_TYPE_LOCAL_X2APIC         9
#define ACPI_MADT_TYPE_LOCAL_X2APIC_NMI    10
#define ACPI_MADT_TYPE_GICC                11
#define ACPI_MADT_TYPE_GICD                12

typedef struct {
    uint8_t type;
    uint8_t length;
} __attribute__((packed)) acpi_madt_entry_header_t;

typedef struct {
    acpi_madt_entry_header_t header;
    uint8_t acpi_processor_id;
    uint8_t apic_id;
    uint32_t flags;
} __attribute__((packed)) acpi_madt_local_apic_t;

typedef struct {
    acpi_madt_entry_header_t header;
    uint8_t io_apic_id;
    uint8_t reserved;
    uint32_t io_apic_address;
    uint32_t global_system_interrupt_base;
} __attribute__((packed)) acpi_madt_io_apic_t;

typedef struct {
    acpi_madt_entry_header_t header;
    uint8_t bus;
    uint8_t source;
    uint32_t global_system_interrupt;
    uint16_t flags;
} __attribute__((packed)) acpi_madt_interrupt_override_t;

typedef struct {
    acpi_madt_entry_header_t header;
    uint8_t acpi_processor_id;
    uint16_t flags;
    uint8_t lint;
} __attribute__((packed)) acpi_madt_local_apic_nmi_t;

typedef struct {
    acpi_madt_entry_header_t header;
    uint16_t reserved;
    uint64_t local_apic_address;
} __attribute__((packed)) acpi_madt_local_apic_override_t;

typedef struct {
    acpi_madt_entry_header_t header;
    uint32_t apic_id;
    uint32_t flags;
    uint32_t acpi_processor_id;
} __attribute__((packed)) acpi_madt_local_x2apic_t;

/* Checksum / parsing API */
int acpi_validate_checksum(void *table, uint32_t length);
uint64_t acpi_find_table(acpi_rsdt_t *root, const char *signature);
void acpi_parse_madt(acpi_madt_t *madt);

#endif /* ACPI_TABLES_H */
