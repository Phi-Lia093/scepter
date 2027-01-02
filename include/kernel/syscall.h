#ifndef SYSCALL_H
#define SYSCALL_H

#include <stdint.h>
#include <stddef.h>
#include "abi.h"
#include "uaccess.h"

/* =========================================================================
 * System Call Numbers (Linux i386-compatible)
 *
 * Every number matches Linux's i386 syscall table (arch/x86/entry/
 * syscalls/syscall_32.tbl).  Scepter adds no private syscall numbers: the
 * Linux i386 ABI is the only system call ABI.
 * ========================================================================= */

/* ---- Process (1..2) ---- */
#define SYS_EXIT    1
#define SYS_FORK    2
#define SYS_CLONE   120  /* clone(flags, child_stack, ptid, ctid, tls) */
#define SYS_VFORK   190  /* vfork */

/* ---- File I/O (3..8) ---- */
#define SYS_READ    3
#define SYS_WRITE   4
#define SYS_OPEN    5
#define SYS_CLOSE   6
#define SYS_WAITPID 7
#define SYS_CREAT   8

#define SYS_LINK    9    /* Hard link */
#define SYS_UNLINK  10   /* Delete a file */
#define SYS_EXECVE  11   /* execve(path, argv, envp) */
#define SYS_CHDIR   12   /* Change working directory */
#define SYS_TIME    13   /* Get seconds since epoch */
#define SYS_MKNOD   14   /* Create a device node */
#define SYS_CHMOD   15   /* Change permission bits */

/* ---- Misc syscalls (19..34) ---- */
#define SYS_LSEEK   19   /* Reposition file offset (legacy 32-bit) */
#define SYS_LLSEEK  140  /* Linux i386 64-bit lseek result */
#define SYS_GETPID  20   /* Get process ID */
#define SYS_MOUNT   21   /* Mount a filesystem */
#define SYS_UMOUNT  22   /* Unmount a filesystem */
#define SYS_ALARM   27   /* Schedule SIGALRM after N seconds */
#define SYS_ACCESS  33   /* Check file accessibility */
#define SYS_NICE    34   /* Adjust the calling process's priority */

/* ---- Signals / time / memory (35..60) ---- */
#define SYS_NANOSLEEP 162  /* Linux i386 nanosleep(2) */
#define SYS_SYNC    36   /* Flush all pending disk writes */
#define SYS_KILL    37   /* Send a signal to a process */
#define SYS_RENAME  38   /* Rename / move a file or directory */
#define SYS_MKDIR   39   /* Create a directory */
#define SYS_RMDIR   40   /* Remove an empty directory */
#define SYS_DUP     41   /* Duplicate file descriptor */
#define SYS_PIPE    42   /* Create an anonymous pipe */
#define SYS_TIMES   43   /* Get process and system times */
#define SYS_BRK     45

/* Linux i386 32-bit identity calls (the 16-bit legacy calls are removed). */
#define SYS_LCHOWN32    198
#define SYS_GETUID32    199
#define SYS_GETGID32    200
#define SYS_GETEUID32   201
#define SYS_GETEGID32   202
#define SYS_SETREUID32  203
#define SYS_SETREGID32  204
#define SYS_GETGROUPS32 205
#define SYS_SETGROUPS32 206
#define SYS_FCHOWN32    207
#define SYS_SETRESUID32 208
#define SYS_GETRESUID32 209
#define SYS_SETRESGID32 210
#define SYS_GETRESGID32 211
#define SYS_CHOWN32     212
#define SYS_SETUID32    213
#define SYS_SETGID32    214
#define SYS_SETFSUID32  215
#define SYS_SETFSGID32  216
#define SYS_UMOUNT2 52   /* Unmount with flags */
#define SYS_IOCTL   54   /* I/O control */
#define SYS_FCNTL   55   /* File control (fcntl) */
#define SYS_SETPGID 57   /* Set process group */
#define SYS_CHROOT  61   /* Change root directory (root only) */
#define SYS_UMASK   60   /* Set file creation mask */

/* ---- Duplicate fds / process groups (63..73) ---- */
#define SYS_DUP2    63   /* Duplicate file descriptor to specific fd */
#define SYS_GETPPID 64   /* Get parent process ID */
#define SYS_GETPGRP 65   /* Get process group of calling process */
#define SYS_SETSID  66   /* Create a new session */


