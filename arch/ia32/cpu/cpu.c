#include "cpu.h"
#include "kernel/sched.h"
#include "gdt.h"
#include "irq.h"
#include "paging.h"
#include "pic.h"
#include "driver/char/serial.h"
#include "lib/printk.h"
#include "kernel/percpu.h"
#include "kernel/lockdep.h"

extern volatile uint32_t kernel_page_table;

/* =========================================================================
 * GDT
 * ========================================================================= */

#define GDT_ENTRIES 10  /* null, kcode, kdata, ucode, udata, TSS, TLS0-2, DF TSS */

static gdt_entry_t gdt[GDT_ENTRIES];
static gdt_ptr_t   gdt_ptr;

/* =========================================================================
 * TSS (Task State Segment)
 * ========================================================================= */

tss_entry_t tss;  /* Global TSS */

/* Dedicated double-fault stack and TSS.  Vector 8 is a task gate pointing
 * at the tss_df descriptor below, so a kernel-stack overflow cannot reuse
 * the faulting stack.  tss_df also disables its I/O bitmap. */
static uint8_t df_stack[8192] __attribute__((aligned(16)));
static tss_entry_t tss_df;

static void df_puts(const char *s)
{
    while (*s)
        serial_write_char(*s++);
}

static void __attribute__((noreturn)) double_fault_handler(void)
{
    df_puts("\n*** DOUBLE FAULT (#DF) — dedicated stack active ***\n");
    for (;;) {
        __asm__ volatile("cli; hlt");
    }
}

/* Fill one GDT entry with a flat segment descriptor */
static void gdt_set_entry(int idx, uint32_t base, uint32_t limit,
                           uint8_t access, uint8_t gran)
{
    gdt[idx].base_low    = (base  & 0x0000FFFF);
    gdt[idx].base_mid    = (base  & 0x00FF0000) >> 16;
    gdt[idx].base_high   = (base  & 0xFF000000) >> 24;

    gdt[idx].limit_low   = (limit & 0x0000FFFF);
    gdt[idx].granularity = (limit & 0x000F0000) >> 16;  /* limit_high nibble */

    gdt[idx].granularity |= gran & 0xF0;  /* G | DB | L | AVL */
    gdt[idx].access       = access;
}

static void gdt_init(void)
{
    gdt_ptr.limit = sizeof(gdt) - 1;
    gdt_ptr.base  = (uint32_t)&gdt;

    /*
     * access byte layout: P | DPL(2) | S | Type(4)
     *   0x9A = 1 001 1 010 -> P=1, DPL=0, S=1 (code/data), Type=1010 (code, readable)
     *   0x92 = 1 001 1 010 -> P=1, DPL=0, S=1,             Type=0010 (data, writable)
     *   0xFA = 1 111 1 010 -> P=1, DPL=3, S=1,             Type=1010 (code, readable)
     *   0xF2 = 1 111 1 010 -> P=1, DPL=3, S=1,             Type=0010 (data, writable)
     *
     * granularity byte: G | DB | L | AVL | limit_high
     *   0xCF = 1100 1111 -> G=1 (4KB), DB=1 (32-bit), L=0, AVL=0, limit_high=0xF
     */

    /* 0: null descriptor */
    gdt_set_entry(0, 0, 0, 0x00, 0x00);

    /* 1: kernel code  - selector 0x08 */
    gdt_set_entry(1, 0x00000000, 0xFFFFFFFF, 0x9A, 0xCF);

    /* 2: kernel data  - selector 0x10 */
    gdt_set_entry(2, 0x00000000, 0xFFFFFFFF, 0x92, 0xCF);

    /* 3: user code    - selector 0x18 (DPL=3) */
    gdt_set_entry(3, 0x00000000, 0xFFFFFFFF, 0xFA, 0xCF);

    /* 4: user data    - selector 0x20 (DPL=3) */
    gdt_set_entry(4, 0x00000000, 0xFFFFFFFF, 0xF2, 0xCF);

    /* 5: TSS - selector 0x28 */
    /* Will be initialized by tss_init() */

    /* 6-8: three Linux-style per-task TLS data segments (selectors 0x30,
     * 0x38, 0x40).  They start as flat data descriptors; the scheduler
     * updates their bases/limits on task switch. */
    for (int i = 0; i < GDT_TLS_SLOTS; i++)
        gdt_set_entry(GDT_TLS_FIRST_INDEX + i, 0, 0xFFFFF, 0xF2, 0xCF);

    gdt_flush(&gdt_ptr);
}

void gdt_set_tls_entry(int slot, uint32_t base, uint32_t limit,
                       uint8_t access, uint8_t gran)
{
    if (slot < 0 || slot >= GDT_TLS_SLOTS)
        return;
    gdt_set_entry(GDT_TLS_FIRST_INDEX + slot, base, limit, access, gran);
}

