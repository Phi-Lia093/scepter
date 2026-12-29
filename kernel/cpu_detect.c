/* ============================================================================
 * Runtime CPU detection
 *
 * The kernel is compiled for i386 so that a real 386 can reach this code and
 * be rejected cleanly.  CPUID is only used after the EFLAGS.ID test says it is
 * safe.  CPUID-less 486 systems are recognized with the non-faulting alignment
 * check (EFLAGS.AC) probe.  The x87 presence probe is made fault-safe by the
 * kernel exception-fixup window in kernel/trap.c.
 * ============================================================================ */

#include "cpu.h"
#include "paging.h"
#include "lib/printk.h"
#include "lib/string.h"

cpu_info_t g_cpu_info;

volatile int cpu_probe_fixup_active;
uint32_t cpu_probe_fixup_eip;

#define CR0_ET (1u << 4)
#define CR0_EM (1u << 2)
#define CR0_TS (1u << 3)
#define CR0_NE (1u << 5)
#define CR0_WP (1u << 16)
#define CR0_AM (1u << 18)
#define CR0_NW (1u << 29)
#define CR0_CD (1u << 30)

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

static bool vendor_is(const char *v)
{
    return strcmp(g_cpu_info.vendor, v) == 0;
}

static bool special_vendor(void)
{
    return vendor_is("CyrixInstead") || vendor_is("CentaurHauls") ||
           vendor_is("TransmetaCPU") || vendor_is("GenuineTMx86") ||
           vendor_is("Geode by NSC");
}

/*
 * Execute FNINIT/FNSTSW only while the exception fixup is enabled.  If the
 * CPU has no x87 (for example a 486SX with CR0.EM clear), the #NM or #UD is
 * caught and control resumes at the assembly fixup label; the caller then
 * sets CR0.EM.  The resume label is in kernel/cpu_probe.s so the compiler
 * cannot fold a C label address.
 */
static bool fpu_probe_hardware(void)
{
    return cpu_fpu_probe_asm();
}

void cpu_note_cr4_security(bool smep, bool smap)
{
    g_cpu_info.smep_enabled = smep;
    g_cpu_info.smap_enabled = smap;
}

void cpu_force_fpu_emulation(void)
{
    uint32_t cr0;

    g_cpu_info.features &= ~CPU_FEAT_FPU;
    g_cpu_info.fpu_probe_ok = false;
    cr0 = read_cr0();
    cr0 |= CR0_EM;
    cr0 &= ~CR0_TS;
    write_cr0(cr0);
}

bool cpu_test_probe_fixup(void)
{
    return cpu_test_probe_fixup_asm();
}

bool cpu_test_wp_write_fault(void)
{
    uintptr_t page = paging_find_writable_kernel_page();
    bool faulted;
    uint32_t saved;

    if (!page)
        return false;
    saved = *(volatile uint32_t *)page;
    if (paging_set_kernel_page_writable(page, 0) < 0)
        return false;
    faulted = cpu_test_wp_write_fault_asm_page(page);
    paging_set_kernel_page_writable(page, 1);
    *(volatile uint32_t *)page = saved;
    return faulted;
}

extern char kernel_end[];

bool cpu_test_smap_user_access(uint32_t user_addr)
{
    return cpu_test_smap_user_access_asm(user_addr);
}

bool cpu_test_smep_user_exec(uint32_t user_code)
{
    return cpu_test_smep_user_exec_asm(user_code);
}