/* ---- Hostname / rlimits / time (74..79) ---- */
#define SYS_SETHOSTNAME 74   /* Set the hostname */
#define SYS_SETRLIMIT 75     /* Set resource limits */
#define SYS_GETRLIMIT 76     /* Get resource limits */
#define SYS_GETRUSAGE 77     /* Get resource usage */
#define SYS_GETTIMEOFDAY 78  /* Get wall-clock time */
#define SYS_SETTIMEOFDAY 79  /* Set wall-clock time (root only) */
#define SYS_SYSINFO   116    /* Get system information */

/* ---- Groups / select / links (80..88) ---- */
#define SYS_SELECT   82      /* Synchronous I/O multiplexing */
#define SYS_SYMLINK  83      /* Create a symbolic link */
#define SYS_READLINK 85      /* Read a symbolic link */
#define SYS_REBOOT   88      /* Reboot / power off */

/* ---- Memory (90..97) ---- */
/* Linux mmap2 (192) is the user-visible mapping call. */
#define SYS_MUNMAP   91
#define SYS_TRUNCATE 92     /* Truncate a file by path */
#define SYS_FTRUNCATE 93    /* Truncate an open file */
#define SYS_TRUNCATE64 193  /* Truncate a file by path (64-bit length) */
#define SYS_FTRUNCATE64 194 /* Truncate an open file (64-bit length) */
#define SYS_FCHMOD   94     /* Change permissions of an open fd */
#define SYS_GETPRIORITY 96  /* Get scheduling priority (nice) */
#define SYS_SETPRIORITY 97  /* Set scheduling priority (nice) */

/* ---- Filesystem stats (99..100) ---- */

/* ---- Timers / stat (104..108) ---- */
#define SYS_SETITIMER 104   /* Set an interval timer */
#define SYS_GETITIMER 105   /* Get an interval timer */

/* ---- wait4 / sync (114..126) ---- */
#define SYS_WAIT4    114    /* Wait with rusage (4 args) */
#define SYS_FSYNC    118    /* Sync a file to disk */
#define SYS_SIGRETURN 119   /* Return from a signal handler */
#define SYS_SETDOMAINNAME 121 /* Set the NIS domain name */
#define SYS_UNAME    122    /* Get system name information */
#define SYS_MPROTECT 125    /* Change protection on a memory region */

/* ---- getpgid / fchdir (132..133) ---- */
#define SYS_GETPGID  132    /* Get process group id */
#define SYS_FCHDIR   133    /* Change working directory by fd */

/* ---- flock (143) ---- */
#define SYS_FLOCK    143    /* Apply/release an advisory lock on an open file */

/* ---- utime (30) ---- */
#define SYS_PAUSE    29     /* Wait for a signal */
#define SYS_UTIME    30     /* Set file access/modification time */

/* ---- personality (136) / fs creds (138..139) ---- */
#define SYS_PERSONALITY 136  /* Get/set execution domain */

/* ---- getdents / readv (141..148) ---- */
#define SYS_READV    145    /* Vector read */
#define SYS_WRITEV   146    /* Vector write */
#define SYS_GETSID   147    /* Get session id */
#define SYS_FDATASYNC 148   /* Sync file data to disk */

/* ---- Memory locking (150..153) ---- */
#define SYS_MLOCK    150
#define SYS_MUNLOCK  151
#define SYS_MLOCKALL 152
#define SYS_MUNLOCKALL 153

/* ---- Scheduling (154..161) ---- */
#define SYS_SCHED_SETPARAM 154
#define SYS_SCHED_GETPARAM 155
#define SYS_SCHED_GETSCHEDULER 157
#define SYS_SCHED_YIELD 158
#define SYS_SCHED_GET_PRIORITY_MAX 159
#define SYS_SCHED_GET_PRIORITY_MIN 160
#define SYS_SCHED_RR_GET_INTERVAL 161

/* ---- poll / prctl (168..172) ---- */
#define SYS_POLL     168    /* Poll fds for readiness */
#define SYS_PRCTL    172    /* Process control (PR_SET_NAME etc.) */

/* ---- pread/pwrite/getcwd (180..183) ---- */
#define SYS_PREAD    180    /* Read at explicit offset */
#define SYS_PWRITE   181    /* Write at explicit offset */
#define SYS_GETCWD   183    /* Get current working directory */

/* ---- mmap2 (192): mmap with page-granular offset (Linux i386 ABI) ---- */
#define SYS_MMAP2    192

