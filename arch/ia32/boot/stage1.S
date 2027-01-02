/*
 * Scepter boot loader - stage 1 (512-byte MBR boot sector)
 *
 * The BIOS loads this sector at 0000:7C00 and jumps to it in 16-bit real
 * mode.  Stage 1 only sets up a tiny stack and loads stage 2 (the next
 * STAGE2_SECTORS sectors on the disk) to 0000:7E00 with the BIOS INT 13h
 * LBA extensions, falling back to CHS when those extensions are unavailable.
 * Filesystem and ELF parsing live in stage 2.  Defining STAGE1_FORCE_CHS
 * builds a test-only stage 1 that takes the CHS path directly.
 *
 * The last 66 bytes of the sector (partition table + 0x55AA) are written
 * by tools/mk_mbr.sh (via tools/mk_parts.sh), so the code and data below must stay within 446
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
#ifdef STAGE1_FORCE_CHS
    jmp chs_load
#else
    movb $0x42, %ah
    movb boot_drive, %dl
    movw $dap, %si
    int $0x13
    jc chs_load
#endif
load_done:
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

chs_load:
    /* Query the drive geometry, then read LBA 1..STAGE2_SECTORS one sector
     * at a time with INT 13h AH=02.  LBA 1 is C=0/H=0/S=1-based sector 2. */
    movb boot_drive, %dl
    movb $0x08, %ah
    int $0x13
    jc disk_error
    movb %cl, %al
    andb $0x3F, %al
    jz disk_error
    movb %al, chs_spt
    movb %dh, %al
    incb %al
    jz disk_error
    movb %al, chs_heads

    movw $0, chs_c
    movb $0, chs_h
    movb $2, chs_s
    movw $STAGE2_ADDR, %bx
    movb $STAGE2_SECTORS, chs_count

chs_loop:
    movw chs_c, %ax
    movb %al, %ch
    shrw $8, %ax
    andb $0x03, %al
    shlb $6, %al
    orb chs_s, %al
    movb %al, %cl
    movb $0x02, %ah
    movb $0x01, %al
    movb chs_h, %dh
    movb boot_drive, %dl
    int $0x13
    jc disk_error

    addw $512, %bx
    decb chs_count
    jz load_done
    incb chs_s
    movb chs_s, %al
    cmpb chs_spt, %al
    jbe chs_loop
    movb $1, chs_s
    incb chs_h
    movb chs_h, %al
    cmpb chs_heads, %al
    jb chs_loop
    movb $0, chs_h
    addw $1, chs_c
    jmp chs_loop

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
chs_spt:
    .byte 0
chs_heads:
    .byte 0
chs_count:
    .byte 0
chs_s:
    .byte 0
chs_h:
    .byte 0
chs_c:
    .word 0

err_msg:
    .asciz "Scepter boot: disk read failed\r\n"
