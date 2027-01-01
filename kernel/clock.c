/* ============================================================================
 * Clock / clocksource abstraction
 *
 * Timekeeping priority: HPET (ACPI HPET table) -> calibrated TSC -> PIT tick
 * count.  The monotonic clock is nanoseconds since boot; CLOCK_REALTIME adds
 * the RTC boot timestamp.  Scheduler ticks are selected separately in
 * kernel/timer.c with priority LAPIC timer > HPET timer > PIT.
 * ============================================================================ */

#include "timer.h"
#include "cpu.h"
#include "io.h"
#include "lib/printk.h"
#include "kernel/sched.h"
#include "driver/acpi/acpi.h"
#include "driver/char/rtc.h"
#include "mm/vmalloc.h"
#include "errno.h"
#include <stdint.h>

#define HPET_REG_CAP      0x000
#define HPET_REG_CFG      0x010
#define HPET_REG_MAIN     0x0F0
#define HPET_MMIO_SIZE    4096
#define HPET_REG_T1_CFG   0x120
#define HPET_REG_T1_CMP   0x128
#define HPET_CFG_ENABLE   0x001
#define HPET_CFG_LEGACY   0x002
#define HPET_TN_ENABLE    0x004
#define HPET_TN_32BIT     0x100
#define HPET_TN_ROUTE_SHIFT 9

/* HPET table (ACPI spec); acpi_gas_t comes from driver/acpi/acpi.h. */
typedef struct __attribute__((packed)) {
    acpi_sdt_header_t header;
    uint32_t reserved;               /* ACPI HPET tables have a 4-byte gap */
    acpi_gas_t base_address;         /* Generic Address Structure at 0x28 */
    uint8_t  hpet_number;
    uint16_t minimum_tick;
    uint8_t  page_protection;
} acpi_hpet_t;

enum clock_kind { CLOCK_KIND_PIT = 0, CLOCK_KIND_TSC, CLOCK_KIND_HPET };
static int g_clock_kind = CLOCK_KIND_PIT;
static const char *g_clock_name = "PIT";

static volatile uint32_t *hpet_mmio;
static uint32_t hpet_period_fs;          /* counter period in femtoseconds */
static uint64_t hpet_start_count;
static uint64_t clock_base_ns;           /* monotonic ns at clock_init() */

static uint64_t tsc_hz;
static uint64_t tsc_start;
static int tsc_constant;

static inline uint64_t read_tsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static uint32_t hpet_read32(uint32_t off)
{
    return hpet_mmio[off / 4];
}

static void hpet_write32(uint32_t off, uint32_t val)
{
    hpet_mmio[off / 4] = val;
}

static uint64_t hpet_read64(uint32_t off)
{
    /* HPET latches the upper 32 bits when the lower half is read, so
     * reading low then high is an atomic 64-bit snapshot. */
    uint32_t lo = hpet_read32(off);
    uint32_t hi = hpet_read32(off + 4);
    return ((uint64_t)hi << 32) | lo;
}

static void hpet_write64(uint32_t off, uint64_t val)
{
    hpet_write32(off, (uint32_t)val);
    hpet_write32(off + 4, (uint32_t)(val >> 32));
}

static int hpet_init(void)
{
    uint64_t table_phys = acpi_find_table_phys("HPET");
    uint32_t hpet_phys;

    if (!table_phys || table_phys > 0xFFFFFFFFULL)
        return -1;
    acpi_hpet_t *table = (acpi_hpet_t *)ioremap((uintptr_t)table_phys,
                                                sizeof(acpi_hpet_t));
    if (!table)
        return -1;
    hpet_phys = (uint32_t)table->base_address.address;
    iounmap(table);
    if (!hpet_phys)
        return -1;

    hpet_mmio = (volatile uint32_t *)ioremap(hpet_phys, HPET_MMIO_SIZE);
    if (!hpet_mmio)
        return -1;

    uint64_t cap = hpet_read64(HPET_REG_CAP);
    hpet_period_fs = (uint32_t)(cap >> 32);
    if (hpet_period_fs == 0) {
        iounmap((void *)hpet_mmio);
        hpet_mmio = 0;
        return -1;
    }
    /* Enable the main counter (bit 0 of General Configuration). */
    uint64_t cfg = hpet_read64(HPET_REG_CFG);
    hpet_write64(HPET_REG_CFG, cfg | 1u);
    hpet_start_count = hpet_read64(HPET_REG_MAIN);
    return 0;
}

/* Use HPET timer 1 as the scheduler tick, routed to IRQ8/GSI8.  One-shot
 * mode is used and the IRQ handler rearms the comparator; this avoids
 * relying on periodic-comparator semantics and keeps the PIT counter running
 * for timer_read_count()/flush delays. */
static uint64_t hpet_sched_period;
static uint64_t hpet_sched_next;
static int hpet_sched_active;
static uint32_t hpet_sched_missed;