/* ---- Linux i386 stat64 / getdents64 (Linux i386 ABI 195..220) ---- */
#define SYS_STAT64    195
#define SYS_LSTAT64   196
#define SYS_FSTAT64   197
#define SYS_GETDENTS64 220
#define SYS_UGETRLIMIT 191  /* legacy Linux i386 getrlimit */

/* ---- Linux i386 statfs64 (Linux i386 ABI 268..269) ---- */
#define SYS_STATFS64  268
#define SYS_FSTATFS64 269

/* ---- Linux i386 *at family ---- */
#define SYS_OPENAT    295
#define SYS_MKDIRAT   296
#define SYS_MKNODAT   297
#define SYS_FCHOWNAT  298
#define SYS_FUTIMESAT 299
#define SYS_FSTATAT64 300
#define SYS_UNLINKAT  301
#define SYS_RENAMEAT  302
#define SYS_LINKAT    303
#define SYS_SYMLINKAT 304
#define SYS_READLINKAT 305
#define SYS_FCHMODAT  306
#define SYS_FACCESSAT 307
#define SYS_RENAMEAT2 353

/* ---- statx (Linux i386 ABI 383); currently falls back to stat64 ---- */
#define SYS_STATX     383

/* ---- PRLIMIT64 (Linux i386 340) ---- */
#define SYS_PRLIMIT64 340

/* ---- sendfile (187) ---- */
#define SYS_SENDFILE 187    /* Copy data between file descriptors */

/* ---- fcntl64 / fadvise64 (Linux i386 numbers) ---- */
#define SYS_FCNTL64   221   /* 64-bit-file fcntl, same core ops as fcntl */
#define SYS_FADVISE64 250   /* File access pattern hint (no-op) */

/* ---- Linux real-time signal ABI (i386 174..179) ---- */
#define SYS_RT_SIGACTION 174
#define SYS_RT_SIGPROCMASK 175
#define SYS_RT_SIGPENDING 176
#define SYS_RT_SIGTIMEDWAIT 177
#define SYS_RT_SIGSUSPEND 179
#define SYS_RT_SIGTIMEDWAIT_TIME64 421
#define SYS_SIGALTSTACK 186
#define SYS_RT_SIGRETURN 173

/* ---- i386 TLS (Linux i386 ABI 243..244) ---- */
#define SYS_SET_THREAD_AREA 243

#define SYS_SWAPON   87   /* Linux i386 swapon */
#define SYS_SWAPOFF  115  /* Linux i386 swapoff */
#define SYS_INIT_MODULE   128  /* Linux i386 init_module: path to .kmod */
#define SYS_DELETE_MODULE 129  /* Linux i386 delete_module: module name */
#define SYS_GET_THREAD_AREA 244

/* ---- exit_group / set_tid_address (252..258) ---- */
#define SYS_EXIT_GROUP 252  /* Exit all threads (same as exit for now) */
#define SYS_SET_TID_ADDRESS 258

/* ---- clock_gettime family (264..267) ---- */
#define SYS_CLOCK_GETTIME 265
#define SYS_CLOCK_GETRES 266
#define SYS_CLOCK_NANOSLEEP 267

/* ---- Linux i386 time64 clock calls ---- */
#define SYS_CLOCK_GETTIME64 403
#define SYS_CLOCK_GETRES_TIME64 406
#define SYS_CLOCK_NANOSLEEP_TIME64 407

/* ---- Linux i386 utimensat ---- */
#define SYS_UTIMENSAT 320
#define SYS_UTIMENSAT_TIME64 412
#define SYS_CLOCK_SETTIME64 404
#define SYS_CLOCK_ADJTIME64 405
#define SYS_TIMER_GETTIME64 408
#define SYS_TIMER_SETTIME64 409
#define SYS_TIMERFD_GETTIME64 410
#define SYS_TIMERFD_SETTIME64 411
#define SYS_PSELECT6_TIME64 413
#define SYS_PPOLL_TIME64 414
#define SYS_FUTEX_TIME64 422
#define SYS_SCHED_RR_GET_INTERVAL_TIME64 423

/* ---- tkill / tgkill / utimes (238, 270..271) ---- */
#define SYS_TKILL    238    /* Send a signal to a thread (tid, sig) */
#define SYS_TGKILL   270    /* Kill a thread (same as kill without threads) */
#define SYS_UTIMES   271    /* Set atime/mtime with timevals */

/* ---- setresuid family (164..171) / chown (182) ---- */

/* ---- syncfs (306) ---- */
#define SYS_SYNCFS   344

/* ---- getcpu (318) ---- */
#define SYS_GETCPU   318

/* ---- getrandom (355) ---- */
#define SYS_GETRANDOM 355   /* getrandom(buf, buflen, flags) */

/* ---- seccomp (354) / bpf (357) extensions ---- */
#define SYS_SECCOMP   354
#define SYS_BPF       357

/* ---- dup3 / pipe2 (330..331) ---- */
#define SYS_DUP3     330    /* dup2 with O_CLOEXEC support */
#define SYS_PIPE2    331    /* pipe with flags */

/* ---- membarrier (375) ---- */
#define SYS_MEMBARRIER 375

/* ---- Linux i386 networking ABI ---- */
#define SYS_SOCKETCALL 102
#define SYS_SENDMMSG 345
#define SYS_RECVMMSG 337
#define SYS_SOCKET     359
#define SYS_SOCKETPAIR 360
#define SYS_BIND       361
#define SYS_CONNECT    362
#define SYS_LISTEN     363
#define SYS_ACCEPT4    364
#define SYS_GETSOCKOPT 365
#define SYS_SETSOCKOPT 366
#define SYS_GETSOCKNAME 367
#define SYS_GETPEERNAME 368
#define SYS_SENDTO     369
#define SYS_SENDMSG    370
#define SYS_RECVFROM   371
#define SYS_RECVMSG    372
#define SYS_SHUTDOWN   373

/* ---- close_range (436) ---- */
#define SYS_CLOSE_RANGE 436

/* =========================================================================
 * waitpid() options
 * ========================================================================= */

#define WNOHANG   1
#define WUNTRACED 2
#define WCONTINUED 8

/* =========================================================================
 * Time Structures
 * ========================================================================= */

/* POSIX timespec (32-bit i386: both fields are 32-bit longs) */
typedef struct timespec {
    int32_t tv_sec;    /* seconds      */
    int32_t tv_nsec;   /* nanoseconds  */
} timespec_t;

/* POSIX timeval (32-bit i386: both fields are 32-bit longs) */
typedef struct timeval {
    int32_t tv_sec;    /* seconds          */
    int32_t tv_usec;   /* microseconds     */
} timeval_t;


/* ---- Thread/futex UAPI additions ---- */
#ifndef SYS_GETTID
#define SYS_GETTID   224
#endif
#ifndef SYS_FUTEX
#define SYS_FUTEX    240
#endif
#ifndef SYS_SCHED_SETAFFINITY
#define SYS_SCHED_SETAFFINITY 241
#endif
#ifndef SYS_SCHED_GETAFFINITY
#define SYS_SCHED_GETAFFINITY 242
#endif
#ifndef SYS_SET_ROBUST_LIST
#define SYS_SET_ROBUST_LIST 311
#endif
#ifndef SYS_GET_ROBUST_LIST
#define SYS_GET_ROBUST_LIST 312
#endif

/* =========================================================================
 * utsname (system identification)
 * ========================================================================= */

struct utsname {
    char sysname[65];
    char nodename[65];
    char release[65];
    char version[65];
    char machine[65];
};

extern struct utsname sys_utsname;   /* global system identity (mutable) */

/* =========================================================================
 * User Pointer Validation
 *
 * valid_user_pointer() / copy_from_user() / copy_to_user() are declared in
 * uaccess.h (included at the top of this header) and implemented by
 * the i386 implementation in kernel/uaccess.c.
 * ========================================================================= */

/* =========================================================================
 * System Call Handler
 * ========================================================================= */

/**
 * Main syscall dispatcher - called from isr128 (int 0x80)
 * @param regs Pointer to saved register state
 * @param num Syscall number (from EAX)
 * @param arg1 First argument (from EBX)
 * @param arg2 Second argument (from ECX)
 * @param arg3 Third argument (from EDX)
 * @param arg4 Fourth argument (from ESI)
 * @param arg5 Fifth argument (from EDI)
 * @param arg6 Sixth argument (from EBP; used by 6-arg syscalls like mmap)
 * @return Syscall return value (stored in EAX)
 */
int syscall_handler(registers_t *regs, int num, uint32_t arg1, uint32_t arg2,
                    uint32_t arg3, uint32_t arg4, uint32_t arg5, uint32_t arg6)
    __attribute__((cdecl));

#endif /* SYSCALL_H */
#ifndef SYS_RT_TGSIGQUEUEINFO
#define SYS_RT_TGSIGQUEUEINFO 335
#endif

