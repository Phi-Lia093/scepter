#ifndef ACPI_AML_H
#define ACPI_AML_H

#include <stdint.h>
#include <stddef.h>

/* Small AML (ACPI Machine Language) interpreter used by the ACPI driver to
 * evaluate DSDT/SSDT namespace objects: _Sx sleep types, _TMP/_CRT/_PSV/_HOT,
 * _BIF/_BIX/_BST, _PSR, _FAN/_FST, _STA, _HID/_CID and OperationRegion fields
 * (SystemIO, SystemMemory, EmbeddedControl). */

#define AML_R_INT 0
#define AML_R_STR 1
#define AML_R_PKG 2
#define AML_R_OTHER 3

#define AML_MAX_PKG 24
#define AML_ITEM_STR 40

typedef struct {
    int      type;
    int64_t  ival;
    char     str[64];
    int      count;
    struct {
        int     type;          /* AML_R_INT / AML_R_STR */
        int64_t ival;
        char    str[AML_ITEM_STR];
    } items[AML_MAX_PKG];
} aml_result_t;

/* Load DSDT (phys) and all SSDTs; build the namespace. */
int aml_init(uint64_t dsdt_phys, int load_ssdt);
int aml_namespace_count(void);

/* Evaluate the object at an absolute namespace path (e.g. "\\_S5"). */
int aml_eval(const char *path, aml_result_t *out);
int aml_eval_int(const char *path, int64_t *out);
int aml_eval_str(const char *path, char *buf, size_t n);

/* Namespace enumeration for device discovery. */
int  aml_node_count(void);
const char *aml_node_path(int i);
int  aml_node_type(int i);
#define AML_N_OTHER    0
#define AML_N_VALUE    1
#define AML_N_METHOD   2
#define AML_N_FIELD    3
#define AML_N_REGION   4
#define AML_N_DEVICE   5
#define AML_N_SCOPE    6
#define AML_N_THERMAL  7
#define AML_N_POWER    8
#define AML_N_PROCESSOR 9
#define AML_N_ALIAS    10

/* Helpers for matching _HID / _CID values against names like "PNP0C0A". */
int aml_result_matches_id(const aml_result_t *r, const char *id);

/* Embedded Controller transport (implemented in power.c). */
uint8_t acpi_ec_read(uint8_t addr);
void    acpi_ec_write(uint8_t addr, uint8_t val);
extern int g_acpi_ec_present;

#endif /* ACPI_AML_H */
