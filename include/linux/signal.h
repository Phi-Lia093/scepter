#ifndef _LINUX_SIGNAL_H
#define _LINUX_SIGNAL_H

#include <stdint.h>

/* Linux i386 rt_sigaction structure (20 bytes).  The kernel mask is two
 * 32-bit words; userspace sigsets are wider, but only the low 64 bits are
 * part of this syscall. */
struct linux_sigaction {
    uint32_t sa_handler;
    uint32_t sa_flags;
    uint32_t sa_restorer;
    uint32_t sa_mask[2];
} __attribute__((packed));

struct linux_sigcontext {
    uint16_t gs, __gsh;
    uint16_t fs, __fsh;
    uint16_t es, __esh;
    uint16_t ds, __dsh;
    uint32_t edi, esi, ebp, esp, ebx, edx, ecx, eax;
    uint32_t trapno, err, eip;
    uint16_t cs, __csh;
    uint32_t eflags, esp_at_signal;
    uint16_t ss, __ssh;
    uint32_t fpstate;
    uint32_t oldmask;
    uint32_t cr2;
} __attribute__((packed));

struct linux_stack_t {
    uint32_t ss_sp;
    int32_t  ss_flags;
    uint32_t ss_size;
} __attribute__((packed));

/* Linux i386 struct _fpstate_32: 112-byte legacy header plus the 512-byte
 * FXSAVE image at offset 112.  FPU state is pointed to by sigcontext.fpstate. */
struct linux_fpreg32 {
    uint16_t significand[4];
    uint16_t exponent;
} __attribute__((packed));

struct linux_fpxreg32 {
    uint16_t significand[4];
    uint16_t exponent;
    uint16_t padding[3];
} __attribute__((packed));

struct linux_xmmreg32 {
    uint32_t element[4];
} __attribute__((packed));

struct linux_fpstate32 {
    uint32_t cw;
    uint32_t sw;
    uint32_t tag;
    uint32_t ipoff;
    uint32_t cssel;
    uint32_t dataoff;
    uint32_t datasel;
    struct linux_fpreg32 _st[8];
    uint16_t status;
    uint16_t magic;
    uint32_t _fxsr_env[6];
    uint32_t mxcsr;
    uint32_t reserved;
    struct linux_fpxreg32 _fxsr_st[8];
    struct linux_xmmreg32 _xmm[8];
    uint32_t padding1[44];
    uint32_t padding2[12];
} __attribute__((packed));

/* Matches musl's i386 ucontext_t / Linux ucontext layout. */
struct linux_ucontext {
    uint32_t uc_flags;
    uint32_t uc_link;
    struct linux_stack_t uc_stack;
    struct linux_sigcontext uc_mcontext;
    uint32_t uc_sigmask[4];       /* musl sigset_t is 128 bits on i386 */
    uint32_t __fpregs_mem[28];
} __attribute__((packed));

struct linux_siginfo {
    int32_t si_signo;
    int32_t si_errno;
    int32_t si_code;
    uint8_t _sifields[116];
} __attribute__((packed));

/* Linux i386 non-SA_SIGINFO signal frame.  The handler sees [esp] as the
 * restorer return address and [esp+4] as the signal number. */
struct linux_sigframe {
    uint32_t pretcode;
    int32_t  sig;
    struct linux_sigcontext sc;
} __attribute__((packed));

/* Linux i386 SA_SIGINFO signal frame.  The handler arguments are
 * [esp+4]=sig, [esp+8]=&info, [esp+12]=&uc. */
struct linux_rt_sigframe {
    uint32_t pretcode;
    int32_t  sig;
    uint32_t pinfo;
    uint32_t puc;
    struct linux_siginfo info;
    struct linux_ucontext uc;
} __attribute__((packed));

#define LINUX_SI_USER   0
#define LINUX_SI_KERNEL 0x80

_Static_assert(sizeof(struct linux_sigaction) == 20, "rt_sigaction size");
_Static_assert(sizeof(struct linux_fpstate32) == 624, "fpstate32 size");
_Static_assert(sizeof(struct linux_sigcontext) == 88, "sigcontext size");
_Static_assert(sizeof(struct linux_ucontext) == 236, "ucontext size");
_Static_assert(sizeof(struct linux_siginfo) == 128, "siginfo size");
_Static_assert(sizeof(struct linux_sigframe) == 96, "sigframe size");
_Static_assert(sizeof(struct linux_rt_sigframe) == 380, "rt_sigframe size");

#endif /* _LINUX_SIGNAL_H */