#ifndef SYS_RSEQ
#define SYS_RSEQ 386
#endif
#ifndef SYS_FUTEX_WAITV
#define SYS_FUTEX_WAITV 449
#endif

#ifndef SYS_UNSHARE
#define SYS_UNSHARE 310
#endif
#ifndef SYS_CLONE3
#define SYS_CLONE3 435
#endif

/* ---- deprecated/legacy Linux 3.2 ABI (Phase 1) ---- */
#ifndef SYS_BREAK
#define SYS_BREAK 17
#endif
#ifndef SYS_OLDSTAT
#define SYS_OLDSTAT 18
#endif
#ifndef SYS_STIME
#define SYS_STIME 25
#endif
#ifndef SYS_OLDOLDUNAME
#define SYS_OLDOLDUNAME 59
#endif
#ifndef SYS_OLDFSTAT
#define SYS_OLDFSTAT 28
#endif
#ifndef SYS_STTY
#define SYS_STTY 31
#endif
#ifndef SYS_GTTY
#define SYS_GTTY 32
#endif
#ifndef SYS_FTIME
#define SYS_FTIME 35
#endif
#ifndef SYS_PROF
#define SYS_PROF 44
#endif
#ifndef SYS_SIGNAL
#define SYS_SIGNAL 48
#endif
#ifndef SYS_LOCK
#define SYS_LOCK 53
#endif
#ifndef SYS_MPX
#define SYS_MPX 56
#endif
#ifndef SYS_ULIMIT
#define SYS_ULIMIT 58
#endif
#ifndef SYS_SIGACTION
#define SYS_SIGACTION 67
#endif
#ifndef SYS_SGETMASK
#define SYS_SGETMASK 68
#endif
#ifndef SYS_SSETMASK
#define SYS_SSETMASK 69
#endif
#ifndef SYS_SIGSUSPEND
#define SYS_SIGSUSPEND 72
#endif
#ifndef SYS_SIGPENDING
#define SYS_SIGPENDING 73
#endif
#ifndef SYS_OLDLSTAT
#define SYS_OLDLSTAT 84
#endif
#ifndef SYS_USELIB
#define SYS_USELIB 86
#endif
#ifndef SYS_READDIR
#define SYS_READDIR 89
#endif
#ifndef SYS_PROFIL
#define SYS_PROFIL 98
#endif
#ifndef SYS_IOPERM
#define SYS_IOPERM 101
#endif
#ifndef SYS_OLDUNAME
#define SYS_OLDUNAME 109
#endif
#ifndef SYS_IOPL
#define SYS_IOPL 110
#endif
#ifndef SYS_VHANGUP
#define SYS_VHANGUP 111
#endif
#ifndef SYS_IDLE
#define SYS_IDLE 112
#endif
#ifndef SYS_VM86OLD
#define SYS_VM86OLD 113
#endif
#ifndef SYS_SIGPROCMASK
#define SYS_SIGPROCMASK 126
#endif
#ifndef SYS__NEWSELECT
#define SYS__NEWSELECT 142
#endif
#ifndef SYS__SYSCTL
#define SYS__SYSCTL 149
#endif
#ifndef SYS_SENDFILE64
#define SYS_SENDFILE64 239
#endif
#ifndef SYS_FADVISE64_64
#define SYS_FADVISE64_64 272
#endif

