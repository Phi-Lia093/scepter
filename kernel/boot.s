/* ============================================================================
 * Scepter i386 kernel entry
 *
 * Entered from the built-in boot loader (boot/stage2.c) in 32-bit protected
 * mode with flat segments, interrupts disabled and paging disabled, at the
 * physical load address of the kernel (0x00100000).  The kernel is linked
 * at 0xC0100000, so this code builds the boot page tables, enables paging
 * and continues in the higher half.
 *
 * Boot protocol v1: EAX holds the physical address of the boot_info_t
 * structure (include/bootinfo.h).  It is kept in EBX across the paging
 * setup and passed to kernel_main() as a higher-half pointer.
 *
 * Memory map set up here:
 *   - 256 page tables (1 MiB in .bss) mapping physical 0 - 1 GiB at
 *     0xC0000000 - 0xFFFFFFFF.
 *   - A temporary identity map of physical 0 - 4 MiB through PDE[0], used
 *     only until the far jump into the higher half.
 * ============================================================================ */

.set KERNEL_VMA, 0xC0000000

.section .text
.global _start
.type _start, @function
_start:
    movl %eax, %ebx                 /* boot_info_t physical pointer */
    cli
    cld

    /* Zero .bss (the boot loader has already done this; be self-contained). */
    movl $__bss_start, %edi
    subl $KERNEL_VMA, %edi
    movl $__bss_end, %ecx
    subl $__bss_start, %ecx
    xorl %eax, %eax
    rep stosb

    /* ---- Zero the page directory (1024 PDEs) ---- */
    movl $boot_page_directory, %edi
    subl $KERNEL_VMA, %edi
    xorl %eax, %eax
    movl $1024, %ecx
    rep stosl

    /* ---- Zero the 256 page tables (262144 PTEs = 1 MiB) ---- */
    movl $boot_page_tables, %edi
    subl $KERNEL_VMA, %edi
    xorl %eax, %eax
    movl $262144, %ecx
    rep stosl

    /* ---- PDE[0] -> first page table (temporary identity map, 0-4 MiB) ---- */
    movl $boot_page_tables, %eax
    subl $KERNEL_VMA, %eax
    orl $0x03, %eax                 /* Present | Writable */
    movl $boot_page_directory, %edi
    subl $KERNEL_VMA, %edi
    movl %eax, (%edi)

    /* ---- PDE[768..1023] -> page tables 0..255 (higher-half mapping) ---- */
    addl $3072, %edi                /* PDE[768] */
    movl $boot_page_tables, %eax
    subl $KERNEL_VMA, %eax
    movl $256, %ecx
1:
    movl %eax, %edx
    orl $0x03, %edx
    movl %edx, (%edi)
    addl $4096, %eax                /* next page table */
    addl $4, %edi
    loop 1b

    /* ---- Fill all 262144 PTEs: phys 0..1 GiB at 4 KiB granularity ---- */
    movl $boot_page_tables, %edi
    subl $KERNEL_VMA, %edi
    movl $0x00000003, %eax          /* phys 0 | Present | Writable */
    movl $262144, %ecx
2:
    movl %eax, (%edi)
    addl $4096, %eax
    addl $4, %edi
    loop 2b

    /* ---- Load CR3 and enable paging (PG in CR0) ---- */
    movl $boot_page_directory, %eax
    subl $KERNEL_VMA, %eax
    movl %eax, %cr3
    movl %cr0, %eax
    orl $0x80000000, %eax
    movl %eax, %cr0

    /* ---- Far jump to the higher-half address ---- */
    ljmp $0x08, $_start_higher

.section .text
.global _start_higher
.type _start_higher, @function
_start_higher:
    /* Drop the temporary identity mapping. */
    movl $0, (boot_page_directory)
    movl %cr3, %eax
    movl %eax, %cr3

    /* Switch to the kernel's higher-half stack. */
    movl $stack_top, %esp
    xorl %ebp, %ebp

    /* Remember the physical address of the boot page directory (CR3). */
    movl $boot_page_directory - KERNEL_VMA, kernel_page_table

    /* kernel_main(boot_info_t *boot): convert the hand-off pointer to the
     * higher-half direct-map address. */
    movl %ebx, %eax
    addl $KERNEL_VMA, %eax
    pushl %eax
    call kernel_main
    addl $4, %esp

    /* kernel_main never returns; halt forever if it does. */
3:
    cli
    hlt
    jmp 3b
.size _start, . - _start

/* ============================================================================
 * Boot page tables and the early kernel stack (zero-initialised, in .bss)
 * ============================================================================ */
.section .bss
.align 4096
.global boot_page_directory
boot_page_directory:
    .skip 4096                      /* 1024 PDEs */

.align 4096
.global boot_page_tables
boot_page_tables:
    .skip 1048576                   /* 256 page tables x 4096 bytes */

.align 4096
.global boot_stack_guard
boot_stack_guard:
    .skip 4096                      /* unmapped guard page below the boot stack */

.align 16
stack_bottom:
    .skip 16384
stack_top:
