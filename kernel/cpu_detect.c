/* ============================================================================
 * Runtime CPU detection
 *
 * The kernel is compiled for i386 so that a real 386 can reach this code and
 * be rejected cleanly.  CPUID is only used after the EFLAGS.ID test says it is
 * safe.  For CPUID-less 486 systems the 486-vs-386 distinction uses the 486
 * alignment-check flag, the same non-faulting probe Linux uses.
 * ============================================================================ */

#include "cpu.h"
#include "lib/printk.h"

cpu_info_t g_cpu_info;

#define CR0_EM (1u << 2)   /* x87 emulation: set when no FPU is usable */
#define CR0_TS (1u << 3)   /* task switched */

static inline uint32_t read_cr0(void)
{
    uint32_t v;
    __asm__ volatile("mov %%cr0, %0" : "=r"(v));
    return v;
}

static inline void write_cr0(uint32_t v)
{
    __asm__ volatile("mov %0, %%cr0" : : "r"(v) : "memory");
}

static bool flag_is_changeable(uint32_t mask)
{
    uint32_t before, after, toggled;

    __asm__ volatile("pushfl\n\tpopl %0" : "=r"(before));
    toggled = before ^ mask;
    __asm__ volatile("pushl %0\n\tpopfl" : : "r"(toggled) : "cc", "memory");
    __asm__ volatile("pushfl\n\tpopl %0" : "=r"(after));
    __asm__ volatile("pushl %0\n\tpopfl" : : "r"(before) : "cc", "memory");

    return (before ^ after) & mask;
}

static bool detect_cpuid(void)
{
    return flag_is_changeable(1u << 21);   /* EFLAGS.ID */
}

static void cpuid(uint32_t leaf, uint32_t *a, uint32_t *b,
                  uint32_t *c, uint32_t *d)
{
    __asm__ volatile("cpuid"
                     : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d)
                     : "a"(leaf), "c"(0));
}

static uint32_t extended_family(uint32_t eax)
{
    uint32_t base = (eax >> 8) & 0xF;
    uint32_t ext  = (eax >> 20) & 0xFF;
    return base == 0xF ? base + ext : base;
}

static uint32_t extended_model(uint32_t eax)
{
    uint32_t base_family = (eax >> 8) & 0xF;
    uint32_t base_model  = (eax >> 4) & 0xF;
    uint32_t ext_model   = (eax >> 16) & 0xF;

    if (base_family == 0x6 || base_family == 0xF)
        return base_model | (ext_model << 4);
    return base_model;
}