/* ---- deprecated/legacy Linux 3.2 ABI (Phase 1) ---- */
#ifndef SYS_SETUID
#define SYS_SETUID 23
#endif
#ifndef SYS_GETUID
#define SYS_GETUID 24
#endif
#ifndef SYS_SETGID
#define SYS_SETGID 46
#endif
#ifndef SYS_GETGID
#define SYS_GETGID 47
#endif
#ifndef SYS_GETEUID
#define SYS_GETEUID 49
#endif
#ifndef SYS_GETEGID
#define SYS_GETEGID 50
#endif
#ifndef SYS_SETREUID
#define SYS_SETREUID 70
#endif
#ifndef SYS_SETREGID
#define SYS_SETREGID 71
#endif
#ifndef SYS_GETGROUPS
#define SYS_GETGROUPS 80
#endif
#ifndef SYS_SETGROUPS
#define SYS_SETGROUPS 81
#endif
#ifndef SYS_MMAP
#define SYS_MMAP 90
#endif
#ifndef SYS_FCHOWN
#define SYS_FCHOWN 95
#endif
#ifndef SYS_STATFS
#define SYS_STATFS 99
#endif
#ifndef SYS_FSTATFS
#define SYS_FSTATFS 100
#endif
#ifndef SYS_STAT
#define SYS_STAT 106
#endif
#ifndef SYS_LSTAT
#define SYS_LSTAT 107
#endif
#ifndef SYS_FSTAT
#define SYS_FSTAT 108
#endif
#ifndef SYS_SETFSUID
#define SYS_SETFSUID 138
#endif
#ifndef SYS_SETFSGID
#define SYS_SETFSGID 139
#endif
#ifndef SYS_GETDENTS
#define SYS_GETDENTS 141
#endif
#ifndef SYS_SETRESUID
#define SYS_SETRESUID 164
#endif
#ifndef SYS_GETRESUID
#define SYS_GETRESUID 165
#endif
#ifndef SYS_SETRESGID
#define SYS_SETRESGID 170
#endif
#ifndef SYS_GETRESGID
#define SYS_GETRESGID 171
#endif
#ifndef SYS_CHOWN
#define SYS_CHOWN 182
#endif
#ifndef SYS_LCHOWN
#define SYS_LCHOWN 16
#endif

/* ---- Phase 2 memory/VFS/xattr ---- */
#ifndef SYS_MSYNC
#define SYS_MSYNC 144
#endif
#ifndef SYS_MREMAP
#define SYS_MREMAP 163
#endif
#ifndef SYS_MINCORE
#define SYS_MINCORE 218
#endif
#ifndef SYS_MADVISE1
#define SYS_MADVISE1 219
#endif
#ifndef SYS_READAHEAD
#define SYS_READAHEAD 225
#endif
#ifndef SYS_SETXATTR
#define SYS_SETXATTR 226
#endif
#ifndef SYS_LSETXATTR
#define SYS_LSETXATTR 227
#endif
#ifndef SYS_FSETXATTR
#define SYS_FSETXATTR 228
#endif
#ifndef SYS_GETXATTR
#define SYS_GETXATTR 229
#endif
#ifndef SYS_LGETXATTR
#define SYS_LGETXATTR 230
#endif
#ifndef SYS_FGETXATTR
#define SYS_FGETXATTR 231
#endif
#ifndef SYS_LISTXATTR
#define SYS_LISTXATTR 232
#endif
#ifndef SYS_LLISTXATTR
#define SYS_LLISTXATTR 233
#endif
#ifndef SYS_FLISTXATTR
#define SYS_FLISTXATTR 234
#endif
#ifndef SYS_REMOVEXATTR
#define SYS_REMOVEXATTR 235
#endif
#ifndef SYS_LREMOVEXATTR
#define SYS_LREMOVEXATTR 236
#endif
#ifndef SYS_FREMOVEXATTR
#define SYS_FREMOVEXATTR 237
#endif
#ifndef SYS_LOOKUP_DCOOKIE
#define SYS_LOOKUP_DCOOKIE 253
#endif
#ifndef SYS_REMAP_FILE_PAGES
#define SYS_REMAP_FILE_PAGES 257
#endif
#ifndef SYS_SPLICE
#define SYS_SPLICE 313
#endif
#ifndef SYS_SYNC_FILE_RANGE
#define SYS_SYNC_FILE_RANGE 314
#endif
#ifndef SYS_TEE
#define SYS_TEE 315
#endif
#ifndef SYS_VMSPLICE
#define SYS_VMSPLICE 316
#endif
#ifndef SYS_FALLOCATE
#define SYS_FALLOCATE 324
#endif
#ifndef SYS_PREADV
#define SYS_PREADV 333
#endif
#ifndef SYS_PWRITEV
#define SYS_PWRITEV 334
#endif
#ifndef SYS_NAME_TO_HANDLE_AT
#define SYS_NAME_TO_HANDLE_AT 341
#endif
#ifndef SYS_OPEN_BY_HANDLE_AT
#define SYS_OPEN_BY_HANDLE_AT 342
#endif

