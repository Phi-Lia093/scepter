/* ============================================================================
 * Exception entry (i386): panic_isr is called from kernel/isr.s
 * ============================================================================ */

#include "cpu.h"
#include "kernel/ptrace.h"
#include "kernel/sched.h"
#include "kernel/panic.h"
#include "kernel/fpu_emu.h"
#include "mm/pagefault.h"
#include "lib/printk.h"
#include <stdint.h>

/* =========================================================================
 * CPU register frame pushed by isr.s
 *
 * Stack layout at the point panic_isr is called (low → high address):
 *   gs, fs, es, ds          (pushed by isr_common, reversed order)
 *   edi..eax                (pusha)
 *   int_no, err_code        (pushed by stub)
 *   eip, cs, eflags         (pushed by CPU)
 *   useresp, ss             (pushed by CPU on privilege change)
 * ========================================================================= */

typedef struct {
    uint32_t cr3_saved;               /* saved CR3 (pushed before call) */
    uint32_t gs, fs, es, ds;          /* segment registers (pushed in this order) */
    uint32_t edi, esi, ebp,
             esp_dummy,               /* ESP value at pusha time (not usable)   */
             ebx, edx, ecx, eax;     /* general-purpose registers               */
    uint32_t int_no;                  /* exception vector number                 */
    uint32_t err_code;                /* error code (0 if none)                  */
    /* pushed by CPU automatically: */
    uint32_t eip;
    uint32_t cs;
    uint32_t eflags;
    uint32_t useresp;                 /* only valid on ring-3 → ring-0 switch    */
    uint32_t ss;
} regs_t;

/* =========================================================================
 * Exception names (Intel SDM Vol.3 Table 6-1)
 * ========================================================================= */

static const char *exception_names[32] = {
    "#DE Divide Error",
    "#DB Debug",
    "NMI Interrupt",
    "#BP Breakpoint",
    "#OF Overflow",
    "#BR BOUND Range Exceeded",
    "#UD Invalid Opcode",
    "#NM Device Not Available",
    "#DF Double Fault",
    "Coprocessor Segment Overrun",
    "#TS Invalid TSS",
    "#NP Segment Not Present",
    "#SS Stack-Segment Fault",
    "#GP General Protection",
    "#PF Page Fault",
    "Reserved (15)",
    "#MF x87 FPU Error",
    "#AC Alignment Check",
    "#MC Machine Check",
    "#XM SIMD Floating-Point",
    "#VE Virtualization",
    "#CP Control Protection",
    "Reserved (22)",
    "Reserved (23)",
    "Reserved (24)",
    "Reserved (25)",
    "Reserved (26)",
    "Reserved (27)",
    "#HV Hypervisor Injection",
    "#VC VMM Communication",
    "#SX Security Exception",
    "Reserved (31)",
};

/* =========================================================================
 * Read control registers via inline asm
 * ========================================================================= */

static inline uint32_t read_cr0(void)
{
    uint32_t v;
    __asm__ volatile ("mov %%cr0, %0" : "=r"(v));
    return v;
}

static inline uint32_t read_cr2(void)
{
    uint32_t v;
    __asm__ volatile ("mov %%cr2, %0" : "=r"(v));
    return v;
}

static inline uint32_t read_cr3(void)
{
    uint32_t v;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(v));
    return v;
}

static inline uint32_t read_cr4(void)
{
    uint32_t v;
    __asm__ volatile ("mov %%cr4, %0" : "=r"(v));
    return v;
}

static inline void write_cr3(uint32_t v)
{
    __asm__ volatile("mov %0, %%cr3" :: "r"(v) : "memory");
}

/* =========================================================================
 * panic_isr – called from isr.s with the saved register frame
 * ========================================================================= */

static int exception_to_signal(int int_no)
{
    switch (int_no) {
        case 0:   /* #DE */
        case 7:   /* #NM: no-FPU / device not available */
        case 16:  /* #MF x87 */
        case 19:  /* #XF SIMD FP */
            return SIGFPE;
        case 1:   /* #DB */
        case 3:   /* #BP */
            return SIGTRAP;
        case 6:   /* #UD */
            return SIGILL;
        case 4:   /* #OF */
        case 5:   /* #BR */
        case 10:  /* #TS */
        case 11:  /* #NP */
        case 12:  /* #SS */
        case 13:  /* #GP */
        case 20:  /* #VE */
        case 21:  /* #CP */
        case 29:  /* #VC */
        case 30:  /* #SX */
            return SIGSEGV;
        case 17:  /* #AC */
            return SIGBUS;
        default:
            return 0;
    }
}

/* Translate the exception frame into the syscall/IRQ registers_t shape,
 * invoke do_signal(), then copy the (possibly rewritten) user context back.
 * The exception frame has int_no/err_code between the GPRs and the IRET
 * frame, so it cannot be passed to do_signal() directly. */