static void tss_init(void)
{
    uint32_t base = (uint32_t)&tss;
    uint32_t limit = sizeof(tss) - 1;
    
    /* Clear TSS */
    for (int i = 0; i < (int)sizeof(tss); i++) {
        ((uint8_t*)&tss)[i] = 0;
    }
    
    /* Set ss0 to kernel data segment */
    tss.ss0 = GDT_KERNEL_DATA;
    
    /* esp0 will be set dynamically when entering userspace */
    tss.esp0 = 0;

    /* I/O permission bitmap starts immediately after the TSS header.
     * All bits default to 1 (deny); ioperm() clears selected port bits. */
    tss.iomap_base = (uint16_t)__builtin_offsetof(tss_entry_t, io_bitmap);
    for (int i = 0; i < (int)sizeof(tss.io_bitmap); i++)
        tss.io_bitmap[i] = 0xff;
    
    /* Add TSS descriptor to GDT 
     * access: 0x89 = 1000 1001 -> P=1, DPL=0, S=0 (system), Type=1001 (available 32-bit TSS)
     * gran: 0x40 = 0100 0000 -> G=0 (byte granularity), DB=1, L=0, AVL=0
     */
    gdt_set_entry(5, base, limit, 0x89, 0x40);

    /* Dedicated double-fault TSS for the vector-8 task gate. */
    for (int i = 0; i < (int)sizeof(tss_df); i++)
        ((uint8_t *)&tss_df)[i] = 0;
    uint32_t df_sp = (uint32_t)(df_stack + sizeof(df_stack));
    tss_df.ss0 = GDT_KERNEL_DATA;
    tss_df.esp0 = df_sp;
    tss_df.esp = df_sp;
    tss_df.ss = GDT_KERNEL_DATA;
    tss_df.cs = GDT_KERNEL_CODE;
    tss_df.ds = GDT_KERNEL_DATA;
    tss_df.es = GDT_KERNEL_DATA;
    tss_df.fs = GDT_KERNEL_DATA;
    tss_df.gs = GDT_KERNEL_DATA;
    tss_df.eip = (uint32_t)double_fault_handler;
    tss_df.eflags = 0x2;
    tss_df.cr3 = kernel_page_table;
    tss_df.iomap_base = (uint16_t)sizeof(tss_df);
    gdt_set_entry(GDT_DF_TSS_INDEX, (uint32_t)&tss_df,
                  sizeof(tss_df) - 1, 0x89, 0x40);
    
    /* Reload GDT to include TSS */
    gdt_flush(&gdt_ptr);
    
    /* Load TSS (selector 0x28 with RPL=0) */
    __asm__ volatile("ltr %%ax" :: "a"(GDT_TSS));

    /* LTR marks the descriptor busy in the GDT; verify the architectural
     * transition rather than silently trusting a malformed GDT. */
    if ((gdt[5].access & 0x0F) != 0x0B)
        printk("[CPU] WARNING: main TSS descriptor is not busy after LTR\n");
}

/* =========================================================================
 * IDT
 * ========================================================================= */

#define IDT_ENTRIES 256

static idt_entry_t idt[IDT_ENTRIES];
static idt_ptr_t   idt_ptr;

void idt_set_gate(uint8_t num, uint32_t handler, uint16_t sel, uint8_t flags)
{
    idt[num].offset_low  = (handler & 0x0000FFFF);
    idt[num].offset_high = (handler & 0xFFFF0000) >> 16;
    idt[num].selector    = sel;
    idt[num].zero        = 0;
    idt[num].type_attr   = flags;
}

static void idt_init(void)
{
    idt_ptr.limit = sizeof(idt) - 1;
    idt_ptr.base  = (uint32_t)&idt;

    /* Zero all entries */
    for (int i = 0; i < IDT_ENTRIES; i++) {
        idt_set_gate(i, 0, 0, 0);
    }

    idt_flush(&idt_ptr);
}

static void isr_init(void)
{
    idt_set_gate( 0, (uint32_t)isr0,  GDT_KERNEL_CODE, IDT_GATE_INT32);
    idt_set_gate( 1, (uint32_t)isr1,  GDT_KERNEL_CODE, IDT_GATE_INT32);
    idt_set_gate( 2, (uint32_t)isr2,  GDT_KERNEL_CODE, IDT_GATE_INT32);
    idt_set_gate( 3, (uint32_t)isr3,  GDT_KERNEL_CODE, IDT_GATE_INT32);
    idt_set_gate( 4, (uint32_t)isr4,  GDT_KERNEL_CODE, IDT_GATE_INT32);
    idt_set_gate( 5, (uint32_t)isr5,  GDT_KERNEL_CODE, IDT_GATE_INT32);
    idt_set_gate( 6, (uint32_t)isr6,  GDT_KERNEL_CODE, IDT_GATE_INT32);
    idt_set_gate( 7, (uint32_t)isr7,  GDT_KERNEL_CODE, IDT_GATE_INT32);
    /* #DF uses a task gate to a dedicated stack/TSS. */
    idt_set_gate( 8, 0, GDT_DF_TSS, 0x85);
    idt_set_gate( 9, (uint32_t)isr9,  GDT_KERNEL_CODE, IDT_GATE_INT32);
    idt_set_gate(10, (uint32_t)isr10, GDT_KERNEL_CODE, IDT_GATE_INT32);
    idt_set_gate(11, (uint32_t)isr11, GDT_KERNEL_CODE, IDT_GATE_INT32);
    idt_set_gate(12, (uint32_t)isr12, GDT_KERNEL_CODE, IDT_GATE_INT32);
    idt_set_gate(13, (uint32_t)isr13, GDT_KERNEL_CODE, IDT_GATE_INT32);
    idt_set_gate(14, (uint32_t)isr14, GDT_KERNEL_CODE, IDT_GATE_INT32);
    idt_set_gate(15, (uint32_t)isr15, GDT_KERNEL_CODE, IDT_GATE_INT32);
    idt_set_gate(16, (uint32_t)isr16, GDT_KERNEL_CODE, IDT_GATE_INT32);
    idt_set_gate(17, (uint32_t)isr17, GDT_KERNEL_CODE, IDT_GATE_INT32);
    idt_set_gate(18, (uint32_t)isr18, GDT_KERNEL_CODE, IDT_GATE_INT32);
    idt_set_gate(19, (uint32_t)isr19, GDT_KERNEL_CODE, IDT_GATE_INT32);
    idt_set_gate(20, (uint32_t)isr20, GDT_KERNEL_CODE, IDT_GATE_INT32);
    idt_set_gate(21, (uint32_t)isr21, GDT_KERNEL_CODE, IDT_GATE_INT32);
    idt_set_gate(22, (uint32_t)isr22, GDT_KERNEL_CODE, IDT_GATE_INT32);
    idt_set_gate(23, (uint32_t)isr23, GDT_KERNEL_CODE, IDT_GATE_INT32);
    idt_set_gate(24, (uint32_t)isr24, GDT_KERNEL_CODE, IDT_GATE_INT32);
    idt_set_gate(25, (uint32_t)isr25, GDT_KERNEL_CODE, IDT_GATE_INT32);
    idt_set_gate(26, (uint32_t)isr26, GDT_KERNEL_CODE, IDT_GATE_INT32);
    idt_set_gate(27, (uint32_t)isr27, GDT_KERNEL_CODE, IDT_GATE_INT32);
    idt_set_gate(28, (uint32_t)isr28, GDT_KERNEL_CODE, IDT_GATE_INT32);
    idt_set_gate(29, (uint32_t)isr29, GDT_KERNEL_CODE, IDT_GATE_INT32);
    idt_set_gate(30, (uint32_t)isr30, GDT_KERNEL_CODE, IDT_GATE_INT32);
    idt_set_gate(31, (uint32_t)isr31, GDT_KERNEL_CODE, IDT_GATE_INT32);
    
    /* Syscall gate (int 0x80) - user-accessible (DPL=3) */
    idt_set_gate(128, (uint32_t)isr128, GDT_KERNEL_CODE, IDT_GATE_USER);
}

/* =========================================================================
 * Paging
 * ========================================================================= */
// global var for page physical addr
volatile uint32_t kernel_page_table;

/* =========================================================================
 * i386 CPU / paging interface (see cpu.h / paging.h)
 * ========================================================================= */

uint32_t kernel_pgdir_phys(void)
{
    return kernel_page_table;
}

void set_kernel_stack(uint32_t esp0)
{
    tss.esp0 = esp0;
}

/* Install the task's I/O permission bitmap in the shared TSS.  Runs after
 * current has been switched so port permissions are strictly per-task. */
void io_bitmap_load(task_struct_t *task)
{
    tss.iomap_base = (uint16_t)__builtin_offsetof(tss_entry_t, io_bitmap);
    if (task && task->io_bitmap) {
        for (int i = 0; i < 8193; i++)
            tss.io_bitmap[i] = task->io_bitmap[i];
    } else {
        for (int i = 0; i < 8193; i++)
            tss.io_bitmap[i] = 0xff;
    }
    tss.io_bitmap[8192] = 0xff;
}

void cpu_init(void)
{
    arch_percpu_init_bsp();
    lockdep_init();
    gdt_init();
    tss_init();
    idt_init();
    isr_init();
    irq_init();              /* install IDT gates for IRQs 0-15 (vectors 32-47) */
    pic_init(0x20, 0x28);    /* initialize PIC early for boot (replaced by APIC later) */
}

/* =========================================================================
 * Cache maintenance (see docs/cpu.md)
 * ========================================================================= */

void cpu_wbinvd(void)
{
    __asm__ volatile("wbinvd" ::: "memory");
}

void cpu_cache_flush_range(void *addr, uint32_t len)
{
    uintptr_t p = (uintptr_t)addr;
    uintptr_t end = p + len;

    if (len == 0)
        return;
    if (cpu_has_feature(CPU_FEAT_CLFLUSH)) {
        for (; p < end; p += 64)
            __asm__ volatile("clflush (%0)" :: "r"(p) : "memory");
    } else {
        cpu_wbinvd();
    }
}