/* ---- Phase 3 event/timer/IPC/process extension surface ---- */
#ifndef SYS_RESTART_SYSCALL
#define SYS_RESTART_SYSCALL 0
#endif
#ifndef SYS_PTRACE
#define SYS_PTRACE 26
#endif
#ifndef SYS_ACCT
#define SYS_ACCT 51
#endif
#ifndef SYS_SYSLOG
#define SYS_SYSLOG 103
#endif
#ifndef SYS_IPC
#define SYS_IPC 117
#endif
#ifndef SYS_ADJTIMEX
#define SYS_ADJTIMEX 124
#endif
#ifndef SYS_CREATE_MODULE
#define SYS_CREATE_MODULE 127
#endif
#ifndef SYS_GET_KERNEL_SYMS
#define SYS_GET_KERNEL_SYMS 130
#endif
#ifndef SYS_QUOTACTL
#define SYS_QUOTACTL 131
#endif
#ifndef SYS_BDFLUSH
#define SYS_BDFLUSH 134
#endif
#ifndef SYS_SYSFS
#define SYS_SYSFS 135
#endif
#ifndef SYS_AFS_SYSCALL
#define SYS_AFS_SYSCALL 137
#endif
#ifndef SYS_SCHED_SETSCHEDULER
#define SYS_SCHED_SETSCHEDULER 156
#endif
#ifndef SYS_VM86
#define SYS_VM86 166
#endif
#ifndef SYS_QUERY_MODULE
#define SYS_QUERY_MODULE 167
#endif
#ifndef SYS_NFSSERVCTL
#define SYS_NFSSERVCTL 169
#endif
#ifndef SYS_RT_SIGQUEUEINFO
#define SYS_RT_SIGQUEUEINFO 178
#endif
#ifndef SYS_CAPGET
#define SYS_CAPGET 184
#endif
#ifndef SYS_CAPSET
#define SYS_CAPSET 185
#endif
#ifndef SYS_GETPMSG
#define SYS_GETPMSG 188
#endif
#ifndef SYS_PUTPMSG
#define SYS_PUTPMSG 189
#endif
#ifndef SYS_PIVOT_ROOT
#define SYS_PIVOT_ROOT 217
#endif
#ifndef SYS_IO_SETUP
#define SYS_IO_SETUP 245
#endif
#ifndef SYS_IO_DESTROY
#define SYS_IO_DESTROY 246
#endif
#ifndef SYS_IO_GETEVENTS
#define SYS_IO_GETEVENTS 247
#endif
#ifndef SYS_IO_SUBMIT
#define SYS_IO_SUBMIT 248
#endif
#ifndef SYS_IO_CANCEL
#define SYS_IO_CANCEL 249
#endif
#ifndef SYS_EPOLL_CREATE
#define SYS_EPOLL_CREATE 254
#endif
#ifndef SYS_EPOLL_CTL
#define SYS_EPOLL_CTL 255
#endif
#ifndef SYS_EPOLL_WAIT
#define SYS_EPOLL_WAIT 256
#endif
#ifndef SYS_TIMER_CREATE
#define SYS_TIMER_CREATE 259
#endif
#ifndef SYS_TIMER_SETTIME
#define SYS_TIMER_SETTIME 260
#endif
#ifndef SYS_TIMER_GETTIME
#define SYS_TIMER_GETTIME 261
#endif
#ifndef SYS_TIMER_GETOVERRUN
#define SYS_TIMER_GETOVERRUN 262
#endif
#ifndef SYS_TIMER_DELETE
#define SYS_TIMER_DELETE 263
#endif
#ifndef SYS_CLOCK_SETTIME
#define SYS_CLOCK_SETTIME 264
#endif
#ifndef SYS_VSERVER
#define SYS_VSERVER 273
#endif
#ifndef SYS_MQ_OPEN
#define SYS_MQ_OPEN 277
#endif
#ifndef SYS_MQ_UNLINK
#define SYS_MQ_UNLINK 278
#endif
#ifndef SYS_MQ_TIMEDSEND
#define SYS_MQ_TIMEDSEND 279
#endif
#ifndef SYS_MQ_TIMEDRECEIVE
#define SYS_MQ_TIMEDRECEIVE 280
#endif
#ifndef SYS_MQ_NOTIFY
#define SYS_MQ_NOTIFY 281
#endif
#ifndef SYS_MQ_GETSETATTR
#define SYS_MQ_GETSETATTR 282
#endif
#ifndef SYS_KEXEC_LOAD
#define SYS_KEXEC_LOAD 283
#endif
#ifndef SYS_WAITID
#define SYS_WAITID 284
#endif
#ifndef SYS_ADD_KEY
#define SYS_ADD_KEY 286
#endif
#ifndef SYS_REQUEST_KEY
#define SYS_REQUEST_KEY 287
#endif
#ifndef SYS_KEYCTL
#define SYS_KEYCTL 288
#endif
#ifndef SYS_IOPRIO_SET
#define SYS_IOPRIO_SET 289
#endif
#ifndef SYS_IOPRIO_GET
#define SYS_IOPRIO_GET 290
#endif
#ifndef SYS_INOTIFY_INIT
#define SYS_INOTIFY_INIT 291
#endif
#ifndef SYS_INOTIFY_ADD_WATCH
#define SYS_INOTIFY_ADD_WATCH 292
#endif
#ifndef SYS_INOTIFY_RM_WATCH
#define SYS_INOTIFY_RM_WATCH 293
#endif
#ifndef SYS_PSELECT6
#define SYS_PSELECT6 308
#endif
#ifndef SYS_PPOLL
#define SYS_PPOLL 309
#endif
#ifndef SYS_EPOLL_PWAIT
#define SYS_EPOLL_PWAIT 319
#endif
#ifndef SYS_SIGNALFD
#define SYS_SIGNALFD 321
#endif
#ifndef SYS_TIMERFD_CREATE
#define SYS_TIMERFD_CREATE 322
#endif
#ifndef SYS_EVENTFD
#define SYS_EVENTFD 323
#endif
#ifndef SYS_TIMERFD_SETTIME
#define SYS_TIMERFD_SETTIME 325
#endif
#ifndef SYS_TIMERFD_GETTIME
#define SYS_TIMERFD_GETTIME 326
#endif
#ifndef SYS_SIGNALFD4
#define SYS_SIGNALFD4 327
#endif
#ifndef SYS_EVENTFD2
#define SYS_EVENTFD2 328
#endif
#ifndef SYS_EPOLL_CREATE1
#define SYS_EPOLL_CREATE1 329
#endif
#ifndef SYS_INOTIFY_INIT1
#define SYS_INOTIFY_INIT1 332
#endif
#ifndef SYS_PERF_EVENT_OPEN
#define SYS_PERF_EVENT_OPEN 336
#endif
#ifndef SYS_FANOTIFY_INIT
#define SYS_FANOTIFY_INIT 338
#endif
#ifndef SYS_FANOTIFY_MARK
#define SYS_FANOTIFY_MARK 339
#endif
#ifndef SYS_CLOCK_ADJTIME
#define SYS_CLOCK_ADJTIME 343
#endif
#ifndef SYS_SETNS
#define SYS_SETNS 346
#endif
#ifndef SYS_PROCESS_VM_READV
#define SYS_PROCESS_VM_READV 347
#endif
#ifndef SYS_PROCESS_VM_WRITEV
#define SYS_PROCESS_VM_WRITEV 348
#endif