uint32_t hpet_sched_missed_ticks(void)
{
    return hpet_sched_missed;
}

int hpet_sched_timer_init(uint32_t hz)
{
    uint64_t cap, tcfg, newcfg, period;

    if (!hpet_mmio || hz == 0)
        return -1;
    cap = hpet_read64(HPET_REG_CAP);
    if (((cap >> 8) & 0x1f) + 1 < 2)
        return -1;
    period = 1000000000000000ULL /
             ((uint64_t)hpet_period_fs * (uint64_t)hz);
    if (period == 0)
        return -1;
    tcfg = hpet_read64(HPET_REG_T1_CFG);
    newcfg = HPET_TN_ENABLE | ((uint64_t)8 << HPET_TN_ROUTE_SHIFT);
    if (!(tcfg & 0x20)) {                  /* timer is 32-bit-only */
        if (period > 0xFFFFFFFFULL)
            return -1;
        newcfg |= HPET_TN_32BIT;
    }

    hpet_sched_period = period;
    hpet_sched_active = 0;
    hpet_sched_missed = 0;
    uint64_t now = hpet_read64(HPET_REG_MAIN);
    hpet_sched_next = now + period;
    hpet_write64(HPET_REG_T1_CFG, 0);
    hpet_write64(HPET_REG_T1_CMP, hpet_sched_next);
    hpet_write64(HPET_REG_T1_CFG, newcfg);
    hpet_sched_active = 1;
    return 0;
}

uint32_t hpet_sched_timer_rearm(void)
{
    uint64_t now;
    uint32_t missed = 0;

    if (!hpet_sched_active || !hpet_mmio || !hpet_sched_period)
        return 0;

    now = hpet_read64(HPET_REG_MAIN);
    /* The comparator is one-shot.  If the handler was delayed by more than
     * one period, count the elapsed periods and advance the next deadline by
     * a whole multiple so the phase does not drift; the caller replays the
     * missed ticks. */
    hpet_sched_next += hpet_sched_period;
    if (now > hpet_sched_next) {
        uint64_t behind = now - hpet_sched_next;
        uint32_t extra = (uint32_t)(behind / hpet_sched_period) + 1;
        missed = extra;
        hpet_sched_next += (uint64_t)extra * hpet_sched_period;
        hpet_sched_missed += extra;
    }
    hpet_write64(HPET_REG_T1_CMP, hpet_sched_next);
    return missed;
}

void hpet_sched_timer_disable(void)
{
    if (hpet_mmio)
        hpet_write64(HPET_REG_T1_CFG, 0);
    hpet_sched_active = 0;
}

static uint64_t hpet_count_to_ns(uint64_t counts)
{
    uint64_t p = hpet_period_fs;
    /* ns = counts * p(fs) / 1e6, split to avoid overflowing 64 bits. */
    return (counts / 1000000ULL) * p +
           ((counts % 1000000ULL) * p) / 1000000ULL;
}

static uint64_t hpet_ns(void)
{
    uint64_t now = hpet_read64(HPET_REG_MAIN) - hpet_start_count;
    return clock_base_ns + hpet_count_to_ns(now);
}

static int calibrate_tsc(void)
{
    uint16_t prev, cur;
    uint32_t total = 0;
    uint64_t c0, c1, cycles, hz_calc;

    if (!cpu_has_feature(CPU_FEAT_TSC))
        return -1;
    if (timer_get_hz() == 0)
        return -1;

    /* TSC constancy: CPUID.80000007:EDX bit 8 ("invariant TSC").  On CPUs
     * that do not advertise it, the TSC may change rate with P-states and is
     * demoted in favour of PIT timekeeping when no HPET is present. */
    if (g_cpu_info.max_ext_leaf >= 0x80000007u) {
        uint32_t a, b, c, d;
        __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                         : "a"(0x80000007u), "c"(0));
        tsc_constant = (d & (1u << 8)) != 0;
    } else {
        tsc_constant = 0;
    }

    /* Calibrate against the PIT counter while interrupts are still off.
     * Mode 3 decrements the counter by 2 per PIT input clock (1193182 Hz),
     * so `total` counter units are total/2 PIT clocks.  Sampling in a tight
     * loop avoids missing a whole 10 ms reload period. */
    c0 = read_tsc();
    prev = timer_read_count();
    while (total < 20000) {
        cur = timer_read_count();
        total += (uint16_t)(prev - cur);
        prev = cur;
    }
    c1 = read_tsc();

    cycles = c1 - c0;
    hz_calc = cycles * 1193182ULL * 2ULL / (uint64_t)total;
    if (hz_calc < 1000000ULL || hz_calc > 10000000000ULL)
        return -1;
    tsc_hz = hz_calc;
    tsc_start = read_tsc();
    return 0;
}

static uint64_t tsc_ns(void)
{
    uint64_t delta = read_tsc() - tsc_start;
    uint64_t sec = delta / tsc_hz;
    uint64_t rem = delta % tsc_hz;
    return clock_base_ns + sec * 1000000000ULL +
           (rem * 1000000000ULL) / tsc_hz;
}

static uint64_t pit_ns(void)
{
    uint64_t hz = timer_get_hz();
    return (uint64_t)timer_get_ticks() * 1000000000ULL / hz;
}

void clock_init(void)
{
    uint32_t hz = timer_get_hz();
    clock_base_ns = (uint64_t)timer_get_ticks() * 1000000000ULL / hz;

    /* HPET first: it is a precise, continuously running 64-bit counter. */
    if (hpet_init() == 0) {
        g_clock_kind = CLOCK_KIND_HPET;
        g_clock_name = "HPET";
    } else if (calibrate_tsc() == 0 && tsc_constant) {
        g_clock_kind = CLOCK_KIND_TSC;
        g_clock_name = "TSC";
    } else {
        g_clock_kind = CLOCK_KIND_PIT;
        g_clock_name = "PIT";
        if (tsc_hz)
            printk("[CLOCK] TSC not invariant (CPUID.80000007:EDX[8]=0); "
                   "demoting TSC to PIT tick clocksource\n");
    }
    printk("[CLOCK] clocksource: %s\n", g_clock_name);
    if (g_clock_kind == CLOCK_KIND_HPET)
        printk("[CLOCK] HPET period %u fs/cycle, 64-bit counter\n",
               hpet_period_fs);
    if (g_clock_kind == CLOCK_KIND_TSC)
        printk("[CLOCK] TSC calibrated: %u Hz (invariant)\n",
               (uint32_t)tsc_hz);
}

const char *clock_source_name(void)
{
    return g_clock_name;
}

uint32_t clock_resolution_ns(void)
{
    if (g_clock_kind == CLOCK_KIND_PIT)
        return timer_get_hz() ? (1000000000u / timer_get_hz()) : 0;
    return 1u;      /* HPET/TSC counters resolve below 1 us; report 1 ns */
}

uint64_t clock_monotonic_ns(void)
{
    switch (g_clock_kind) {
    case CLOCK_KIND_HPET: return hpet_ns();
    case CLOCK_KIND_TSC:  return tsc_ns();
    default:              return pit_ns();
    }
}

uint64_t clock_realtime_ns(void)
{
    return (uint64_t)rtc_get_boot_unix_time() * 1000000000ULL +
           clock_monotonic_ns();
}

uint32_t clock_realtime_sec(void)
{
    return (uint32_t)(clock_realtime_ns() / 1000000000ULL);
}

int clock_get_ns(int clockid, uint64_t *ns)
{
    if (!ns)
        return -EINVAL;
    switch (clockid) {
    case KERNEL_CLOCK_REALTIME:
        *ns = clock_realtime_ns();
        return 0;
    case KERNEL_CLOCK_MONOTONIC:
        *ns = clock_monotonic_ns();
        return 0;
    case KERNEL_CLOCK_PROCESS_CPUTIME_ID: {
        uint64_t ticks = 0;
        if (current) {
            extern list_head_t *task_list_head(void);
            list_head_t *pos;
            list_for_each(pos, task_list_head()) {
                task_struct_t *t = list_entry(pos, task_struct_t, task_list);
                if (t->pid != 0 && t->tgid == current->tgid)
                    ticks += (uint64_t)t->uticks + t->sticks;
            }
        }
        *ns = ticks * 1000000000ULL / timer_get_hz();
        return 0;
    }
    case KERNEL_CLOCK_THREAD_CPUTIME_ID:
        *ns = current ? (uint64_t)(current->uticks + current->sticks) *
                            1000000000ULL / timer_get_hz() : 0;
        return 0;
    case 4: /* CLOCK_MONOTONIC_RAW */
    case 7: /* CLOCK_BOOTTIME */
        *ns = clock_monotonic_ns(); return 0;
    case 5: /* CLOCK_REALTIME_COARSE */
        *ns = clock_realtime_ns(); return 0;
    case 6: /* CLOCK_MONOTONIC_COARSE */
        *ns = clock_monotonic_ns(); return 0;
    default:
        return -EINVAL;
    }
}

void clock_busy_wait_ns(uint64_t ns)
{
    if (g_clock_kind == CLOCK_KIND_PIT) {
        /* PIT tick interrupts may be disabled; use the PIT counter itself.
         * Mode 3 decrements by 2 per PIT input clock (1193182 Hz). */
        uint32_t need = (uint32_t)((ns * 1193182ULL) /
                                   (2ULL * 1000000000ULL));
        if (need == 0)
            need = 1;
        uint16_t prev = timer_read_count();
        uint32_t got = 0;
        while (got < need) {
            uint16_t cur = timer_read_count();
            got += (uint16_t)(prev - cur);
            prev = cur;
        }
        return;
    }
    uint64_t start = clock_monotonic_ns();
    while (clock_monotonic_ns() - start < ns)
        ;
}