bool cpu_detect(void)
{
    uint32_t max_leaf = 0;
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    uint32_t cr0;

    memset(&g_cpu_info, 0, sizeof(g_cpu_info));
    g_cpu_info.tier = CPU_TIER_386;

    g_cpu_info.has_cpuid = detect_cpuid();

    if (g_cpu_info.has_cpuid) {
        cpuid(0, &max_leaf, &ebx, &ecx, &edx);
        g_cpu_info.max_basic_leaf = max_leaf;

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
            g_cpu_info.cpuid1_ecx = ecx;
            g_cpu_info.cpuid1_edx = edx;
            g_cpu_info.fpu_cpuid = (edx & (1u << 0)) != 0;

            if (edx & (1u << 0))  g_cpu_info.features |= CPU_FEAT_FPU;
            if (edx & (1u << 3))  g_cpu_info.features |= CPU_FEAT_PSE;
            if (edx & (1u << 4))  g_cpu_info.features |= CPU_FEAT_TSC;
            if (edx & (1u << 5))  g_cpu_info.features |= CPU_FEAT_MSR;
            if (edx & (1u << 6))  g_cpu_info.features |= CPU_FEAT_PAE;
            if (edx & (1u << 9))  g_cpu_info.features |= CPU_FEAT_APIC;
            if (edx & (1u << 11)) g_cpu_info.features |= CPU_FEAT_SEP;
            if (edx & (1u << 12)) g_cpu_info.features |= CPU_FEAT_MTRR;
            if (edx & (1u << 13)) g_cpu_info.features |= CPU_FEAT_PGE;
            if (edx & (1u << 15)) g_cpu_info.features |= CPU_FEAT_CMOV;
            if (edx & (1u << 19)) g_cpu_info.features |= CPU_FEAT_CLFLUSH;
            if (edx & (1u << 23)) g_cpu_info.features |= CPU_FEAT_MMX;
            if (edx & (1u << 24)) g_cpu_info.features |= CPU_FEAT_FXSR;
            if (edx & (1u << 25)) g_cpu_info.features |= CPU_FEAT_SSE;
            if (edx & (1u << 26)) g_cpu_info.features |= CPU_FEAT_SSE2;
            if (edx & (1u << 29)) g_cpu_info.features |= CPU_FEAT_MONITOR;

            if (ecx & (1u << 0))  g_cpu_info.features |= CPU_FEAT_SSE3;
            if (ecx & (1u << 9))  g_cpu_info.features |= CPU_FEAT_SSSE3;
            if (ecx & (1u << 13)) g_cpu_info.features |= CPU_FEAT_CMPXCHG16B;
            if (ecx & (1u << 19)) g_cpu_info.features |= CPU_FEAT_SSE4_1;
            if (ecx & (1u << 20)) g_cpu_info.features |= CPU_FEAT_SSE4_2;
            if (ecx & (1u << 23)) g_cpu_info.features |= CPU_FEAT_POPCNT;
            if (ecx & (1u << 26)) g_cpu_info.features |= CPU_FEAT_XSAVE;
            if (ecx & (1u << 27)) g_cpu_info.features |= CPU_FEAT_OSXSAVE;
            if (ecx & (1u << 28)) g_cpu_info.features |= CPU_FEAT_AVX;

            if (max_leaf >= 7) {
                cpuid(7, &eax, &ebx, &ecx, &edx);
                g_cpu_info.leaf7_ebx = ebx;
                if (ebx & (1u << 5))
                    g_cpu_info.features |= CPU_FEAT_AVX2;
                /* leaf7 EBX bit 7 = SMEP, bit 20 = SMAP; recorded in
                 * leaf7_ebx and consumed by paging_enable_features(). */
            }
            if (max_leaf >= 0xD) {
                cpuid(0xD, &eax, &ebx, &ecx, &edx);
                g_cpu_info.xsave_lo = eax;
                g_cpu_info.xsave_hi = edx;
            }
        } else {
            /* CPUID exists but does not even expose leaf 1.  Treat it as a
             * 486 only if the AC probe agrees; this avoids trusting bogus
             * CPUID leaves on some Cyrix/Transmeta/Geode parts. */
            if (!flag_is_changeable(1u << 18))
                return false;
            g_cpu_info.has_cpuid = false;
            g_cpu_info.family = 4;
            g_cpu_info.features = 0;
        }

        if (g_cpu_info.has_cpuid &&
            (g_cpu_info.family == 0 || g_cpu_info.family > 0xF)) {
            if (!flag_is_changeable(1u << 18))
                return false;
            g_cpu_info.has_cpuid = false;
            g_cpu_info.family = 4;
            g_cpu_info.features = 0;
        }

        /* Extended CPUID leaves: NX, long mode, SYSCALL/SYSRET, LAHF/SAHF. */
        if (g_cpu_info.has_cpuid) {
            cpuid(0x80000000u, &eax, &ebx, &ecx, &edx);
            if (eax >= 0x80000001u) {
                g_cpu_info.max_ext_leaf = eax;
                cpuid(0x80000001u, &eax, &ebx, &ecx, &edx);
                g_cpu_info.cpuid_ext1_ecx = ecx;
                g_cpu_info.cpuid_ext1_edx = edx;
                if (ecx & (1u << 0))
                    g_cpu_info.features |= CPU_FEAT_LAHF_SAHF;
                if (edx & (1u << 11))
                    g_cpu_info.features |= CPU_FEAT_SYSCALL;
                if (edx & (1u << 20))
                    g_cpu_info.features |= CPU_FEAT_NX;
                if (edx & (1u << 29))
                    g_cpu_info.features |= CPU_FEAT_LM;
            }
        }
    } else {
        /* CPUID is absent.  The AC flag exists on the 486 and is writable
         * there; on a 386 it is reserved.  This probe does not fault. */
        if (!flag_is_changeable(1u << 18))
            return false;

        g_cpu_info.family = 4;
        g_cpu_info.model = 0;
        g_cpu_info.stepping = 0;
        g_cpu_info.has_cpuid = false;
    }

    /* INVLPG is a 486 feature.  CR4 was introduced with the Pentium, so a
     * real 486 must never have code attempt to access it. */
    if (g_cpu_info.family >= 4)
        g_cpu_info.features |= CPU_FEAT_INVLPG;
    if (g_cpu_info.family >= 5)
        g_cpu_info.features |= CPU_FEAT_CR4;

    /*
     * x87 presence is corroborated without trusting the CPUID FPU bit alone.
     * CR0.EM remains the hard gate for the CPUID-less path.  The actual
     * FNINIT/FNSTSW probe is exception-fixup guarded.
     */
    cr0 = read_cr0();
    g_cpu_info.cr0_boot = cr0;
    bool cpuid_fpu = (g_cpu_info.features & CPU_FEAT_FPU) != 0;
    bool probe = false;
    bool probe_ok = false;

    if (g_cpu_info.has_cpuid) {
        if (cpuid_fpu) {
            cr0 &= ~(CR0_EM | CR0_TS);
            write_cr0(cr0);
            probe = true;
            probe_ok = fpu_probe_hardware();
        } else if (!(cr0 & CR0_EM)) {
            probe = true;
            probe_ok = fpu_probe_hardware();
        }
    } else if (!(cr0 & CR0_EM)) {
        probe = true;
        probe_ok = fpu_probe_hardware();
    }

    g_cpu_info.fpu_probed = probe;
    g_cpu_info.fpu_probe_ok = probe_ok;
    if (probe_ok) {
        g_cpu_info.features |= CPU_FEAT_FPU;
        cr0 &= ~(CR0_EM | CR0_TS);
    } else {
        g_cpu_info.features &= ~CPU_FEAT_FPU;
        cr0 |= CR0_EM;
        cr0 &= ~CR0_TS;
    }

    /* Cache policy: keep caches enabled; clear CD/NW if firmware left them
     * set.  CR0.NE/ET are observed (and left otherwise unchanged). */
    cr0 &= ~(CR0_CD | CR0_NW);
    /* Write protect: supervisor writes to read-only pages must fault, so
     * direct writes through read-only kernel aliases are caught. */
    cr0 |= CR0_WP;
    write_cr0(cr0);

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
               g_cpu_info.vendor[0] ? g_cpu_info.vendor : "unknown");
        if (special_vendor())
            printk("[CPU] non-standard vendor leaves: using conservative boot path\n");
        printk("[CPU] max leaves: basic 0x%x extended 0x%x\n",
               g_cpu_info.max_basic_leaf, g_cpu_info.max_ext_leaf);
        printk("[CPU] x87: cpuid=%d probed=%d present=%d "
               "CR0(EM=%d NE=%d ET=%d)\n",
               g_cpu_info.fpu_cpuid ? 1 : 0,
               g_cpu_info.fpu_probed ? 1 : 0,
               (g_cpu_info.features & CPU_FEAT_FPU) ? 1 : 0,
               (g_cpu_info.cr0_boot & CR0_EM) ? 1 : 0,
               (g_cpu_info.cr0_boot & CR0_NE) ? 1 : 0,
               (g_cpu_info.cr0_boot & CR0_ET) ? 1 : 0);
        printk("[CPU] features:%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s\n",
               (g_cpu_info.features & CPU_FEAT_FPU)  ? " FPU" : "",
               (g_cpu_info.features & CPU_FEAT_TSC)  ? " TSC" : "",
               (g_cpu_info.features & CPU_FEAT_MSR)  ? " MSR" : "",
               (g_cpu_info.features & CPU_FEAT_PAE)  ? " PAE" : "",
               (g_cpu_info.features & CPU_FEAT_APIC) ? " APIC" : "",
               (g_cpu_info.features & CPU_FEAT_PGE)  ? " PGE" : "",
               (g_cpu_info.features & CPU_FEAT_PSE)  ? " PSE" : "",
               (g_cpu_info.features & CPU_FEAT_CMOV) ? " CMOV" : "",
               (g_cpu_info.features & CPU_FEAT_MMX)  ? " MMX" : "",
               (g_cpu_info.features & CPU_FEAT_FXSR) ? " FXSR" : "",
               (g_cpu_info.features & CPU_FEAT_SSE)  ? " SSE" : "",
               (g_cpu_info.features & CPU_FEAT_SSE2) ? " SSE2" : "",
               (g_cpu_info.features & CPU_FEAT_SEP)  ? " SEP" : "",
               (g_cpu_info.features & CPU_FEAT_MTRR) ? " MTRR" : "",
               (g_cpu_info.features & CPU_FEAT_CLFLUSH) ? " CLFLUSH" : "",
               (g_cpu_info.features & CPU_FEAT_MONITOR) ? " MONITOR" : "");
        printk("[CPU] SSE/state:%s%s%s%s%s%s%s%s%s%s\n",
               (g_cpu_info.features & CPU_FEAT_SSE3)  ? " SSE3" : "",
               (g_cpu_info.features & CPU_FEAT_SSSE3) ? " SSSE3" : "",
               (g_cpu_info.features & CPU_FEAT_SSE4_1) ? " SSE4.1" : "",
               (g_cpu_info.features & CPU_FEAT_SSE4_2) ? " SSE4.2" : "",
               (g_cpu_info.features & CPU_FEAT_POPCNT) ? " POPCNT" : "",
               (g_cpu_info.features & CPU_FEAT_XSAVE) ? " XSAVE" : "",
               (g_cpu_info.features & CPU_FEAT_OSXSAVE) ? " OSXSAVE" : "",
               (g_cpu_info.features & CPU_FEAT_AVX) ? " AVX" : "",
               (g_cpu_info.features & CPU_FEAT_AVX2) ? " AVX2" : "",
               (g_cpu_info.features & CPU_FEAT_CMPXCHG16B) ? " CMPXCHG16B" : "");
        printk("[CPU] extended:%s%s%s%s\n",
               (g_cpu_info.features & CPU_FEAT_LAHF_SAHF) ? " LAHF/SAHF" : "",
               (g_cpu_info.features & CPU_FEAT_NX) ? " NX" : "",
               (g_cpu_info.features & CPU_FEAT_LM) ? " LM" : "",
               (g_cpu_info.features & CPU_FEAT_SYSCALL) ? " SYSCALL" : "");
    }

    return g_cpu_info.tier >= CPU_TIER_486;
}