bool cpu_detect(void)
{
    uint32_t max_leaf = 0;
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    uint32_t cr0;

    g_cpu_info.tier = CPU_TIER_386;
    g_cpu_info.features = 0;
    g_cpu_info.has_cpuid = false;
    g_cpu_info.vendor[0] = '\0';
    g_cpu_info.detected = false;

    g_cpu_info.has_cpuid = detect_cpuid();

    if (g_cpu_info.has_cpuid) {
        cpuid(0, &max_leaf, &ebx, &ecx, &edx);

        /* Store the 12-byte CPUID vendor string in display order. */
        *(uint32_t *)&g_cpu_info.vendor[0] = ebx;
        *(uint32_t *)&g_cpu_info.vendor[4] = edx;
        *(uint32_t *)&g_cpu_info.vendor[8] = ecx;
        g_cpu_info.vendor[12] = '\0';

        if (max_leaf >= 1) {
            cpuid(1, &eax, &ebx, &ecx, &edx);
            g_cpu_info.family = extended_family(eax);
            g_cpu_info.model = extended_model(eax);
            g_cpu_info.stepping = eax & 0xF;

            if (edx & (1u << 0))  g_cpu_info.features |= CPU_FEAT_FPU;
            if (edx & (1u << 3))  g_cpu_info.features |= CPU_FEAT_PSE;
            if (edx & (1u << 4))  g_cpu_info.features |= CPU_FEAT_TSC;
            if (edx & (1u << 5))  g_cpu_info.features |= CPU_FEAT_MSR;
            if (edx & (1u << 6))  g_cpu_info.features |= CPU_FEAT_PAE;
            if (edx & (1u << 9))  g_cpu_info.features |= CPU_FEAT_APIC;
            if (edx & (1u << 13)) g_cpu_info.features |= CPU_FEAT_PGE;
            if (edx & (1u << 15)) g_cpu_info.features |= CPU_FEAT_CMOV;
            if (edx & (1u << 23)) g_cpu_info.features |= CPU_FEAT_MMX;
            if (edx & (1u << 24)) g_cpu_info.features |= CPU_FEAT_FXSR;
            if (edx & (1u << 25)) g_cpu_info.features |= CPU_FEAT_SSE;
            if (edx & (1u << 26)) g_cpu_info.features |= CPU_FEAT_SSE2;
        }
    } else {
        /*
         * CPUID is absent.  The AC flag exists on the 486 and is writable
         * there; on a 386 it is reserved.  This probe does not fault.
         */
        if (!flag_is_changeable(1u << 18))
            return false;

        g_cpu_info.family = 4;
        g_cpu_info.model = 0;
        g_cpu_info.stepping = 0;
        g_cpu_info.has_cpuid = false;
    }

    /* INVLPG is a 486 feature.  CR4 was introduced with the Pentium, so a
     * real 486 must never have code attempt to access it. */
    g_cpu_info.features |= CPU_FEAT_INVLPG;
    if (g_cpu_info.family >= 5)
        g_cpu_info.features |= CPU_FEAT_CR4;

    /*
     * For CPUID-capable CPUs the hardware FPU bit is authoritative.  Early
     * 486 systems without CPUID expose their FPU state through CR0.EM, which
     * the BIOS sets for 486SX-class machines.  No x87 instruction is executed
     * during detection.
     */
    cr0 = read_cr0();
    if (g_cpu_info.has_cpuid) {
        if (g_cpu_info.features & CPU_FEAT_FPU) {
            cr0 &= ~(CR0_EM | CR0_TS);
            write_cr0(cr0);
        } else {
            cr0 |= CR0_EM;
            cr0 &= ~CR0_TS;
            write_cr0(cr0);
        }
    } else if (cr0 & CR0_EM) {
        g_cpu_info.features &= ~CPU_FEAT_FPU;
    } else {
        g_cpu_info.features |= CPU_FEAT_FPU;
    }

    if (g_cpu_info.family >= 6)
        g_cpu_info.tier = CPU_TIER_686;
    else if (g_cpu_info.family == 5)
        g_cpu_info.tier = CPU_TIER_586;
    else if (g_cpu_info.family == 4)
        g_cpu_info.tier = CPU_TIER_486;
    else if (g_cpu_info.has_cpuid)
        g_cpu_info.tier = CPU_TIER_486;   /* CPUID-capable clones */
    else
        g_cpu_info.tier = CPU_TIER_386;

    g_cpu_info.detected = true;

    if (g_cpu_info.tier >= CPU_TIER_486) {
        static const char *const tier_names[] = {
            "386", "486", "586", "686+"
        };
        printk("[CPU] tier %s, family %u model %u stepping %u, vendor %s\n",
               tier_names[(int)g_cpu_info.tier],
               g_cpu_info.family, g_cpu_info.model, g_cpu_info.stepping,
               g_cpu_info.has_cpuid ? g_cpu_info.vendor : "unknown");
        printk("[CPU] %s%s%s%s%s%s\n",
               (g_cpu_info.features & CPU_FEAT_FPU)  ? "FPU "  : "",
               (g_cpu_info.features & CPU_FEAT_TSC)  ? "TSC "  : "",
               (g_cpu_info.features & CPU_FEAT_MSR)  ? "MSR "  : "",
               (g_cpu_info.features & CPU_FEAT_APIC) ? "APIC " : "",
               (g_cpu_info.features & CPU_FEAT_CMOV) ? "CMOV " : "",
               (g_cpu_info.features & CPU_FEAT_SSE)  ? "SSE "  : "");
    }

    return g_cpu_info.tier >= CPU_TIER_486;
}
