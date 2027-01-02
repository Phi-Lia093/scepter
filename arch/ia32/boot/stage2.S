/*
 * Scepter boot loader - stage 2 entry and mode-switching helpers.
 *
 * Stage 2 is linked at 0x7E00 and runs as 16-bit code ("-m16", the
 * equivalent of GCC's .code16gcc): instructions are 16-bit but pointers
 * and the C ABI are 32-bit, which matches the "unreal mode" flat data
 * segments set up below.
 *
 * The raw BCB / ELF32 loader is written in C (stage2.c).  It runs with
 * interrupts disabled.  Before every BIOS disk call it drops back to plain
 * real mode (unreal_leave) and afterwards re-installs the flat 4 GiB data
 * segments (unreal_enter), because the BIOS reloads DS/ES on return.
 */
.code16

.equ STACK_TOP, 0x7C00

.section .text
.extern stage2_main
.extern __bss_start
.extern __bss_end

.global _start
_start:
    cli
    xorw %ax, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movw %ax, %fs
    movw %ax, %gs
    movl $STACK_TOP, %esp
    cld

    movb %dl, boot_drive

    /* Zero the C .bss (the binary image itself ends before __bss_start). */
    movw $__bss_start, %di
    movw $__bss_end, %cx
    subw %di, %cx
    xorw %ax, %ax
    rep stosb

    /* Fast A20 gate (port 0x92); keep bit 0 clear so we do not reset. */
    inb $0x92, %al
    orb $0x02, %al
    andb $0xFE, %al
    outb %al, $0x92

    calll unreal_enter

    movzbl boot_drive, %eax
    pushl %eax
    calll stage2_main
    addl $4, %esp

.Lhang:
    cli
    hlt
    jmp .Lhang

/*
 * unreal_enter: give DS/ES/FS/GS/SS a flat 4 GiB limit and base 0, then
 * return to real mode with those hidden descriptor caches intact.
 * Preserves EAX (the BIOS return value in AX must survive the call).
 */
.global unreal_enter
unreal_enter:
    pushl %eax
    cli
    xorw %ax, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %fs
    movw %ax, %gs

    lgdtl gdtr
    movl %cr0, %eax
    orl $0x00000001, %eax
    movl %eax, %cr0

    ljmp $0x08, $unreal_pm

.code32
unreal_pm:
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %fs
    movw %ax, %gs
    movw %ax, %ss

    /* Switch to a 16-bit protected-mode code segment first.  A far jump's
     * offset size follows the current CS.D bit, so a 16-bit far jump is
     * only possible once CS itself is a 16-bit code segment. */
    ljmp $0x18, $unreal_pm16

.code16
unreal_pm16:
    movl %cr0, %eax
    andl $0xFFFFFFFE, %eax
    movl %eax, %cr0

    /* PE is now clear: reload CS through a real-mode 16-bit far jump. */
    ljmp $0x0000, $unreal_rm

unreal_rm:
    /* Real-mode segment reloads (DS/ES/FS/GS/SS = 0), 64 KiB limits. */
    popl %eax
    retl

/*
 * unreal_leave: drop back to non-unreal real mode for a BIOS call.
 * Reloading SS with 0 is safe because the stack is far below 64 KiB.
 */
.global unreal_leave
unreal_leave:
    cli
    xorw %ax, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %fs
    movw %ax, %gs
    movw %ax, %ss
    retl

/*
 * boot_jump(u32 physical_entry, u32 boot_info_phys): enter 32-bit protected
 * mode with flat segments and no paging, set up a physical stack and jump to
 * the kernel.  EAX = boot_info_phys on entry to the kernel (boot protocol).
 */
.global boot_jump
boot_jump:
    cli
    xorw %ax, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %fs
    movw %ax, %gs
    movw %ax, %ss
    movl 4(%esp), %esi          /* kernel physical entry */
    movl 8(%esp), %edi          /* boot_info_t physical address */
    xorl %edx, %edx

    lgdtl gdtr
    movl %cr0, %edx
    orl $0x00000001, %edx
    movl %edx, %cr0

    ljmp $0x08, $boot_pm

.code32
boot_pm:
    movw $0x10, %cx
    movw %cx, %ds
    movw %cx, %es
    movw %cx, %fs
    movw %cx, %gs
    movw %cx, %ss
    xorl %ebp, %ebp
    movl $0x7C00, %esp
    movl %edi, %eax
    jmp *%esi

.section .data
.align 8
gdt:
    .quad 0x0000000000000000    /* 0x00: null */
    .quad 0x00CF9A000000FFFF    /* 0x08: 32-bit flat code, 4 GiB */
    .quad 0x00CF92000000FFFF    /* 0x10: flat data, 4 GiB */
    .quad 0x00009A000000FFFF    /* 0x18: 16-bit code, base 0, 64 KiB */
gdt_end:

.align 2
gdtr:
    .word gdt_end - gdt - 1
    .long gdt

.global boot_drive
boot_drive:
    .byte 0
