/*
 * Scepter boot loader - stage 1 (512-byte MBR boot sector)
 *
 * The BIOS loads this sector at 0000:7C00 and jumps to it in 16-bit real
 * mode.  Stage 1 only sets up a tiny stack and loads stage 2 (the next
 * STAGE2_SECTORS sectors on the disk) to 0000:7E00 with the BIOS INT 13h
 * LBA extensions.  Filesystem and ELF parsing live in stage 2.
 *
 * The last 66 bytes of the sector (partition table + 0x55AA) are written
 * by tools/mkimage.py, so the code and data below must stay within 446
 * bytes (the build asserts this).
 */
.code16

.equ STAGE2_SECTORS, 32
.equ STAGE2_ADDR,    0x7E00
.equ STACK_TOP,      0x7C00

.section .text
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
    sti

    /* BIOS passes the boot drive in DL; stage 2 needs it for further reads. */
    movb %dl, boot_drive

    /* Read stage 2 with INT 13h, AH=42h (extended read), one DAP transfer. */
    movb $0x42, %ah
    movb boot_drive, %dl
    movw $dap, %si
    int $0x13
    jc disk_error

    /* INT 13h may leave DL unchanged or not; stage 2 expects the drive. */
    movb boot_drive, %dl

    /* Transfer control to stage 2 (CS = 0, IP = 0x7E00). */
    ljmp $0x0000, $STAGE2_ADDR

disk_error:
    /* BIOS calls may clobber DS; restore it before printing. */
    xorw %ax, %ax
    movw %ax, %ds
    movw $err_msg, %si
1:
    lodsb
    testb %al, %al
    jz 2f
    movb $0x0E, %ah
    movw $0x0007, %bx
    int $0x10
    jmp 1b
2:
    cli
    hlt
    jmp 2b

.section .data
.align 4
dap:
    .byte 0x10                  /* DAP size */
    .byte 0x00
    .word STAGE2_SECTORS        /* sectors to read */
    .word STAGE2_ADDR           /* destination offset */
    .word 0x0000                /* destination segment */
    .long 1                     /* start LBA (sector right after the MBR) */
    .long 0

boot_drive:
    .byte 0

err_msg:
    .asciz "Scepter boot: disk read failed\r\n"