/* ---- Phase 4 remaining legacy/admin calls ---- */
#ifndef SYS_USTAT
#define SYS_USTAT 62
#endif
#ifndef SYS_MODIFY_LDT
#define SYS_MODIFY_LDT 123

/* ---- Post-baseline extensions for IPC, AIO, memfd and io_uring ---- */
#ifndef SYS_MEMFD_CREATE
#define SYS_MEMFD_CREATE 356
#endif
#ifndef SYS_SEMGET
#define SYS_SEMGET 393
#endif
#ifndef SYS_SEMCTL
#define SYS_SEMCTL 394
#endif
#ifndef SYS_SHMGET
#define SYS_SHMGET 395
#endif
#ifndef SYS_SHMCTL
#define SYS_SHMCTL 396
#endif
#ifndef SYS_SHMAT
#define SYS_SHMAT 397
#endif
#ifndef SYS_SHMDT
#define SYS_SHMDT 398
#endif
#ifndef SYS_MSGGET
#define SYS_MSGGET 399
#endif
#ifndef SYS_MSGSND
#define SYS_MSGSND 400
#endif
#ifndef SYS_MSGRCV
#define SYS_MSGRCV 401
#endif
#ifndef SYS_MSGCTL
#define SYS_MSGCTL 402
#endif
#ifndef SYS_SEMTIMEDOP_TIME64
#define SYS_SEMTIMEDOP_TIME64 420
#endif
#ifndef SYS_IO_URING_SETUP
#define SYS_IO_URING_SETUP 425
#endif
#ifndef SYS_IO_URING_ENTER
#define SYS_IO_URING_ENTER 426
#endif
#ifndef SYS_IO_URING_REGISTER
#define SYS_IO_URING_REGISTER 427
#endif
#endif
