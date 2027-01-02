/*
 * Scepter i386 kernel link script.
 *
 * The kernel is linked at 0xC0100000 in the higher half.  The physical load
 * address (LMA) of the first section is 0x00100000 because AT(...) subtracts
 * KERNEL_VMA.  The boot loader maps ELF PT_LOAD segments by p_paddr, then
 * jumps to the physical entry address.
 */
OUTPUT_FORMAT(elf32-i386)
ENTRY(_start)

KERNEL_VMA = 0xC0000000;

SECTIONS
{
    . = 0xC0100000;

    .text ALIGN(4096) : AT(ADDR(.text) - KERNEL_VMA)
    {
        *(.text .text.*)
        *(.rodata .rodata.*)
    }

    .data ALIGN(4096) : AT(ADDR(.data) - KERNEL_VMA)
    {
        *(.data .data.*)
    }

    __bss_start = .;

    .bss ALIGN(4096) (NOLOAD) : AT(ADDR(.bss) - KERNEL_VMA)
    {
        *(.bss .bss.*)
        *(COMMON)
    }

    . = ALIGN(4096);
    __bss_end = .;
    kernel_end = .;

    /DISCARD/ :
    {
        *(.comment*)
        *(.note*)
        *(.eh_frame*)
        *(.llvm_addrsig)
    }
}