static void exception_to_registers(regs_t *r, registers_t *f)
{
    f->edi = r->edi;
    f->esi = r->esi;
    f->ebp = r->ebp;
    f->esp_dummy = r->esp_dummy;
    f->ebx = r->ebx;
    f->edx = r->edx;
    f->ecx = r->ecx;
    f->eax = r->eax;
    f->gs = r->gs;
    f->fs = r->fs;
    f->es = r->es;
    f->ds = r->ds;
    f->cr3 = r->cr3_saved;
    f->eip = r->eip;
    f->cs = r->cs;
    f->eflags = r->eflags;
    f->user_esp = r->useresp;
    f->ss = r->ss;
}

static void registers_to_exception(regs_t *r, const registers_t *f)
{
    r->edi = f->edi;
    r->esi = f->esi;
    r->ebp = f->ebp;
    r->esp_dummy = f->esp_dummy;
    r->ebx = f->ebx;
    r->edx = f->edx;
    r->ecx = f->ecx;
    r->eax = f->eax;
    r->gs = f->gs;
    r->fs = f->fs;
    r->es = f->es;
    r->ds = f->ds;
    r->eip = f->eip;
    r->cs = f->cs;
    r->eflags = f->eflags;
    r->useresp = f->user_esp;
    r->ss = f->ss;
}

static void deliver_user_exception(regs_t *r, int sig)
{
    registers_t f;

    exception_to_registers(r, &f);
    signal_raise_pending(current, sig);
    do_signal(&f);
    registers_to_exception(r, &f);
}

/* Called by the IRQ stubs before restoring the user frame.  Build a
 * registers_t from the IRQ stack layout and deliver pending signals only when
 * the interrupt came from ring 3; kernel-mode interrupts are left alone. */
void irq_user_return(uint32_t *f)
{
    if (!current || current->pid == 0)
        return;
    if ((f[14] & 3) != 3)
        return;
    registers_t r;
    r.cr3 = f[0];
    r.gs = f[1]; r.fs = f[2]; r.es = f[3]; r.ds = f[4];
    r.edi = f[5]; r.esi = f[6]; r.ebp = f[7]; r.esp_dummy = f[8];
    r.ebx = f[9]; r.edx = f[10]; r.ecx = f[11]; r.eax = f[12];
    r.eip = f[13]; r.cs = f[14]; r.eflags = f[15];
    r.user_esp = f[16]; r.ss = f[17];
    do_signal(&r);
    f[0] = r.cr3;
    f[1] = r.gs; f[2] = r.fs; f[3] = r.es; f[4] = r.ds;
    f[5] = r.edi; f[6] = r.esi; f[7] = r.ebp; f[8] = r.esp_dummy;
    f[9] = r.ebx; f[10] = r.edx; f[11] = r.ecx; f[12] = r.eax;
    f[13] = r.eip; f[14] = r.cs; f[15] = r.eflags;
    f[16] = r.user_esp; f[17] = r.ss;
}

void panic_isr(regs_t *r)
{
    int from_userspace = (r->cs & 0x3) == 3;

    /* The x87 presence probe and the WP/SMAP self-tests use the fixup
     * window: a kernel-mode #UD/#NM/#PF resumes at the fixup address. */
    if (!from_userspace && cpu_probe_fixup_active &&
        (r->int_no == 6 || r->int_no == 7 || r->int_no == 14)) {
        cpu_probe_fixup_active = 0;
        r->eip = cpu_probe_fixup_eip;
        return;
    }

    /* NMI and machine check get explicit diagnostics rather than falling
     * through the generic "unknown exception" panic path. */
    if (r->int_no == 2) {
        printk("[CPU] NMI at EIP=%08x CS=%04x\n", r->eip, r->cs & 0xFFFF);
        return;
    }
    if (r->int_no == 18) {
        printk("[CPU] Machine check at EIP=%08x CS=%04x EAX=%08x\n",
               r->eip, r->cs & 0xFFFF, r->eax);
        panic("Machine check");
    }

    /* Special handling for page faults (exception 14) */
    if (r->int_no == 14) {
        uint32_t fault_addr = read_cr2();
        /* Verbose register/stack dump only for KERNEL faults (which panic).
         * User-space faults are normal demand-paging; the handler prints
         * its own diagnostics only on error. */
        if (!(r->err_code & 0x4)) {
            extern task_struct_t *current;
            printk("\n[PAGEFAULT] INT14 cr2=0x%08x err=0x%x EIP=0x%08x CS=0x%x pid=%u\n",
                   fault_addr, r->err_code, r->eip, r->cs, current ? current->pid : 0xffffffffu);
            printk("[PAGEFAULT] EAX=%08x EBX=%08x ECX=%08x EDX=%08x\n",
                   r->eax, r->ebx, r->ecx, r->edx);
            printk("[PAGEFAULT] ESI=%08x EDI=%08x EBP=%08x\n",
                   r->esi, r->edi, r->ebp);
            printk("[PAGEFAULT] esp_dummy=%08x\n", r->esp_dummy);
            {
                uint32_t *sp = (uint32_t *)r->esp_dummy;
                for (int i = 0; i < 40; i++) {
                    if ((uint32_t)sp < 0xC0000000U) break;  /* sanity */
                    printk("[PAGEFAULT]   [%08x] %08x\n",
                           (uint32_t)(sp + i), sp[i]);
                }
            }
        }
        /* User faults may allocate pages and, on failure, terminate the
         * task.  Exit cleanup writes user memory (clear_child_tid etc.), so
         * handle user faults with the task's user page directory active. */
        if (r->err_code & 0x4)
            write_cr3(r->cr3_saved);
        page_fault_handler(r->err_code, fault_addr);
        /* If we get here, the page fault was handled successfully */
        return;
    }

    /* No x87 hardware: emulate user-mode x87 instructions on #NM.  The
     * emulator walks user page tables and copies operands directly, so it
     * must run with the process's CR3 active. */
    if (from_userspace && r->int_no == 7 &&
        !cpu_has_feature(CPU_FEAT_FPU)) {
        registers_t f;
        int sig;
        uint32_t kernel_cr3 = read_cr3();

        exception_to_registers(r, &f);
        write_cr3(f.cr3);
        sig = fpu_emulate_user(&f);
        if (sig == 0) {
            write_cr3(kernel_cr3);
            registers_to_exception(r, &f);
            return;
        }
        /* Keep the user CR3 active for signal-frame writes into user
         * memory, then restore the kernel CR3 expected by isr_common. */
        deliver_user_exception(r, sig);
        write_cr3(kernel_cr3);
        return;
    }

    /* A debug exception is the architecture-defined single-step trap.
     * Clear TF in the saved frame so resuming does not re-trap. */
    if (from_userspace && r->int_no == 1 && current && current->ptrace_traced) {
        registers_t f;
        uint32_t dr6;
        __asm__ volatile("movl %%dr6, %0" : "=r"(dr6));
        current->debugreg[6] = dr6;
        __asm__ volatile("xorl %%eax, %%eax\n\tmovl %%eax, %%dr6" ::: "eax");
        exception_to_registers(r, &f);
        f.eflags &= ~0x100u;
        r->eflags &= ~0x100u;
        if (current->ptrace_singleblock && ptrace_singleblock_step(current, &f)) {
            registers_to_exception(r, &f);
            return;
        }
        ptrace_trap_stop(current, &f);
        registers_to_exception(r, &f);
        return;
    }

    if (from_userspace && r->int_no == 1)
        r->eflags &= ~0x100u;

    /* User-mode hardware exceptions become signals.  The default action
     * (for #UD/#FPE/#GP/...) terminates the task; an installed handler runs
     * and the saved faulting context is restored on return. */
    if (from_userspace) {
        int sig = exception_to_signal((int)r->int_no);
        if (sig != 0) {
            deliver_user_exception(r, sig);
            return;
        }
    }

    const char *name = (r->int_no < 32)
                       ? exception_names[r->int_no]
                       : "Unknown Exception";

    printk("\n\n*** CPU EXCEPTION ***\n");
    printk("Vector : %u  %s\n", r->int_no, name);
    printk("ErrCode: 0x%08x\n\n", r->err_code);

    /* General-purpose registers */
    printk("EAX=%08x  EBX=%08x  ECX=%08x  EDX=%08x\n",
           r->eax, r->ebx, r->ecx, r->edx);
    printk("ESI=%08x  EDI=%08x  EBP=%08x\n",
           r->esi, r->edi, r->ebp);

    /* Instruction / stack pointers */
    printk("EIP=%08x  EFLAGS=%08x\n", r->eip, r->eflags);

    /* Segment registers
     * SS and user ESP are only pushed by the CPU on a ring-3 -> ring-0 transition.
     * If CS DPL == 0 (kernel exception), those stack slots don't exist. */
    if (from_userspace) {
        printk("CS=%04x  DS=%04x  ES=%04x  FS=%04x  GS=%04x  SS=%04x\n",
               r->cs, r->ds, r->es, r->fs, r->gs, r->ss);
        printk("ESP(user)=%08x\n", r->useresp);
    } else {
        printk("CS=%04x  DS=%04x  ES=%04x  FS=%04x  GS=%04x  SS=<kernel>\n",
               r->cs, r->ds, r->es, r->fs, r->gs);
    }

    /* Control registers.  CR4 does not exist on a 386. */
    if (cpu_has_feature(CPU_FEAT_CR4)) {
        printk("CR0=%08x  CR2=%08x  CR3=%08x  CR4=%08x\n",
               read_cr0(), read_cr2(), read_cr3(), read_cr4());
    } else {
        printk("CR0=%08x  CR2=%08x  CR3=%08x  CR4=<absent>\n",
               read_cr0(), read_cr2(), read_cr3());
    }

    /* panic() prints a real EBP-chain stack trace before halting. */
    panic(name);
}
