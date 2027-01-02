#ifndef PROCESS_H
#define PROCESS_H

#include <stdint.h>
#include "kernel/syscall.h"
#include "kernel/exec.h"
#include "fs/fs.h"

struct task_struct;

/* clone(2) flags (Linux i386 UAPI values). */
#ifndef CLONE_VM
#define CLONE_VM          0x00000100
#define CLONE_PIDFD       0x00001000
#define CLONE_FS          0x00000200
#define CLONE_FILES       0x00000400
#define CLONE_SIGHAND     0x00000800
#define CLONE_VFORK       0x00004000
#define CLONE_PARENT      0x00008000
#define CLONE_THREAD      0x00010000
#define CLONE_NEWNS       0x00020000
#define CLONE_NEWCGROUP   0x02000000
#define CLONE_SYSVSEM     0x00040000
#define CLONE_SETTLS      0x00080000
#define CLONE_PARENT_SETTID 0x00100000
#define CLONE_CHILD_CLEARTID 0x00200000
#define CLONE_DETACHED    0x00400000
#define CLONE_CHILD_SETTID 0x01000000
#define CLONE_NEWUTS      0x04000000
#define CLONE_NEWIPC      0x08000000
#define CLONE_NEWUSER     0x10000000
#define CLONE_NEWPID      0x20000000
#define CLONE_NEWNET      0x40000000
#endif
#ifndef CLONE_CLEAR_SIGHAND
#define CLONE_CLEAR_SIGHAND 0x100000000ULL
#endif
#ifndef CLONE_INTO_CGROUP
#define CLONE_INTO_CGROUP   0x200000000ULL
#endif


/* =========================================================================
 * Executable argument/environment copying
 *
 * The kernel copies argv/envp from the caller's (old) user space into a
 * fixed kernel scratch area BEFORE freeing the old process image. The
 * strings are then packed into the fresh user stack page of the new image
 * by setup_initial_stack().
 * ========================================================================= */

#define EXEC_MAX_ARGS 32    /* max argc/envc entries               */
#define EXEC_MAX_STR  128   /* max bytes per individual string     */
#define EXEC_MAX_DATA 1024  /* max total string bytes per table    */

typedef struct {
    char     *ptrs[EXEC_MAX_ARGS];  /* NULL-terminated string pointers */
    char      data[EXEC_MAX_DATA];  /* packed string storage           */
    uint32_t  count;                /* number of strings               */
    uint32_t  data_len;             /* bytes used in data[]            */
} exec_strings_t;

/**
 * Copy a NULL-terminated array of user pointers to strings into kernel
 * scratch (an exec_strings_t). Empty (NULL) array yields count == 0.
 * @param user_ptrs User pointer to the pointer array (may be NULL)
 * @param out       Kernel scratch to fill
 * @return 0 on success, -1 on invalid pointer / overflow
 */
int copy_exec_strings(char **user_ptrs, exec_strings_t *out);

/**
 * Build the initial Linux-style user stack for a new process image:
 * argc/argv[]/envp[]/auxv[] plus the strings and AT_RANDOM bytes.
 * @param stack_pages  Direct-mapped base of the stack allocation
 * @param stack_vaddr  User virtual address of stack_pages
 * @param argv         Kernel argv table (count >= 1)
 * @param envp         Kernel envp table (may be empty)
 * @param task         Credentials for AT_UID/AT_EUID/AT_GID/AT_EGID
 * @param img          ELF image metadata for AT_PHDR/AT_ENTRY, or NULL
 * @param esp          Out: initial user ESP pointing at argc
 * @return 0 on success, -1 if the block does not fit
 */
int setup_initial_stack(void *stack_pages, uintptr_t stack_vaddr,
                        exec_strings_t *argv, exec_strings_t *envp,
                        struct task_struct *task, const exec_image_t *img,
                        uintptr_t *esp);

/* =========================================================================
 * Process Management System Calls
 * ========================================================================= */

/**
 * sys_exit - Terminate current process
 * @param status Exit status code
 * 
 * This function never returns.
 */
void sys_exit(int status) __attribute__((noreturn));
int sys_futex(uint32_t *uaddr, int op, uint32_t val, void *timeout,
              uint32_t *uaddr2, uint32_t val3);
