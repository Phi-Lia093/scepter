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

/* Boot test: write through a read-only kernel alias.  With CR0.WP set this
 * must raise #PF instead of silently patching kernel text.  The fixup window
 * is used to turn the expected fault into a PASS; a successful store leaves
 * CR0.WP effectively unset and returns 0. */
.align 16
.global cpu_test_wp_write_fault_asm_page
.type cpu_test_wp_write_fault_asm_page, @function
cpu_test_wp_write_fault_asm_page:
    pushl %ebp
    movl %esp, %ebp
    pushl %ebx
    movl 12(%ebp), %ebx
    movl $cpu_test_wp_write_fault_resume, cpu_probe_fixup_eip
    movl $1, cpu_probe_fixup_active
    movl $0x11111111, %eax
    movl %eax, (%ebx)
    movl $0, cpu_probe_fixup_active
    xorl %eax, %eax
    popl %ebx
    leave
    ret

cpu_test_wp_write_fault_resume:
    movl $0, cpu_probe_fixup_active
    movl $1, %eax
    popl %ebx
    leave
    ret
.size cpu_test_wp_write_fault_asm_page, . - cpu_test_wp_write_fault_asm_page

/* Boot test: read from a user mapping with AC=0 (SMAP active) must fault.
 * On CPUs without SMAP the fixup is never entered and the read succeeds. */
.align 16
.global cpu_test_smap_user_access_asm
.type cpu_test_smap_user_access_asm, @function
cpu_test_smap_user_access_asm:
    pushl %ebp
    movl %esp, %ebp
    pushl %ebx
    movl 12(%ebp), %ebx
    movl $cpu_test_smap_user_access_resume, cpu_probe_fixup_eip
    movl $1, cpu_probe_fixup_active
    movl (%ebx), %eax
    movl $0, cpu_probe_fixup_active
    xorl %eax, %eax
    popl %ebx
    leave
    ret

cpu_test_smap_user_access_resume:
    movl $0, cpu_probe_fixup_active
    movl $1, %eax
    popl %ebx
    leave
    ret
.size cpu_test_smap_user_access_asm, . - cpu_test_smap_user_access_asm

/* Boot test: execute a user-mapped page while CPL0.  With SMEP enabled this
 * must raise #PF; the fixup window turns that into a PASS. */
.align 16
.global cpu_test_smep_user_exec_asm
.type cpu_test_smep_user_exec_asm, @function
cpu_test_smep_user_exec_asm:
    pushl %ebp
    movl %esp, %ebp
    pushl %ebx
    movl 12(%ebp), %ebx
    movl $cpu_test_smep_user_exec_resume, cpu_probe_fixup_eip
    movl $1, cpu_probe_fixup_active
    call *%ebx
    movl $0, cpu_probe_fixup_active
    xorl %eax, %eax
    popl %ebx
    leave
    ret

cpu_test_smep_user_exec_resume:
    movl $0, cpu_probe_fixup_active
    movl $1, %eax
    popl %ebx
    leave
    ret
.size cpu_test_smep_user_exec_asm, . - cpu_test_smep_user_exec_asm
