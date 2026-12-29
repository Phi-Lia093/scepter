/* ============================================================================
 * Exception-fixup assembly probes
 *
 * The C detect code cannot rely on GCC/Clang labels-as-values here: Clang
 * folded the local label address to 1 under optimization.  These stubs use
 * real assembly labels for the kernel #NM/#UD fixup window.
 * ============================================================================ */

.section .text
.align 16
.global cpu_fpu_probe_asm
.type cpu_fpu_probe_asm, @function
cpu_fpu_probe_asm:
    pushl %ebp
    movl %esp, %ebp
    movl $cpu_fpu_probe_fault, cpu_probe_fixup_eip
    movl $1, cpu_probe_fixup_active
    fninit
    fnstsw %ax
    movl $0, cpu_probe_fixup_active
    movzwl %ax, %eax
    testl %eax, %eax
    sete %al
    movzbl %al, %eax
    leave
    ret

cpu_fpu_probe_fault:
    movl $0, cpu_probe_fixup_active
    xorl %eax, %eax
    leave
    ret
.size cpu_fpu_probe_asm, . - cpu_fpu_probe_asm

.align 16
.global cpu_test_probe_fixup_asm
.type cpu_test_probe_fixup_asm, @function
cpu_test_probe_fixup_asm:
    pushl %ebp
    movl %esp, %ebp
    movl $cpu_test_probe_fixup_fault, cpu_probe_fixup_eip
    movl $1, cpu_probe_fixup_active
    ud2
    movl $0, cpu_probe_fixup_active
    xorl %eax, %eax
    leave
    ret

cpu_test_probe_fixup_fault:
    movl $0, cpu_probe_fixup_active
    movl $1, %eax
    leave
    ret
.size cpu_test_probe_fixup_asm, . - cpu_test_probe_fixup_asm
