/* ============================================================================
 * Scepter i386 kernel entry
 *
 * Entered from the built-in boot loader (boot/stage2.c) in 32-bit protected
 * mode with flat segments, interrupts disabled and paging disabled, at the
 * physical load address of the kernel (0x00100000).  The kernel is linked
 * at 0xC0100000, so this code builds the boot page tables, enables paging
 * and continues in the higher half.
 *
 * Paging mode is selected before paging is enabled:
 *   - CPUID leaf 1 EDX.PAE set: 3-level PAE page tables with 64-bit entries
 *   - no CPUID or no PAE:       classic 2-level 32-bit page tables (486)
 *
 * Boot protocol v1: EAX holds the physical address of the boot_info_t
 * structure (include/bootinfo.h).  It is kept in %ebp across the paging
 * setup and passed to kernel_main() as a higher-half pointer.
 *
 * Memory map set up here:
 *   - 1 GiB of physical memory mapped at 0xC0000000 (4 KiB pages).
 *   - A temporary identity map of physical 0 - 1 GiB, used only until the
 *     far jump into the higher half.  The identity map is removed again in
 *     _start_higher.
 * ============================================================================ */

.set KERNEL_VMA, 0xC0000000

.section .text
.global _start
.type _start, @function
_start:
    movl %eax, %ebp                 /* boot_info_t physical pointer */
    cli
    cld

    /* Zero .bss (the boot loader has already done this; be self-contained). */
    movl $__bss_start, %edi
    subl $KERNEL_VMA, %edi
    movl $__bss_end, %ecx
    subl $__bss_start, %ecx
    xorl %eax, %eax
    rep stosb

    /* ---- CPUID availability and PAE detection ---------------------- */
    pushfl
    popl %eax
    movl %eax, %ecx
    xorl $0x00200000, %ecx          /* toggle EFLAGS.ID */
    pushl %ecx
    popfl
    pushfl
    popl %ecx
    pushl %eax
    popfl                          /* restore original flags */
    xorl %eax, %ecx
    testl $0x00200000, %ecx
    jz .Lsetup_nonpae

    xorl %eax, %eax
    cpuid
    cmpl $1, %eax
    jb .Lsetup_nonpae
    movl $1, %eax
    xorl %ecx, %ecx
    cpuid
    testl $0x00000040, %edx         /* CPUID.1:EDX.PAE */
    jz .Lsetup_nonpae

    /* ================================================================
     * PAE setup (64-bit entries, 4 KiB pages)
     * ================================================================ */
    movl $1, (paging_use_pae - KERNEL_VMA)

    /* Fill 512 PAE page tables (2 MiB) mapping phys 0..1 GiB. */
    movl $(boot_page_tables - KERNEL_VMA), %edi
    movl $0x00000003, %eax          /* phys 0 | Present | Writable */
    movl $262144, %ecx
1:
    movl %eax, (%edi)
    movl $0, 4(%edi)
    addl $4096, %eax
    addl $8, %edi
    loop 1b

    /* Fill the 512-entry PAE kernel page directory. */
    movl $(boot_page_directory - KERNEL_VMA), %edi
    movl $(boot_page_tables - KERNEL_VMA), %eax
    orl $0x00000003, %eax           /* Present | Writable */
    movl $512, %ecx
2:
    movl %eax, (%edi)
    movl $0, 4(%edi)
    addl $4096, %eax
    addl $8, %edi
    loop 2b

    /* Clear the page-directory pointer table and map index 0 and 3 to the
     * same kernel page directory (temporary identity map + higher half). */
    movl $(boot_pae_pdpt - KERNEL_VMA), %edi
    xorl %eax, %eax
    movl $8, %ecx
    rep stosl
    movl $(boot_pae_pdpt - KERNEL_VMA), %edi
    movl $(boot_page_directory - KERNEL_VMA), %eax
    orl $0x00000003, %eax
    movl %eax, 0(%edi)              /* PDPT[0] identity */
    movl $0, 4(%edi)
    movl %eax, 24(%edi)             /* PDPT[3] kernel higher half */
    movl $0, 28(%edi)

    movl %cr4, %eax
    orl $0x00000020, %eax           /* CR4.PAE */
    movl %eax, %cr4
    movl $(boot_pae_pdpt - KERNEL_VMA), %eax
    movl %eax, %cr3
    movl %cr0, %eax
    orl $0x80000000, %eax           /* CR0.PG */
    movl %eax, %cr0
    jmp .Lenter_higher

    /* ================================================================
     * Legacy two-level paging (486 fallback, 32-bit entries)
     * ================================================================ */