int sys_set_robust_list(uintptr_t head, size_t len);
int sys_get_robust_list(int pid, void *head_ptr, void *len_ptr);
void futex_wake_all(void);

/**
 * do_exit - Terminate the current process (shared core for sys_exit and
 * kill-on-fault paths). Never returns.
 * @param status Exit status code
 */
void do_exit(int status) __attribute__((noreturn));
void do_thread_exit(int status) __attribute__((noreturn));

/**
 * sys_fork - Create a copy of the current process
 * @param regs CPU register state from syscall entry
 * @return Child PID to parent, 0 to child, -1 on error
 */
int sys_fork(struct registers *regs);
int sys_vfork(struct registers *regs);
int sys_clone(struct registers *regs, uint32_t flags, uint32_t child_stack,
              uint32_t ptid, uint32_t ctid, uint32_t tls);

/**
 * sys_wait4 - Wait for a child process to exit
 * @param pid  -1: any child; 0: any group child; >0: specific child
 * @param status_ptr User pointer to store exit status (can be NULL)
 * @param options    Reserved (0)
 * @param rusage     Reserved (NULL)
 * @return Child PID on success, -1 on error
 */
int sys_wait4(int pid, int *status_ptr, int options, void *rusage);
int sys_waitid(int which, int pid, void *uinfo, int options, void *rusage);
struct task_struct;
void acct_process_exit(struct task_struct *task);

/**
 * sys_wait - Wait for any child process to exit
 * @param status_ptr User pointer to store exit status (can be NULL)
 * @return Child PID on success, -1 on error
 */
int sys_wait(int *status_ptr);

/**
 * sys_exec - Replace current process with new program (no argv/envp)
 * @param path Path to executable file
 * @return -1 on error (does not return on success)
 */
int sys_exec(const char *path);

/**
 * sys_execv - Replace current process with new program + argv
 * @param path Path to executable file
 * @param argv User pointer to NULL-terminated argv array
 * @return -1 on error (does not return on success)
 */
int sys_execv(const char *path, char **argv);

/**
 * sys_execve - Replace current process with new program + argv + envp
 * @param path Path to executable file
 * @param argv User pointer to NULL-terminated argv array
 * @param envp User pointer to NULL-terminated envp array
 * @return -1 on error (does not return on success)
 */
int sys_execve(const char *path, char **argv, char **envp);

/**
 * sys_chdir - Change the current working directory
 * @param path User pointer to directory path
 * @return 0 on success, -1 on error
 */
int sys_chdir(const char *path);

/**
 * sys_getdents64 - Read directory entries in Linux getdents64(2) format.
 * @param fd     Directory file descriptor
 * @param buf    User destination buffer
 * @param count  Buffer size in bytes
 * @return Bytes written, 0 at end of directory, or -errno
 */
int sys_getdents64(int fd, void *buf, unsigned int count);

/**
 * sys_nanosleep - Sleep for a specified duration
 * @param req User pointer to timespec (seconds + nanoseconds)
 * @param rem User pointer to store remaining time (can be NULL)
 * @return 0 on success, -1 on error
 */
int sys_nanosleep(timespec_t *req, timespec_t *rem);

/* =========================================================================
 * Process groups & sessions
 * ========================================================================= */

int sys_setpgid(int pid, int pgid);
int sys_getpgid(int pid);
int sys_getpgrp(void);
int sys_setsid(void);
int sys_getsid(int pid);
int process_group_in_session(int pgid, int sid);

/* =========================================================================
 * User / group ids
 * ========================================================================= */

int sys_getuid(void);
int sys_geteuid(void);
int sys_getgid(void);
int sys_getegid(void);
int sys_setuid(uint32_t uid);
int sys_setgid(uint32_t gid);
int sys_umask(uint32_t mask);

#endif /* PROCESS_H */
int sys_rt_tgsigqueueinfo(int tgid, int tid, int sig, const void *info);

void robust_list_walk(struct task_struct *task);

int sys_futex_waitv(void *waiters, uint32_t nr, uint32_t flags, void *timeout, uint32_t clockid);
int sys_futex_time64(uint32_t *uaddr, int op, uint32_t val, void *timeout,
                     uint32_t *uaddr2, uint32_t val3);
int sys_rseq(void *rseq, uint32_t len, int flags, uint32_t sig);

int sys_clone3(registers_t *regs, void *uargs, uint32_t size);