.Lsetup_nonpae:
    movl $0, (paging_use_pae - KERNEL_VMA)

    /* Fill 256 page tables (1 MiB of PTEs) mapping phys 0..1 GiB. */
    movl $(boot_page_tables - KERNEL_VMA), %edi
    movl $0x00000003, %eax
    movl $262144, %ecx
3:
    movl %eax, (%edi)
    addl $4096, %eax
    addl $4, %edi
    loop 3b

    /* PDE[0] gives the temporary identity map; PDE[768..1023] map the
     * higher-half 1 GiB direct map. */
    movl $(boot_page_directory - KERNEL_VMA), %edi
    movl $(boot_page_tables - KERNEL_VMA), %eax
    orl $0x00000003, %eax
    movl %eax, 0(%edi)

    addl $3072, %edi                /* PDE[768] */
    movl $(boot_page_tables - KERNEL_VMA), %eax
    movl $256, %ecx
4:
    movl %eax, %edx
    orl $0x00000003, %edx
    movl %edx, (%edi)
    addl $4096, %eax
    addl $4, %edi
    loop 4b

    movl $(boot_page_directory - KERNEL_VMA), %eax
    movl %eax, %cr3
    movl %cr0, %eax
    orl $0x80000000, %eax
    movl %eax, %cr0

.Lenter_higher:
    movl %ebp, %ebx                 /* restore boot_info physical pointer */
    ljmp $0x08, $_start_higher

/* ============================================================================
 * Higher-half entry
 * ============================================================================ */
.section .text
.global _start_higher
.type _start_higher, @function
_start_higher:
    /* Drop the temporary identity mapping in the active paging mode and
     * record the kernel CR3 for later userspace switches. */
    movl paging_use_pae, %eax
    testl %eax, %eax
    jz 5f

    movl $boot_pae_pdpt, %eax
    movl $0, (%eax)
    movl $0, 4(%eax)
    movl %cr3, %eax
    movl %eax, %cr3
    movl $(boot_pae_pdpt - KERNEL_VMA), %eax
    movl %eax, kernel_page_table
    jmp 6f

5:
    movl $boot_page_directory, %eax
    movl $0, (%eax)
    movl %cr3, %eax
    movl %eax, %cr3
    movl $(boot_page_directory - KERNEL_VMA), %eax
    movl %eax, kernel_page_table

6:
    /* Switch to the kernel's higher-half stack. */
    movl $stack_top, %esp
    xorl %ebp, %ebp

    /* kernel_main(boot_info_t *boot): convert the hand-off pointer to the
     * higher-half direct-map address. */
    movl %ebx, %eax
    addl $KERNEL_VMA, %eax
    pushl %eax
    call kernel_main
    addl $4, %esp

    /* kernel_main never returns; halt forever if it does. */
7:
    cli
    hlt
    jmp 7b
.size _start, . - _start

/* ============================================================================
 * Boot page tables and the early kernel stack (zero-initialised, in .bss)
 * ============================================================================ */
.section .bss
.align 4096
.global boot_page_directory
boot_page_directory:
    .skip 4096                      /* non-PAE PD or PAE kernel PD */

.align 32
.global boot_pae_pdpt
boot_pae_pdpt:
    .skip 4096                      /* PAE PDPT (first 4 entries used) */

.align 4096
.global boot_page_tables
boot_page_tables:
    .skip 2097152                   /* 1 MiB non-PAE or 2 MiB PAE PTEs */

.align 4096
.global boot_stack_guard
boot_stack_guard:
    .skip 4096                      /* unmapped guard page below the boot stack */

.align 16
stack_bottom:
    .skip 16384
stack_top:
