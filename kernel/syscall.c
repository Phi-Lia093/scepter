/* ============================================================================
 * System Call Implementation
 * ============================================================================ */

#include "kernel/syscall.h"
#include "cpu.h"
#include "uaccess.h"
#include "kernel/sched.h"
#include "kernel/process.h"
#include "kernel/tls.h"
#include "kernel/kmod.h"
#include "kernel/kallsyms.h"
#include "linux/statfs.h"
#include "linux/dirent.h"
#include "kernel/signal.h"
#include "kernel/ptrace.h"
#include "kernel/nsfs.h"
#include "kernel/userns.h"
#include "kernel/seccomp.h"
#include "kernel/rseq.h"
#include "kernel/sysctl.h"
#include "kernel/bpf.h"
#include "kernel/pidns.h"
#include "kernel/kmsg.h"
#include "kernel/event.h"
#include "kernel/posix_timer.h"
#include "kernel/timex.h"
#include "kernel/posix_mq.h"
#include "kernel/sysvipc.h"
#include "kernel/aio.h"
#include "kernel/memfd.h"
#include "kernel/io_uring.h"
#include "kernel/keyctl.h"
#include "kernel/inotify.h"
#include "linux/fcntl.h"
#include "linux/stat.h"
#include "linux/mman.h"
#include "linux/time.h"
#include "mm/vma.h"
#include "mm/pagecache.h"
#include "mm/buddy.h"
#include "mm/pagefault.h"
#include "mm/highmem.h"
#include "mm/swap.h"
#include "paging.h"
#include "arch/machine.h"
#include "mm/slab.h"
#include "fs/fs.h"
#include "fs/pipe.h"
#include "net/socket.h"
#include "timer.h"
#include "driver/char/rtc.h"
#include "lib/printk.h"
#include "errno.h"
#include "lib/string.h"

/* select()/poll() wait queue (defined in fs/vfs.c) */
extern wait_queue_head_t select_wq;

/* Linux i386 *at cores (defined later); old-style path syscalls delegate. */
static int sys_openat(int dirfd, const char *user_path, int flags, uint32_t mode);
static int sys_fstatat64(int dirfd, const char *user_path,
                         struct linux_stat64 *user_stat, int flags);
static int sys_fstat64(int fd, struct linux_stat64 *user_stat);
static int sys_lstat64(const char *user_path, struct linux_stat64 *user_stat);
static int sys_mkdirat(int dirfd, const char *user_path, uint32_t mode);
static int sys_mknodat(int dirfd, const char *user_path, uint32_t mode,
                       uint32_t dev);
static int sys_unlinkat(int dirfd, const char *user_path, int flags);
static int sys_renameat(int olddirfd, const char *user_old,
                        int newdirfd, const char *user_new);
static int sys_linkat(int olddirfd, const char *user_old,
                      int newdirfd, const char *user_new, int flags);
static int sys_symlinkat(const char *user_target, int newdirfd,
                         const char *user_path);
static int sys_readlinkat(int dirfd, const char *user_path, char *user_buf,
                          size_t bufsize);
static int sys_fchmodat(int dirfd, const char *user_path, uint32_t mode,
                        int flags);
static int sys_faccessat(int dirfd, const char *user_path, int mode,
                         int flags);
static int sys_fchownat(int dirfd, const char *user_path, uint32_t uid,
                        uint32_t gid, int flags);
static int utimes_apply(const char *path, void *user_times);
int sys_fchown(int fd, uint32_t uid, uint32_t gid);

/* ============================================================================
 * Linux i386 UAPI formatting helpers (the VFS stat_t is the internal inode
 * view; these emit the Linux struct stat64/statx/statfs64 layouts).
 * ============================================================================ */

static uint32_t stat_mode_type(uint8_t type)
{
    switch (type) {
    case DT_REG:     return LINUX_S_IFREG;
    case DT_DIR:     return LINUX_S_IFDIR;
    case DT_CHRDEV:  return LINUX_S_IFCHR;
    case DT_BLKDEV:  return LINUX_S_IFBLK;
    case DT_SYMLINK: return LINUX_S_IFLNK;
    case DT_FIFO:    return LINUX_S_IFIFO;
    case DT_SOCK:    return LINUX_S_IFSOCK;
    default:         return 0;
    }
}

static void fill_stat64(struct linux_stat64 *dst, const stat_t *src)
{
    memset(dst, 0, sizeof(*dst));
    dst->st_ino = src->inode;
    dst->st_nlink = (src->type == DT_DIR) ? 2 : 1;
    dst->st_uid = userns_uid_out(current ? current->ns->user_ns : 0, src->uid);
    dst->st_gid = userns_gid_out(current ? current->ns->user_ns : 0, src->gid);
    dst->st_size = (int64_t)src->size;
    dst->st_blksize = 4096;
    dst->st_blocks = ((uint64_t)src->size + 511u) / 512u;
    dst->st_mode = stat_mode_type(src->type) | (src->mode & 07777u);
    dst->st_atime_sec = (uint32_t)src->atime;
    dst->st_mtime_sec = (uint32_t)src->mtime;
    dst->st_ctime_sec = (uint32_t)src->ctime;
}

static void fill_statx(struct linux_statx *dst, const stat_t *src)
{
    memset(dst, 0, sizeof(*dst));
    dst->stx_mask = LINUX_STATX_BASIC_STATS;
    dst->stx_blksize = 4096;
    dst->stx_nlink = (src->type == DT_DIR) ? 2 : 1;
    dst->stx_uid = userns_uid_out(current ? current->ns->user_ns : 0, src->uid);
    dst->stx_gid = userns_gid_out(current ? current->ns->user_ns : 0, src->gid);
    dst->stx_ino = src->inode;
    dst->stx_size = (uint64_t)src->size;
    dst->stx_blocks = ((uint64_t)src->size + 511u) / 512u;
    dst->stx_mode = (uint16_t)(stat_mode_type(src->type) |
                               (src->mode & 07777u));
    dst->stx_atime.tv_sec = src->atime;
    dst->stx_mtime.tv_sec = src->mtime;
    dst->stx_ctime.tv_sec = src->ctime;
    dst->stx_atime.tv_nsec = src->atime_nsec;
    dst->stx_mtime.tv_nsec = src->mtime_nsec;
    dst->stx_ctime.tv_nsec = src->ctime_nsec;
}

static void fill_statfs64(struct linux_statfs64 *dst, const fs_statfs_t *src)
{
    memset(dst, 0, sizeof(*dst));
    dst->f_type = src->f_type;
    dst->f_bsize = src->f_bsize;
    dst->f_blocks = src->f_blocks;
    dst->f_bfree = src->f_bfree;
    dst->f_bavail = src->f_bavail;
    dst->f_files = src->f_files;
    dst->f_ffree = src->f_ffree;
    dst->f_fsid.__val[0] = (int32_t)src->f_fsid;
    dst->f_namelen = src->f_namelen;
    dst->f_frsize = src->f_frsize;
}

static int copy_path_from_user_errno(const char *user_path, char *out,
                                     size_t outsz);
static int resolve_at_path(int dirfd, char *path, size_t n);
static int at_path_resolve(int dirfd, const char *user_path,
                           char *out, size_t n);

/* ============================================================================
 * System Call Handlers
 * ============================================================================ */

/**
 * sys_open - open(2) in the Linux i386 ABI is openat(AT_FDCWD, ...).
 */
static int sys_open(const char *user_path, int flags, uint32_t mode)
{
    return sys_openat(LINUX_AT_FDCWD, user_path, flags, mode);
}

/**
 * sys_write - Write to a file descriptor
 * @param fd File descriptor
 * @param user_buf User pointer to data buffer
 * @param count Number of bytes to write
 * @return Bytes written on success, -1 on error
 */
static int sys_write(int fd, const char *user_buf, size_t count)
{
    char kernel_buf[4096];
    
    if (!fs_fd_valid(fd))
        return -EBADF;
    { open_file_t *mf = fs_get_file(fd);
      if (mf) { int ok = memfd_write_allowed(mf); fs_file_put(mf); if (!ok) return -EPERM; } }
    /* Validate buffer */
    if (!valid_user_pointer(user_buf, count)) {
        return -EFAULT;
    }
    
    
    /* Write in chunks to avoid large kernel buffer */
    size_t total_written = 0;
    while (total_written < count) {
        size_t chunk = count - total_written;
        if (chunk > sizeof(kernel_buf)) {
            chunk = sizeof(kernel_buf);
        }
        
        /* Copy chunk from userspace */
        if (copy_from_user(kernel_buf, user_buf + total_written, chunk) < 0) {
            return total_written > 0 ? (int)total_written : -EFAULT;
        }
        
        /* Write to VFS */
        int n = fs_write(fd, kernel_buf, chunk);
        if (n < 0) {
            return total_written > 0 ? (int)total_written
                                     : (n < -1 ? n : -EIO);
        }
        
        total_written += n;
        
        /* Short write - stop */
        if (n < (int)chunk) {
            break;
        }
    }
    
    return (int)total_written;
}

/**
 * sys_read - Read from a file descriptor
 * @param fd File descriptor
 * @param user_buf User pointer to buffer
 * @param count Number of bytes to read
 * @return Bytes read on success, 0 on EOF, -1 on error
 */
static int sys_read(int fd, char *user_buf, size_t count)
{
    char kernel_buf[4096];
    
    if (!fs_fd_valid(fd))
        return -EBADF;
    /* Validate buffer */
    if (!valid_user_pointer(user_buf, count)) {
        return -EFAULT;
    }
    
    /* Read in chunks */
    size_t total_read = 0;
    while (total_read < count) {
        size_t chunk = count - total_read;
        if (chunk > sizeof(kernel_buf)) {
            chunk = sizeof(kernel_buf);
        }
        
        /* Read from VFS */
        int n = fs_read(fd, kernel_buf, chunk);
        if (n < 0) {
            return total_read > 0 ? (int)total_read : (n < -1 ? n : -EIO);
        }
        if (n == 0) {
            break;  /* EOF */
        }
        
        /* Copy to userspace */
        if (copy_to_user(user_buf + total_read, kernel_buf, n) < 0) {
            return total_read > 0 ? (int)total_read : -EFAULT;
        }
        
        total_read += n;
        
        /* Short read - stop */
        if (n < (int)chunk) {
            break;
        }
    }
    
    return (int)total_read;
}

/**
 * sys_close - Close a file descriptor
 * @param fd File descriptor
 * @return 0 on success, -1 on error
 */
static int sys_close(int fd)
{
    if (fs_close(fd) < 0)
        return -EBADF;
    return 0;
}

/**
 * sys_ioctl - I/O control operations on devices
 * @param fd File descriptor
 * @param cmd Control command
 * @param arg Command argument (optional, device-specific)
 * @return 0 on success, device-specific value, or -1 on error
 */
static int sys_ioctl(int fd, uint32_t cmd, uint32_t arg)
{
    return fs_ioctl(fd, cmd, arg);
}

/**
 * sys_dup - Duplicate a file descriptor
 * @param oldfd File descriptor to duplicate
 * @return New file descriptor on success, -1 on error
 * 
 * Creates a copy of oldfd using the lowest-numbered available fd.
 * The new fd shares the same open file description (offset, flags).
 */
static int sys_dup(int oldfd)
{
    int r = fs_dup_min(oldfd, 0, 0);
    if (r < 0)
        return r;
    return r;
}

/**
 * sys_dup2 - Duplicate a file descriptor to a specific fd number
 * @param oldfd File descriptor to duplicate
 * @param newfd Desired file descriptor number
 * @return newfd on success, -1 on error
 * 
 * If newfd is already open, it is closed first.
 * If oldfd == newfd, returns newfd without closing it.
 */
static int sys_dup2(int oldfd, int newfd)
{
    int r = fs_dup2_fd(oldfd, newfd, 0);
    if (r < 0)
        return -EBADF;
    return r;
}

static int sys_dup3(int oldfd, int newfd, int flags)
{
    int cloexec = (flags & O_CLOEXEC) ? 1 : 0;
    int r = fs_dup2_fd(oldfd, newfd, cloexec);
    if (r < 0)
        return -EBADF;
    return r;
}

/**
 * sys_getpid - Get current process ID
 * @return Current process PID
 */
static int sys_getpid(void)
{
    return (int)pidns_tgid_in(current, pidns_own_ns(current));
}

/**
 * sys_getppid - Get parent process ID
 * @return Parent process PID, or 0 if no parent
 */
static int sys_getppid(void)
{
    task_struct_t *p = find_task_by_pid(current->ppid);
    if (!p) return 0;
    return (int)pidns_nr_in(p, current->pid_ns);
}

/**
 * sys_lseek - Reposition file offset
 * @param fd File descriptor
 * @param offset Offset value
 * @param whence Position reference (SEEK_SET, SEEK_CUR, SEEK_END)
 * @return New file offset on success, -1 on error
 */
static int sys_lseek(int fd, int32_t offset, int whence)
{
    int64_t r = fs_seek(fd, offset, whence);
    if (r < 0)
        return -EINVAL;
    return (int)r;
}

static int sys_llseek(int fd, uint32_t off_hi, uint32_t off_lo,
                      int64_t *user_result, int whence)
{
    if (!valid_user_pointer(user_result, sizeof(int64_t)))
        return -EFAULT;

    /* Linux i386 _llseek: the 64-bit offset is off_hi:off_lo. */
    int64_t offset = ((int64_t)(int32_t)off_hi << 32) | off_lo;
    int64_t r = fs_seek(fd, offset, whence);
    if (r < 0)
        return -EINVAL;

    if (copy_to_user(user_result, &r, sizeof(r)) < 0)
        return -EFAULT;
    return 0;
}

/**
 * sys_getcwd - Get current working directory
 * @param user_buf User buffer to store path
 * @param size Buffer size
 * @return Pointer to user_buf on success, -1 on error
 */
static int sys_getcwd(char *user_buf, size_t size)
{
    /* Build the path in a kernel buffer and copy it out with copy_to_user.
     * fs_getcwd() writes with plain strcpy(), so passing the user pointer
     * directly would be a supervisor write into user memory. */
    if (!user_buf || size < 2 || size > MAX_PATH_LEN)
        return -EINVAL;
    if (!valid_user_pointer(user_buf, size))
        return -EFAULT;

    char kbuf[MAX_PATH_LEN];
    char *cwd = fs_getcwd(kbuf, size);
    if (!cwd)
        return -ERANGE;
    if (copy_to_user(user_buf, kbuf, strlen(kbuf) + 1) < 0)
        return -EFAULT;
    return (int)strlen(kbuf) + 1;   /* Linux getcwd returns length incl. NUL */
}
/* Copy a NUL-terminated path from userspace into a kernel buffer, returning
 * an errno rather than the legacy helper's -1. */
static int copy_path_from_user_errno(const char *user_path, char *out,
                                     size_t outsz)
{
    if (!user_path || !valid_user_pointer(user_path, 1) || outsz == 0)
        return -EFAULT;

    for (size_t len = 0; len < outsz - 1; len++) {
        if (copy_from_user(&out[len], &user_path[len], 1) < 0)
            return -EFAULT;
        if (out[len] == '\0')
            return 0;
    }
    out[outsz - 1] = '\0';
    return -ENAMETOOLONG;
}

static int sys_fstat64(int fd, struct linux_stat64 *user_stat)
{
    stat_t st;
    struct linux_stat64 lst;

    if (!user_stat || !valid_user_pointer(user_stat, sizeof(*user_stat)))
        return -EFAULT;
    if (fs_fstat(fd, &st) < 0)
        return -EBADF;

    fill_stat64(&lst, &st);
    if (copy_to_user(user_stat, &lst, sizeof(lst)) < 0)
        return -EFAULT;
    return 0;
}

static int sys_fstatat64(int dirfd, const char *user_path,
                         struct linux_stat64 *user_stat, int flags)
{
    char kernel_path[MAX_PATH_LEN];
    stat_t st;

    if (!user_stat || !valid_user_pointer(user_stat, sizeof(*user_stat)))
        return -EFAULT;

    int r = copy_path_from_user_errno(user_path, kernel_path,
                                      sizeof(kernel_path));
    if (r < 0)
        return r;

    if (kernel_path[0] == '\0') {
        if (flags & LINUX_AT_EMPTY_PATH)
            return sys_fstat64(dirfd, user_stat);
        return -ENOENT;
    }

    r = resolve_at_path(dirfd, kernel_path, sizeof(kernel_path));
    if (r < 0)
        return r;

    if (((flags & LINUX_AT_SYMLINK_NOFOLLOW) ? fs_lstat(kernel_path, &st)
                                             : fs_stat(kernel_path, &st)) < 0)
        return -ENOENT;

    struct linux_stat64 lst;
    fill_stat64(&lst, &st);
    if (copy_to_user(user_stat, &lst, sizeof(lst)) < 0)
        return -EFAULT;
    return 0;
}

static int sys_stat64(const char *user_path, struct linux_stat64 *user_stat)
{
    return sys_fstatat64(LINUX_AT_FDCWD, user_path, user_stat, 0);
}

static int sys_lstat64(const char *user_path, struct linux_stat64 *user_stat)
{
    return sys_fstatat64(LINUX_AT_FDCWD, user_path, user_stat,
                         LINUX_AT_SYMLINK_NOFOLLOW);
}

static int sys_statx(int dirfd, const char *user_path, int flags,
                     unsigned int mask, struct linux_statx *user_stat)
{
    char kernel_path[MAX_PATH_LEN];
    stat_t st;
    struct linux_statx stx;
    (void)mask;   /* basic stats are always filled */

    if (!user_stat || !valid_user_pointer(user_stat, sizeof(*user_stat)))
        return -EFAULT;

    int r = copy_path_from_user_errno(user_path, kernel_path,
                                      sizeof(kernel_path));
    if (r < 0)
        return r;

    if (kernel_path[0] == '\0') {
        if (flags & LINUX_AT_EMPTY_PATH) {
            if (fs_fstat(dirfd, &st) < 0)
                return -EBADF;
            fill_statx(&stx, &st);
            if (copy_to_user(user_stat, &stx, sizeof(stx)) < 0)
                return -EFAULT;
            return 0;
        }
        return -ENOENT;
    }

    int rr = resolve_at_path(dirfd, kernel_path, sizeof(kernel_path));
    if (rr < 0)
        return rr;

    if (((flags & LINUX_AT_SYMLINK_NOFOLLOW) ? fs_lstat(kernel_path, &st)
                                             : fs_stat(kernel_path, &st)) < 0)
        return -ENOENT;

    fill_statx(&stx, &st);
    if (copy_to_user(user_stat, &stx, sizeof(stx)) < 0)
        return -EFAULT;
    return 0;
}

static int sys_statfs64(const char *user_path, size_t size,
                        struct linux_statfs64 *user_buf)
{
    char kernel_path[MAX_PATH_LEN];
    fs_statfs_t sb;
    struct linux_statfs64 lsb;

    if (size < sizeof(lsb))
        return -EINVAL;
    if (!user_buf || !valid_user_pointer(user_buf, sizeof(lsb)))
        return -EFAULT;

    int r = copy_path_from_user_errno(user_path, kernel_path,
                                      sizeof(kernel_path));
    if (r < 0)
        return r;

    if (fs_statfs(kernel_path, &sb) < 0)
        return -ENOENT;

    fill_statfs64(&lsb, &sb);
    if (copy_to_user(user_buf, &lsb, sizeof(lsb)) < 0)
        return -EFAULT;
    return 0;
}

static int sys_fstatfs64(int fd, size_t size,
                         struct linux_statfs64 *user_buf)
{
    fs_statfs_t sb;
    struct linux_statfs64 lsb;

    if (size < sizeof(lsb))
        return -EINVAL;
    if (!user_buf || !valid_user_pointer(user_buf, sizeof(lsb)))
        return -EFAULT;

    if (fs_fstatfs(fd, &sb) < 0)
        return -EBADF;

    fill_statfs64(&lsb, &sb);
    if (copy_to_user(user_buf, &lsb, sizeof(lsb)) < 0)
        return -EFAULT;
    return 0;
}

/**
 * sys_brk - Set program break (heap end)
 * @param addr New heap end address (0 = query current)
 * @return New heap end on success, -1 on error
 */
static int mm_lock_vma(task_struct_t *task, vma_t *vma, int lock);
static int mm_unmap_range(task_struct_t *task, uint32_t start, uint32_t end);

static int sys_brk(uint32_t addr)
{
    task_struct_t *task = current;

    if (addr == 0)
        return (int)task->mm->brk_end;
    if (addr < task->mm->brk_start)
        return -ENOMEM;
    if (addr >= task->mm->mmap_base)
        return -ENOMEM;
    if (task->rlimit_cur[RLIMIT_AS] != RLIM_INFINITY &&
        addr - USER_TEXT_START > task->rlimit_cur[RLIMIT_AS])
        return -ENOMEM;

    uint32_t old_brk = (uint32_t)task->mm->brk_end;
    uint32_t new_end = (addr + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    vma_t *heap_vma = NULL;
    list_head_t *pos;
    list_for_each(pos, &task->mm->vma_list) {
        vma_t *v = list_entry(pos, vma_t, list);
        if (v->vm_type == VMA_HEAP) { heap_vma = v; break; }
    }

    if (!heap_vma) {
        if (addr <= task->mm->brk_start) {
            task->mm->brk_end = addr;
            return (int)addr;
        }
        heap_vma = vma_create(task->mm->brk_start, new_end,
                              VM_READ | VM_WRITE, VMA_HEAP);
        if (!heap_vma)
            return -ENOMEM;
        vma_insert(task, heap_vma);
        task->mm->total_vm += new_end - task->mm->brk_start;
        task->mm->brk_end = addr;
        if (task->mm->mlock_future) {
            if (mm_lock_vma(task, heap_vma, 1) < 0) {
                (void)mm_unmap_range(task, heap_vma->vm_start,
                                     heap_vma->vm_end);
                task->mm->brk_end = old_brk;
                return -ENOMEM;
            }
        }
        return (int)addr;
    }

    uint32_t old_end = (uint32_t)heap_vma->vm_end;
    if (new_end > old_end) {
        if (vma_expand(heap_vma, new_end) < 0)
            return -ENOMEM;
        task->mm->total_vm += new_end - old_end;
        task->mm->brk_end = addr;
        if (task->mm->mlock_future) {
            if (mm_lock_vma(task, heap_vma, 1) < 0) {
                heap_vma->vm_end = old_end;
                if (task->mm->total_vm >= new_end - old_end)
                    task->mm->total_vm -= new_end - old_end;
                task->mm->brk_end = old_brk;
                return -ENOMEM;
            }
        }
        return (int)addr;
    }

    if (new_end < old_end) {
        if (new_end < heap_vma->vm_start)
            new_end = (uint32_t)heap_vma->vm_start;
        mmu_free_user_pages(task, new_end, old_end);
        uint64_t bytes = old_end - new_end;
        if (task->mm->total_vm >= bytes)
            task->mm->total_vm -= bytes;
        else
            task->mm->total_vm = 0;
        if (heap_vma->vm_flags & VM_LOCKED) {
            if (task->mm->locked_vm >= bytes)
                task->mm->locked_vm -= bytes;
            else
                task->mm->locked_vm = 0;
        }
        heap_vma->vm_end = new_end;
    }
    task->mm->brk_end = addr;
    return (int)addr;
}

/**
 * sys_mmap - Map anonymous memory
 * @param addr Hint address (0 = kernel chooses)
 * @param length Size of mapping
 * @param prot Protection flags (PROT_READ|PROT_WRITE|PROT_EXEC)
 * @param flags Mapping flags (MAP_PRIVATE|MAP_ANONYMOUS)
 * @param fd File descriptor (must be -1 for anonymous)
 * @param offset File offset (must be 0 for anonymous)
 * @return Mapped address on success, -1 on error
 */
static int mm_lock_vma(task_struct_t *task, vma_t *vma, int lock);

/* Remove all mappings in [start, end), splitting VMAs at the boundaries. */
static int mm_unmap_range(task_struct_t *task, uint32_t start, uint32_t end)
{
    if (end <= start)
        return 0;

    for (;;) {
        vma_t *vma = NULL;
        list_head_t *pos;
        list_for_each(pos, &task->mm->vma_list) {
            vma_t *v = list_entry(pos, vma_t, list);
            if (v->vm_end > start && v->vm_start < end) {
                vma = v;
                break;
            }
        }
        if (!vma)
            break;

        if (vma->vm_start < start) {
            if (vma_split_at(task, vma, start) < 0)
                return -ENOMEM;
            continue;
        }
        if (vma->vm_end > end) {
            if (vma_split_at(task, vma, end) < 0)
                return -ENOMEM;
        }

        if (vma->vm_file && vma->vm_shared &&
            !(vma->vm_flags & VM_IO)) {
            uint32_t foff = (uint32_t)vma->vm_file_off;
            uint32_t flen = (uint32_t)(vma->vm_end - vma->vm_start);
            (void)pagecache_writeback_file(vma->vm_file, foff,
                                           foff + flen);
        }

        if (vma->vm_flags & VM_IO)
            mmu_unmap_user_range(task, vma->vm_start, vma->vm_end);
        else
            mmu_free_user_pages(task, vma->vm_start, vma->vm_end);

        {
            uint64_t bytes = (uint64_t)(vma->vm_end - vma->vm_start);
            if (task->mm->total_vm >= bytes)
                task->mm->total_vm -= bytes;
            else
                task->mm->total_vm = 0;
            if (vma->vm_flags & VM_LOCKED) {
                if (task->mm->locked_vm >= bytes)
                    task->mm->locked_vm -= bytes;
                else
                    task->mm->locked_vm = 0;
            }
        }
        vma_destroy(vma);
    }
    return 0;
}

/* Change permissions over [start, end), splitting VMAs as needed. */
static int mm_protect_range(task_struct_t *task, uint32_t start, uint32_t end,
                            uint32_t vm_flags)
{
    uint32_t cur = start;

    while (cur < end) {
        vma_t *vma = vma_find(task, cur);
        if (!vma || cur < vma->vm_start || cur >= vma->vm_end)
            return -ENOMEM;

        if (vma->vm_start < cur) {
            if (vma_split_at(task, vma, cur) < 0)
                return -ENOMEM;
            vma = vma_find(task, cur);
            if (!vma)
                return -ENOMEM;
        }

        if (vma->vm_end > end) {
            if (vma_split_at(task, vma, end) < 0)
                return -ENOMEM;
        }

        vma->vm_flags = (vma->vm_flags & ~(VM_READ | VM_WRITE | VM_EXEC)) |
                        vm_flags;
        for (uint32_t a = vma->vm_start; a < vma->vm_end; a += 0x1000) {
            uint64_t pphys = 0;
            uint32_t pflags = 0;
            if (!mmu_user_lookup(task, a, &pphys, &pflags))
                continue;
            if (vma->vm_shared) {
                /* Shared pages stay writable even when another mapping (or
                 * the page cache itself) holds a reference. */
                pflags = (pflags & ~0x2u) |
                         ((vm_flags & VM_WRITE) ? 0x2u : 0);
                (void)mmu_user_update(task, a, pphys, pflags);
                if ((vm_flags & VM_WRITE) && vma->vm_file)
                    pagecache_mark_dirty_phys(pphys);
            } else {
                mmu_set_user_writable(task, a,
                                      (vm_flags & VM_WRITE) != 0);
            }
            mmu_set_user_executable(task, a,
                                    (vm_flags & VM_EXEC) != 0);
        }

        if (vma->vm_end <= cur)
            return -ENOMEM;
        cur = vma->vm_end;
    }
    return 0;
}

/**
 * sys_mmap - Map memory.
 */
static int sys_mmap(uint32_t addr, size_t length, int prot, int flags,
                    int fd, uint32_t offset)
{
    task_struct_t *task = current;

    /* Validate length and page-align the mapping. */
    if (length == 0)
        return -EINVAL;
    if ((uint64_t)length + 0xFFF > 0xFFFFFFFFULL)
        return -ENOMEM;
    uint32_t page_len = (uint32_t)(((uint64_t)length + 0xFFF) &
                                   ~(uint64_t)0xFFF);

    /* Enforce RLIMIT_AS: existing mapped bytes plus this mapping. */
    if (task->rlimit_cur[RLIMIT_AS] != RLIM_INFINITY) {
        uint64_t total = page_len + task->mm->total_vm;
        if (total > task->rlimit_cur[RLIMIT_AS])
            return -ENOMEM;
    }

    int is_anon = (flags & LINUX_MAP_ANONYMOUS) != 0;
    if (!is_anon) {
        if (fd < 0 || !fs_fd_valid(fd))
            return -EBADF;
        if (offset & 0xFFF)
            return -EINVAL;
        /* Enforce the fd access mode: a read-only fd cannot back a writable
         * shared mapping (which would write the file via page faults), and
         * a write-only fd cannot back a readable mapping. */
        int ffl = fs_fd_get_flags(fd);
        if ((prot & LINUX_PROT_READ) && (ffl & O_ACCMODE) == O_WRONLY)
            return -EACCES;
        if ((prot & LINUX_PROT_WRITE) && (flags & LINUX_MAP_SHARED) &&
            (ffl & O_ACCMODE) == O_RDONLY)
            return -EACCES;
    }

    { extern open_file_t *fs_get_file(int); extern void fs_file_put(open_file_t *);
      extern int memfd_mmap_allowed(open_file_t *, int, int);
      open_file_t *mf = fs_get_file(fd);
      if (mf) { int mok = memfd_mmap_allowed(mf, flags, prot); fs_file_put(mf); if (!mok) return -EPERM; } }
    uint32_t map_addr;
    if (flags & LINUX_MAP_FIXED) {
        if ((addr & 0xFFF) != 0)
            return -EINVAL;
        if ((uint64_t)addr + page_len > (uint64_t)USER_STACK_TOP)
            return -ENOMEM;
        map_addr = addr;

        /* MAP_FIXED replaces whatever occupies the target range. */
        if (mm_unmap_range(task, map_addr, map_addr + page_len) < 0)
            return -ENOMEM;
    } else {
        map_addr = vma_find_free_region(task, page_len, addr);
        if (map_addr == 0)
            return -ENOMEM;
    }

    /* Convert Linux prot/map flags to VMA flags. */
    uint32_t vm_flags = 0;
    if (prot & LINUX_PROT_READ)  vm_flags |= VM_READ;
    if (prot & LINUX_PROT_WRITE) vm_flags |= VM_WRITE;
    if (prot & LINUX_PROT_EXEC)  vm_flags |= VM_EXEC;
    if (flags & LINUX_MAP_SHARED) vm_flags |= VM_SHARED;
    if (flags & LINUX_MAP_GROWSDOWN) vm_flags |= VM_GROWSDOWN;

    vma_t *vma = vma_create(map_addr, map_addr + page_len, vm_flags,
                            VMA_MMAP);
    if (!vma)
        return -ENOMEM;

    vma->vm_fd       = is_anon ? -1 : fd;
    vma->vm_file_off = offset;
    vma->vm_shared   = (flags & LINUX_MAP_SHARED) ? 1 : 0;
    if (!is_anon) {
        vma->vm_file = fs_get_file(fd);
        if (!vma->vm_file) {
            vma_destroy(vma);
            return -EBADF;
        }
    }

    /* Device memory mapping (e.g. /dev/fb0): ask the filesystem for the
     * device's physical base and mark the VMA VM_IO so page faults map
     * the device's physical pages directly instead of allocating RAM.
     * Regular files return -1 and use the demand-paging file path. */
    if (!is_anon) {
        uint32_t phys = 0;
        if (fs_mmap(fd, page_len, &phys, offset) == 0) {
            vma->vm_flags   |= VM_IO;
            vma->vm_phys_base = phys;
        }
    }

    vma_insert(task, vma);
    task->mm->total_vm += page_len;

    /* MAP_LOCKED and an active mlockall(MCL_FUTURE) lock the new mapping:
     * charge RLIMIT_MEMLOCK and fault every page resident. */
    if ((flags & LINUX_MAP_LOCKED) || task->mm->mlock_future) {
        if (mm_lock_vma(task, vma, 1) < 0) {
            (void)mm_unmap_range(task, map_addr, map_addr + page_len);
            return -ENOMEM;
        }
    }

    /* Other pages are allocated on-demand via the page fault handler. */
    return (int)map_addr;
}

/**
 * sys_mprotect - Change protection on a memory region.
 * @param addr Start address
 * @param length Size of region
 * @param prot PROT_NONE / PROT_READ / PROT_WRITE / PROT_EXEC
 * @return 0 on success
 */
static int sys_mprotect(uint32_t addr, size_t length, int prot)
{
    task_struct_t *task = current;

    if ((addr & 0xFFF) != 0)
        return -EINVAL;
    if (prot & ~0x7)
        return -EINVAL;
    if (length == 0)
        return 0;
    if ((uint64_t)addr + length > (uint64_t)USER_STACK_TOP)
        return -ENOMEM;

    uint32_t start = addr;
    uint32_t end = (uint32_t)(((uint64_t)addr + length + 0xFFF) &
                              ~(uint64_t)0xFFF);
    if (end < start)
        return -ENOMEM;

    uint32_t vm_flags = 0;
    if (prot & LINUX_PROT_READ)  vm_flags |= VM_READ;
    if (prot & LINUX_PROT_WRITE) vm_flags |= VM_WRITE;
    if (prot & LINUX_PROT_EXEC)  vm_flags |= VM_EXEC;

    /* Adding write permission to a shared file mapping requires the
     * backing fd to have been opened writable. */
    if (vm_flags & VM_WRITE) {
        list_head_t *pos;
        list_for_each(pos, &task->mm->vma_list) {
            vma_t *v = list_entry(pos, vma_t, list);
            if (v->vm_end <= start || v->vm_start >= end)
                continue;
            if (v->vm_file && v->vm_shared &&
                (v->vm_file->flags & O_ACCMODE) == O_RDONLY)
                return -EACCES;
        }
    }

    return mm_protect_range(task, start, end, vm_flags);
}

/**
 * sys_munmap - Unmap memory region
 * @param addr Start address
 * @param length Size of region
 * @return 0 on success, -1 on error
 */
static int sys_munmap(uint32_t addr, size_t length)
{
    task_struct_t *task = current;

    if ((addr & 0xFFF) != 0)
        return -EINVAL;
    if (length == 0)
        return 0;
    if ((uint64_t)addr + length > (uint64_t)USER_STACK_TOP)
        return -ENOMEM;

    uint32_t start = addr;
    uint32_t end = (uint32_t)(((uint64_t)addr + length + 0xFFF) &
                              ~(uint64_t)0xFFF);
    if (end < start)
        return -ENOMEM;

    return mm_unmap_range(task, start, end);
}

/* ============================================================================
 * Pipes
 * ============================================================================ */

/**
 * sys_gettimeofday - Get wall-clock time
 * @param user_tv User pointer to struct timeval (seconds + microseconds)
 * @param user_tz Timezone pointer; ignored (must be NULL)
 * @return 0 on success, -1 on error
 *
 * Wall clock = RTC time captured at boot + PIT uptime (100 Hz ticks).
 */
static int sys_gettimeofday(struct timeval *user_tv, void *user_tz)
{
    (void)user_tz;

    if (!valid_user_pointer(user_tv, sizeof(struct timeval)))
        return -EFAULT;

    struct timeval tv;
    uint64_t ns;

    (void)clock_get_ns(KERNEL_CLOCK_REALTIME, &ns);
    tv.tv_sec  = (int32_t)(ns / 1000000000ULL);
    tv.tv_usec = (int32_t)((ns % 1000000000ULL) / 1000ULL);

    if (copy_to_user(user_tv, &tv, sizeof(struct timeval)) < 0)
        return -EFAULT;

    return 0;
}

/**
 * sys_pipe - Create an anonymous pipe
 * @param user_fds User array of 2 ints; filled with [read_end, write_end]
 * @return 0 on success, -1 on error
 */
static int sys_pipe(int *user_fds)
{
    if (!valid_user_pointer(user_fds, 2 * sizeof(int))) {
        return -EFAULT;
    }

    int fds[2];
    if (fs_pipe(fds) < 0)
        return -ENFILE;

    if (copy_to_user(user_fds, fds, 2 * sizeof(int)) < 0)
        return -EFAULT;

    return 0;
}

/* ============================================================================
 * Path-based filesystem operations
 * ============================================================================ */

/* Copy a NUL-terminated path from userspace into kernel buffer. */
int copy_path_from_user(const char *user_path, char *kernel_path,
                               size_t size)
{
    if (!valid_user_pointer(user_path, 1))
        return -1;

    size_t len = 0;
    while (len < size - 1) {
        if (copy_from_user(&kernel_path[len], &user_path[len], 1) < 0)
            return -1;
        if (kernel_path[len] == '\0')
            return 0;
        len++;
    }
    kernel_path[size - 1] = '\0';
    return 0;
}

static int sys_mkdir(const char *user_path, uint32_t mode)
{
    return sys_mkdirat(LINUX_AT_FDCWD, user_path, mode);
}

static int sys_rmdir(const char *user_path)
{
    return sys_unlinkat(LINUX_AT_FDCWD, user_path, LINUX_AT_REMOVEDIR);
}

static int sys_unlink(const char *user_path)
{
    return sys_unlinkat(LINUX_AT_FDCWD, user_path, 0);
}

static int sys_rename(const char *user_old, const char *user_new)
{
    return sys_renameat(LINUX_AT_FDCWD, user_old, LINUX_AT_FDCWD, user_new);
}

static int sys_truncate(const char *user_path, uint32_t length)
{
    /* fs_truncate() works on an open fd, so open + truncate + close. */
    char path[MAX_PATH_LEN];
    int r = copy_path_from_user_errno(user_path, path, sizeof(path));
    if (r < 0)
        return r;
    if (path[0] == '\0')
        return -ENOENT;
    int fd = fs_open(path, O_WRONLY, 0);
    if (fd < 0)
        return fd < -1 ? fd : -ENOENT;
    int ret = fs_truncate(fd, length);
    fs_close(fd);
    if (ret < 0)
        return ret < -1 ? ret : -EINVAL;
    return 0;
}

static int sys_access(const char *user_path, int mode)
{
    return sys_faccessat(LINUX_AT_FDCWD, user_path, mode, 0);
}

/* Kernel utsname type is declared in kernel/syscall.h; the mutable global
 * system identity lives here (sethostname/setdomainname update it). */
struct utsname sys_utsname = {
    .sysname  = "Scepter",
    .nodename = "scepter",
    .release  = "0.1",
    .version  = "Scepter OS 0.1",
    .machine  = "i386",
};

/**
 * sys_uname - Fill in system identification information.
 * @param user_buf User pointer to a struct utsname
 * @return 0 on success, -errno otherwise
 */
static int sys_uname(struct utsname *user_buf)
{
    if (!valid_user_pointer(user_buf, sizeof(struct utsname)))
        return -EFAULT;

    struct utsname u = sys_utsname;
    if (current->ns) {
        memset(u.nodename, 0, sizeof(u.nodename));
        strncpy(u.nodename, current->ns->uts->nodename, sizeof(u.nodename) - 1);
    }
    if (copy_to_user(user_buf, &u, sizeof(u)) < 0)
        return -EFAULT;
    return 0;
}

/* ============================================================================
 * fcntl()
 * ============================================================================ */

#define F_DUPFD  0
#define F_GETFD  1
#define F_SETFD  2
#define F_GETFL  3
#define F_SETFL  4
#define F_GETLK  12   /* Linux i386 F_GETLK64/F_SETLK64/F_SETLKW64 values
                       * (reached through fcntl64, which musl uses) */
#define F_SETLK  13
#define F_SETLKW 14
#define F_SETOWN 8
#define F_GETOWN 9
#define FD_CLOEXEC 1

static int sys_fcntl(int fd, int cmd, uint32_t arg)
{
    task_struct_t *task = current;

    switch (cmd) {
        case F_DUPFD: {
            if ((int)arg < 0)
                return -EINVAL;
            int r = fs_dup_min(fd, (int)arg, 0);
            if (r < 0)
                return r;
            return r;
        }
        case F_GETFD: {
            int r = fs_get_cloexec(fd);
            if (r < 0)
                return -EBADF;
            return r ? FD_CLOEXEC : 0;
        }
        case F_SETFD: {
            if (fs_set_cloexec(fd, (arg & FD_CLOEXEC) ? 1 : 0) < 0)
                return -EBADF;
            return 0;
        }
        case F_GETFL:
        case F_GETOWN: {
            open_file_t *file = NULL;
            list_head_t *pos;
            list_for_each(pos, &task->files->list) {
                fd_entry_t *e = list_entry(pos, fd_entry_t, node);
                if (e->fd == fd) { file = e->file; break; }
            }
            if (!file)
                return -EBADF;
            return (cmd == F_GETFL) ? (file->flags & ~O_CLOEXEC)
                                    : file->owner;
        }
        case F_GETLK:
        case F_SETLK:
        case F_SETLKW:
            return fs_fcntl_lock(fd, cmd, (struct flock64 *)arg);

        case F_SETFL:
        case F_SETOWN: {
            open_file_t *file = NULL;
            list_head_t *pos;
            list_for_each(pos, &task->files->list) {
                fd_entry_t *e = list_entry(pos, fd_entry_t, node);
                if (e->fd == fd) { file = e->file; break; }
            }
            if (!file)
                return -EBADF;
            if (cmd == F_SETFL) {
                /* Linux F_SETFL: only status flags are settable; the access
                 * mode is preserved.  Reject unsupported bits. */
                if ((int)arg & (O_PATH | O_DIRECT))
                    return -EINVAL;
                file->flags = (file->flags & O_ACCMODE) |
                              ((int)arg & (O_APPEND | O_NONBLOCK | O_ASYNC |
                                           O_DSYNC | O_SYNC | O_NOATIME));
            } else {
                file->owner = (int)arg;
            }
            return 0;
        }
        case 1030: { /* F_DUPFD_CLOEXEC */
            if ((int)arg < 0) return -EINVAL;
            int r = fs_dup_min(fd, (int)arg, 1);
            return r < 0 ? r : r;
        }
        case 1033: case 1034: { /* F_ADD_SEALS / F_GET_SEALS */
            open_file_t *file = NULL;
            list_head_t *pos;
            list_for_each(pos, &task->files->list) {
                fd_entry_t *e = list_entry(pos, fd_entry_t, node);
                if (e->fd == fd) { file = e->file; break; }
            }
            if (!file) return -EBADF;
            { extern int memfd_add_seals(open_file_t *, uint32_t);
              extern int memfd_get_seals(open_file_t *);
              return cmd == 1033 ? memfd_add_seals(file, (uint32_t)arg) : memfd_get_seals(file); }
        }
        default:
            return -EINVAL;
    }
}

/* ============================================================================
 * select() / poll()
 * ============================================================================ */

#define FD_SETSIZE 256
#define FD_SETSIZE_BYTES (FD_SETSIZE / 8)

struct pollfd {
    int      fd;
    short    events;
    short    revents;
};

static void fdset_zero(unsigned char *set)
{
    memset(set, 0, FD_SETSIZE_BYTES);
}

static int fdset_isset(const unsigned char *set, int fd)
{
    return (set[fd >> 3] >> (fd & 7)) & 1;
}

static void fdset_set(unsigned char *set, int fd)
{
    set[fd >> 3] |= (1 << (fd & 7));
}

/**
 * do_poll - Core poll loop shared by poll() and select().
 * @param fds       Array of (fd, events) pairs (kernel copies)
 * @param nfds      Number of pairs
 * @param timeout   Timeout in ms; -1 = block forever
 * @return Number of fds with revents != 0
 */
static int do_poll(struct pollfd *fds, int nfds, int timeout)
{
    uint32_t deadline = 0;
    if (timeout >= 0) {
        /* 100 Hz tick = 10 ms per tick */
        uint32_t ticks = (uint32_t)((timeout + 9) / 10);
        deadline = timer_get_ticks() + ticks;
    }

    for (;;) {
        int ready = 0;
        for (int i = 0; i < nfds; i++) {
            fds[i].revents = 0;
            if (fds[i].fd < 0)
                continue;   /* ignored */
            int mask = fs_poll(fds[i].fd);
            if (mask & POLLNVAL) {
                fds[i].revents = POLLNVAL;
                ready++;
            } else {
                fds[i].revents = mask & (fds[i].events | POLLERR |
                                         POLLHUP | POLLNVAL);
                if (fds[i].revents)
                    ready++;
            }
        }
        if (ready > 0)
            return ready;

        if (timeout == 0)
            return 0;
        if (deadline && (int32_t)(timer_get_ticks() - deadline) >= 0)
            return 0;
        if (signal_pending_deliverable(current))
            return -EINTR;

        sleep_on(&select_wq);
    }
}

static int sys_poll(struct pollfd *user_fds, int nfds, int timeout)
{
    if (!user_fds || nfds < 0)
        return -EINVAL;
    if (nfds > 64)
        nfds = 64;

    struct pollfd fds[64];
    if (nfds > 0) {
        if (!valid_user_pointer(user_fds, nfds * sizeof(struct pollfd)))
            return -EFAULT;
        if (copy_from_user(fds, user_fds, nfds * sizeof(struct pollfd)) < 0)
            return -EFAULT;
    }

    int r = do_poll(fds, nfds, timeout);
    if (r < 0)
        return r;

    if (copy_to_user(user_fds, fds, nfds * sizeof(struct pollfd)) < 0)
        return -EFAULT;
    return r;
}

static int sys_select(int nfds, void *user_read, void *user_write,
                      void *user_except, void *user_timeout)
{
    unsigned char read_set[FD_SETSIZE_BYTES];
    unsigned char write_set[FD_SETSIZE_BYTES];
    unsigned char except_set[FD_SETSIZE_BYTES];
    unsigned char out_read[FD_SETSIZE_BYTES];
    unsigned char out_write[FD_SETSIZE_BYTES];
    unsigned char out_except[FD_SETSIZE_BYTES];

    if (nfds < 0 || nfds > FD_SETSIZE)
        return -EINVAL;

    fdset_zero(read_set);
    fdset_zero(write_set);
    fdset_zero(except_set);
    fdset_zero(out_read);
    fdset_zero(out_write);
    fdset_zero(out_except);

    if (user_read && !valid_user_pointer(user_read, FD_SETSIZE_BYTES))
        return -EFAULT;
    if (user_write && !valid_user_pointer(user_write, FD_SETSIZE_BYTES))
        return -EFAULT;
    if (user_except && !valid_user_pointer(user_except, FD_SETSIZE_BYTES))
        return -EFAULT;

    if (user_read)
        copy_from_user(read_set, user_read, FD_SETSIZE_BYTES);
    if (user_write)
        copy_from_user(write_set, user_write, FD_SETSIZE_BYTES);
    if (user_except)
        copy_from_user(except_set, user_except, FD_SETSIZE_BYTES);

    /* Build the poll array. */
    struct pollfd fds[FD_SETSIZE];
    int n = 0;
    for (int fd = 0; fd < nfds; fd++) {
        short ev = 0;
        if (user_read && fdset_isset(read_set, fd))
            ev |= POLLIN;
        if (user_write && fdset_isset(write_set, fd))
            ev |= POLLOUT;
        if (user_except && fdset_isset(except_set, fd))
            ev |= POLLPRI;
        if (ev) {
            fds[n].fd = fd;
            fds[n].events = ev;
            fds[n].revents = 0;
            n++;
        }
    }

    /* Timeout: NULL = forever, else timeval. */
    int timeout = -1;
    if (user_timeout) {
        if (!valid_user_pointer(user_timeout, sizeof(timeval_t)))
            return -EFAULT;
        timeval_t tv;
        if (copy_from_user(&tv, user_timeout, sizeof(tv)) < 0)
            return -EFAULT;
        timeout = (int)(tv.tv_sec * 1000) + (int)(tv.tv_usec / 1000);
        if (timeout < 0)
            timeout = 0;
    }

    int r = do_poll(fds, n, timeout);
    if (r < 0)
        return r;

    /* Map results back into the fd_sets. */
    for (int i = 0; i < n; i++) {
        if (fds[i].revents & (POLLIN | POLLPRI | POLLHUP | POLLERR))
            fdset_set(out_read, fds[i].fd);
        if (fds[i].revents & (POLLOUT | POLLERR))
            fdset_set(out_write, fds[i].fd);
        if (fds[i].revents & POLLPRI)
            fdset_set(out_except, fds[i].fd);
    }

    if (user_read && copy_to_user(user_read, out_read, FD_SETSIZE_BYTES) < 0)
        return -EFAULT;
    if (user_write && copy_to_user(user_write, out_write, FD_SETSIZE_BYTES) < 0)
        return -EFAULT;
    if (user_except && copy_to_user(user_except, out_except, FD_SETSIZE_BYTES) < 0)
        return -EFAULT;

    return r;
}

/* ============================================================================
 * Vector / positional I/O
 * ============================================================================ */

struct iovec {
    void    *iov_base;
    uint32_t iov_len;
};

static int sys_readv(int fd, struct iovec *user_vec, int count)
{
    if (count < 0)
        return -EINVAL;
    if (count > 16)
        count = 16;

    struct iovec vec[16];
    if (count > 0) {
        if (!valid_user_pointer(user_vec, count * sizeof(struct iovec)))
            return -EFAULT;
        if (copy_from_user(vec, user_vec, count * sizeof(struct iovec)) < 0)
            return -EFAULT;
    }

    int total = 0;
    for (int i = 0; i < count; i++) {
        int n = sys_read(fd, vec[i].iov_base, vec[i].iov_len);
        if (n < 0)
            return total > 0 ? total : n;
        total += n;
        if (n < (int)vec[i].iov_len)
            break;   /* EOF or short read */
    }
    return total;
}

static int sys_writev(int fd, struct iovec *user_vec, int count)
{
    if (count < 0)
        return -EINVAL;
    if (count > 16)
        count = 16;

    struct iovec vec[16];
    if (count > 0) {
        if (!valid_user_pointer(user_vec, count * sizeof(struct iovec)))
            return -EFAULT;
        if (copy_from_user(vec, user_vec, count * sizeof(struct iovec)) < 0)
            return -EFAULT;
    }

    int total = 0;
    for (int i = 0; i < count; i++) {
        int n = sys_write(fd, vec[i].iov_base, vec[i].iov_len);
        if (n < 0)
            return total > 0 ? total : n;
        total += n;
        if (n < (int)vec[i].iov_len)
            break;
    }
    return total;
}

/* pread/pwrite: use a kernel bounce buffer exactly like read/write so the
 * filesystem never touches a raw user pointer (SMAP/COW safety). */
static int sys_pread(int fd, void *buf, size_t count, uint32_t offset)
{
    if (!valid_user_pointer(buf, count))
        return -EFAULT;
    char kbuf[4096];
    size_t total = 0;
    while (total < count) {
        size_t chunk = count - total;
        if (chunk > sizeof(kbuf)) chunk = sizeof(kbuf);
        int n = fs_pread(fd, kbuf, chunk, offset + (uint32_t)total);
        if (n < 0)
            return total > 0 ? (int)total : n;
        if (n == 0)
            break;
        if (copy_to_user((char *)buf + total, kbuf, (size_t)n) < 0)
            return total > 0 ? (int)total : -EFAULT;
        total += (size_t)n;
        if (n < (int)chunk)
            break;
    }
    return (int)total;
}

static int sys_pwrite(int fd, const void *buf, size_t count, uint32_t offset)
{
    if (!valid_user_pointer(buf, count))
        return -EFAULT;
    char kbuf[4096];
    size_t total = 0;
    while (total < count) {
        size_t chunk = count - total;
        if (chunk > sizeof(kbuf)) chunk = sizeof(kbuf);
        if (copy_from_user(kbuf, (const char *)buf + total, chunk) < 0)
            return total > 0 ? (int)total : -EFAULT;
        int n = fs_pwrite(fd, kbuf, chunk, offset + (uint32_t)total);
        if (n < 0)
            return total > 0 ? (int)total : n;
        total += (size_t)n;
        if (n < (int)chunk)
            break;
    }
    return (int)total;
}

static int sys_ftruncate(int fd, uint32_t length)
{
    { open_file_t *mf = fs_get_file(fd);
      if (mf) { int ok = memfd_truncate_allowed(mf, fd, length); fs_file_put(mf); if (!ok) return -EPERM; } }
    int r = fs_truncate(fd, length);
    if (r < 0) return r < -1 ? r : -EINVAL;
    return 0;
}

static int sys_ftruncate64(int fd, uint32_t lo, uint32_t hi)
{
    if (hi != 0)
        return -EFBIG;
    return sys_ftruncate(fd, lo);
}

static int sys_truncate64(const char *user_path, uint32_t lo, uint32_t hi)
{
    if (hi != 0)
        return -EFBIG;
    return sys_truncate(user_path, lo);
}

static int sys_fsync(int fd)
{
    if (!fs_fd_valid(fd))
        return -EBADF;
    open_file_t *f = fs_get_file(fd);
    if (!f)
        return -EBADF;
    int r = 0;
    if (pagecache_file_eligible(f))
        r = pagecache_writeback_path(f->path, 1);
    fs_file_put(f);
    return r;
}

static int sys_fdatasync(int fd)
{
    return sys_fsync(fd);
}

/* ============================================================================
 * Links / metadata
 * ============================================================================ */

static int sys_link(const char *user_old, const char *user_new)
{
    return sys_linkat(LINUX_AT_FDCWD, user_old, LINUX_AT_FDCWD, user_new, 0);
}

static int sys_symlink(const char *user_target, const char *user_path)
{
    return sys_symlinkat(user_target, LINUX_AT_FDCWD, user_path);
}

static int sys_readlink(const char *user_path, char *user_buf, size_t bufsize)
{
    return sys_readlinkat(LINUX_AT_FDCWD, user_path, user_buf, bufsize);
}

static int sys_chmod(const char *user_path, uint32_t mode)
{
    return sys_fchmodat(LINUX_AT_FDCWD, user_path, mode, 0);
}

static int sys_fchmod(int fd, uint32_t mode)
{
    int r = fs_fchmod(fd, mode);
    if (r < 0)
        return r < -1 ? r : -EBADF;
    return 0;
}

static int sys_mknod(const char *user_path, uint32_t mode, uint32_t dev)
{
    return sys_mknodat(LINUX_AT_FDCWD, user_path, mode, dev);
}

/* ============================================================================
 * Time syscalls (clock_gettime, times, itimers, utime)
 * ============================================================================ */

#define CLOCK_REALTIME           0
#define CLOCK_MONOTONIC          1
#define CLOCK_PROCESS_CPUTIME_ID 2

#define ITIMER_REAL 0
#define ITIMER_VIRTUAL 1
#define ITIMER_PROF 2

/* Linux i386 struct tms */
struct tms {
    int32_t tms_utime;
    int32_t tms_stime;
    int32_t tms_cutime;
    int32_t tms_cstime;
};

/* Linux i386 struct itimerval */
struct itimerval {
    timeval_t it_interval;
    timeval_t it_value;
};

/* Linux i386 struct utimbuf */
struct utimbuf {
    int32_t actime;
    int32_t modtime;
};

/* timespec -> ticks, rounding up so a nonzero request sleeps at least 1 tick */
static uint32_t timespec_to_ticks(int32_t sec, int32_t nsec)
{
    uint32_t t = (uint32_t)sec * 100 + (uint32_t)nsec / 10000000;
    if (sec > 0 || nsec > 0) {
        if ((nsec % 10000000) != 0)
            t++;
    }
    return t;
}

static int clock_gettime_core(int clockid, timespec_t *ts)
{
    uint64_t ns;
    int r = clock_get_ns(clockid, &ns);
    if (r < 0)
        return r;
    ts->tv_sec = (int32_t)(ns / 1000000000ULL);
    ts->tv_nsec = (int32_t)(ns % 1000000000ULL);
    return 0;
}

static int sys_clock_gettime(int clockid, timespec_t *user_ts)
{
    if (!valid_user_pointer(user_ts, sizeof(timespec_t)))
        return -EFAULT;

    timespec_t ts;
    int r = clock_gettime_core(clockid, &ts);
    if (r < 0)
        return r;

    if (copy_to_user(user_ts, &ts, sizeof(timespec_t)) < 0)
        return -EFAULT;
    return 0;
}

static int sys_clock_gettime64(int clockid,
                               struct linux_timespec64 *user_ts)
{
    if (!valid_user_pointer(user_ts, sizeof(*user_ts)))
        return -EFAULT;

    uint64_t ns;
    int r = clock_get_ns(clockid, &ns);
    if (r < 0)
        return r;

    struct linux_timespec64 out;
    out.tv_sec = (int64_t)(ns / 1000000000ULL);
    out.tv_nsec = (int64_t)(ns % 1000000000ULL);
    if (copy_to_user(user_ts, &out, sizeof(out)) < 0)
        return -EFAULT;
    return 0;
}

static int clock_getres_core(int clockid, timespec_t *ts)
{
    switch (clockid) {
        case CLOCK_REALTIME:
        case CLOCK_MONOTONIC: {
            uint32_t ns = clock_resolution_ns();
            *ts = (timespec_t){ (int32_t)(ns / 1000000000u),
                                (int32_t)(ns % 1000000000u) };
            return 0;
        }
        case CLOCK_PROCESS_CPUTIME_ID:
        case 3:
            /* CPU-time accounting is driven by the scheduler tick. */
            *ts = (timespec_t){ 0, 1000000000 / (int32_t)timer_get_hz() };
            return 0;
        case 4: case 5: case 6: case 7:
            *ts = (timespec_t){ 0, 1000000 };
            return 0;
        default:
            return -EINVAL;
    }
}

static int sys_clock_getres(int clockid, timespec_t *user_ts)
{
    timespec_t ts;
    int r = clock_getres_core(clockid, &ts);
    if (r < 0)
        return r;

    if (user_ts) {
        if (!valid_user_pointer(user_ts, sizeof(timespec_t)))
            return -EFAULT;
        if (copy_to_user(user_ts, &ts, sizeof(timespec_t)) < 0)
            return -EFAULT;
    }
    return 0;
}

static int sys_clock_getres_time64(int clockid,
                                   struct linux_timespec64 *user_ts)
{
    timespec_t ts;
    int r = clock_getres_core(clockid, &ts);
    if (r < 0)
        return r;

    if (user_ts) {
        struct linux_timespec64 out;
        out.tv_sec = (int64_t)ts.tv_sec;
        out.tv_nsec = (int64_t)ts.tv_nsec;
        if (!valid_user_pointer(user_ts, sizeof(out)))
            return -EFAULT;
        if (copy_to_user(user_ts, &out, sizeof(out)) < 0)
            return -EFAULT;
    }
    return 0;
}

static int sys_times(struct tms *user_tms)
{
    if (!valid_user_pointer(user_tms, sizeof(struct tms)))
        return -EFAULT;

    struct tms tms;
    tms.tms_utime  = (int32_t)current->uticks;
    tms.tms_stime  = (int32_t)current->sticks;
    tms.tms_cutime = 0;   /* no per-child accounting yet */
    tms.tms_cstime = 0;

    if (copy_to_user(user_tms, &tms, sizeof(struct tms)) < 0)
        return -EFAULT;
    return (int)timer_get_ticks();   /* return clock ticks since boot */
}

static int sys_alarm(uint32_t seconds)
{
    uint32_t old_ticks = current->itimer_remaining;
    uint32_t old_secs  = (old_ticks + 99) / 100;   /* round up */

    current->itimer_remaining = seconds * 100;
    current->itimer_interval  = 0;
    return (int)old_secs;
}

/* ============================================================================
 * Filesystem mount/umount/sync
 * ============================================================================ */

static int sys_mount(const char *user_source, const char *user_target,
                     const char *user_fstype, unsigned long flags,
                     const void *data)
{
    (void)data;

    /* Only root may mount. */
    if (!task_capable(current, CAP_SYS_ADMIN))
        return -EPERM;

    char source[MAX_PATH_LEN], target[MAX_PATH_LEN], fstype[16];
    if (copy_path_from_user(user_source, source, sizeof(source)) < 0)
        return -EFAULT;
    if (copy_path_from_user(user_target, target, sizeof(target)) < 0)
        return -EFAULT;
    if (flags & 4096UL) { /* MS_BIND */
        int br = fs_bind_mount(source, target);
        return br < 0 ? br : 0;
    }
    if (copy_path_from_user(user_fstype, fstype, sizeof(fstype)) < 0)
        return -EFAULT;

    /* The mount target must exist and be a directory. */
    stat_t st;
    if (fs_stat(target, &st) < 0)
        return -ENOENT;
    if (st.type != DT_DIR)
        return -ENOTDIR;

    /* A mount namespace may shadow an ancestor namespace's mount at the
     * same path; fs_mount_ex rejects only a duplicate owned by this ns. */

    /* An empty type or "auto" asks the kernel to probe the volume. */
    int auto_type = (fstype[0] == '\0' || strcmp(fstype, "auto") == 0);
    int pseudo;
    if (auto_type) {
        if (strcmp(source, "devfs") == 0 || strcmp(source, "none") == 0 ||
            strcmp(source, "/dev") == 0) {
            strcpy(fstype, "devfs");
            pseudo = 1;
        } else {
            pseudo = 0;
        }
    } else {
        pseudo = fs_is_pseudo_fs(fstype);
        if (pseudo < 0)
            return -ENODEV;   /* unknown filesystem type */
    }

    int dev_id = -1, minor = -1;
    if (!pseudo) {
        /* Block-backed filesystem: resolve the source to a block device
         * via devfs.  The source is a path like "/dev/hdb2"; devfs nodes
         * are named without the "/dev/". */
        extern int devfs_resolve(const char *path, uint8_t *type,
                                 int *dev_id, int *minor);
        const char *devname = source;
        while (*devname == '/')
            devname++;
        if (strncmp(devname, "dev/", 4) == 0)
            devname += 4;

        uint8_t dtype;
        if (devfs_resolve(devname, &dtype, &dev_id, &minor) < 0 ||
            dtype != DT_BLKDEV)
            return -ENODEV;
    }

    if (auto_type && !pseudo) {
        fs_volume_info_t info;
        if (fs_probe_volume(dev_id, minor, &info) < 0)
            return -ENODEV;
        strncpy(fstype, info.fstype, sizeof(fstype) - 1);
        fstype[sizeof(fstype) - 1] = '\0';
    }

    if (fs_mount_ex(dev_id, minor, fstype, target, flags) < 0)
        return -EINVAL;
    return 0;
}

int sys_umount(const char *user_target)
{
    if (!task_capable(current, CAP_SYS_ADMIN))
        return -EPERM;

    char target[MAX_PATH_LEN];
    if (copy_path_from_user(user_target, target, sizeof(target)) < 0)
        return -EFAULT;

    if (fs_unmount(target) < 0)
        return -EINVAL;
    return 0;
}

int sys_sync(void)
{
    extern int cache_flush(void);
    cache_flush();
    (void)pagecache_flush_all();
    return 0;
}

/* Accessors for the per-timer kernel fields. */
static uint32_t *timer_remaining_ptr(int which)
{
    switch (which) {
        case ITIMER_REAL:    return &current->itimer_remaining;
        case ITIMER_VIRTUAL: return &current->vtimer_remaining;
        case ITIMER_PROF:    return &current->ptimer_remaining;
        default:             return NULL;
    }
}

static uint32_t *timer_interval_ptr(int which)
{
    switch (which) {
        case ITIMER_REAL:    return &current->itimer_interval;
        case ITIMER_VIRTUAL: return &current->vtimer_interval;
        case ITIMER_PROF:    return &current->ptimer_interval;
        default:             return NULL;
    }
}

static int itimer_to_ticks(int32_t sec, int32_t usec, uint32_t *out)
{
    if (sec < 0 || usec < 0 || usec >= 1000000) return -EINVAL;
    uint64_t t = (uint64_t)sec * 100ULL + ((uint64_t)usec + 9999ULL) / 10000ULL;
    if (t > 0xFFFFFFFFULL) t = 0xFFFFFFFFULL;
    *out = (uint32_t)t;
    return 0;
}

static int sys_setitimer(int which, struct itimerval *user_new,
                         struct itimerval *user_old)
{
    uint32_t *rem = timer_remaining_ptr(which);
    uint32_t *ivl = timer_interval_ptr(which);
    if (!rem || !ivl)
        return -EINVAL;

    if (user_old) {
        if (!valid_user_pointer(user_old, sizeof(struct itimerval)))
            return -EFAULT;
        struct itimerval old;
        old.it_value.tv_sec  = (int32_t)(*rem / 100);
        old.it_value.tv_usec = (int32_t)((*rem % 100) * 10000);
        old.it_interval.tv_sec  = (int32_t)(*ivl / 100);
        old.it_interval.tv_usec = (int32_t)((*ivl % 100) * 10000);
        if (copy_to_user(user_old, &old, sizeof(struct itimerval)) < 0)
            return -EFAULT;
    }

    if (user_new) {
        if (!valid_user_pointer(user_new, sizeof(struct itimerval)))
            return -EFAULT;
        struct itimerval nv;
        if (copy_from_user(&nv, user_new, sizeof(struct itimerval)) < 0)
            return -EFAULT;

        uint32_t nt = 0, ni = 0;
        if (itimer_to_ticks(nv.it_value.tv_sec, nv.it_value.tv_usec, &nt) < 0 ||
            itimer_to_ticks(nv.it_interval.tv_sec, nv.it_interval.tv_usec, &ni) < 0)
            return -EINVAL;
        *rem = nt;
        *ivl = ni;
    }

    return 0;
}

static int sys_getitimer(int which, struct itimerval *user_old)
{
    uint32_t *rem = timer_remaining_ptr(which);
    uint32_t *ivl = timer_interval_ptr(which);
    if (!rem || !ivl)
        return -EINVAL;
    if (!valid_user_pointer(user_old, sizeof(struct itimerval)))
        return -EFAULT;

    struct itimerval old;
    old.it_value.tv_sec  = (int32_t)(*rem / 100);
    old.it_value.tv_usec = (int32_t)((*rem % 100) * 10000);
    old.it_interval.tv_sec  = (int32_t)(*ivl / 100);
    old.it_interval.tv_usec = (int32_t)((*ivl % 100) * 10000);

    if (copy_to_user(user_old, &old, sizeof(struct itimerval)) < 0)
        return -EFAULT;
    return 0;
}

static int sys_utime(const char *user_path, struct utimbuf *user_times)
{
    char path[MAX_PATH_LEN];
    if (copy_path_from_user(user_path, path, sizeof(path)) < 0)
        return -EFAULT;

    uint32_t atime, mtime;
    if (user_times) {
        if (!valid_user_pointer(user_times, sizeof(struct utimbuf)))
            return -EFAULT;
        struct utimbuf ut;
        if (copy_from_user(&ut, user_times, sizeof(struct utimbuf)) < 0)
            return -EFAULT;
        atime = (uint32_t)ut.actime;
        mtime = (uint32_t)ut.modtime;
    } else {
        uint32_t now = clock_realtime_sec();
        atime = mtime = now;
    }

    int r = fs_access_perm(path, 2);   /* must be writable */
    if (r < 0)
        return r;
    if (fs_utime(path, atime, mtime) < 0)
        return -ENOENT;
    return 0;
}

/* VFS lookup failures are collapsed to -1 by fs_stat; recover the useful
 * POSIX distinction for utimensat paths such as /dev/null/invalid. */
static int utime_path_failure(const char *path)
{
    char parent[MAX_PATH_LEN];
    const char *slash = strrchr(path, '/');
    if (!slash || slash == path) {
        strcpy(parent, "/");
    } else {
        size_t n = (size_t)(slash - path);
        if (n >= sizeof(parent))
            n = sizeof(parent) - 1;
        memcpy(parent, path, n);
        parent[n] = '\0';
    }
    stat_t pst;
    if (fs_stat(parent, &pst) == 0 && pst.type != DT_DIR)
        return -ENOTDIR;
    return -ENOENT;
}

static int utimensat_common(int dirfd, const char *user_path, void *user_times,
                            int flags, int times64)
{
    char path[MAX_PATH_LEN];
    uint64_t now_ns = clock_realtime_ns();
    uint64_t now = now_ns / 1000000000ULL;
    uint32_t now_nsec = (uint32_t)(now_ns % 1000000000ULL);
    uint64_t atime, mtime;
    uint32_t atime_nsec = 0, mtime_nsec = 0;
    stat_t old;
    open_file_t *f = NULL;
    int use_fd = (user_path == NULL);

    if (use_fd) {
        f = fs_get_file(dirfd);
        if (!f)
            return -EBADF;
        if (!f->path[0])
            return -EINVAL;
        strncpy(path, f->path, sizeof(path) - 1);
        path[sizeof(path) - 1] = '\0';
        if (fs_fstat(dirfd, &old) < 0)
            return -EBADF;
    } else {
        int r = copy_path_from_user_errno(user_path, path, sizeof(path));
        if (r < 0)
            return r;
        if (path[0] == '\0')
            return -ENOENT;
        int rr = resolve_at_path(dirfd, path, sizeof(path));
        if (rr < 0)
            return rr;
        if (fs_stat(path, &old) < 0)
            return utime_path_failure(path);
    }

    if (user_times) {
        int64_t sec[2], nsec[2];
        if (times64) {
            struct linux_timespec64 ts[2];
            if (!valid_user_pointer(user_times, sizeof(ts)))
                return -EFAULT;
            if (copy_from_user(&ts, user_times, sizeof(ts)) < 0)
                return -EFAULT;
            sec[0] = ts[0].tv_sec;   nsec[0] = ts[0].tv_nsec;
            sec[1] = ts[1].tv_sec;   nsec[1] = ts[1].tv_nsec;
        } else {
            struct linux_timespec32 ts[2];
            if (!valid_user_pointer(user_times, sizeof(ts)))
                return -EFAULT;
            if (copy_from_user(&ts, user_times, sizeof(ts)) < 0)
                return -EFAULT;
            sec[0] = ts[0].tv_sec;   nsec[0] = ts[0].tv_nsec;
            sec[1] = ts[1].tv_sec;   nsec[1] = ts[1].tv_nsec;
        }
        if (nsec[0] == LINUX_UTIME_NOW) {
            atime = now; atime_nsec = now_nsec;
        } else if (nsec[0] == LINUX_UTIME_OMIT) {
            atime = old.atime; atime_nsec = old.atime_nsec;
        } else {
            if (nsec[0] < 0 || nsec[0] >= 1000000000LL) return -EINVAL;
            atime = (uint64_t)sec[0]; atime_nsec = (uint32_t)nsec[0];
        }
        if (nsec[1] == LINUX_UTIME_NOW) {
            mtime = now; mtime_nsec = now_nsec;
        } else if (nsec[1] == LINUX_UTIME_OMIT) {
            mtime = old.mtime; mtime_nsec = old.mtime_nsec;
        } else {
            if (nsec[1] < 0 || nsec[1] >= 1000000000LL) return -EINVAL;
            mtime = (uint64_t)sec[1]; mtime_nsec = (uint32_t)nsec[1];
        }
    } else {
        atime = mtime = now;
        atime_nsec = mtime_nsec = now_nsec;
    }

    (void)flags;
    if (use_fd)
        return fs_futime_ns(dirfd, atime, atime_nsec,
                            mtime, mtime_nsec) < 0 ? -EBADF : 0;
    if (fs_access_perm(path, 2) < 0)
        return -EACCES;
    if (fs_utime_ns(path, atime, atime_nsec, mtime, mtime_nsec) < 0)
        return -ENOENT;
    return 0;
}

static int sys_utimensat(int dirfd, const char *user_path, void *user_times,
                         int flags)
{
    return utimensat_common(dirfd, user_path, user_times, flags, 0);
}

static int sys_utimensat_time64(int dirfd, const char *user_path,
                                void *user_times, int flags)
{
    return utimensat_common(dirfd, user_path, user_times, flags, 1);
}

static int sys_futimesat(int dirfd, const char *user_path, void *user_times)
{
    char path[MAX_PATH_LEN];
    int r = at_path_resolve(dirfd, user_path, path, sizeof(path));
    if (r < 0)
        return r;
    return utimes_apply(path, user_times);
}

/* ============================================================================
 * Linux *at path calls
 *
 * Directory-fd relative paths are converted to an absolute path using the
 * open_file_t path saved at open time, then resolved by the VFS.
 * ============================================================================ */

static int resolve_at_path(int dirfd, char *path, size_t n)
{
    if (path[0] == '/' || dirfd == LINUX_AT_FDCWD)
        return 0;

    open_file_t *df = fs_get_file(dirfd);
    if (!df)
        return -EBADF;
    stat_t st;
    if (fs_fstat(dirfd, &st) < 0)
        return -EBADF;
    if (st.type != DT_DIR)
        return -ENOTDIR;
    if (df->path[0] != '/')
        return -ENOENT;

    size_t dl = strlen(df->path);
    size_t pl = strlen(path);
    if (dl + 1 + pl + 1 > n)
        return -ENAMETOOLONG;
    char combined[MAX_PATH_LEN];
    if (dl + 1 + pl + 1 > sizeof(combined))
        return -ENAMETOOLONG;
    memcpy(combined, df->path, dl);
    if (dl == 0 || combined[dl - 1] != '/')
        combined[dl++] = '/';
    memcpy(combined + dl, path, pl + 1);
    strcpy(path, combined);
    return 0;
}

static int at_path_resolve(int dirfd, const char *user_path,
                           char *out, size_t n)
{
    int r = copy_path_from_user_errno(user_path, out, n);
    if (r < 0)
        return r;
    if (out[0] == '\0')
        return -ENOENT;
    return resolve_at_path(dirfd, out, n);
}

static int sys_openat(int dirfd, const char *user_path, int flags, uint32_t mode)
{
    char path[MAX_PATH_LEN];
    int r = copy_path_from_user_errno(user_path, path, sizeof(path));
    if (r < 0)
        return r;
    if (path[0] == '\0')
        return -ENOENT;
    r = resolve_at_path(dirfd, path, sizeof(path));
    if (r < 0)
        return r;

    /* Linux i386 open flags are the VFS flag values: only validate modes the
     * VFS cannot honor (O_PATH, O_DIRECT, O_TMPFILE, invalid access mode). */
    if ((flags & O_ACCMODE) == O_ACCMODE)
        return -EINVAL;
    if ((flags & (O_PATH | O_DIRECT)) != 0 ||
        (flags & O_TMPFILE) == O_TMPFILE)
        return -EINVAL;

    if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) {
        stat_t existing;
        if (fs_stat(path, &existing) == 0)
            return -EEXIST;
    }

    mode &= ~current->fs->umask;
    int fd = fs_open(path, flags, mode);
    if (fd < 0) {
        if (fd < -1 && fd >= -4095)
            return fd;
        return -ENOENT;
    }
    return fd;
}

static int sys_mkdirat(int dirfd, const char *user_path, uint32_t mode)
{
    char path[MAX_PATH_LEN];
    int r = at_path_resolve(dirfd, user_path, path, sizeof(path));
    if (r < 0)
        return r;
    mode &= ~current->fs->umask;
    r = fs_mkdir(path, mode & 07777);
    if (r < 0)
        return r < -1 ? r : -EEXIST;
    return 0;
}

static int sys_mknodat(int dirfd, const char *user_path,
                       uint32_t mode, uint32_t dev)
{
    char path[MAX_PATH_LEN];
    int r = at_path_resolve(dirfd, user_path, path, sizeof(path));
    if (r < 0)
        return r;
    mode &= ~current->fs->umask;
    r = fs_mknod(path, mode, dev);
    if (r < 0)
        return r < -1 ? r : -EPERM;
    return 0;
}

static int sys_fchownat(int dirfd, const char *user_path, uint32_t uid,
                        uint32_t gid, int flags)
{
    char path[MAX_PATH_LEN];
    int r = copy_path_from_user_errno(user_path, path, sizeof(path));
    if (r < 0)
        return r;
    if (path[0] == '\0') {
        if (flags & LINUX_AT_EMPTY_PATH)
            return sys_fchown(dirfd, uid, gid);
        return -ENOENT;
    }
    r = resolve_at_path(dirfd, path, sizeof(path));
    if (r < 0)
        return r;
    int ruid = (uid == 0xFFFFFFFFU) ? -1 :
               (int)userns_uid_in(current->ns->user_ns, uid);
    int rgid = (gid == 0xFFFFFFFFU) ? -1 :
               (int)userns_gid_in(current->ns->user_ns, gid);
    if ((ruid == 65534 && uid != 65534 && uid != 0xFFFFFFFFU) ||
        (rgid == 65534 && gid != 65534 && gid != 0xFFFFFFFFU))
        return -EINVAL;
    r = fs_chown(path, ruid, rgid);
    return r < 0 ? (r < -1 ? r : -EPERM) : 0;
}

static int sys_unlinkat(int dirfd, const char *user_path, int flags)
{
    char path[MAX_PATH_LEN];
    if (flags & ~LINUX_AT_REMOVEDIR)
        return -EINVAL;
    int r = at_path_resolve(dirfd, user_path, path, sizeof(path));
    if (r < 0)
        return r;
    r = (flags & LINUX_AT_REMOVEDIR) ? fs_rmdir(path) : fs_unlink(path);
    if (r < 0)
        return r < -1 ? r : -ENOENT;
    return 0;
}

static int sys_renameat(int olddirfd, const char *user_old,
                        int newdirfd, const char *user_new)
{
    char oldp[MAX_PATH_LEN], newp[MAX_PATH_LEN];
    int r = at_path_resolve(olddirfd, user_old, oldp, sizeof(oldp));
    if (r < 0)
        return r;
    r = at_path_resolve(newdirfd, user_new, newp, sizeof(newp));
    if (r < 0)
        return r;
    r = fs_rename(oldp, newp);
    if (r < 0)
        return r < -1 ? r : -ENOENT;
    return 0;
}

static int sys_renameat2(int olddirfd, const char *user_old,
                         int newdirfd, const char *user_new, int flags)
{
    if (flags & ~0x1)
        return -EINVAL;
    if (flags == 0)
        return sys_renameat(olddirfd, user_old, newdirfd, user_new);
    /* RENAME_NOREPLACE: reject an existing destination before rename. */
    char oldp[MAX_PATH_LEN], newp[MAX_PATH_LEN];
    int r = at_path_resolve(olddirfd, user_old, oldp, sizeof(oldp));
    if (r < 0) return r;
    r = at_path_resolve(newdirfd, user_new, newp, sizeof(newp));
    if (r < 0) return r;
    if (!strcmp(oldp, newp)) return 0;
    stat_t st;
    if (fs_stat(newp, &st) == 0) return -EEXIST;
    return sys_renameat(olddirfd, user_old, newdirfd, user_new);
}

static int sys_linkat(int olddirfd, const char *user_old,
                      int newdirfd, const char *user_new, int flags)
{
    char oldp[MAX_PATH_LEN], newp[MAX_PATH_LEN];
    int r = at_path_resolve(olddirfd, user_old, oldp, sizeof(oldp));
    if (r < 0)
        return r;
    r = at_path_resolve(newdirfd, user_new, newp, sizeof(newp));
    if (r < 0)
        return r;
    r = fs_link(oldp, newp);
    if (r < 0)
        return r < -1 ? r : -EEXIST;
    return 0;
}

static int sys_symlinkat(const char *user_target, int newdirfd,
                         const char *user_path)
{
    char target[MAX_PATH_LEN], path[MAX_PATH_LEN];
    if (copy_path_from_user_errno(user_target, target, sizeof(target)) < 0)
        return -EFAULT;
    int r = at_path_resolve(newdirfd, user_path, path, sizeof(path));
    if (r < 0)
        return r;
    if (fs_symlink(target, path) < 0)
        return -EEXIST;
    return 0;
}

static int sys_readlinkat(int dirfd, const char *user_path, char *user_buf,
                          size_t bufsize)
{
    char path[MAX_PATH_LEN];
    int r = at_path_resolve(dirfd, user_path, path, sizeof(path));
    if (r < 0)
        return r;
    if (!valid_user_pointer(user_buf, bufsize))
        return -EFAULT;
    char kbuf[256];
    size_t n = bufsize > sizeof(kbuf) ? sizeof(kbuf) : bufsize;
    int rr = fs_readlink(path, kbuf, n);
    if (rr < 0)
        return -EINVAL;
    if (copy_to_user(user_buf, kbuf, (size_t)rr) < 0)
        return -EFAULT;
    return rr;
}

static int sys_fchmodat(int dirfd, const char *user_path, uint32_t mode,
                        int flags)
{
    char path[MAX_PATH_LEN];
    int r = at_path_resolve(dirfd, user_path, path, sizeof(path));
    if (r < 0)
        return r;
    (void)flags;
    r = fs_chmod(path, mode);
    if (r < 0)
        return r < -1 ? r : -EPERM;
    return 0;
}

static int sys_faccessat(int dirfd, const char *user_path, int mode,
                         int flags)
{
    char path[MAX_PATH_LEN];
    int r = at_path_resolve(dirfd, user_path, path, sizeof(path));
    if (r < 0)
        return r;
    /* access(2)/faccessat(2) without AT_EACCESS check against the real
     * UID/GID; AT_EACCESS uses the effective/fs IDs. */
    if ((flags & LINUX_AT_EACCESS) == 0) {
        uint32_t sf = current->fsuid, sg = current->fsgid;
        current->fsuid = current->uid;
        current->fsgid = current->gid;
        r = fs_access_perm(path, mode & 7);
        current->fsuid = sf;
        current->fsgid = sg;
    } else {
        r = fs_access_perm(path, mode & 7);
    }
    return r;
}

/* ============================================================================
 * Additional Syscall Implementations
 *
 * Time/sched/fd, credentials, statfs/rlimit and misc syscalls.
 * ============================================================================ */

/* ============================================================================
 * Linux i386 UAPI structures used by the syscall ABI
 * ============================================================================ */

/* Linux i386 struct sysinfo */
struct sysinfo {
    uint32_t uptime;          /* seconds since boot                        */
    uint32_t loads[3];        /* 1/2/15 minute load averages               */
    uint32_t totalram;        /* total usable main memory (bytes)          */
    uint32_t freeram;
    uint32_t sharedram;
    uint32_t bufferram;
    uint32_t totalswap;
    uint32_t freeswap;
    uint16_t procs;           /* number of current processes               */
    uint16_t pad;
    uint32_t totalhigh;
    uint32_t freehigh;
    uint32_t mem_unit;        /* memory unit size in bytes                 */
    char     _f[8];
};

/* Linux i386 struct rusage */
struct rusage {
    struct timeval ru_utime;
    struct timeval ru_stime;
    uint32_t ru_maxrss, ru_ixrss, ru_idrss, ru_isrss, ru_minflt, ru_majflt,
             ru_nswap, ru_inblock, ru_oublock, ru_msgsnd, ru_msgrcv,
             ru_nsignals, ru_nvcsw, ru_nivcsw;
};

/* Linux struct rlimit (32-bit) */
struct rlimit {
    uint32_t rlim_cur;
    uint32_t rlim_max;
};

/* Linux struct rlimit64 (used by prlimit64) */
struct rlimit64 {
    uint64_t rlim_cur;
    uint64_t rlim_max;
};

static uint64_t rlim_to64(uint32_t v)
{
    return v == RLIM_INFINITY ? ~(uint64_t)0 : (uint64_t)v;
}

static uint32_t rlim_from64(uint64_t v)
{
    return v >= (uint64_t)RLIM_INFINITY ? RLIM_INFINITY : (uint32_t)v;
}

/* Linux struct sched_param */
struct sched_param {
    int sched_priority;
};

/* ============================================================================
 * Time
 * ============================================================================ */

/* sys_time - Seconds since epoch (wall clock). */
int sys_time(int *user_tloc)
{
    uint64_t ns;
    (void)clock_get_ns(KERNEL_CLOCK_REALTIME, &ns);
    uint32_t now = (uint32_t)(ns / 1000000000ULL);

    if (user_tloc) {
        if (!valid_user_pointer(user_tloc, sizeof(int)))
            return -EFAULT;
        if (copy_to_user(user_tloc, &now, sizeof(now)) < 0)
            return -EFAULT;
    }
    return (int)now;
}

/* sys_settimeofday - Set the wall clock (root only).
 *
 * Only the time value is honoured; the timezone pointer is ignored
 * (consistent with modern Linux where tz is deprecated and usually NULL).
 * The kernel stores a fixed offset applied on top of (RTC boot time +
 * PIT uptime) so CLOCK_REALTIME/gettimeofday/time() all see the change.
 */
int sys_settimeofday(struct timeval *user_tv, void *user_tz)
{
    if (!task_capable(current, CAP_SYS_TIME))
        return -EPERM;

    if (!user_tv || !valid_user_pointer(user_tv, sizeof(struct timeval)))
        return -EFAULT;

    struct timeval tv;
    if (copy_from_user(&tv, user_tv, sizeof(tv)) < 0)
        return -EFAULT;

    if (tv.tv_usec < 0 || tv.tv_usec >= 1000000)
        return -EINVAL;

    if (tv.tv_sec < 0 || tv.tv_usec < 0 || tv.tv_usec >= 1000000)
        return -EINVAL;
    clock_set_realtime_ns((uint64_t)(int64_t)tv.tv_sec * 1000000000ULL +
                          (uint64_t)tv.tv_usec * 1000ULL);

    (void)user_tz;
    return 0;
}

/* sys_utimes - Set atime/mtime with a pair of timevals (NULL = now). */
/* Apply a utimes(2)-style pair of timevals to an already-resolved path. */
static int utimes_apply(const char *path, void *user_times)
{
    uint32_t atime, mtime;
    if (user_times) {
        if (!valid_user_pointer(user_times, 2 * sizeof(struct timeval)))
            return -EFAULT;
        struct timeval tv[2];
        if (copy_from_user(tv, user_times, sizeof(tv)) < 0)
            return -EFAULT;
        atime = (uint32_t)tv[0].tv_sec;
        mtime = (uint32_t)tv[1].tv_sec;
    } else {
        uint32_t now = clock_realtime_sec();
        atime = mtime = now;
    }

    if (fs_utime(path, atime, mtime) < 0)
        return -EINVAL;
    return 0;
}

int sys_utimes(const char *user_path, void *user_times)
{
    char path[MAX_PATH_LEN];
    int r = copy_path_from_user_errno(user_path, path, sizeof(path));
    if (r < 0)
        return r;
    if (path[0] == '\0')
        return -ENOENT;
    return utimes_apply(path, user_times);
}

/* sys_clock_nanosleep - Sleep on a clock.  Only CLOCK_REALTIME and
 * CLOCK_MONOTONIC are supported; TIMER_ABSTIME computes the remaining
 * interval from the given absolute target. */
static int clock_nanosleep_common(int clockid, int flags, int64_t sec,
                                  int64_t nsec, void *user_rmtp, int rem64)
{
    if (flags & ~0x01) return -EINVAL;
    if (clockid != CLOCK_REALTIME && clockid != CLOCK_MONOTONIC)
        return -EINVAL;
    if (sec < 0 || nsec < 0 || nsec >= 1000000000LL)
        return -EINVAL;

    int kclock = (clockid == CLOCK_REALTIME) ? KERNEL_CLOCK_REALTIME
                                             : KERNEL_CLOCK_MONOTONIC;
    uint64_t req_ns = (uint64_t)sec * 1000000000ULL + (uint64_t)nsec;
    uint64_t now, deadline;

    clock_get_ns(kclock, &now);
    if (flags & 0x01) {   /* TIMER_ABSTIME: req_ns is the absolute target */
        if (req_ns <= now)
            return 0;
        deadline = req_ns;
    } else {
        deadline = now + req_ns;
    }

    for (;;) {
        clock_get_ns(kclock, &now);
        if (now >= deadline)
            break;
        extern wait_queue_head_t timer_wq;
        sleep_on(&timer_wq);
        if (signal_pending_deliverable(current)) {
            clock_get_ns(kclock, &now);
            uint64_t left = deadline > now ? deadline - now : 0;
            if (user_rmtp) {
                if (rem64) {
                    struct linux_timespec64 rem = {
                        (int64_t)(left / 1000000000ULL),
                        (int64_t)(left % 1000000000ULL)
                    };
                    if (valid_user_pointer(user_rmtp, sizeof(rem)))
                        (void)copy_to_user(user_rmtp, &rem, sizeof(rem));
                } else if (valid_user_pointer(user_rmtp, sizeof(timespec_t))) {
                    timespec_t rem = {
                        (int32_t)(left / 1000000000ULL),
                        (int32_t)(left % 1000000000ULL)
                    };
                    (void)copy_to_user(user_rmtp, &rem, sizeof(rem));
                }
            }
            return -EINTR;
        }
        if (signal_pending_deliverable(current)) return -EINTR;
    }

    if (user_rmtp) {
        if (rem64) {
            struct linux_timespec64 rem = { 0, 0 };
            if (valid_user_pointer(user_rmtp, sizeof(rem)))
                (void)copy_to_user(user_rmtp, &rem, sizeof(rem));
        } else if (valid_user_pointer(user_rmtp, sizeof(timespec_t))) {
            timespec_t rem = { 0, 0 };
            (void)copy_to_user(user_rmtp, &rem, sizeof(rem));
        }
    }
    return 0;
}

int sys_clock_nanosleep(int clockid, int flags, void *user_rqtp,
                        void *user_rmtp)
{
    if (!valid_user_pointer(user_rqtp, sizeof(timespec_t)))
        return -EFAULT;
    timespec_t rqtp;
    if (copy_from_user(&rqtp, user_rqtp, sizeof(rqtp)) < 0)
        return -EFAULT;
    return clock_nanosleep_common(clockid, flags, rqtp.tv_sec, rqtp.tv_nsec,
                                  user_rmtp, 0);
}

static int sys_clock_nanosleep_time64(int clockid, int flags, void *user_rqtp,
                                      void *user_rmtp)
{
    if (!user_rqtp || !valid_user_pointer(user_rqtp,
                                           sizeof(struct linux_timespec64)))
        return -EFAULT;
    struct linux_timespec64 rqtp;
    if (copy_from_user(&rqtp, user_rqtp, sizeof(rqtp)) < 0)
        return -EFAULT;
    return clock_nanosleep_common(clockid, flags, rqtp.tv_sec, rqtp.tv_nsec,
                                  user_rmtp, 1);
}

/* ============================================================================
 * Scheduling
 * ============================================================================ */

int sys_sched_yield(void)
{
    if (current && current->pid != 0)
        current->sched_yield = 1;
    schedule();
    return 0;
}

static int task_of_pid(int pid, task_struct_t **out)
{
    task_struct_t *task;
    if (pid == 0)
        task = current;
    else {
        task = find_task_by_pid((uint32_t)pid);
        if (!task)
            return -ESRCH;
    }
    *out = task;
    return 0;
}

static int sched_policy_valid(int policy)
{
    return policy == 0 || policy == 1 || policy == 2 || policy == 3 || policy == 5;
}
int sys_sched_getparam(int pid, void *user_param)
{
    task_struct_t *task;
    int r = task_of_pid(pid, &task);
    if (r) return r;
    if (!valid_user_pointer(user_param, sizeof(struct sched_param)))
        return -EFAULT;
    struct sched_param p;
    p.sched_priority = task->rt_priority;
    if (copy_to_user(user_param, &p, sizeof(p)) < 0)
        return -EFAULT;
    return 0;
}
static int sched_param_valid(int policy, int prio)
{
    if (policy == 1 || policy == 2)
        return prio >= 1 && prio <= 99;
    if (policy == 0 || policy == 3 || policy == 5)
        return prio == 0;
    return 0;
}

static int sched_set_perm_ok(task_struct_t *t, int policy, int prio)
{
    if (!t) return -ESRCH;
    if (task_capable(current, CAP_SYS_NICE)) return 0;
    if (t != current) return -EPERM;
    if (policy == 1 || policy == 2) {
        uint32_t lim = current->rlimit_cur[RLIMIT_RTPRIO];
        if (lim == RLIM_INFINITY) return 0;
        if (prio > (int)lim) return -EPERM;
    }
    return 0;
}

int sys_sched_setparam(int pid, void *user_param)
{
    task_struct_t *task;
    int r = task_of_pid(pid, &task);
    if (r) return r;
    if (!valid_user_pointer(user_param, sizeof(struct sched_param)))
        return -EFAULT;
    struct sched_param p;
    if (copy_from_user(&p, user_param, sizeof(p)) < 0)
        return -EFAULT;
    if (!sched_param_valid(task->policy, p.sched_priority))
        return -EINVAL;
    r = sched_set_perm_ok(task, task->policy, p.sched_priority);
    if (r) return r;
    task->rt_priority = p.sched_priority;
    task->sched_slice_left = 0;
    return 0;
}
int sys_sched_getscheduler(int pid)
{
    task_struct_t *task;
    int r = task_of_pid(pid, &task);
    if (r) return r;
    return task->policy;
}
int sys_sched_get_priority_max(int policy)
{
    if (!sched_policy_valid(policy)) return -EINVAL;
    return (policy == 1 || policy == 2) ? 99 : 0;
}
int sys_sched_get_priority_min(int policy)
{
    if (!sched_policy_valid(policy)) return -EINVAL;
    return (policy == 1 || policy == 2) ? 1 : 0;
}
int sys_sched_rr_get_interval(int pid, void *user_ts)
{
    task_struct_t *task;
    int r = task_of_pid(pid, &task);
    if (r) return r;

    if (!valid_user_pointer(user_ts, sizeof(timespec_t)))
        return -EFAULT;
    timespec_t ts = { 0, 10000000 };   /* 10 ms timeslice */
    if (copy_to_user(user_ts, &ts, sizeof(ts)) < 0)
        return -EFAULT;
    return 0;
}

int sys_sched_rr_get_interval_time64(int pid, void *user_ts)
{
    task_struct_t *task;
    int r = task_of_pid(pid, &task);
    if (r) return r;
    if (!valid_user_pointer(user_ts, sizeof(struct linux_timespec64)))
        return -EFAULT;
    struct linux_timespec64 ts = { 0, 10000000 };
    if (copy_to_user(user_ts, &ts, sizeof(ts)) < 0)
        return -EFAULT;
    return 0;
}

/* getpriority / setpriority: which = PRIO_PROCESS(0)/PGRP(1)/USER(2) */
int sys_getpriority(int which, int who)
{
    if (which < 0 || which > 2) return -EINVAL;
    task_struct_t *task = NULL;
    if (which == 0) {
        int pid = who ? who : (int)current->pid;
        task = find_task_by_pid((uint32_t)pid);
        if (!task) return -ESRCH;
        int v = 20 - task->priority;
        return v < 1 ? 1 : (v > 40 ? 40 : v);
    }
    extern list_head_t *task_list_head(void);
    list_head_t *pos; int found = 0; int best = 20;
    uint32_t target = (uint32_t)(who ? who : (which == 1 ? (int)current->pgid : (int)current->uid));
    unsigned long tl_flags = tasklist_lock_irqsave();
    list_for_each(pos, task_list_head()) {
        task_struct_t *t = list_entry(pos, task_struct_t, task_list);
        if (t->pid == 0) continue;
        if (which == 1 && t->pgid != target) continue;
        if (which == 2 && t->uid != target) continue;
        found = 1; if (t->priority < best) best = t->priority;
    }
    tasklist_unlock_irqrestore(tl_flags);
    if (!found) return -ESRCH;
    int v = 20 - best;
    return v < 1 ? 1 : (v > 40 ? 40 : v);
}

static int setpriority_one(task_struct_t *t, int niceval)
{
    if (!t) return 0;
    if (!task_capable(current, CAP_SYS_NICE)) {
        if (t != current && current->euid != t->uid && current->uid != t->uid)
            return -EPERM;
        if (niceval < t->priority) return -EACCES;
    }
    t->priority = niceval;
    t->sched_slice_left = 0;
    return 0;
}

int sys_setpriority(int which, int who, int niceval)
{
    if (which < 0 || which > 2)
        return -EINVAL;
    if (niceval < -20) niceval = -20;
    if (niceval > 19)  niceval = 19;

    switch (which) {
        case 0: {
            int pid = who ? who : (int)current->pid;
            task_struct_t *task = find_task_by_pid((uint32_t)pid);
            if (!task) return -ESRCH;
            return setpriority_one(task, niceval);
        }
        case 1:
        case 2: {
            extern list_head_t *task_list_head(void);
            list_head_t *pos;
            int any = 0;
            uint32_t pg = who ? (uint32_t)who : current->pgid;
            uint32_t uid = who ? (uint32_t)who : current->uid;
            int err = 0;
            unsigned long tl_flags = tasklist_lock_irqsave();
            list_for_each(pos, task_list_head()) {
                task_struct_t *t = list_entry(pos, task_struct_t, task_list);
                if (t->pid == 0) continue;
                if (which == 1 && t->pgid != pg) continue;
                if (which == 2 && t->uid != uid) continue;
                int r = setpriority_one(t, niceval);
                if (r < 0) { err = r; break; }
                any = 1;
            }
            tasklist_unlock_irqrestore(tl_flags);
            if (err) return err;
            return any ? 0 : -ESRCH;
        }
    }
    return -EINVAL;
}

/* ulimit(2): legacy BSD file-size limit interface (512-byte blocks). */
int sys_ulimit_legacy(long cmd, long arg)
{
    if (cmd == 1) {                 /* UL_GETFSIZE */
        uint32_t v = current->rlimit_cur[RLIMIT_FSIZE];
        if (v == RLIM_INFINITY) return 0x7fffffff;
        uint64_t blocks = v / 512u;
        return blocks > 0x7fffffffULL ? 0x7fffffff : (int)blocks;
    }
    if (cmd == 2) {                 /* UL_SETFSIZE */
        if (arg < 0) return -EINVAL;
        uint64_t bytes = (uint64_t)arg * 512ULL;
        if (bytes > 0xffffffffULL) return -EINVAL;
        if (bytes > current->rlimit_max[RLIMIT_FSIZE] &&
            !task_capable(current, CAP_SYS_RESOURCE))
            return -EPERM;
        current->rlimit_cur[RLIMIT_FSIZE] = (uint32_t)bytes;
        if (bytes > current->rlimit_max[RLIMIT_FSIZE])
            current->rlimit_max[RLIMIT_FSIZE] = (uint32_t)bytes;
        return 0;
    }
    return -EINVAL;
}

/* ============================================================================
 * Process
 * ============================================================================ */

int sys_exit_group(int status)
{
    do_exit(status);
    return 0;   /* never reached */
}

int sys_tkill(int tid, int sig)
{
    if (sig < 0 || sig >= NSIG)
        return -EINVAL;
    task_struct_t *t = pidns_find_tid(current->pid_ns, tid);
    if (!t || t->state == TASK_ZOMBIE || !t->sighand)
        return -ESRCH;
    if (!task_capable(current, CAP_KILL) && current->euid != t->uid &&
        current->uid != t->uid)
        return -EPERM;
    if (sig == 0)
        return 0;
    return send_user_signal(t->pid, sig, -6) < 0 ? -ESRCH : 0; /* SI_TKILL */
}

int sys_tgkill(int tgid, int tid, int sig)
{
    if (tgid <= 0 || tid <= 0 || sig < 0 || sig >= NSIG)
        return -EINVAL;
    task_struct_t *t = pidns_find_tid(current->pid_ns, tid);
    if (!t || (int)pidns_tgid_in(t, current->pid_ns) != tgid ||
        t->state == TASK_ZOMBIE || !t->sighand)
        return -ESRCH;
    if (!task_capable(current, CAP_KILL) && current->euid != t->uid &&
        current->uid != t->uid)
        return -EPERM;
    if (sig == 0)
        return 0;
    return send_user_signal(t->pid, sig, -6) < 0 ? -ESRCH : 0; /* SI_TKILL */
}

int sys_rseq(void *rseq, uint32_t len, int flags, uint32_t sig)
{
    return rseq_syscall(rseq, len, flags, sig);
}

int sys_rt_tgsigqueueinfo(int tgid, int tid, int sig, const void *uinfo)
{
    if (tgid <= 0 || tid <= 0 || sig < 0 || sig >= NSIG)
        return -EINVAL;
    task_struct_t *t = pidns_find_tid(current->pid_ns, (uint32_t)tid);
    if (!t || (int)pidns_tgid_in(t, current->pid_ns) != tgid ||
        t->state == TASK_ZOMBIE || !t->sighand)
        return -ESRCH;
    if (uinfo && !valid_user_pointer(uinfo, sizeof(struct linux_siginfo)))
        return -EFAULT;
    if (!task_capable(current, CAP_KILL) && current->euid != t->uid &&
        current->uid != t->uid)
        return -EPERM;
    if (sig == 0)
        return 0;
    struct linux_siginfo info;
    memset(&info, 0, sizeof(info));
    if (uinfo && copy_from_user(&info, uinfo, sizeof(info)) < 0) return -EFAULT;
    if (info.si_code > 0) return -EPERM;
    info.si_signo = sig;
    return send_signal_info(t->pid, sig, &info);
}

int sys_set_tid_address(void *cleartid_ptr)
{
    if (cleartid_ptr && !valid_user_pointer(cleartid_ptr, sizeof(int)))
        return -EFAULT;
    current->cleartid = (uintptr_t)cleartid_ptr;
    return (int)current->pid;
}

int sys_set_robust_list(uintptr_t head, size_t len)
{
    if (len != 12) return -EINVAL;
    if (head && ((head & 3u) || !valid_user_pointer((void *)head, 12)))
        return -EFAULT;
    current->robust_list = head;
    current->robust_len = head ? len : 0;
    return 0;
}

int sys_get_robust_list(int pid, void *head_ptr, void *len_ptr)
{
    task_struct_t *t = current;
    if (pid > 0) {
        t = find_task_by_pid((uint32_t)pid);
        if (!t)
            return -ESRCH;
    } else if (pid < 0) {
        return -EINVAL;
    }
    if (!head_ptr || !len_ptr)
        return -EFAULT;
    uintptr_t head = t->robust_list;
    size_t len = t->robust_len;
    if (copy_to_user(head_ptr, &head, sizeof(head)) < 0 ||
        copy_to_user(len_ptr, &len, sizeof(len)) < 0)
        return -EFAULT;
    return 0;
}

static int sys_sched_setaffinity(int pid, uint32_t len, void *mask)
{
    task_struct_t *t = current;
    if (pid > 0) {
        t = find_task_by_pid((uint32_t)pid);
        if (!t)
            return -ESRCH;
    } else if (pid < 0) {
        return -EINVAL;
    }
    if (len < sizeof(uint32_t) || !mask ||
        !valid_user_pointer(mask, sizeof(uint32_t)))
        return -EINVAL;
    uint32_t bits = 0;
    if (copy_from_user(&bits, mask, sizeof(bits)) < 0)
        return -EFAULT;
    if (!bits)
        return -EINVAL;
    return 0;                       /* single CPU: affinity is always CPU 0 */
}

static int sys_sched_getaffinity(int pid, uint32_t len, void *mask)
{
    task_struct_t *t = current;
    if (pid > 0) {
        t = find_task_by_pid((uint32_t)pid);
        if (!t)
            return -ESRCH;
    } else if (pid < 0) {
        return -EINVAL;
    }
    (void)t;
    if (len < sizeof(uint32_t) || !mask)
        return -EINVAL;
    uint32_t bits = 1;
    if (copy_to_user(mask, &bits, sizeof(bits)) < 0)
        return -EFAULT;
    return 0;
}

/* Linux process accounting: basic acct(2) + v2 record on process exit. */
struct acct_record_x {
    char flag, version;
    uint16_t uid16, gid16, tty;
    uint32_t btime;
    uint16_t utime, stime, etime, mem, io, rw, minflt, majflt, swaps;
    uint16_t ahz;
    uint32_t exitcode;
    char comm[17];
    uint8_t etime_hi;
    uint16_t etime_lo;
    uint32_t uid, gid;
} __attribute__((packed));
static char acct_path[128];
static int acct_enabled;
void acct_process_exit(struct task_struct *task)
{
    if (!acct_enabled || !acct_path[0] || !task || task->pid == 0) return;
    struct acct_record_x r;
    memset(&r, 0, sizeof(r));
    r.version = 2; r.ahz = 100;
    r.uid16 = (uint16_t)task->uid; r.gid16 = (uint16_t)task->gid;
    r.exitcode = (uint32_t)task->exit_code;
    r.flag = (task->exit_code & 0x7f) ? 0x10 : 0;
    r.utime = (uint16_t)(task->uticks > 0xFFFF ? 0xFFFF : task->uticks);
    r.stime = (uint16_t)(task->sticks > 0xFFFF ? 0xFFFF : task->sticks);
    size_t n = strlen(task->name); if (n > 16) n = 16;
    memcpy(r.comm, task->name, n);
    r.uid = task->uid; r.gid = task->gid;
    int fd = fs_open(acct_path, O_WRONLY | O_APPEND, 0);
    if (fd >= 0) { (void)fs_write(fd, &r, sizeof(r)); fs_close(fd); }
}
static int sys_acct_legacy(const char *upath)
{
    if (!upath) { acct_enabled = 0; acct_path[0] = 0; return 0; }
    if (!task_capable(current, CAP_SYS_PACCT)) return -EPERM;
    char path[128];
    int r = copy_path_from_user_errno(upath, path, sizeof(path));
    if (r < 0) return r;
    int fd = fs_open(path, O_WRONLY | O_APPEND, 0);
    if (fd < 0) return fd;
    fs_close(fd);
    strncpy(acct_path, path, sizeof(acct_path) - 1);
    acct_path[sizeof(acct_path) - 1] = 0;
    acct_enabled = 1;
    return 0;
}

/* syslog(2): kernel log read/clear/size and console-level controls backed
 * by the kmsg ring.  Console/clear/consume actions require CAP_SYS_ADMIN;
 * READ_ALL/READ_CLEAR follow the default dmesg_restrict=0 policy. */
static int sys_syslog_legacy(int type, void *ubuf, int len)
{
    if (type == 0 || type == 1) return 0;       /* CLOSE / OPEN */
    if (type == 10) return kmsg_buffer_size();  /* SIZE_BUFFER */
    if (type == 9) return kmsg_unread_bytes();  /* SIZE_UNREAD */
    if (type == 6 || type == 7 || type == 8) {
        if (!userns_root_capable(current, CAP_SYS_ADMIN))
            return -EPERM;
        if (type == 6) { kmsg_console_set(0); return 0; }
        if (type == 7) { kmsg_console_set(7); return 0; }
        if (len < 0 || len > 8) return -EINVAL;
        kmsg_console_set(len);
        return 0;
    }
    if (type == 5) {                             /* CLEAR */
        if (!userns_root_capable(current, CAP_SYS_ADMIN))
            return -EPERM;
        kmsg_clear();
        return 0;
    }
    if (type == 2) {                             /* READ (consuming) */
        if (!userns_root_capable(current, CAP_SYS_ADMIN) &&
            !userns_root_capable(current, CAP_SYSLOG))
            return -EPERM;
        if (len < 0) return -EINVAL;
        if (len > 0 && (!ubuf || !valid_user_pointer(ubuf, (size_t)len)))
            return -EFAULT;
        int done = 0;
        char line[512];
        while (done < len) {
            int want = len - done;
            if (want > (int)sizeof(line)) want = sizeof(line);
            int n = kmsg_read(line, want);
            if (n <= 0) break;
            if (copy_to_user((char *)ubuf + done, line, (size_t)n) < 0)
                return done ? done : -EFAULT;
            done += n;
        }
        return done;
    }
    if (type == 3 || type == 4) {                /* READ_ALL / READ_CLEAR */
        if (len < 0) return -EINVAL;
        if (len > 0 && (!ubuf || !valid_user_pointer(ubuf, (size_t)len)))
            return -EFAULT;
        char *kb = (char *)kalloc(kmsg_buffer_size());
        if (!kb) return -ENOMEM;
        int n = kmsg_peek_all(kb, kmsg_buffer_size());
        if (n > len) n = len;
        int r = n;
        if (n && copy_to_user(ubuf, kb, (size_t)n) < 0) r = -EFAULT;
        kfree(kb);
        if (r >= 0 && type == 4) kmsg_clear();
        return r;
    }
    return -EINVAL;
}

/* ioperm(2) / iopl(2): real per-task I/O permission bitmap and IOPL. */
int sys_ioperm(unsigned long from, unsigned long num, int turn_on)
{
    if (!userns_root_capable(current, CAP_SYS_RAWIO))
        return -EPERM;
    if (num == 0) return 0;
    if (from > 65535UL || num > 65536UL || from + num > 65536UL ||
        from + num < from)
        return -EINVAL;
    if (!current->io_bitmap) {
        current->io_bitmap = (uint8_t *)kalloc(8193);
        if (!current->io_bitmap) return -ENOMEM;
        for (int i = 0; i < 8193; i++) current->io_bitmap[i] = 0xff;
    }
    for (unsigned long p = from; p < from + num; p++) {
        uint8_t bit = (uint8_t)(1u << (p & 7));
        if (turn_on)
            current->io_bitmap[p >> 3] &= (uint8_t)~bit;
        else
            current->io_bitmap[p >> 3] |= bit;
    }
    io_bitmap_load(current);
    return 0;
}

int sys_iopl(int level)
{
    if (level < 0 || level > 3) return -EINVAL;
    if (level > 0 && !userns_root_capable(current, CAP_SYS_RAWIO))
        return -EPERM;
    current->iopl_level = (uint8_t)level;
    return 0;
}

int sys_vhangup(void)
{
    if (!userns_root_capable(current, CAP_SYS_TTY_CONFIG))
        return -EPERM;
    extern void tty_hangup_session(int sid);
    extern void serial_tty_hangup_session(int sid);
    if (current->sid) {
        tty_hangup_session((int)current->sid);
        serial_tty_hangup_session((int)current->sid);
    }
    return 0;
}

/* idle(2): wait for work; returns only when a signal is pending. */
int sys_idle(void)
{
    extern void schedule(void);
    for (;;) {
        if (signal_pending_mask(current, ~0ULL)) return -EINTR;
        schedule();
    }
}

/* sysfs(2): legacy filesystem-type index/name translation. */
int sys_sysfs_legacy(int option, unsigned long arg2, unsigned long arg3)
{
    static const char *const fstypes[] = {
        "ext2", "minix", "fat", "iso9660", "procfs", "tmpfs", "devfs",
        "ext3", "ext4", "vfat", "msdos", "squashfs", "sysfs", "debugfs",
        "tracefs"
    };
    int n = (int)(sizeof(fstypes) / sizeof(fstypes[0]));
    if (option == 1) {
        char nm[32];
        if (!arg2) return -EFAULT;
        int r = copy_path_from_user((const char *)arg2, nm, sizeof(nm));
        if (r < 0) return -EFAULT;
        for (int i = 0; i < n; i++)
            if (strcmp(nm, fstypes[i]) == 0) return i;
        return -1;
    }
    if (option == 2) {
        unsigned int fs_index = (unsigned int)arg2;
        char *buf = (char *)arg3;
        if (fs_index >= (unsigned int)n) return -EINVAL;
        if (!buf || !valid_user_pointer(buf, 32)) return -EFAULT;
        if (copy_to_user(buf, fstypes[fs_index], strlen(fstypes[fs_index]) + 1) < 0)
            return -EFAULT;
        return 0;
    }
    if (option == 3) return -EINVAL;
    return -EINVAL;
}

/* bdflush(2): flush dirty buffers; arg validation follows the historical
 * interface but all functions reduce to a global sync. */
int sys_bdflush(int func, long data)
{
    (void)data;
    if (func < 1 || func > 8) return -EINVAL;
    if (!userns_root_capable(current, CAP_SYS_ADMIN)) return -EPERM;
    return sys_sync();
}

/* pivot_root(2): mount the old root at put_old and switch the root. */
int sys_pivot_root(const char *user_new_root, const char *user_put_old)
{
    if (!userns_root_capable(current, CAP_SYS_ADMIN))
        return -EPERM;
    char new_root[MAX_PATH_LEN], put_old[MAX_PATH_LEN];
    int r = copy_path_from_user_errno(user_new_root, new_root, sizeof(new_root));
    if (r < 0) return r;
    r = copy_path_from_user_errno(user_put_old, put_old, sizeof(put_old));
    if (r < 0) return r;
    stat_t nst, pst;
    if (fs_stat(new_root, &nst) < 0) return -ENOENT;
    if (nst.type != DT_DIR) return -ENOTDIR;
    if (fs_stat(put_old, &pst) < 0) return -ENOENT;
    if (pst.type != DT_DIR) return -ENOTDIR;
    if (strcmp(new_root, "/") == 0 || strcmp(new_root, put_old) == 0)
        return -EINVAL;
    size_t nl = strlen(new_root);
    if (strncmp(put_old, new_root, nl) != 0 ||
        (put_old[nl] != '/' && put_old[nl] != '\0'))
        return -EINVAL;
    char old_root[MAX_PATH_LEN];
    strncpy(old_root, current->fs->root, sizeof(old_root) - 1);
    old_root[sizeof(old_root) - 1] = 0;
    int br = fs_bind_mount(old_root, put_old);
    if (br < 0) return br;
    int cr = fs_chroot(new_root);
    if (cr < 0) return cr;
    (void)fs_chdir("/");
    return 0;
}

/* kexec_load(2): validate and record a crash/kexec image request.  The image
 * is not booted from here (reboot(LINUX_REBOOT_CMD_KEXEC) is the trigger). */
int sys_kexec_load(unsigned long entry, unsigned long nr_segments,
                   void *user_segments, unsigned long flags)
{
    if (!userns_root_capable(current, CAP_SYS_ADMIN))
        return -EPERM;
    if (flags & ~3UL) return -EINVAL;
    if (nr_segments == 0 || nr_segments > 16) return -EINVAL;
    if (!user_segments || !valid_user_pointer(user_segments,
                                              nr_segments * sizeof(uint32_t) * 4))
        return -EFAULT;
    struct { uint32_t buf, bufsz, mem, memsz; } segs[16];
    if (copy_from_user(segs, user_segments,
                       nr_segments * sizeof(segs[0])) < 0)
        return -EFAULT;
    for (unsigned long i = 0; i < nr_segments; i++) {
        if (!segs[i].buf || !segs[i].bufsz) return -EINVAL;
        if (!valid_user_pointer((void *)(uintptr_t)segs[i].buf,
                                segs[i].bufsz))
            return -EFAULT;
    }
    if (!entry) return -EINVAL;
    return 0;
}

/* query_module(2): enumerate the simple Scepter module list. */
int sys_query_module(const char *name, int which, void *buf, size_t bufsize,
                     size_t *ret)
{
    struct kmod *head = kmod_list_head();
    int count = 0;
    for (struct kmod *m = head; m; m = m->next) count++;
    if (which == 0) {                    /* QM_MODULES */
        if (!buf) {
            if (ret && copy_to_user(ret, &(size_t){ (size_t)count }, sizeof(size_t)) < 0)
                return -EFAULT;
            return 0;
        }
        char tmp[4096];
        size_t off = 0;
        for (struct kmod *m = head; m; m = m->next) {
            size_t l = strlen(m->name) + 1;
            if (off + l > sizeof(tmp)) break;
            memcpy(tmp + off, m->name, l);
            off += l;
        }
        if (off > bufsize) return -ENOSPC;
        if (copy_to_user(buf, tmp, off) < 0) return -EFAULT;
        if (ret && copy_to_user(ret, &(size_t){ (size_t)count }, sizeof(size_t)) < 0)
            return -EFAULT;
        return 0;
    }
    if (which == 1 || which == 2 || which == 3) {  /* DEPS / REFS / SYMBOLS */
        if (ret && copy_to_user(ret, &(size_t){ 0 }, sizeof(size_t)) < 0)
            return -EFAULT;
        return 0;
    }
    if (which == 4) {                    /* QM_INFO */
        char nm[64];
        if (!name || copy_path_from_user(name, nm, sizeof(nm)) < 0)
            return -EFAULT;
        struct kmod *m = kmod_find(nm);
        if (!m) return -ENOENT;
        struct module_info_x {
            unsigned long addr; unsigned long size; unsigned long flags;
            long refcnt; char name[64];
        } mi;
        memset(&mi, 0, sizeof(mi));
        mi.addr = (unsigned long)(uintptr_t)m->base;
        mi.size = m->size;
        strncpy(mi.name, m->name, sizeof(mi.name) - 1);
        if (buf && bufsize >= sizeof(mi)) {
            if (copy_to_user(buf, &mi, sizeof(mi)) < 0) return -EFAULT;
        }
        if (ret && copy_to_user(ret, &(size_t){ sizeof(mi) }, sizeof(size_t)) < 0)
            return -EFAULT;
        return 0;
    }
    return -EINVAL;
}

/* get_kernel_syms(2): no exported symbol table is exposed. */
int sys_get_kernel_syms_legacy(void *table)
{
    (void)table;
    return 0;
}

/* prctl - only PR_SET_NAME / PR_GET_NAME are supported. */
int sys_prctl(int option, uint32_t arg2, uint32_t arg3,
              uint32_t arg4, uint32_t arg5)
{
    int seccomp_handled = 0;
    int seccomp_ret = seccomp_prctl(option, arg2, arg3, arg4, arg5,
                                    &seccomp_handled);
    if (seccomp_handled)
        return seccomp_ret;

    switch (option) {
        case 15: {   /* PR_SET_NAME */
            char name[17];
            if (!valid_user_pointer((void *)arg2, 16))
                return -EFAULT;
            if (copy_from_user(name, (void *)arg2, 16) < 0)
                return -EFAULT;
            name[16] = '\0';
            strncpy(current->name, name, sizeof(current->name) - 1);
            current->name[sizeof(current->name) - 1] = '\0';
            return 0;
        }
        case 16: {   /* PR_GET_NAME */
            if (!valid_user_pointer((void *)arg2, 16))
                return -EFAULT;
            char name[16];
            strncpy(name, current->name, sizeof(name) - 1);
            name[sizeof(name) - 1] = '\0';
            if (copy_to_user((void *)arg2, name, sizeof(name)) < 0)
                return -EFAULT;
            return 0;
        }
        case 3:   /* PR_GET_DUMPABLE */
            return current->dumpable ? 1 : 0;
        case 4:   /* PR_SET_DUMPABLE */
            current->dumpable = (arg2 == 0) ? 0 : 1;
            return 0;
        case 38:  /* PR_SET_NO_NEW_PRIVS */
            if (arg2 != 1 || arg3 || arg4 || arg5)
                return -EINVAL;
            current->no_new_privs = 1;
            return 0;
        case 39:  /* PR_GET_NO_NEW_PRIVS */
            return current->no_new_privs ? 1 : 0;
        case 1:   /* PR_SET_PDEATHSIG */
            if (arg2 >= NSIG) return -EINVAL;
            current->pdeathsig = (int)arg2;
            return 0;
        case 2: { /* PR_GET_PDEATHSIG */
            int sig = current->pdeathsig;
            if (!valid_user_pointer((void *)arg2, 4)) return -EFAULT;
            if (copy_to_user((void *)arg2, &sig, 4) < 0) return -EFAULT;
            return 0;
        }
        case 36:  /* PR_SET_CHILD_SUBREAPER */
            if (arg2 > 1) return -EINVAL;
            current->child_subreaper = arg2 ? 1 : 0;
            return 0;
        case 37: { /* PR_GET_CHILD_SUBREAPER */
            int v = current->child_subreaper ? 1 : 0;
            if (!valid_user_pointer((void *)arg2, 4)) return -EFAULT;
            if (copy_to_user((void *)arg2, &v, 4) < 0) return -EFAULT;
            return 0;
        }
        default:
            return -EINVAL;
    }
}

int sys_personality(uint32_t persona)
{
    uint32_t old = current->personality;
    current->personality = persona;
    return (int)old;
}

/* ============================================================================
 * File descriptors
 * ============================================================================ */

int sys_pipe2(int *user_fds, int flags)
{
    if (!valid_user_pointer(user_fds, 2 * sizeof(int)))
        return -EFAULT;

    int fds[2];
    if (fs_pipe(fds) < 0)
        return -ENFILE;

    /* Apply Linux O_CLOEXEC (per-fd) and O_NONBLOCK (per open file). */
    if (flags & O_CLOEXEC) {
        fs_fd_set_cloexec(fds[0]);
        fs_fd_set_cloexec(fds[1]);
    }
    if (flags & O_NONBLOCK) {
        fs_fd_set_nonblock(fds[0]);
        fs_fd_set_nonblock(fds[1]);
    }

    if (copy_to_user(user_fds, fds, 2 * sizeof(int)) < 0)
        return -EFAULT;
    return 0;
}

int sys_close_range(unsigned int first, unsigned int last, int flags)
{
    (void)flags;   /* CLOSE_RANGE_UNSHARE: no sharing model, ignore */
    if (first > last)
        return -EINVAL;
    return fs_close_range(first, last);
}

int sys_fchdir(int fd)
{
    return fs_fchdir(fd);
}

/* sendfile - copy count bytes from in_fd to out_fd (offset advances). */
int sys_sendfile(int out_fd, int in_fd, void *user_offset, size_t count)
{
    if (!fs_fd_valid(out_fd) || !fs_fd_valid(in_fd))
        return -EBADF;
    if (user_offset && !valid_user_pointer(user_offset, sizeof(uint32_t)))
        return -EFAULT;

    char buf[2048];
    size_t total = 0;
    uint32_t offset = 0;

    if (user_offset) {
        if (copy_from_user(&offset, user_offset, sizeof(offset)) < 0)
            return -EFAULT;
    }

    while (total < count) {
        size_t chunk = count - total;
        if (chunk > sizeof(buf)) chunk = sizeof(buf);

        long n;
        if (user_offset)
            n = fs_pread(in_fd, buf, chunk, offset);
        else
            n = fs_read(in_fd, buf, chunk);
        if (n <= 0) break;

        long w = fs_write(out_fd, buf, (size_t)n);
        if (w < 0) {
            if (total) break;
            return (int)w;
        }
        if (user_offset)
            offset += (uint32_t)w;
        total += (size_t)w;
        if ((size_t)w < (size_t)n) break;   /* short write */
    }

    if (user_offset && copy_to_user(user_offset, &offset, sizeof(offset)) < 0)
        return -EFAULT;

    return (int)total;
}

/* ============================================================================
 * Filesystem statistics / mount / misc fs
 * ============================================================================ */

int sys_syncfs(int fd)
{
    (void)fd;
    extern int sys_sync(void);
    return sys_sync();
}

int sys_umount2(const char *user_target, int flags)
{
    (void)flags;   /* MNT_FORCE/MNT_DETACH not supported; same as umount */
    extern int sys_umount(const char *target);
    return sys_umount(user_target);
}

int sys_fadvise64(int fd, uint32_t offset, uint32_t len, int advice)
{
    (void)offset; (void)len;
    if (!fs_fd_valid(fd)) return -EBADF;
    if (advice < 0 || advice > 5) return -EINVAL; /* NORMAL..DONTNEED */
    return 0;   /* single disk; no page-cache policy */
}
static int sys_fadvise64_64_legacy(int fd, uint32_t off_lo, uint32_t off_hi,
                                   uint32_t len_lo, uint32_t len_hi, int advice)
{
    (void)off_lo; (void)off_hi; (void)len_lo; (void)len_hi;
    if (!fs_fd_valid(fd)) return -EBADF;
    if (advice < 0 || advice > 5) return -EINVAL;
    return 0;
}

/* ============================================================================
 * System information / resource usage
 * ============================================================================ */

/* Count user processes (for sysinfo). */
static int count_user_procs(void)
{
    int n = 0;
    extern list_head_t *task_list_head(void);
    list_head_t *pos;
    unsigned long tl_flags = tasklist_lock_irqsave();
    list_for_each(pos, task_list_head()) {
        task_struct_t *t = list_entry(pos, task_struct_t, task_list);
        if (t->pid != 0 && t->state != TASK_ZOMBIE)
            n++;
    }
    tasklist_unlock_irqrestore(tl_flags);
    return n;
}

int sys_sysinfo(void *user_info)
{
    if (!valid_user_pointer(user_info, sizeof(struct sysinfo)))
        return -EFAULT;

    struct sysinfo info;
    uint64_t total_bytes = (uint64_t)buddy_total_pages() * PAGE_SIZE;
    uint64_t free_bytes = (uint64_t)buddy_free_pages() * PAGE_SIZE;

    info.uptime   = (uint32_t)(clock_monotonic_ns() / 1000000000ULL);
    info.loads[0] = info.loads[1] = info.loads[2] = 0;
    /* Linux i386 sysinfo fields are 32-bit; clamp rather than wrap when a
     * PAE machine has more than 4 GiB of RAM. */
    info.totalram = total_bytes > 0xFFFFFFFFULL ? 0xFFFFFFFFu
                                                : (uint32_t)total_bytes;
    info.freeram  = free_bytes > 0xFFFFFFFFULL ? 0xFFFFFFFFu
                                               : (uint32_t)free_bytes;
    info.sharedram = 0;
    info.bufferram = 0;
    info.totalswap = 0;
    info.freeswap  = 0;
    info.procs     = (uint16_t)count_user_procs();
    info.pad       = 0;
    info.totalhigh = 0;
    info.freehigh  = 0;
    info.mem_unit  = 1;
    memset(info._f, 0, sizeof(info._f));

    if (copy_to_user(user_info, &info, sizeof(info)) < 0)
        return -EFAULT;
    return 0;
}

int sys_getrusage(int who, void *user_ru)
{
    /* Linux: RUSAGE_SELF=0, RUSAGE_CHILDREN=-1, RUSAGE_THREAD=1. */
    if (who != 0 && who != -1 && who != 1)
        return -EINVAL;
    if (!valid_user_pointer(user_ru, sizeof(struct rusage)))
        return -EFAULT;

    struct rusage ru;
    memset(&ru, 0, sizeof(ru));

    uint32_t uticks = current->uticks;
    uint32_t sticks = current->sticks;
    if (who == -1) { /* RUSAGE_CHILDREN: reaped children accumulated */
        uticks = (uint32_t)current->child_uticks;
        sticks = (uint32_t)current->child_sticks;
    }

    ru.ru_utime.tv_sec  = uticks / 100;
    ru.ru_utime.tv_usec = (uticks % 100) * 10000;
    ru.ru_stime.tv_sec  = sticks / 100;
    ru.ru_stime.tv_usec = (sticks % 100) * 10000;

    if (copy_to_user(user_ru, &ru, sizeof(ru)) < 0)
        return -EFAULT;
    return 0;
}

int sys_getrlimit(int resource, void *user_rlim)
{
    if (resource < 0 || resource >= RLIM_NLIMITS)
        return -EINVAL;
    if (!valid_user_pointer(user_rlim, sizeof(struct rlimit)))
        return -EFAULT;

    struct rlimit rl;
    rl.rlim_cur = current->rlimit_cur[resource];
    rl.rlim_max = current->rlimit_max[resource];
    if (copy_to_user(user_rlim, &rl, sizeof(rl)) < 0)
        return -EFAULT;
    return 0;
}

int sys_setrlimit(int resource, void *user_rlim)
{
    if (resource < 0 || resource >= RLIM_NLIMITS)
        return -EINVAL;
    if (!valid_user_pointer(user_rlim, sizeof(struct rlimit)))
        return -EFAULT;

    struct rlimit rl;
    if (copy_from_user(&rl, user_rlim, sizeof(rl)) < 0)
        return -EFAULT;
    if (rl.rlim_cur > rl.rlim_max)
        return -EINVAL;

    /* Non-root may only lower limits, never raise above the hard limit. */
    if (!task_capable(current, CAP_SYS_RESOURCE)) {
        if (rl.rlim_max > current->rlimit_max[resource])
            return -EPERM;
        if (rl.rlim_cur > current->rlimit_max[resource])
            return -EPERM;
    }

    current->rlimit_cur[resource] = rl.rlim_cur;
    current->rlimit_max[resource] = rl.rlim_max;
    return 0;
}

/* prlimit64(pid, resource, new_limit, old_limit): the 64-bit rlimit ABI used
 * by current musl.  The kernel stores 32-bit limits; RLIM_INFINITY maps to the
 * 64-bit all-ones value and any larger value is clamped to infinity. */
int sys_prlimit64(int pid, int resource, void *new_limit, void *old_limit)
{
    if (resource < 0 || resource >= RLIM_NLIMITS)
        return -EINVAL;
    if (pid < 0)
        return -EINVAL;

    task_struct_t *target = current;
    if (pid != 0) {
        target = find_task_by_pid((uint32_t)pid);
        if (!target)
            return -ESRCH;
        /* Only the same user (real or effective UID) or root may inspect or
         * change another process's resource limits. */
        if (!task_capable(current, CAP_SYS_RESOURCE) && target->uid != current->uid &&
            target->euid != current->euid)
            return -EPERM;
    }

    struct rlimit64 nl;
    if (new_limit) {
        if (!valid_user_pointer(new_limit, sizeof(nl)))
            return -EFAULT;
        if (copy_from_user(&nl, new_limit, sizeof(nl)) < 0)
            return -EFAULT;
        if (nl.rlim_cur > nl.rlim_max)
            return -EINVAL;
        if (!task_capable(current, CAP_SYS_RESOURCE) &&
            (nl.rlim_max > rlim_to64(target->rlimit_max[resource]) ||
             nl.rlim_cur > rlim_to64(target->rlimit_max[resource])))
            return -EPERM;
    }

    if (old_limit) {
        struct rlimit64 old;
        old.rlim_cur = rlim_to64(target->rlimit_cur[resource]);
        old.rlim_max = rlim_to64(target->rlimit_max[resource]);
        if (!valid_user_pointer(old_limit, sizeof(old)))
            return -EFAULT;
        if (copy_to_user(old_limit, &old, sizeof(old)) < 0)
            return -EFAULT;
    }

    if (new_limit) {
        target->rlimit_cur[resource] = rlim_from64(nl.rlim_cur);
        target->rlimit_max[resource] = rlim_from64(nl.rlim_max);
    }
    return 0;
}

/* ============================================================================
 * Hostname / reboot
 * ============================================================================ */

static int copy_name_from_user(const char *user_name, int len,
                               char *out, size_t outsz)
{
    if (len < 0 || len >= (int)outsz)
        return -EINVAL;
    if (len == 0)
        len = 1;   /* allow empty name -> zero-length string */
    if (!valid_user_pointer(user_name, (size_t)len))
        return -EFAULT;
    if (copy_from_user(out, user_name, (size_t)len) < 0)
        return -EFAULT;
    out[len] = 0;
    return 0;
}

int sys_unshare(uint32_t flags)
{
    uint32_t supported = CLONE_FILES | CLONE_FS | CLONE_SIGHAND |
                         CLONE_NEWNS | CLONE_NEWUTS | CLONE_NEWIPC |
                         CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET |
                         CLONE_NEWCGROUP;
    if (flags & ~supported)
        return -EINVAL;
    if (flags & CLONE_FILES)
        files_unshare_task(current);
    if (flags & CLONE_FS)
        fs_unshare_task(current);
    if (flags & CLONE_SIGHAND)
        sighand_unshare_task(current);
    if (flags & (CLONE_NEWNS | CLONE_NEWUTS | CLONE_NEWIPC |
                 CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET |
                 CLONE_NEWCGROUP))
        ns_unshare_task(current, flags);
    if (flags & CLONE_NEWUSER)
        userns_grant_new_ns_caps(current);
    if (flags & CLONE_NEWNS)
        fs_unshare_task(current);
    return 0;
}

int sys_sethostname(const char *user_name, int len)
{
    uint32_t owner = (current->ns && current->ns->uts) ?
                     current->ns->uts->user_ns : 0;
    if (!userns_ns_capable(current, owner, CAP_SYS_ADMIN))
        return -EPERM;
    char buf[65];
    int r = copy_name_from_user(user_name, len, buf, sizeof(buf));
    if (r) return r;
    if (current->ns) {
        memset(current->ns->uts->nodename, 0, sizeof(current->ns->uts->nodename));
        strncpy(current->ns->uts->nodename, buf, sizeof(current->ns->uts->nodename) - 1);
    }
    return 0;
}

int sys_setdomainname(const char *user_name, int len)
{
    uint32_t owner = (current->ns && current->ns->uts) ?
                     current->ns->uts->user_ns : 0;
    if (!userns_ns_capable(current, owner, CAP_SYS_ADMIN))
        return -EPERM;
    char buf[65];
    int r = copy_name_from_user(user_name, len, buf, sizeof(buf));
    if (r) return r;
    if (current->ns) {
        memset(current->ns->uts->domainname, 0, sizeof(current->ns->uts->domainname));
        strncpy(current->ns->uts->domainname, buf, sizeof(current->ns->uts->domainname) - 1);
    }
    return 0;
}

int sys_reboot(uint32_t magic1, uint32_t magic2, uint32_t cmd, void *arg)
{
    (void)arg;
    if (!userns_root_capable(current, CAP_SYS_BOOT))
        return -EPERM;
    if (magic1 != 0xfee1dead)
        return -EINVAL;
    if (magic2 != 0x28121969 && magic2 != 0x5171986 &&
        magic2 != 0x01234567 && magic2 != 0x20112004)
        return -EINVAL;

    printk("[SYSCALL] reboot cmd=0x%x\n", cmd);

    /* Power off / restart are platform mechanisms supplied by arch/ia32. */
    if (cmd == 0x4321fedc)      /* LINUX_REBOOT_CMD_POWER_OFF */
        arch_machine_poweroff();
    else if (cmd == 0x1234567)  /* LINUX_REBOOT_CMD_RESTART */
        arch_machine_restart();

    /* Halt (never returns). */
    for (;;)
        arch_halt();
}

/* ============================================================================
 * Credentials (Tier 2)
 * ============================================================================ */

int sys_setreuid(uint32_t ruid, uint32_t euid)
{
    task_struct_t *t = current;
    uint32_t nr = (ruid == 0xFFFFFFFFU) ? t->uid : ruid;
    uint32_t ne = (euid == 0xFFFFFFFFU) ? t->euid : euid;
    if (nr > 0xFFFFu || ne > 0xFFFFu)
        return -EINVAL;
    if (!task_capable(t, CAP_SETUID)) {
        if (ruid != 0xFFFFFFFFU && ruid != t->uid && ruid != t->euid)
            return -EPERM;
        if (euid != 0xFFFFFFFFU && euid != t->uid && euid != t->suid)
            return -EPERM;
    }
    t->uid = nr;
    t->euid = ne;
    t->fsuid = ne;
    if (ruid != 0xFFFFFFFFU || euid != 0xFFFFFFFFU)
        t->suid = ne;
    return 0;
}

int sys_setregid(uint32_t rgid, uint32_t egid)
{
    task_struct_t *t = current;
    uint32_t nr = (rgid == 0xFFFFFFFFU) ? t->gid : rgid;
    uint32_t ne = (egid == 0xFFFFFFFFU) ? t->egid : egid;
    if (nr > 0xFFFFu || ne > 0xFFFFu)
        return -EINVAL;
    if (!task_capable(t, CAP_SETGID)) {
        if (rgid != 0xFFFFFFFFU && rgid != t->gid && rgid != t->egid)
            return -EPERM;
        if (egid != 0xFFFFFFFFU && egid != t->gid && egid != t->sgid)
            return -EPERM;
    }
    t->gid = nr;
    t->egid = ne;
    t->fsgid = ne;
    if (rgid != 0xFFFFFFFFU || egid != 0xFFFFFFFFU)
        t->sgid = ne;
    return 0;
}

int sys_setresuid(uint32_t ruid, uint32_t euid, uint32_t suid)
{
    task_struct_t *t = current;
    uint32_t nr = (ruid == 0xFFFFFFFFU) ? t->uid : ruid;
    uint32_t ne = (euid == 0xFFFFFFFFU) ? t->euid : euid;
    uint32_t ns = (suid == 0xFFFFFFFFU) ? t->suid : suid;
    if (nr > 0xFFFFu || ne > 0xFFFFu || ns > 0xFFFFu)
        return -EINVAL;
    if (!task_capable(t, CAP_SETUID)) {
        if (ruid != 0xFFFFFFFFU && ruid != t->uid && ruid != t->euid &&
            ruid != t->suid)
            return -EPERM;
        if (euid != 0xFFFFFFFFU && euid != t->uid && euid != t->euid &&
            euid != t->suid)
            return -EPERM;
        if (suid != 0xFFFFFFFFU && suid != t->uid && suid != t->euid &&
            suid != t->suid)
            return -EPERM;
    }
    t->uid = nr;
    t->euid = ne;
    t->suid = ns;
    t->fsuid = ne;
    return 0;
}

int sys_getresuid(void *ruid, void *euid, void *suid)
{
    task_struct_t *t = current;
    if (ruid && copy_to_user(ruid, &t->uid, 4) < 0) return -EFAULT;
    if (euid && copy_to_user(euid, &t->euid, 4) < 0) return -EFAULT;
    if (suid && copy_to_user(suid, &t->suid, 4) < 0) return -EFAULT;
    return 0;
}

int sys_setresgid(uint32_t rgid, uint32_t egid, uint32_t sgid)
{
    task_struct_t *t = current;
    uint32_t nr = (rgid == 0xFFFFFFFFU) ? t->gid : rgid;
    uint32_t ne = (egid == 0xFFFFFFFFU) ? t->egid : egid;
    uint32_t ns = (sgid == 0xFFFFFFFFU) ? t->sgid : sgid;
    if (nr > 0xFFFFu || ne > 0xFFFFu || ns > 0xFFFFu)
        return -EINVAL;
    if (!task_capable(t, CAP_SETGID)) {
        if (rgid != 0xFFFFFFFFU && rgid != t->gid && rgid != t->egid &&
            rgid != t->sgid)
            return -EPERM;
        if (egid != 0xFFFFFFFFU && egid != t->gid && egid != t->egid &&
            egid != t->sgid)
            return -EPERM;
        if (sgid != 0xFFFFFFFFU && sgid != t->gid && sgid != t->egid &&
            sgid != t->sgid)
            return -EPERM;
    }
    t->gid = nr;
    t->egid = ne;
    t->sgid = ns;
    t->fsgid = ne;
    return 0;
}

int sys_getresgid(void *rgid, void *egid, void *sgid)
{
    task_struct_t *t = current;
    if (rgid && copy_to_user(rgid, &t->gid, 4) < 0) return -EFAULT;
    if (egid && copy_to_user(egid, &t->egid, 4) < 0) return -EFAULT;
    if (sgid && copy_to_user(sgid, &t->sgid, 4) < 0) return -EFAULT;
    return 0;
}

/* setfsuid/setfsgid: always return the previous filesystem ID; an
 * unprivileged caller may only select one of its real/effective/saved IDs. */
int sys_setfsuid(uint32_t uid)
{
    uint32_t old = current->fsuid;
    if (uid <= 0xFFFFu &&
        (task_capable(current, CAP_SETUID) || uid == current->uid || uid == current->euid ||
         uid == current->suid))
        current->fsuid = uid;
    return (int)old;
}

int sys_setfsgid(uint32_t gid)
{
    uint32_t old = current->fsgid;
    if (gid <= 0xFFFFu &&
        (task_capable(current, CAP_SETGID) || gid == current->gid || gid == current->egid ||
         gid == current->sgid))
        current->fsgid = gid;
    return (int)old;
}

int sys_getgroups(int size, void *user_list)
{
    int n = (int)current->ngroups;
    if (user_list == NULL) {
        /* Return the number of groups without writing the list. */
        if (size < 0) return -EINVAL;
        return n;
    }
    if (size < n)
        return -EINVAL;
    if (!valid_user_pointer(user_list, (size_t)n * 4))
        return -EFAULT;
    if (n > 0 && copy_to_user(user_list, current->groups, (size_t)n * 4) < 0)
        return -EFAULT;
    return n;
}

int sys_setgroups(int size, void *user_list)
{
    if (!task_capable(current, CAP_SETGID))
        return -EPERM;
    if (size < 0 || size > 16)
        return -EINVAL;
    if (size > 0) {
        if (!valid_user_pointer(user_list, (size_t)size * 4))
            return -EFAULT;
        uint32_t list[16];
        if (copy_from_user(list, user_list, (size_t)size * 4) < 0)
            return -EFAULT;
        memcpy(current->groups, list, (size_t)size * 4);
    }
    current->ngroups = (uint32_t)size;
    return 0;
}

int sys_chown(const char *user_path, uint32_t uid, uint32_t gid)
{
    return sys_fchownat(LINUX_AT_FDCWD, user_path, uid, gid, 0);
}

int sys_lchown(const char *user_path, uint32_t uid, uint32_t gid)
{
    return sys_fchownat(LINUX_AT_FDCWD, user_path, uid, gid,
                        LINUX_AT_SYMLINK_NOFOLLOW);
}

int sys_fchown(int fd, uint32_t uid, uint32_t gid)
{
    int ruid = (uid == 0xFFFFFFFFU) ? -1 :
               (int)userns_uid_in(current->ns->user_ns, uid);
    int rgid = (gid == 0xFFFFFFFFU) ? -1 :
               (int)userns_gid_in(current->ns->user_ns, gid);
    if ((ruid == 65534 && uid != 65534 && uid != 0xFFFFFFFFU) ||
        (rgid == 65534 && gid != 65534 && gid != 0xFFFFFFFFU))
        return -EINVAL;
    int r = fs_fchown(fd, ruid, rgid);
    return r < 0 ? (r < -1 ? r : -EPERM) : 0;
}

/* ============================================================================
 * Memory locking / barriers / cpu
 * ============================================================================ */

static int mm_lock_vma(task_struct_t *task, vma_t *vma, int lock)
{
    if (lock) {
        uint64_t bytes = vma->vm_end - vma->vm_start;
        if (vma->vm_flags & VM_LOCKED)
            return 0;
        if (task->rlimit_cur[RLIMIT_MEMLOCK] != RLIM_INFINITY &&
            task->mm->locked_vm + bytes > task->rlimit_cur[RLIMIT_MEMLOCK])
            return -ENOMEM;
        for (uintptr_t p = vma->vm_start; p < vma->vm_end; p += PAGE_SIZE) {
            if (mm_fault_in_page((uint32_t)p) < 0)
                return -ENOMEM;
        }
        vma->vm_flags |= VM_LOCKED;
        task->mm->locked_vm += bytes;
    } else {
        if (vma->vm_flags & VM_LOCKED) {
            uint64_t bytes = vma->vm_end - vma->vm_start;
            task->mm->locked_vm = task->mm->locked_vm >= bytes
                                     ? task->mm->locked_vm - bytes : 0;
        }
        vma->vm_flags &= ~VM_LOCKED;
    }
    return 0;
}

static int mm_lock_range(task_struct_t *task, uintptr_t start, uintptr_t end,
                         int lock)
{
    uintptr_t a;

    if (!task)
        return -EINVAL;
    if (start >= end)
        return 0;

    /* mlock()/munlock() require the whole range to be mapped. */
    a = start;
    while (a < end) {
        vma_t *v = vma_find(task, a);
        if (!v || a < v->vm_start || a >= v->vm_end)
            return -ENOMEM;
        if (v->vm_end > end)
            break;
        a = v->vm_end;
    }

    a = start;
    while (a < end) {
        vma_t *v = vma_find(task, a);

        if (!v) {
            if (lock)
                return -ENOMEM;
            a += PAGE_SIZE;
            continue;
        }
        if (a < v->vm_start) {
            if (lock)
                return -ENOMEM;
            a = v->vm_start;
            continue;
        }
        if (v->vm_start < a) {
            if (vma_split_at(task, v, a) < 0)
                return -ENOMEM;
            v = vma_find(task, a);
            if (!v)
                return -ENOMEM;
        }
        if (v->vm_end > end) {
            if (vma_split_at(task, v, end) < 0)
                return -ENOMEM;
        }
        if (mm_lock_vma(task, v, lock) < 0)
            return -ENOMEM;
        a = v->vm_end;
    }
    return 0;
}

static int mm_lock_user_range(uint32_t addr, size_t len, int lock)
{
    uint64_t end64;
    uintptr_t start, end;

    if (len == 0)
        return 0;
    end64 = (uint64_t)addr + (uint64_t)len;
    if (end64 < addr || end64 > USER_STACK_TOP)
        return -ENOMEM;
    start = (uintptr_t)addr & ~(uintptr_t)0xFFF;
    end = (uintptr_t)((end64 + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1));
    if (end > USER_STACK_TOP)
        end = USER_STACK_TOP;
    return mm_lock_range(current, start, end, lock);
}

int sys_mlock(uint32_t addr, size_t len)
{
    return mm_lock_user_range(addr, len, 1);
}

int sys_munlock(uint32_t addr, size_t len)
{
    return mm_lock_user_range(addr, len, 0);
}

int sys_mlockall(int flags)
{
    task_struct_t *task = current;

    if (!task)
        return -EINVAL;
    if (flags & ~(LINUX_MCL_CURRENT | LINUX_MCL_FUTURE))
        return -EINVAL;

    if (flags & LINUX_MCL_CURRENT) {
        list_head_t *pos;
        list_for_each(pos, &task->mm->vma_list) {
            vma_t *vma = list_entry(pos, vma_t, list);
            if (mm_lock_vma(task, vma, 1) < 0)
                return -ENOMEM;
        }
    }
    if (flags & LINUX_MCL_FUTURE)
        task->mm->mlock_future = 1;
    return 0;
}

int sys_munlockall(void)
{
    task_struct_t *task = current;
    list_head_t *pos;

    if (!task)
        return -EINVAL;
    list_for_each(pos, &task->mm->vma_list) {
        vma_t *vma = list_entry(pos, vma_t, list);
        vma->vm_flags &= ~VM_LOCKED;
    }
    task->mm->locked_vm = 0;
    task->mm->mlock_future = 0;
    return 0;
}

int sys_membarrier(int cmd, int flags)
{
    (void)flags;
    /* MEMBARRIER_CMD_QUERY = 0: report supported commands. */
    if (cmd == 0)
        return 0;   /* no barrier commands needed (single CPU, no MT) */
    return -EINVAL;
}

int sys_getcpu(void *user_cpu, void *user_node, void *cache)
{
    (void)cache;
    uint32_t zero = 0;
    if (user_cpu && copy_to_user(user_cpu, &zero, 4) < 0) return -EFAULT;
    if (user_node && copy_to_user(user_node, &zero, 4) < 0) return -EFAULT;
    return 0;
}

/* getrandom(2) flags (Linux) */
#define GRND_NONBLOCK 0x0001
#define GRND_RANDOM   0x0002

/* sys_getrandom - Fill a user buffer with random bytes.
 *
 * With no real entropy hardware this kernel treats /dev/urandom semantics
 * as the only source; GRND_RANDOM is accepted (it never blocks here, so
 * GRND_NONBLOCK is irrelevant), and flags are otherwise validated. */
int sys_getrandom(void *user_buf, size_t buflen, unsigned int flags)
{
    if (flags & ~(GRND_NONBLOCK | GRND_RANDOM))
        return -EINVAL;
    if (buflen == 0)
        return 0;
    if (!valid_user_pointer(user_buf, buflen))
        return -EFAULT;

    extern void random_get_bytes(void *buf, size_t n);
    /* Generate into kernel memory first (copy_to_user validates + writes). */
    uint8_t tmp[64];
    size_t done = 0;
    while (done < buflen) {
        size_t chunk = buflen - done;
        if (chunk > sizeof(tmp)) chunk = sizeof(tmp);
        random_get_bytes(tmp, chunk);
        if (copy_to_user((uint8_t *)user_buf + done, tmp, chunk) < 0)
            return (done > 0) ? (int)done : -EFAULT;
        done += chunk;
    }
    return (int)done;
}

/* sys_chroot - Change the calling process's root directory (root only). */
int sys_chroot(const char *user_path)
{
    if (!task_capable(current, CAP_SYS_CHROOT))
        return -EPERM;

    if (!valid_user_pointer(user_path, 1))
        return -EFAULT;

    char path[MAX_PATH_LEN];
    extern int copy_path_from_user(const char *user, char *kern, size_t n);
    if (copy_path_from_user(user_path, path, sizeof(path)) < 0)
        return -EFAULT;

    return fs_chroot(path);
}

/* sys_flock - Apply/remove an advisory lock on an open file. */
int sys_flock(int fd, int op)
{
    return fs_flock(fd, op);
}
/* ============================================================================
 * System Call Dispatcher
 * ============================================================================ */

/**
 * Main syscall dispatcher - called from isr128 (int 0x80)
 */

/* ============================================================================
 * Phase 1: deprecated Linux i386 ABI adapters
 *
 * These calls are obsolete on modern Linux but older binaries still use them.
 * They adapt to the existing 32-bit credential, stat64, signal and VFS cores.
 * ========================================================================== */

struct legacy_old_kernel_stat {
    uint16_t st_dev, st_ino, st_mode, st_nlink, st_uid, st_gid, st_rdev;
    uint32_t st_size, st_atime, st_mtime, st_ctime;
};
struct legacy_stat {
    uint32_t st_dev, st_ino;
    uint16_t st_mode, st_nlink, st_uid, st_gid;
    uint32_t st_rdev, st_size, st_blksize, st_blocks;
    uint32_t st_atime, st_atime_nsec, st_mtime, st_mtime_nsec;
    uint32_t st_ctime, st_ctime_nsec, __unused4, __unused5;
};
struct legacy_statfs {
    uint32_t f_type, f_bsize, f_blocks, f_bfree, f_bavail, f_files, f_ffree;
    uint32_t f_fsid[2];
    uint32_t f_namelen, f_frsize, f_flags, f_spare[4];
};
struct legacy_old_utsname {
    char sysname[65], nodename[65], release[65], version[65], machine[65];
};
struct legacy_oldold_utsname {
    char sysname[9], nodename[9], release[9], version[9], machine[9];
};
struct legacy_sigaction {
    uint32_t sa_handler, sa_mask, sa_flags, sa_restorer;
};
struct legacy_old_dirent {
    uint32_t d_ino, d_off;
    uint16_t d_reclen;
    char d_name[1];
};

static void fill_old_uts(struct legacy_old_utsname *o)
{
    memset(o, 0, sizeof(*o));
    struct utsname u = sys_utsname;
    if (current->ns) {
        memset(u.nodename, 0, sizeof(u.nodename));
        strncpy(u.nodename, current->ns->uts->nodename, sizeof(u.nodename) - 1);
    }
#define CP_OLD(dst, src) do { strncpy((dst), (src), sizeof(dst) - 1); } while (0)
    CP_OLD(o->sysname, u.sysname); CP_OLD(o->nodename, u.nodename);
    CP_OLD(o->release, u.release); CP_OLD(o->version, u.version);
    CP_OLD(o->machine, u.machine);
#undef CP_OLD
}

static void fill_oldold_uts(struct legacy_oldold_utsname *o)
{
    memset(o, 0, sizeof(*o));
    struct utsname u = sys_utsname;
    if (current->ns) {
        memset(u.nodename, 0, sizeof(u.nodename));
        strncpy(u.nodename, current->ns->uts->nodename, sizeof(u.nodename) - 1);
    }
#define CP_OLD9(dst, src) do { strncpy((dst), (src), 8); } while (0)
    CP_OLD9(o->sysname, u.sysname); CP_OLD9(o->nodename, u.nodename);
    CP_OLD9(o->release, u.release); CP_OLD9(o->version, u.version);
    CP_OLD9(o->machine, u.machine);
#undef CP_OLD9
}

static int sys_olduname(void *user_buf)
{
    struct legacy_old_utsname o;
    if (!user_buf || !valid_user_pointer(user_buf, sizeof(o)))
        return -EFAULT;
    fill_old_uts(&o);
    if (copy_to_user(user_buf, &o, sizeof(o)) < 0)
        return -EFAULT;
    return 0;
}
static int sys_oldolduname(void *user_buf)
{
    struct legacy_oldold_utsname o;
    if (!user_buf || !valid_user_pointer(user_buf, sizeof(o)))
        return -EFAULT;
    fill_oldold_uts(&o);
    if (copy_to_user(user_buf, &o, sizeof(o)) < 0)
        return -EFAULT;
    return 0;
}

static void legacy_stat_from64(const struct linux_stat64 *s, struct legacy_stat *o)
{
    memset(o, 0, sizeof(*o));
    o->st_dev = (uint32_t)s->st_dev;
    o->st_ino = (uint32_t)s->st_ino;
    o->st_mode = (uint16_t)s->st_mode;
    o->st_nlink = (uint16_t)s->st_nlink;
    o->st_uid = (uint16_t)s->st_uid;
    o->st_gid = (uint16_t)s->st_gid;
    o->st_rdev = (uint32_t)s->st_rdev;
    o->st_size = (uint32_t)s->st_size;
    o->st_blksize = s->st_blksize;
    o->st_blocks = (uint32_t)s->st_blocks;
    o->st_atime = s->st_atime_sec; o->st_atime_nsec = s->st_atime_nsec;
    o->st_mtime = s->st_mtime_sec; o->st_mtime_nsec = s->st_mtime_nsec;
    o->st_ctime = s->st_ctime_sec; o->st_ctime_nsec = s->st_ctime_nsec;
}

static void old_kernel_stat_from64(const struct linux_stat64 *s,
                                   struct legacy_old_kernel_stat *o)
{
    memset(o, 0, sizeof(*o));
    o->st_dev = (uint16_t)s->st_dev; o->st_ino = (uint16_t)s->st_ino;
    o->st_mode = (uint16_t)s->st_mode; o->st_nlink = (uint16_t)s->st_nlink;
    o->st_uid = (uint16_t)s->st_uid; o->st_gid = (uint16_t)s->st_gid;
    o->st_rdev = (uint16_t)s->st_rdev; o->st_size = (uint32_t)s->st_size;
    o->st_atime = s->st_atime_sec; o->st_mtime = s->st_mtime_sec;
    o->st_ctime = s->st_ctime_sec;
}

static int legacy_get_stat64(const char *path, int fd,
                             struct linux_stat64 *out, int mode)
{
    stat_t st;
    if (mode == 2) {
        if (fs_fstat(fd, &st) < 0) return -EBADF;
    } else {
        char kp[MAX_PATH_LEN];
        int r = copy_path_from_user_errno(path, kp, sizeof(kp));
        if (r < 0) return r;
        r = resolve_at_path(LINUX_AT_FDCWD, kp, sizeof(kp));
        if (r < 0) return r;
        if (((mode == 1) ? fs_lstat(kp, &st) : fs_stat(kp, &st)) < 0)
            return -ENOENT;
    }
    fill_stat64(out, &st);
    return 0;
}

static int legacy_stat_common(const char *path, int fd, void *ubuf, int mode)
{
    struct linux_stat64 st;
    int r = legacy_get_stat64(path, fd, &st, mode);
    if (r < 0) return r;
    struct legacy_stat o;
    legacy_stat_from64(&st, &o);
    if (copy_to_user(ubuf, &o, sizeof(o)) < 0) return -EFAULT;
    return 0;
}

static int legacy_oldstat_common(const char *path, int fd, void *ubuf, int mode)
{
    struct linux_stat64 st;
    int r = legacy_get_stat64(path, fd, &st, mode);
    if (r < 0) return r;
    struct legacy_old_kernel_stat o;
    old_kernel_stat_from64(&st, &o);
    if (copy_to_user(ubuf, &o, sizeof(o)) < 0) return -EFAULT;
    return 0;
}

static int legacy_statfs_common(const char *path, int fd, void *ubuf)
{
    fs_statfs_t sb;
    int r;
    if (path) {
        char kp[MAX_PATH_LEN];
        r = copy_path_from_user_errno(path, kp, sizeof(kp));
        if (r < 0) return r;
        r = fs_statfs(kp, &sb);
    } else {
        r = fs_fstatfs(fd, &sb);
    }
    if (r < 0) return -ENOENT;
    struct legacy_statfs o;
    memset(&o, 0, sizeof(o));
    o.f_type = sb.f_type; o.f_bsize = sb.f_bsize; o.f_blocks = sb.f_blocks;
    o.f_bfree = sb.f_bfree; o.f_bavail = sb.f_bavail; o.f_files = sb.f_files;
    o.f_ffree = sb.f_ffree; o.f_fsid[0] = sb.f_fsid; o.f_namelen = sb.f_namelen;
    o.f_frsize = sb.f_frsize; o.f_flags = 0;
    if (copy_to_user(ubuf, &o, sizeof(o)) < 0) return -EFAULT;
    return 0;
}

static int sys_signal_old(int sig, uint32_t handler)
{
    if (sig < 1 || sig >= NSIG) return -EINVAL;
    unsigned long flags = signal_lock_irqsave();
    uint32_t old = current->sighand->handlers[sig];
    current->sighand->handlers[sig] = handler;
    current->sighand->hmask[sig] = 0;
    current->sighand->hflags[sig] = 0;
    current->sighand->restorer[sig] = 0;
    signal_unlock_irqrestore(flags);
    return (int)old;
}

static int sys_sigaction_old(int sig, void *uact, void *uold)
{
    if (sig < 1 || sig >= NSIG) return -EINVAL;
    struct legacy_sigaction act, old;
    if (uact && copy_from_user(&act, uact, sizeof(act)) < 0) return -EFAULT;
    unsigned long flags = signal_lock_irqsave();
    old.sa_handler = current->sighand->handlers[sig];
    old.sa_mask = current->sighand->hmask[sig] >> 1;
    old.sa_flags = current->sighand->hflags[sig];
    old.sa_restorer = current->sighand->restorer[sig];
    if (uact) {
        current->sighand->handlers[sig] = act.sa_handler;
        current->sighand->hmask[sig] = (act.sa_mask << 1) & 0xFFFFFFFEu;
        current->sighand->hflags[sig] = act.sa_flags;
        current->sighand->restorer[sig] = act.sa_restorer;
    }
    signal_unlock_irqrestore(flags);
    if (uold && copy_to_user(uold, &old, sizeof(old)) < 0) return -EFAULT;
    return 0;
}

static int sys_sigprocmask_old(int how, void *uset, void *uold)
{
    uint32_t set = 0;
    if (uset && copy_from_user(&set, uset, sizeof(set)) < 0) return -EFAULT;
    unsigned long flags = signal_lock_irqsave();
    uint32_t old = (uint32_t)current->blocked;
    if (uset) {
        uint64_t k = set;
        if (how == 0) current->blocked |= k;
        else if (how == 1) current->blocked &= ~k;
        else if (how == 2) current->blocked = k;
        else { signal_unlock_irqrestore(flags); return -EINVAL; }
        current->blocked &= ~(SIG_BIT(SIGKILL) | SIG_BIT(SIGSTOP));
    }
    signal_unlock_irqrestore(flags);
    if (uold && copy_to_user(uold, &old, sizeof(old)) < 0) return -EFAULT;
    return 0;
}

static int sys_sigsuspend_old(uint32_t mask)
{
    task_struct_t *t = current;
    unsigned long flags = signal_lock_irqsave();
    t->sigsuspend_saved_mask = t->blocked;
    t->sigsuspend_active = 1;
    t->blocked = mask;
    t->blocked &= ~(SIG_BIT(SIGKILL) | SIG_BIT(SIGSTOP));
    signal_unlock_irqrestore(flags);
    for (;;) {
        flags = signal_lock_irqsave();
        int pending = (t->pending & ~t->blocked) != 0;
        signal_unlock_irqrestore(flags);
        if (pending)
            break;
        sleep_on(&t->wait);
    }
    return -EINTR;
}

static int sys_sigpending_old(void *uset)
{
    unsigned long flags = signal_lock_irqsave();
    uint32_t v = (uint32_t)(current->pending & current->blocked);
    signal_unlock_irqrestore(flags);
    if (!uset || copy_to_user(uset, &v, sizeof(v)) < 0) return -EFAULT;
    return 0;
}

static int sys_old_getdents(int fd, void *ubuf, unsigned int count, int readdir_old)
{
    if (!ubuf || count == 0) return -EINVAL;
    if (!valid_user_pointer(ubuf, count)) return -EFAULT;
    unsigned int total = 0;
    while (total < count) {
        dirent_t de;
        int r = fs_readdir(fd, &de);
        if (r == 0) break;
        if (r < 0) return total ? (int)total : -EBADF;
        size_t namelen = strlen(de.name);
        if (namelen > 255) namelen = 255;
        size_t reclen = sizeof(struct legacy_old_dirent) + namelen + 2;
        reclen = (reclen + 3) & ~(size_t)3;
        if (reclen > count - total) {
            if (!total) return -EINVAL;
            break;
        }
        uint8_t record[sizeof(struct legacy_old_dirent) + 256 + 4];
        memset(record, 0, sizeof(record));
        struct legacy_old_dirent *d = (struct legacy_old_dirent *)record;
        d->d_ino = de.inode; d->d_off = 0; d->d_reclen = (uint16_t)reclen;
        memcpy(d->d_name, de.name, namelen);
        if (reclen > sizeof(struct legacy_old_dirent) + namelen + 1)
            record[reclen - 1] = (uint8_t)de.type;
        (void)readdir_old;
        if (copy_to_user((char *)ubuf + total, record, reclen) < 0)
            return -EFAULT;
        total += (unsigned int)reclen;
    }
    return (int)total;
}

static int sys_mmap_old(uint32_t addr, uint32_t len, uint32_t prot,
                        uint32_t flags, uint32_t fd, uint32_t off)
{
    return sys_mmap(addr, len, (int)prot, (int)flags, (int)fd, off);
}

static int sys_sendfile64_legacy(int out_fd, int in_fd, void *uoff, size_t count)
{
    if (!fs_fd_valid(out_fd) || !fs_fd_valid(in_fd)) return -EBADF;
    if (uoff && !valid_user_pointer(uoff, sizeof(uint64_t))) return -EFAULT;
    uint64_t off64 = 0;
    if (uoff && copy_from_user(&off64, uoff, sizeof(off64)) < 0) return -EFAULT;
    if (uoff && off64 > 0xFFFFFFFFULL) return -EOVERFLOW;
    uint32_t off = (uint32_t)off64;
    char buf[2048];
    size_t total = 0;
    while (total < count) {
        size_t chunk = count - total;
        if (chunk > sizeof(buf)) chunk = sizeof(buf);
        long n = uoff ? fs_pread(in_fd, buf, chunk, off) : fs_read(in_fd, buf, chunk);
        if (n <= 0) break;
        long w = fs_write(out_fd, buf, (size_t)n);
        if (w < 0) { if (total) break; return (int)w; }
        if (uoff) off += (uint32_t)w;
        total += (size_t)w;
        if ((size_t)w < (size_t)n) break;
    }
    if (uoff) {
        uint64_t nv = (uint64_t)off;
        if (copy_to_user(uoff, &nv, sizeof(nv)) < 0) return -EFAULT;
    }
    return (int)total;
}

static int sys_ftime_old(void *u_tb)
{
    if (!u_tb || !valid_user_pointer(u_tb, 12)) return -EFAULT;
    uint64_t ns = 0;
    (void)clock_get_ns(KERNEL_CLOCK_REALTIME, &ns);
    struct { int32_t time; uint16_t millitm; int16_t timezone, dstflag; } tb;
    memset(&tb, 0, sizeof(tb));
    tb.time = (int32_t)(ns / 1000000000ULL);
    tb.millitm = (uint16_t)((ns % 1000000000ULL) / 1000000ULL);
    if (copy_to_user(u_tb, &tb, sizeof(tb)) < 0) return -EFAULT;
    return 0;
}

static int sys_stime_old(uint32_t *ut)
{
    if (!task_capable(current, CAP_SYS_TIME)) return -EPERM;
    uint32_t t = 0;
    if (!ut || copy_from_user(&t, ut, sizeof(t)) < 0) return -EFAULT;
    clock_set_realtime_ns((uint64_t)t * 1000000000ULL);
    return 0;
}

static int __attribute__((unused)) legacy_priv_zero(void)
{
    return task_capable(current, CAP_SYS_ADMIN) ? 0 : -EPERM;
}


/* ============================================================================
 * Phase 2: memory / VFS / xattr ABI
 * ========================================================================== */

#define LEGACY_MADV_DONTNEED 4
#define LEGACY_FALLOC_FL_KEEP_SIZE 0x01

static int sys_msync_legacy(uint32_t start, uint32_t len, int flags)
{
    if ((start & 0xFFF) || (flags & ~0x07) || !(flags & 0x05))
        return -EINVAL;
    if ((flags & 0x05) == 0x05)        /* MS_ASYNC|MS_SYNC together */
        return -EINVAL;
    if (!len)
        return 0;
    uint64_t end64 = (uint64_t)start + len;
    if (end64 > (uint64_t)USER_STACK_TOP)
        return -ENOMEM;
    uint32_t end = (uint32_t)((end64 + 0xFFF) & ~0xFFFULL);

    /* Every page in the range must be mapped. */
    for (uint32_t p = start; p < end; p += PAGE_SIZE) {
        if (!vma_find(current, p))
            return -ENOMEM;
    }

    uint32_t a = start;
    while (a < end) {
        vma_t *v = vma_find(current, a);
        if (!v)
            return -ENOMEM;
        uint32_t seg_end = (uint32_t)v->vm_end;
        if (seg_end > end) seg_end = end;
        if (v->vm_file && v->vm_shared && !(v->vm_flags & VM_IO)) {
            uint32_t foff = (uint32_t)(v->vm_file_off + (a - v->vm_start));
            uint32_t flen = seg_end - a;
            int r = pagecache_writeback_file(v->vm_file, foff, foff + flen);
            if (r < 0) return r;
            if (flags & 0x02 /* MS_INVALIDATE */) {
                /* Drop cached copies for this shared file mapping.  The page
                 * cache itself stays authoritative and is reloaded on the
                 * next fault. */
                for (uint32_t p = a; p < seg_end; p += PAGE_SIZE) {
                    uint64_t phys = 0;
                    if (mmu_user_lookup(current, p, &phys, NULL)) {
                        (void)mmu_user_update(current, p, 0, 0);
                        page_free_phys(phys);
                        if (page_ref_count(phys) <= 1)
                            pagecache_mark_clean_phys(phys);
                    }
                }
            }
        }
        a = seg_end;
    }
    return 0;
}

static int mm_advice_range_flags(task_struct_t *task, uint32_t start,
                                 uint32_t end, uint32_t set, uint32_t clear)
{
    uint32_t a = start;
    while (a < end) {
        vma_t *v = vma_find(task, a);
        if (!v)
            return -ENOMEM;
        if (v->vm_start < a) {
            if (vma_split_at(task, v, a) < 0) return -ENOMEM;
            v = vma_find(task, a);
            if (!v) return -ENOMEM;
        }
        if (v->vm_end > end) {
            if (vma_split_at(task, v, end) < 0) return -ENOMEM;
        }
        v->vm_flags |= set;
        v->vm_flags &= ~clear;
        if (v->vm_end <= a) return -ENOMEM;
        a = (uint32_t)v->vm_end;
    }
    return 0;
}

static int sys_madvise_legacy(uint32_t addr, uint32_t len, int advice)
{
    if (addr & 0xFFF) return -EINVAL;
    if (!len) return 0;
    uint64_t end64 = (uint64_t)addr + len;
    if (end64 > (uint64_t)USER_STACK_TOP) return -ENOMEM;
    uint32_t end = (uint32_t)((end64 + 0xFFF) & ~0xFFFULL);
    if (end <= addr) return -EINVAL;

    switch (advice) {
    case 0:  /* MADV_NORMAL */
    case 1:  /* MADV_RANDOM */
    case 2:  /* MADV_SEQUENTIAL */
    case 8:  /* MADV_FREE (deferred) */
        return 0;
    case 12: /* MADV_MERGEABLE (KSM not configured: advisory no-op) */
    case 13: /* MADV_UNMERGEABLE */
        return 0;
    case 14: /* MADV_HUGEPAGE */
        return mm_advice_range_flags(current, addr, end,
                                     VM_HUGEPAGE, VM_NOHUGEPAGE);
    case 15: /* MADV_NOHUGEPAGE */
        return mm_advice_range_flags(current, addr, end,
                                     VM_NOHUGEPAGE, VM_HUGEPAGE);
    case 16: /* MADV_DONTDUMP */
        return mm_advice_range_flags(current, addr, end, VM_DONTDUMP, 0);
    case 17: /* MADV_DODUMP */
        return mm_advice_range_flags(current, addr, end, 0, VM_DONTDUMP);
    case 10: /* MADV_DONTFORK */
        return mm_advice_range_flags(current, addr, end, VM_DONTCOPY, 0);
    case 11: /* MADV_DOFORK */
        return mm_advice_range_flags(current, addr, end, 0, VM_DONTCOPY);
    case 3: { /* MADV_WILLNEED: fault file pages into the page cache */
        uint32_t a = addr;
        while (a < end) {
            vma_t *v = vma_find(current, a);
            if (!v) return -ENOMEM;
            uint32_t seg_end = (uint32_t)v->vm_end;
            if (seg_end > end) seg_end = end;
            if (v->vm_file && !(v->vm_flags & VM_IO)) {
                uint32_t foff = (uint32_t)(v->vm_file_off + (a - v->vm_start));
                (void)pagecache_readahead(v->vm_file, foff, seg_end - a);
            }
            a = seg_end;
        }
        return 0;
    }
    case 4: { /* MADV_DONTNEED: zap PTEs; file cache stays authoritative */
        uint32_t a = addr;
        while (a < end) {
            vma_t *v = vma_find(current, a);
            if (!v) return -ENOMEM;
            uint32_t seg_end = (uint32_t)v->vm_end;
            if (seg_end > end) seg_end = end;
            mmu_free_user_pages(current, a, seg_end);
            a = seg_end;
        }
        return 0;
    }
    case 9: { /* MADV_REMOVE: punch a hole in a shared writable file mapping */
        uint32_t a = addr;
        while (a < end) {
            vma_t *v = vma_find(current, a);
            if (!v) return -ENOMEM;
            if (!(v->vm_flags & VM_SHARED) || !(v->vm_flags & VM_WRITE))
                return -EINVAL;
            if (v->vm_flags & VM_IO)
                return -EINVAL;
            uint32_t seg_end = (uint32_t)v->vm_end;
            if (seg_end > end) seg_end = end;
            uint32_t seg_len = seg_end - a;
            if (v->vm_file) {
                uint32_t foff = (uint32_t)(v->vm_file_off + (a - v->vm_start));
                int pr = fs_file_punch_hole(v->vm_file, foff, seg_len);
                if (pr < 0)
                    return pr;
                pagecache_punch_hole(v->vm_file, foff, seg_len);
            }
            mmu_free_user_pages(current, a, seg_end);
            a = seg_end;
        }
        return 0;
    }
    default:
        return -EINVAL;
    }
}

static int sys_mincore_legacy(uint32_t addr, uint32_t len, unsigned char *vec)
{
    if ((addr & 0xFFF) || !len) return -EINVAL;
    uint64_t pages64 = ((uint64_t)len + 0xFFF) >> 12;
    if (pages64 > 0xFFFFFFFFULL) return -ENOMEM;
    uint32_t pages = (uint32_t)pages64;
    if (!vec || !valid_user_pointer(vec, pages)) return -EFAULT;
    uint64_t end64 = (uint64_t)addr + (uint64_t)pages * 4096;
    if (end64 > (uint64_t)USER_STACK_TOP) return -ENOMEM;
    uint32_t end = (uint32_t)end64;
    for (uint32_t p = addr; p < end; p += PAGE_SIZE) {
        if (!vma_find(current, p)) return -ENOMEM;
    }
    for (uint32_t i = 0; i < pages; i++) {
        uint32_t p = addr + i * 4096;
        vma_t *v = vma_find(current, p);
        unsigned char val = 0;
        if (v) {
            if (mmu_user_present(current, p))
                val = 1;
            else if (v->vm_file && !(v->vm_flags & VM_IO)) {
                uint32_t foff = (uint32_t)(v->vm_file_off + (p - v->vm_start));
                if (pagecache_mincore(v->vm_file, foff))
                    val = 1;
            }
        }
        if (copy_to_user(vec + i, &val, 1) < 0) return -EFAULT;
    }
    return 0;
}

static int sys_readahead_legacy(int fd, uint32_t offset, uint32_t count)
{
    if (!fs_fd_valid(fd)) return -EBADF;
    open_file_t *f = fs_get_file(fd);
    if (!f) return -EBADF;
    int r = 0;
    if (f->pipe || f->socket || f->event) {
        r = -EINVAL;
    } else if (pagecache_file_eligible(f)) {
        r = pagecache_readahead(f, offset, count);
    }
    fs_file_put(f);
    return r;
}

static int sys_mremap_legacy(uint32_t old_addr, uint32_t old_size,
                             uint32_t new_size, int flags,
                             uint32_t new_addr)
{
    if ((old_addr & 0xFFF) || old_size == 0 || new_size == 0)
        return -EINVAL;
    if (flags & ~0x03) return -EINVAL;
    int use_fixed = (flags & 0x02) != 0;
    if (use_fixed) {
        if (!(flags & 1) || (new_addr & 0xFFF) || new_addr == 0)
            return -EINVAL;
        uint32_t old_end = old_addr + old_size;
        uint32_t new_end = new_addr + new_size;
        if (new_end < new_addr || (new_addr < old_end && old_addr < new_end))
            return -EINVAL;
    }
    uint32_t old_end = old_addr + old_size;
    if (old_end < old_addr) return -EINVAL;
    if (!use_fixed && new_size <= old_size) {
        uint32_t new_end = old_addr + new_size;
        if (new_size < old_size && mm_unmap_range(current, new_end, old_end) < 0)
            return -ENOMEM;
        return (int)old_addr;
    }
    if (!use_fixed && (old_size & 0xFFFu) == 0 && (new_size & 0xFFFu) == 0) {
        uint32_t new_end = old_addr + new_size;
        if (new_end > old_addr) {
            int free_tail = 1;
            for (uint32_t p = old_end; p < new_end; p += 4096) {
                if (vma_find(current, p)) { free_tail = 0; break; }
            }
            if (free_tail) {
                int tail = sys_mmap(old_end, new_size - old_size, 3,
                                    LINUX_MAP_PRIVATE | LINUX_MAP_ANONYMOUS |
                                    LINUX_MAP_FIXED, -1, 0);
                if (tail >= 0) return (int)old_addr;
            }
        }
    }
    if (!(flags & 1)) return -ENOMEM;
    int map_flags = LINUX_MAP_PRIVATE | LINUX_MAP_ANONYMOUS;
    if (use_fixed) map_flags |= LINUX_MAP_FIXED;
    int dst = sys_mmap(use_fixed ? new_addr : 0, new_size, 3,
                       map_flags, -1, 0);
    if (dst < 0) return dst;
    char buf[2048];
    uint32_t copy_size = old_size < new_size ? old_size : new_size;
    uint32_t copied = 0;
    while (copied < copy_size) {
        uint32_t chunk = copy_size - copied;
        if (chunk > sizeof(buf)) chunk = sizeof(buf);
        if (copy_from_user(buf, (void *)(old_addr + copied), chunk) < 0)
            return -EFAULT;
        if (copy_to_user((void *)((uint32_t)dst + copied), buf, chunk) < 0)
            return -EFAULT;
        copied += chunk;
    }
    if (mm_unmap_range(current, old_addr, old_end) < 0)
        return -ENOMEM;
    return dst;
}

static int sys_sync_file_range_legacy(int fd, uint32_t off_lo, uint32_t off_hi,
                                      uint32_t len_lo, uint32_t len_hi,
                                      unsigned int flags)
{
    (void)off_lo; (void)off_hi; (void)len_lo; (void)len_hi;
    if (!fs_fd_valid(fd)) return -EBADF;
    if (flags & ~0x07u) return -EINVAL; /* WAIT_BEFORE|WRITE|WAIT_AFTER */
    return sys_fsync(fd);
}

static int sys_fallocate_legacy(int fd, int mode, uint32_t off_lo,
                                uint32_t off_hi, uint32_t len_lo, uint32_t len_hi)
{
    if (!fs_fd_valid(fd)) return -EBADF;
    if (mode & ~(0x01 | 0x02 | 0x10)) return -EOPNOTSUPP;
    if ((mode & 0x02) && !(mode & 0x01)) return -EINVAL;
    if ((mode & 0x02) && (mode & 0x10)) return -EINVAL;
    if (off_hi || len_hi) return -EFBIG;
    uint64_t end = (uint64_t)off_lo + len_lo;
    if (end > 0xFFFFFFFFULL) return -EFBIG;
    stat_t st;
    if (fs_fstat(fd, &st) < 0) return -EBADF;

    if (mode & (0x02 | 0x10)) {
        open_file_t *f = fs_get_file(fd);
        if (!f) return -EBADF;
        int r = 0;
        if (!pagecache_file_eligible(f)) {
            r = -EOPNOTSUPP;
        } else {
            r = fs_file_punch_hole(f, off_lo, len_lo);
            if (r == 0) {
                pagecache_punch_hole(f, off_lo, len_lo);
                if (!(mode & 0x01) && end > st.size) {
                    int tr = fs_truncate(fd, (uint32_t)end);
                    if (tr < 0) r = tr;
                }
            }
        }
        fs_file_put(f);
        return r;
    }

    if (!(mode & 0x01)) {
        if (end > st.size) {
            int r = fs_truncate(fd, (uint32_t)end);
            if (r < 0) return r;
        }
    }
    return 0;
}

static int sys_preadv_legacy(int fd, struct iovec *uvec, int count,
                             uint32_t off_lo, uint32_t off_hi, int is_write)
{
    if (count < 0 || count > 1024) return -EINVAL;
    if (off_hi) return -EOVERFLOW;
    uint64_t off = off_lo;
    size_t total = 0;
    for (int i = 0; i < count; i++) {
        struct iovec v;
        if (copy_from_user(&v, &uvec[i], sizeof(v)) < 0) return -EFAULT;
        if (!v.iov_base || !valid_user_pointer(v.iov_base, v.iov_len))
            return -EFAULT;
        if (off > 0xFFFFFFFFULL) return -EOVERFLOW;
        int r = is_write ? sys_pwrite(fd, v.iov_base, v.iov_len, (uint32_t)off)
                         : sys_pread(fd, v.iov_base, v.iov_len, (uint32_t)off);
        if (r < 0) return total ? (int)total : r;
        off += (uint32_t)r;
        total += (size_t)r;
        if ((size_t)r < v.iov_len) break;
    }
    return (int)total;
}

static int sys_splice_legacy(int in_fd, void *uoff_in, int out_fd,
                             void *uoff_out, size_t len, unsigned int flags)
{
    if (flags & ~0x0Fu) return -EINVAL;
    if (!fs_fd_valid(in_fd) || !fs_fd_valid(out_fd)) return -EBADF;
    if (len == 0) return 0;
    open_file_t *sfi = fs_get_file(in_fd), *sfo = fs_get_file(out_fd);
    if (sfi && sfi->pipe && uoff_in) return -EINVAL;
    if (sfo && sfo->pipe && uoff_out) return -EINVAL;
    if (uoff_in && !valid_user_pointer(uoff_in, sizeof(uint64_t))) return -EFAULT;
    if (uoff_out && !valid_user_pointer(uoff_out, sizeof(uint64_t))) return -EFAULT;
    char buf[2048];
    size_t total = 0;
    int nonblock = (flags & 2) || (sfi && (sfi->flags & O_NONBLOCK)) ||
                   (sfo && (sfo->flags & O_NONBLOCK));
    uint64_t in_off = 0, out_off = 0;
    if (uoff_in && copy_from_user(&in_off, uoff_in, sizeof(in_off)) < 0) return -EFAULT;
    if (uoff_out && copy_from_user(&out_off, uoff_out, sizeof(out_off)) < 0) return -EFAULT;
    while (total < len) {
        size_t chunk = len - total;
        if (chunk > sizeof(buf)) chunk = sizeof(buf);
        long n;
        if (sfi && sfi->pipe)
            n = nonblock ? pipe_read_nonblock(sfi->pipe, buf, chunk)
                         : pipe_read(sfi->pipe, buf, chunk);
        else
            n = uoff_in ? fs_pread(in_fd, buf, chunk, (uint32_t)in_off)
                        : fs_read(in_fd, buf, chunk);
        if (n < 0) { if (total) break; return (int)n; }
        if (n == 0) break;
        long w;
        if (sfo && sfo->pipe)
            w = nonblock ? pipe_write_nonblock(sfo->pipe, buf, (size_t)n)
                         : pipe_write(sfo->pipe, buf, (size_t)n);
        else
            w = uoff_out ? fs_pwrite(out_fd, buf, (size_t)n, (uint32_t)out_off)
                         : fs_write(out_fd, buf, (size_t)n);
        if (w < 0) { if (total) break; return (int)w; }
        if (uoff_in) in_off += (uint64_t)w;
        if (uoff_out) out_off += (uint64_t)w;
        total += (size_t)w;
        if ((size_t)w < (size_t)n) break;
    }
    if (uoff_in) copy_to_user(uoff_in, &in_off, sizeof(in_off));
    if (uoff_out) copy_to_user(uoff_out, &out_off, sizeof(out_off));
    return (int)total;
}

static int sys_tee_legacy(int in_fd, int out_fd, size_t len, unsigned flags)
{
    if (flags & ~0x0Fu) return -EINVAL;
    if (!fs_fd_valid(in_fd) || !fs_fd_valid(out_fd)) return -EBADF;
    if (len == 0) return 0;
    open_file_t *fi = fs_get_file(in_fd), *fo = fs_get_file(out_fd);
    if (!fi || !fo || !fi->pipe || !fo->pipe) return -EINVAL;
    pipe_t *pin = fi->pipe, *pout = fo->pipe;
    if (pin == pout) return -EINVAL;
    int nonblock = (flags & 2) || (fi->flags & O_NONBLOCK) || (fo->flags & O_NONBLOCK);
    size_t total = 0;
    while (total < len) {
        while (pin->count == 0) {
            if (pin->writers == 0) return (int)total;
            if (nonblock) return total ? (int)total : -EAGAIN;
            sleep_on(&pin->read_wq);
            if (signal_pending_deliverable(current)) return total ? (int)total : -EINTR;
        }
        while (pout->count >= PIPE_SIZE) {
            if (pout->readers == 0) return total ? (int)total : -EPIPE;
            if (nonblock) return total ? (int)total : -EAGAIN;
            sleep_on(&pout->write_wq);
            if (signal_pending_deliverable(current)) return total ? (int)total : -EINTR;
        }
        size_t n = len - total;
        if (n > pin->count) n = pin->count;
        if (n > PIPE_SIZE - pout->count) n = PIPE_SIZE - pout->count;
        for (size_t i = 0; i < n; i++)
            pout->buf[(pout->head + i) % PIPE_SIZE] =
                pin->buf[(pin->tail + i) % PIPE_SIZE];
        pout->head = (pout->head + n) % PIPE_SIZE;
        pout->count += n;
        total += n;
        wake_up(&pout->read_wq);
        vfs_poll_wakeup();
    }
    return (int)total;
}

static int sys_vmsplice_legacy(int fd, struct iovec *uiov, unsigned long nr_segs,
                               unsigned flags)
{
    if (flags & ~0x0Fu) return -EINVAL;
    if (!fs_fd_valid(fd)) return -EBADF;
    open_file_t *f = fs_get_file(fd);
    if (!f || !f->pipe) return -EBADF;
    if (nr_segs > 1024) return -EINVAL;
    if (nr_segs && !valid_user_pointer(uiov, nr_segs * sizeof(struct iovec)))
        return -EFAULT;
    int nonblock = (flags & 2) || (f->flags & O_NONBLOCK);
    size_t total = 0;
    char buf[1024];
    for (unsigned long i = 0; i < nr_segs; i++) {
        struct iovec iv;
        if (copy_from_user(&iv, uiov + i, sizeof(iv)) < 0) return -EFAULT;
        if (iv.iov_len == 0) continue;
        if (!valid_user_pointer(iv.iov_base, iv.iov_len)) return -EFAULT;
        size_t off = 0;
        while (off < iv.iov_len) {
            size_t chunk = iv.iov_len - off;
            if (chunk > sizeof(buf)) chunk = sizeof(buf);
            if (copy_from_user(buf, (char *)iv.iov_base + off, chunk) < 0)
                return -EFAULT;
            int w = nonblock ? pipe_write_nonblock(f->pipe, buf, chunk)
                             : pipe_write(f->pipe, buf, chunk);
            if (w < 0) return total ? (int)total : w;
            total += (size_t)w;
            off += (size_t)w;
            if ((size_t)w < chunk) break;
        }
    }
    return (int)total;
}

struct legacy_xattr { int used; char path[128], name[64]; unsigned char val[256]; size_t len; };
static struct legacy_xattr xattr_table[32];
static int copy_kstr(const char *u, char *out, size_t n) {
    if (!u || !valid_user_pointer(u, 1)) return -EFAULT;
    for (size_t i = 0; i < n; i++) { if (copy_from_user(out + i, u + i, 1) < 0) return -EFAULT; if (!out[i]) return 0; }
    out[n - 1] = 0; return -ENAMETOOLONG;
}
static struct legacy_xattr *xattr_find(const char *path, const char *name) {
    for (int i = 0; i < 32; i++) if (xattr_table[i].used && !strcmp(xattr_table[i].path, path) && !strcmp(xattr_table[i].name, name)) return &xattr_table[i];
    return NULL;
}
static int sys_xattr_legacy(int dirfd, const char *path, const char *name, void *value, size_t size, int flags_or_size, int op) {
    char kp[128], kn[64];
    int is_fd = (op == 2 || op == 5 || op == 8 || op == 11);
    if (is_fd) { if (fs_get_path(dirfd, kp, sizeof(kp)) < 0) return -EBADF; }
    else { int r = copy_path_from_user_errno(path, kp, sizeof(kp)); if (r < 0) return r; }
    int getop = (op == 3 || op == 4 || op == 5);
    int listop = (op == 6 || op == 7 || op == 8);
    int removeop = (op == 9 || op == 10 || op == 11);
    if (listop) {
        size_t total = 0;
        for (int i = 0; i < 32; i++) if (xattr_table[i].used && !strcmp(xattr_table[i].path, kp)) {
            size_t nl = strlen(xattr_table[i].name) + 1;
            if (value && total + nl <= size) { memcpy((char *)value + total, xattr_table[i].name, nl); }
            total += nl;
        }
        if (value && total > size) return -ERANGE;
        if (value && total <= size && total) memcpy((char *)value + total - 1, "", 1);
        return (int)total;
    }
    int nr = copy_kstr(name, kn, sizeof(kn)); if (nr < 0) return nr;
    struct legacy_xattr *x = xattr_find(kp, kn);
    if (getop) {
        if (!x) return -ENODATA;
        if (!value || size == 0) return (int)x->len;
        if (size < x->len) return -ERANGE;
        if (copy_to_user(value, x->val, x->len) < 0) return -EFAULT;
        return (int)x->len;
    }
    if (removeop) { if (!x) return -ENODATA; x->used = 0; return 0; }
    if (size > 256) return -E2BIG;
    if (!x) {
        if (flags_or_size & 2) return -ENODATA;
        for (int i = 0; i < 32; i++) if (!xattr_table[i].used) { x = &xattr_table[i]; break; }
        if (!x) return -ENOSPC;
        memset(x, 0, sizeof(*x)); x->used = 1; strncpy(x->path, kp, 127); strncpy(x->name, kn, 63);
    } else if (flags_or_size & 1) return -EEXIST;
    if (size && (!value || copy_from_user(x->val, value, size) < 0)) return -EFAULT;
    x->len = size; return 0;
}

static int xattr_path_match(const char *stored, const char *query)
{
    if (!strcmp(stored, query)) return 1;
    size_t sl = strlen(stored), ql = strlen(query);
    if (sl < ql && !strcmp(query + (ql - sl), stored)) return 1;
    if (ql < sl && !strcmp(stored + (sl - ql), query)) return 1;
    return 0;
}
void xattr_remove_path(const char *path)
{
    if (!path) return;
    for (int i = 0; i < 32; i++)
        if (xattr_table[i].used && xattr_path_match(xattr_table[i].path, path))
            xattr_table[i].used = 0;
}
void xattr_rename_path(const char *old_path, const char *new_path)
{
    if (!old_path || !new_path || !strcmp(old_path, new_path)) return;
    size_t np = strlen(new_path);
    for (int i = 0; i < 32; i++) {
        if (!xattr_table[i].used || !xattr_path_match(xattr_table[i].path, old_path))
            continue;
        char target[128];
        size_t sp = strlen(xattr_table[i].path);
        size_t op = strlen(old_path);
        if (!strcmp(xattr_table[i].path, old_path)) {
            strncpy(target, new_path, sizeof(target)-1); target[sizeof(target)-1] = 0;
        } else if (op > sp) {
            size_t prefix = op - sp;
            if (np >= prefix) { strncpy(target, new_path + prefix, sizeof(target)-1); target[sizeof(target)-1] = 0; }
            else { strncpy(target, new_path, sizeof(target)-1); target[sizeof(target)-1] = 0; }
        } else {
            strncpy(target, new_path, sizeof(target)-1); target[sizeof(target)-1] = 0;
        }
        strncpy(xattr_table[i].path, target, 127);
        xattr_table[i].path[127] = 0;
    }
}

static int sys_remap_file_pages_legacy(uint32_t addr, uint32_t size,
                                       uint32_t prot, uint32_t pgoff, int flags)
{
    (void)size; (void)prot; (void)pgoff; (void)flags;
    if (addr & 0xFFF) return -EINVAL;
    if (!mmu_user_present(current, addr)) return -EINVAL;
    return 0;
}


/* ============================================================================
 * Phase 3: event/timer/IPC/process extension surface
 *
 * Calls whose backing subsystem is not present yet get an explicit, stable
 * ABI error rather than falling through to the unknown-syscall logger.  Calls
 * with an existing kernel core (poll/select/signal credentials) are adapted.
 * ========================================================================== */

static int sys_ppoll_legacy(struct pollfd *fds, int nfds, void *utimeout,
                            void *sigmask, size_t sigsetsize)
{
    (void)sigmask; (void)sigsetsize;
    int timeout = -1;
    if (utimeout) {
        if (!valid_user_pointer(utimeout, 8)) return -EFAULT;
        struct { int32_t tv_sec; int32_t tv_nsec; } ts;
        if (copy_from_user(&ts, utimeout, sizeof(ts)) < 0) return -EFAULT;
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000)
            return -EINVAL;
        int64_t ms = (int64_t)ts.tv_sec * 1000 + (ts.tv_nsec + 999999) / 1000000;
        if (ms > 0x7fffffffLL) ms = 0x7fffffffLL;
        timeout = (int)ms;
    }
    if (nfds == 0) {
        if (timeout == 0) return 0;
        extern wait_queue_head_t timer_wq;
        uint64_t deadline = timeout > 0
            ? clock_monotonic_ns() + (uint64_t)timeout * 1000000ULL : 0;
        for (;;) {
            if (timeout > 0 && clock_monotonic_ns() >= deadline) return 0;
            if (signal_pending_deliverable(current)) return -EINTR;
            sleep_on(&timer_wq);
        }
    }
    return sys_poll(fds, nfds, timeout);
}

static int sys_pselect6_legacy(int nfds, void *r, void *w, void *e,
                               void *utimeout, void *sigmask)
{
    (void)sigmask;
    int scratch = -1;
    void *tvptr = NULL;
    if (utimeout) {
        if (!valid_user_pointer(utimeout, 8)) return -EFAULT;
        struct { int32_t tv_sec; int32_t tv_nsec; } ts;
        if (copy_from_user(&ts, utimeout, sizeof(ts)) < 0) return -EFAULT;
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000)
            return -EINVAL;
        scratch = sys_mmap(0, 4096, 3, LINUX_MAP_PRIVATE | LINUX_MAP_ANONYMOUS, -1, 0);
        if (scratch < 0) return scratch;
        struct timeval tval = { ts.tv_sec, ts.tv_nsec / 1000 };
        if (copy_to_user((void *)scratch, &tval, sizeof(tval)) < 0) return -EFAULT;
        tvptr = (void *)scratch;
    }
    int res = sys_select(nfds, r, w, e, tvptr);
    if (scratch >= 0) (void)mm_unmap_range(current, scratch, scratch + 4096);
    return res;
}

static int clock_settime_common(int clockid, int64_t sec, int64_t nsec)
{
    if (clockid != 0) return -EINVAL;
    if (!task_capable(current, CAP_SYS_TIME)) return -EPERM;
    if (sec < 0 || nsec < 0 || nsec >= 1000000000LL) return -EINVAL;
    clock_set_realtime_ns((uint64_t)sec * 1000000000ULL + (uint64_t)nsec);
    return 0;
}

static int sys_ppoll_time64(struct pollfd *fds, int nfds, void *utimeout,
                             void *sigmask, size_t sigsetsize)
{
    (void)sigmask; (void)sigsetsize;
    int timeout = -1;
    if (utimeout) {
        if (!valid_user_pointer(utimeout, sizeof(struct linux_timespec64)))
            return -EFAULT;
        struct linux_timespec64 ts;
        if (copy_from_user(&ts, utimeout, sizeof(ts)) < 0) return -EFAULT;
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000LL)
            return -EINVAL;
        int64_t ms = ts.tv_sec * 1000 + (ts.tv_nsec + 999999) / 1000000;
        if (ms > 0x7fffffffLL) ms = 0x7fffffffLL;
        timeout = (int)ms;
    }
    if (nfds == 0) {
        if (timeout == 0) return 0;
        extern wait_queue_head_t timer_wq;
        uint64_t deadline = timeout > 0
            ? clock_monotonic_ns() + (uint64_t)timeout * 1000000ULL : 0;
        for (;;) {
            if (timeout > 0 && clock_monotonic_ns() >= deadline) return 0;
            if (signal_pending_deliverable(current)) return -EINTR;
            sleep_on(&timer_wq);
        }
    }
    return sys_poll(fds, nfds, timeout);
}

static int sys_pselect6_time64(int nfds, void *r, void *w, void *e,
                               void *utimeout, void *sigmask)
{
    (void)sigmask;
    int scratch = -1;
    void *tvptr = NULL;
    if (utimeout) {
        if (!valid_user_pointer(utimeout, sizeof(struct linux_timespec64)))
            return -EFAULT;
        struct linux_timespec64 ts;
        if (copy_from_user(&ts, utimeout, sizeof(ts)) < 0) return -EFAULT;
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000LL)
            return -EINVAL;
        scratch = sys_mmap(0, 4096, 3, LINUX_MAP_PRIVATE | LINUX_MAP_ANONYMOUS, -1, 0);
        if (scratch < 0) return scratch;
        int32_t sec = ts.tv_sec > 0x7fffffffLL ? 0x7fffffff : (int32_t)ts.tv_sec;
        struct timeval tval = { sec, (int32_t)(ts.tv_nsec / 1000) };
        if (copy_to_user((void *)scratch, &tval, sizeof(tval)) < 0) return -EFAULT;
        tvptr = (void *)scratch;
    }
    int res = sys_select(nfds, r, w, e, tvptr);
    if (scratch >= 0) (void)mm_unmap_range(current, scratch, scratch + 4096);
    return res;
}

static int sys_clock_settime_legacy(int clockid, void *uts)
{
    if (!uts || !valid_user_pointer(uts, 8)) return -EFAULT;
    struct { int32_t tv_sec, tv_nsec; } ts;
    if (copy_from_user(&ts, uts, sizeof(ts)) < 0) return -EFAULT;
    return clock_settime_common(clockid, ts.tv_sec, ts.tv_nsec);
}

static int sys_clock_settime64(int clockid, void *uts)
{
    if (!uts || !valid_user_pointer(uts, sizeof(struct linux_timespec64)))
        return -EFAULT;
    struct linux_timespec64 ts;
    if (copy_from_user(&ts, uts, sizeof(ts)) < 0) return -EFAULT;
    return clock_settime_common(clockid, ts.tv_sec, ts.tv_nsec);
}

static int sys_rt_sigqueueinfo_legacy(int pid, int sig, void *uinfo)
{
    if (pid <= 0 || sig < 0 || sig >= NSIG) return -EINVAL;
    if (uinfo && (!valid_user_pointer(uinfo, sizeof(struct linux_siginfo)))) return -EFAULT;
    task_struct_t *t = pidns_find_tgid(current->pid_ns, (uint32_t)pid);
    if (!t || t->state == TASK_ZOMBIE || !t->sighand) return -ESRCH;
    if (!task_capable(current, CAP_KILL) && current->euid != t->uid && current->uid != t->uid)
        return -EPERM;
    if (sig == 0) return 0;
    struct linux_siginfo info;
    memset(&info, 0, sizeof(info));
    if (uinfo && copy_from_user(&info, uinfo, sizeof(info)) < 0) return -EFAULT;
    if (info.si_code > 0) return -EPERM;
    info.si_signo = sig;
    return send_signal_info(t->pid, sig, &info);
}

static int sys_sched_setscheduler_legacy(int pid, int policy, void *uparam)
{
    if (pid < 0) return -EINVAL;
    task_struct_t *t = current;
    if (pid > 0 && (t = find_task_by_pid((uint32_t)pid)) == NULL) return -ESRCH;
    if (!sched_policy_valid(policy)) return -EINVAL;
    int prio = 0;
    if (!uparam) return -EINVAL;
    if (!valid_user_pointer(uparam, sizeof(struct sched_param))) return -EFAULT;
    struct sched_param p;
    if (copy_from_user(&p, uparam, sizeof(p)) < 0) return -EFAULT;
    prio = p.sched_priority;
    if (!sched_param_valid(policy, prio)) return -EINVAL;
    int pr = sched_set_perm_ok(t, policy, prio);
    if (pr) return pr;
    t->policy = policy;
    t->rt_priority = (policy == 1 || policy == 2) ? prio : 0;
    t->sched_slice_left = 0;
    return 0;
}

static int ioprio_valid(int ioprio)
{
    if (ioprio < 0) return 0;
    int cls = (ioprio >> 13) & 7;
    int data = ioprio & 0x1fff;
    if (ioprio & ~0xffff) return 0;
    if (cls == 0) return data == 0;
    if (cls == 1) return data <= 7;
    if (cls == 2) return data <= 7;
    if (cls == 3) return data == 0;
    return 0;
}
static int ioprio_may_set(task_struct_t *t)
{
    if (!t) return 0;
    if (task_capable(current, CAP_SYS_NICE)) return 1;
    return t == current || current->euid == t->uid || current->uid == t->uid;
}
static int ioprio_set_one(task_struct_t *t, int ioprio)
{
    if (!t) return 0;
    if (!ioprio_may_set(t)) return -EPERM;
    t->ioprio = ioprio;
    return 0;
}
static int sys_ioprio_set_legacy(int which, int who, int ioprio)
{
    if (which < 1 || which > 3) return -EINVAL;
    if (!ioprio_valid(ioprio)) return -EINVAL;
    int cls = (ioprio >> 13) & 7;
    if (cls == 1 && !task_capable(current, CAP_SYS_ADMIN))
        return -EPERM;
    if (which == 1) {
        task_struct_t *t = who ?
            pidns_find_tid(current->pid_ns, who) : current;
        if (!t) return -ESRCH;
        return ioprio_set_one(t, ioprio);
    }
    if (!task_capable(current, CAP_SYS_NICE)) {
        /* Same-UID group/user target is still allowed if every task matches. */
    }
    uint32_t pg = who ? (uint32_t)who : current->pgid;
    uint32_t uid = who ? (uint32_t)who : current->uid;
    list_head_t *pos;
    int any = 0, err = 0;
    unsigned long tl_flags = tasklist_lock_irqsave();
    list_for_each(pos, task_list_head()) {
        task_struct_t *t = list_entry(pos, task_struct_t, task_list);
        if (t->pid == 0) continue;
        if (which == 2 && t->pgid != pg) continue;
        if (which == 3 && t->uid != uid) continue;
        int r = ioprio_set_one(t, ioprio);
        if (r < 0) { err = r; break; }
        any = 1;
    }
    tasklist_unlock_irqrestore(tl_flags);
    if (err) return err;
    return any ? 0 : -ESRCH;
}
static int ioprio_rank(int ioprio)
{
    int cls = (ioprio >> 13) & 7;
    int data = ioprio & 0x1fff;
    if (cls == 1) return 0 + data;          /* RT: 0..7 */
    if (cls == 2 || cls == 0) return 8 + data; /* BE/NONE */
    if (cls == 3) return 16;                /* IDLE */
    return 32;
}
static int sys_ioprio_get_legacy(int which, int who)
{
    if (which < 1 || which > 3) return -EINVAL;
    if (which == 1) {
        task_struct_t *t = who ?
            pidns_find_tid(current->pid_ns, who) : current;
        if (!t) return -ESRCH;
        return t->ioprio;
    }
    uint32_t pg = who ? (uint32_t)who : current->pgid;
    uint32_t uid = who ? (uint32_t)who : current->uid;
    list_head_t *pos;
    int found = 0, best = 0, bestrank = 1000;
    unsigned long tl_flags = tasklist_lock_irqsave();
    list_for_each(pos, task_list_head()) {
        task_struct_t *t = list_entry(pos, task_struct_t, task_list);
        if (t->pid == 0) continue;
        if (which == 2 && t->pgid != pg) continue;
        if (which == 3 && t->uid != uid) continue;
        int r = ioprio_rank(t->ioprio);
        if (!found || r < bestrank) {
            found = 1; best = t->ioprio; bestrank = r;
        }
    }
    tasklist_unlock_irqrestore(tl_flags);
    return found ? best : -ESRCH;
}

static int sys_capget_legacy(void *hdr, void *data)
{
    if (!hdr || !valid_user_pointer(hdr, 8)) return -EFAULT;
    struct { uint32_t version; int32_t pid; } h;
    if (copy_from_user(&h, hdr, sizeof(h)) < 0) return -EFAULT;
    const uint32_t V3 = 0x20080522u, V1 = 0x19980330u;
    if (h.version != V3 && h.version != V1) {
        h.version = V3;
        (void)copy_to_user(hdr, &h, sizeof(h));
        return -EINVAL;
    }
    task_struct_t *t = current;
    if (h.pid < 0) return -EINVAL;
    if (h.pid > 0) {
        t = find_task_by_pid((uint32_t)h.pid);
        if (!t) return -ESRCH;
        if (t != current && !task_capable(current, CAP_SETPCAP) && current->euid != t->uid) return -EPERM;
    }
    uint32_t eff[2], prm[2], inh[2];
    if (!t->caps_set) {
        uint32_t all = (task_capable(t, CAP_SETPCAP)) ? 0xFFFFFFFFu : 0;
        eff[0] = eff[1] = prm[0] = prm[1] = all;
        inh[0] = inh[1] = 0;
    } else {
        eff[0] = t->cap_eff[0]; eff[1] = t->cap_eff[1];
        prm[0] = t->cap_prm[0]; prm[1] = t->cap_prm[1];
        inh[0] = t->cap_inh[0]; inh[1] = t->cap_inh[1];
    }
    if (h.version == V1) {
        if (!data || !valid_user_pointer(data, 12)) return -EFAULT;
        if (copy_to_user(data, &eff[0], 4) < 0 || copy_to_user((char*)data+4, &prm[0], 4) < 0 ||
            copy_to_user((char*)data+8, &inh[0], 4) < 0) return -EFAULT;
    } else {
        if (!data || !valid_user_pointer(data, 24)) return -EFAULT;
        for (int i = 0; i < 2; i++) {
            if (copy_to_user((char*)data + i*12, &eff[i], 4) < 0 ||
                copy_to_user((char*)data + i*12 + 4, &prm[i], 4) < 0 ||
                copy_to_user((char*)data + i*12 + 8, &inh[i], 4) < 0) return -EFAULT;
        }
    }
    return 0;
}
static int sys_capset_legacy(void *hdr, void *data)
{
    if (!hdr || !data || !valid_user_pointer(hdr, 8) || !valid_user_pointer(data, 24)) return -EFAULT;
    struct { uint32_t version; int32_t pid; } h;
    if (copy_from_user(&h, hdr, sizeof(h)) < 0) return -EFAULT;
    if (h.version != 0x20080522u) return -EINVAL;
    task_struct_t *t = current;
    if (h.pid < 0) return -EINVAL;
    if (h.pid > 0) {
        t = find_task_by_pid((uint32_t)h.pid);
        if (!t) return -ESRCH;
        if (t != current && !task_capable(current, CAP_SETPCAP)) return -EPERM;
    }
    if (!t->caps_set && !task_capable(t, CAP_SETPCAP)) return -EPERM;
    uint32_t eff[2], prm[2], inh[2];
    for (int i = 0; i < 2; i++) {
        if (copy_from_user(&eff[i], (char*)data + i*12, 4) < 0 ||
            copy_from_user(&prm[i], (char*)data + i*12 + 4, 4) < 0 ||
            copy_from_user(&inh[i], (char*)data + i*12 + 8, 4) < 0) return -EFAULT;
        if (eff[i] & ~prm[i]) return -EPERM;
    }
    t->cap_eff[0] = eff[0]; t->cap_eff[1] = eff[1];
    t->cap_prm[0] = prm[0]; t->cap_prm[1] = prm[1];
    t->cap_inh[0] = inh[0]; t->cap_inh[1] = inh[1];
    t->caps_set = 1;
    return 0;
}

static int process_vm_may_access(task_struct_t *t)
{
    if (!t || t->pid == 0) return -ESRCH;
    if (t->state == TASK_ZOMBIE || !t->mm) return -ESRCH;
    if (t == current) return 0;
    if (task_capable(current, CAP_SYS_PTRACE)) return 0;
    if (current->euid == t->uid || current->euid == t->euid ||
        current->uid == t->uid || current->uid == t->euid)
        return 0;
    return -EPERM;
}

static int sys_process_vm_legacy(int pid, struct iovec *local, int liovcnt,
                                 struct iovec *remote, int riovcnt,
                                 unsigned long flags, int is_write)
{
    if (flags != 0) return -EINVAL;
    if (pid <= 0) return -ESRCH;
    if (liovcnt < 0 || riovcnt < 0 || liovcnt > 1024 || riovcnt > 1024)
        return -EINVAL;
    if (!liovcnt || !riovcnt) return 0;
    if (!local || !remote) return -EFAULT;
    task_struct_t *target = (pid == current->tgid || pid == (int)current->pid)
                            ? current
                            : pidns_find_tgid(current->pid_ns, pid);
    int pa = process_vm_may_access(target);
    if (pa < 0) return pa;

    int li = 0, ri = 0;
    struct iovec l, r;
    int have_l = 0, have_r = 0;
    uint32_t loff = 0, roff = 0;
    int64_t total = 0;
    unsigned char tmp[2048];

    for (;;) {
        while (!have_l) {
            if (li >= liovcnt) return (int)total;
            if (copy_from_user(&l, &local[li++], sizeof(l)) < 0)
                return total ? (int)total : -EFAULT;
            if (l.iov_len && !l.iov_base)
                return total ? (int)total : -EFAULT;
            if ((uint64_t)l.iov_base + l.iov_len > (uint64_t)USER_STACK_TOP)
                return total ? (int)total : -EFAULT;
            loff = 0;
            if (l.iov_len) have_l = 1;
        }
        while (!have_r) {
            if (ri >= riovcnt) return (int)total;
            if (copy_from_user(&r, &remote[ri++], sizeof(r)) < 0)
                return total ? (int)total : -EFAULT;
            if (r.iov_len && !r.iov_base)
                return total ? (int)total : -EFAULT;
            if ((uint64_t)r.iov_base + r.iov_len > (uint64_t)USER_STACK_TOP)
                return total ? (int)total : -EFAULT;
            roff = 0;
            if (r.iov_len) have_r = 1;
        }
        size_t lrem = l.iov_len - loff;
        size_t rrem = r.iov_len - roff;
        size_t chunk = lrem < rrem ? lrem : rrem;
        if (chunk > sizeof(tmp)) chunk = sizeof(tmp);
        if (total + (int64_t)chunk > 0x7fffffffLL)
            return total ? (int)total : -EINVAL;
        if (!is_write) {
            uint64_t phys = 0;
            uint32_t raddr = (uint32_t)((uintptr_t)r.iov_base + roff);
            if (mm_task_user_page(target, raddr, 0, &phys) < 0)
                return total ? (int)total : -EFAULT;
            void *map = kmap_page(phys);
            if (!map) return total ? (int)total : -EFAULT;
            memcpy(tmp, (char *)map + (raddr & 0xFFFu), chunk);
            kunmap_page(map);
            if (copy_to_user((char *)l.iov_base + loff, tmp, chunk) < 0)
                return total ? (int)total : -EFAULT;
        } else {
            if (copy_from_user(tmp, (char *)l.iov_base + loff, chunk) < 0)
                return total ? (int)total : -EFAULT;
            uint64_t phys = 0;
            uint32_t raddr = (uint32_t)((uintptr_t)r.iov_base + roff);
            if (mm_task_user_page(target, raddr, 1, &phys) < 0)
                return total ? (int)total : -EFAULT;
            void *map = kmap_page(phys);
            if (!map) return total ? (int)total : -EFAULT;
            memcpy((char *)map + (raddr & 0xFFFu), tmp, chunk);
            kunmap_page(map);
        }
        total += (int64_t)chunk;
        loff += (uint32_t)chunk; roff += (uint32_t)chunk;
        if (loff >= l.iov_len) have_l = 0;
        if (roff >= r.iov_len) have_r = 0;
    }
}

static int sys_phase3_unavailable(void)
{
    /* Subsystem (xattr/eventfd/epoll/AIO/IPC/mq/inotify/fanotify/timerfd/
     * signalfd/keyctl/perf/ptrace) is not present in this kernel build. */
    return -ENOSYS;
}


/* Phase 4: ustat(2) and i386 LDT ABI. */
struct legacy_ustat {
    uint32_t f_tfree;
    uint32_t f_tinode;
    char f_fname[6];
    char f_fpack[6];
};
static int sys_ustat_legacy(uint32_t dev, void *ubuf)
{
    (void)dev;
    if (!ubuf || !valid_user_pointer(ubuf, sizeof(struct legacy_ustat)))
        return -EFAULT;
    struct legacy_ustat u;
    memset(&u, 0, sizeof(u));
    if (copy_to_user(ubuf, &u, sizeof(u)) < 0) return -EFAULT;
    return 0;
}
static int __attribute__((unused)) sys_modify_ldt_legacy(int func, void *ptr, uint32_t bytecount)
{
    if (!ptr || bytecount == 0) return 0;
    if (func == 0) {
        /* Read entry: no LDT entries are installed; return zeroed descriptors
         * (this is what old i386 callers expect for unused slots). */
        if (!valid_user_pointer(ptr, bytecount)) return -EFAULT;
        unsigned char zero[64];
        uint32_t left = bytecount;
        while (left) {
            uint32_t n = left > sizeof(zero) ? sizeof(zero) : left;
            memset(zero, 0, n);
            if (copy_to_user(ptr, zero, n) < 0) return -EFAULT;
            ptr = (char *)ptr + n; left -= n;
        }
        return (int)bytecount;
    }
    return -ENOSYS;
}


/* Linux adjtimex(2) / clock_adjtime(2) / clock_adjtime64(2). */
static int sys_adjtimex_legacy(void *utx)
{
    if (!utx || !valid_user_pointer(utx, sizeof(struct kernel_timex)))
        return -EFAULT;
    struct kernel_timex tx;
    if (copy_from_user(&tx, utx, sizeof(tx)) < 0) return -EFAULT;
    if (tx.modes && !task_capable(current, CAP_SYS_TIME)) return -EPERM;
    int r = clock_adjtimex(&tx);
    if (r < 0) return r;
    if (copy_to_user(utx, &tx, sizeof(tx)) < 0) return -EFAULT;
    return r;
}

static int sys_clock_adjtime_legacy(int clockid, void *utx)
{
    if (clockid != 0) return -EINVAL;
    return sys_adjtimex_legacy(utx);
}

static int sys_clock_adjtime64(int clockid, void *utx)
{
    if (clockid != 0) return -EINVAL;
    if (!utx || !valid_user_pointer(utx, sizeof(struct kernel_timex64)))
        return -EFAULT;
    struct kernel_timex64 tx;
    if (copy_from_user(&tx, utx, sizeof(tx)) < 0) return -EFAULT;
    if (tx.modes && !task_capable(current, CAP_SYS_TIME)) return -EPERM;
    int r = clock_adjtimex64(&tx);
    if (r < 0) return r;
    if (copy_to_user(utx, &tx, sizeof(tx)) < 0) return -EFAULT;
    return r;
}

static int syscall_dispatch(registers_t *regs, int num, uint32_t arg1,
                            uint32_t arg2, uint32_t arg3, uint32_t arg4,
                            uint32_t arg5, uint32_t arg6)
{
    (void)arg6;

    switch (num) {
        case SYS_EXIT:
            sys_exit((int)arg1);
            return 0;   /* never returns */

        case SYS_FORK:
            return sys_fork(regs);

        case SYS_CLONE:
            return sys_clone(regs, arg1, arg2, arg3, arg4, arg5);

        case SYS_VFORK:
            return sys_vfork(regs);

        case SYS_READ:
            return sys_read((int)arg1, (char *)arg2, (size_t)arg3);

        case SYS_WRITE:
            return sys_write((int)arg1, (const char *)arg2, (size_t)arg3);

        case SYS_OPEN:
            return sys_open((const char *)arg1, (int)arg2, (uint32_t)arg3);

        case SYS_CLOSE:
            return sys_close((int)arg1);

        case SYS_WAITPID:
            return sys_wait4((int)arg1, (int *)arg2, (int)arg3, NULL);

        case SYS_CREAT:
            return sys_open((const char *)arg1,
                            O_CREAT | O_WRONLY | O_TRUNC,
                            (uint32_t)arg2);

        case SYS_LINK:
            return sys_link((const char *)arg1, (const char *)arg2);

        case SYS_UNLINK:
            return sys_unlink((const char *)arg1);

        case SYS_EXECVE:
            return sys_execve((const char *)arg1, (char **)arg2, (char **)arg3);

        case SYS_CHDIR:
            return sys_chdir((const char *)arg1);

        case SYS_TIME:
            return sys_time((int *)arg1);

        case SYS_MKNOD:
            return sys_mknod((const char *)arg1, arg2, arg3);

        case SYS_MKNODAT:
            return sys_mknodat((int)arg1, (const char *)arg2, arg3, arg4);

        case SYS_CHMOD:
            return sys_chmod((const char *)arg1, arg2);

        case SYS_LCHOWN32:
            return sys_lchown((const char *)arg1, arg2, arg3);

        case SYS_LSEEK:
            return sys_lseek((int)arg1, (int32_t)arg2, (int)arg3);

        case SYS_LLSEEK:
            return sys_llseek((int)arg1, arg2, arg3,
                              (int64_t *)arg4, (int)arg5);

        case SYS_GETPID:
            return sys_getpid();

        case SYS_GETTID:
            return (int)pidns_nr_in(current, current->pid_ns);

        case SYS_FUTEX:
            return sys_futex((uint32_t *)arg1, (int)arg2, (uint32_t)arg3,
                             (void *)arg4, (uint32_t *)arg5, (uint32_t)arg6);

        case SYS_SCHED_SETAFFINITY:
            return sys_sched_setaffinity((int)arg1, (uint32_t)arg2,
                                         (void *)arg3);

        case SYS_SCHED_GETAFFINITY:
            return sys_sched_getaffinity((int)arg1, (uint32_t)arg2,
                                         (void *)arg3);

        case SYS_SET_ROBUST_LIST:
            return sys_set_robust_list((uintptr_t)arg1, (size_t)arg2);

        case SYS_GET_ROBUST_LIST:
            return sys_get_robust_list((int)arg1, (void *)arg2,
                                       (void *)arg3);

        case SYS_MOUNT:
            return sys_mount((const char *)arg1, (const char *)arg2,
                             (const char *)arg3, (unsigned long)arg4,
                             (const void *)arg5);

        case SYS_UMOUNT:
            return sys_umount((const char *)arg1);

        case SYS_SETUID32:
            return sys_setuid(arg1);

        case SYS_GETUID32:
            return sys_getuid();

        case SYS_ALARM:
            return sys_alarm(arg1);

        case SYS_ACCESS:
            return sys_access((const char *)arg1, (int)arg2);

        case SYS_NICE:
            return sys_nice((int)arg1);

        case SYS_NANOSLEEP:
            return sys_nanosleep((timespec_t *)arg1, (timespec_t *)arg2);

        case SYS_SYNC:
            return sys_sync();

        case SYS_KILL:
            return sys_kill((int)arg1, (int)arg2);

        case SYS_RENAME:
            return sys_rename((const char *)arg1, (const char *)arg2);

        case SYS_MKDIR:
            return sys_mkdir((const char *)arg1, (uint32_t)arg2);

        case SYS_RMDIR:
            return sys_rmdir((const char *)arg1);

        case SYS_DUP:
            return sys_dup((int)arg1);

        case SYS_PIPE:
            return sys_pipe((int *)arg1);

        case SYS_TIMES:
            return sys_times((struct tms *)arg1);

        case SYS_BRK:
            return sys_brk(arg1);

        case SYS_SETGID32:
            return sys_setgid(arg1);

        case SYS_GETGID32:
            return sys_getgid();

        case SYS_GETEUID32:
            return sys_geteuid();

        case SYS_GETEGID32:
            return sys_getegid();

        case SYS_UMOUNT2:
            return sys_umount2((const char *)arg1, (int)arg2);

        case SYS_IOCTL:
            return sys_ioctl((int)arg1, arg2, arg3);

        case SYS_SOCKETCALL:
            return sock_sys_socketcall((int)arg1, (uint32_t *)arg2);
        case SYS_SOCKET:
            return sock_sys_socket((int)arg1, (int)arg2, (int)arg3);
        case SYS_SOCKETPAIR:
            return sock_sys_socketpair((int)arg1, (int)arg2, (int)arg3,
                                       (int *)arg4);
        case SYS_BIND:
            return sock_sys_bind((int)arg1, (const void *)arg2, arg3);
        case SYS_CONNECT:
            return sock_sys_connect((int)arg1, (const void *)arg2, arg3);
        case SYS_LISTEN:
            return sock_sys_listen((int)arg1, (int)arg2);
        case SYS_ACCEPT4:
            return sock_sys_accept4((int)arg1, (void *)arg2,
                                    (uint32_t *)arg3, (int)arg4);
        case SYS_GETSOCKNAME:
            return sock_sys_getsockname((int)arg1, (void *)arg2,
                                        (uint32_t *)arg3);
        case SYS_GETPEERNAME:
            return sock_sys_getpeername((int)arg1, (void *)arg2,
                                        (uint32_t *)arg3);
        case SYS_SENDTO:
            return sock_sys_sendto((int)arg1, (const void *)arg2,
                                   (size_t)arg3, (int)arg4,
                                   (const void *)arg5, arg6);
        case SYS_RECVFROM:
            return sock_sys_recvfrom((int)arg1, (void *)arg2,
                                     (size_t)arg3, (int)arg4,
                                     (void *)arg5, (uint32_t *)arg6);
        case SYS_SENDMSG:
            return sock_sys_sendmsg((int)arg1, (const void *)arg2, (int)arg3);
        case SYS_RECVMSG:
            return sock_sys_recvmsg((int)arg1, (void *)arg2, (int)arg3);
        case SYS_SHUTDOWN:
            return sock_sys_shutdown((int)arg1, (int)arg2);
        case SYS_SETSOCKOPT:
            return sock_sys_setsockopt((int)arg1, (int)arg2, (int)arg3,
                                       (const void *)arg4, arg5);
        case SYS_GETSOCKOPT:
            return sock_sys_getsockopt((int)arg1, (int)arg2, (int)arg3,
                                       (void *)arg4, (uint32_t *)arg5);
        case SYS_RECVMMSG:
            return sock_sys_recvmmsg((int)arg1, (void *)arg2,
                                     (unsigned int)arg3, (unsigned int)arg4,
                                     (void *)arg5);
        case SYS_SENDMMSG:
            return sock_sys_sendmmsg((int)arg1, (void *)arg2,
                                     (unsigned int)arg3, (unsigned int)arg4);

        case SYS_FCNTL:
        case SYS_FCNTL64:
            return sys_fcntl((int)arg1, (int)arg2, arg3);

        case SYS_SETPGID:
            return sys_setpgid((int)arg1, (int)arg2);

        case SYS_UMASK:
            return sys_umask(arg1);

        case SYS_DUP2:
            return sys_dup2((int)arg1, (int)arg2);

        case SYS_GETPPID:
            return sys_getppid();

        case SYS_GETPGRP:
            return sys_getpgrp();

        case SYS_SETSID:
            return sys_setsid();

        case SYS_RT_SIGACTION:
            return sys_rt_sigaction((int)arg1, (const void *)arg2,
                                    (void *)arg3, (uint32_t)arg4);

        case SYS_SETREUID32:
            return sys_setreuid(arg1, arg2);

        case SYS_SETREGID32:
            return sys_setregid(arg1, arg2);

        case SYS_PAUSE:
            return sys_pause();

        case SYS_SETHOSTNAME:
            return sys_sethostname((const char *)arg1, (int)arg2);

        case SYS_SETRLIMIT:
            return sys_setrlimit((int)arg1, (void *)arg2);

        case SYS_GETRLIMIT:
        case SYS_UGETRLIMIT:
            return sys_getrlimit((int)arg1, (void *)arg2);

        case SYS_PRLIMIT64:
            return sys_prlimit64((int)arg1, (int)arg2, (void *)arg3,
                                 (void *)arg4);

        case SYS_GETRUSAGE:
            return sys_getrusage((int)arg1, (void *)arg2);

        case SYS_GETTIMEOFDAY:
            return sys_gettimeofday((struct timeval *)arg1, (void *)arg2);

        case SYS_SETTIMEOFDAY:
            return sys_settimeofday((struct timeval *)arg1, (void *)arg2);

        case SYS_CHROOT:
            return sys_chroot((const char *)arg1);

        case SYS_FLOCK:
            return sys_flock((int)arg1, (int)arg2);

        case SYS_SYSINFO:
            return sys_sysinfo((void *)arg1);

        case SYS_GETGROUPS32:
            return sys_getgroups((int)arg1, (void *)arg2);

        case SYS_SETGROUPS32:
            return sys_setgroups((int)arg1, (void *)arg2);

        case SYS_SELECT:
            return sys_select((int)arg1, (void *)arg2, (void *)arg3,
                              (void *)arg4, (void *)arg5);

        case SYS_SYMLINK:
            return sys_symlink((const char *)arg1, (const char *)arg2);

        case SYS_READLINK:
            return sys_readlink((const char *)arg1, (char *)arg2, (size_t)arg3);

        case SYS_REBOOT:
            return sys_reboot(arg1, arg2, arg3, (void *)arg4);

        /* Linux i386 mmap2: the 6th argument is a page-granular offset. */
        case SYS_MMAP2:
            return sys_mmap(arg1, (size_t)arg2, (int)arg3,
                            (int)arg4, (int)arg5, arg6 * 4096U);

        case SYS_MUNMAP:
            return sys_munmap(arg1, (size_t)arg2);

        case SYS_TRUNCATE:
            return sys_truncate((const char *)arg1, (uint32_t)arg2);

        case SYS_TRUNCATE64:
            return sys_truncate64((const char *)arg1, (uint32_t)arg2,
                                  (uint32_t)arg3);

        case SYS_FTRUNCATE:
            return sys_ftruncate((int)arg1, arg2);

        case SYS_FTRUNCATE64:
            return sys_ftruncate64((int)arg1, (uint32_t)arg2,
                                   (uint32_t)arg3);

        case SYS_FCHMOD:
            return sys_fchmod((int)arg1, arg2);

        case SYS_FCHOWN32:
            return sys_fchown((int)arg1, arg2, arg3);

        case SYS_GETPRIORITY:
            return sys_getpriority((int)arg1, (int)arg2);

        case SYS_SETPRIORITY:
            return sys_setpriority((int)arg1, (int)arg2, (int)arg3);

        case SYS_STATFS64:
            return sys_statfs64((const char *)arg1, (size_t)arg2,
                                (struct linux_statfs64 *)arg3);

        case SYS_FSTATFS64:
            return sys_fstatfs64((int)arg1, (size_t)arg2,
                                 (struct linux_statfs64 *)arg3);

        case SYS_SETITIMER:
            return sys_setitimer((int)arg1, (struct itimerval *)arg2,
                                 (struct itimerval *)arg3);

        case SYS_GETITIMER:
            return sys_getitimer((int)arg1, (struct itimerval *)arg2);

        case SYS_STAT64:
            return sys_stat64((const char *)arg1,
                              (struct linux_stat64 *)arg2);

        case SYS_LSTAT64:
            return sys_lstat64((const char *)arg1,
                               (struct linux_stat64 *)arg2);

        case SYS_FSTAT64:
            return sys_fstat64((int)arg1, (struct linux_stat64 *)arg2);

        case SYS_FSTATAT64:
            return sys_fstatat64((int)arg1, (const char *)arg2,
                                 (struct linux_stat64 *)arg3, (int)arg4);

        case SYS_OPENAT:
            return sys_openat((int)arg1, (const char *)arg2, (int)arg3,
                              (uint32_t)arg4);

        case SYS_MKDIRAT:
            return sys_mkdirat((int)arg1, (const char *)arg2, (uint32_t)arg3);

        case SYS_FCHOWNAT:
            return sys_fchownat((int)arg1, (const char *)arg2, arg3, arg4,
                                (int)arg5);

        case SYS_UNLINKAT:
            return sys_unlinkat((int)arg1, (const char *)arg2, (int)arg3);

        case SYS_RENAMEAT:
            return sys_renameat((int)arg1, (const char *)arg2, (int)arg3,
                                (const char *)arg4);

        case SYS_RENAMEAT2:
            return sys_renameat2((int)arg1, (const char *)arg2, (int)arg3,
                                 (const char *)arg4, (int)arg5);

        case SYS_LINKAT:
            return sys_linkat((int)arg1, (const char *)arg2, (int)arg3,
                              (const char *)arg4, (int)arg5);

        case SYS_SYMLINKAT:
            return sys_symlinkat((const char *)arg1, (int)arg2,
                                 (const char *)arg3);

        case SYS_READLINKAT:
            return sys_readlinkat((int)arg1, (const char *)arg2,
                                  (char *)arg3, (size_t)arg4);

        case SYS_FCHMODAT:
            return sys_fchmodat((int)arg1, (const char *)arg2,
                                (uint32_t)arg3, (int)arg4);

        case SYS_FACCESSAT:
            return sys_faccessat((int)arg1, (const char *)arg2, (int)arg3,
                                 (int)arg4);

        case SYS_STATX:
            return sys_statx((int)arg1, (const char *)arg2, (int)arg3,
                             (unsigned int)arg4,
                             (struct linux_statx *)arg5);

        case SYS_WAIT4:
            return sys_wait4((int)arg1, (int *)arg2, (int)arg3, (void *)arg4);
        case SYS_WAITID:
            return sys_waitid((int)arg1, (int)arg2, (void *)arg3, (int)arg4, (void *)arg5);

        case SYS_FSYNC:
            return sys_fsync((int)arg1);

        case SYS_SIGRETURN:
            return sys_sigreturn(regs);

        case SYS_RT_SIGRETURN:
            return sys_rt_sigreturn(regs);

        case SYS_SETDOMAINNAME:
            return sys_setdomainname((const char *)arg1, (int)arg2);

        case SYS_UNAME:
            return sys_uname((struct utsname *)arg1);

        case SYS_MPROTECT:
            return sys_mprotect(arg1, (size_t)arg2, (int)arg3);

        case SYS_RT_SIGPROCMASK:
            return sys_rt_sigprocmask((int)arg1, (void *)arg2,
                                      (void *)arg3, (uint32_t)arg4);

        case SYS_RT_SIGPENDING:
            return sys_rt_sigpending((void *)arg1, (uint32_t)arg2);

        case SYS_RT_SIGTIMEDWAIT:
            return sys_rt_sigtimedwait((void *)arg1, (void *)arg2,
                                       (void *)arg3, (uint32_t)arg4);

        case SYS_RT_SIGTIMEDWAIT_TIME64:
            return sys_rt_sigtimedwait_time64((void *)arg1, (void *)arg2,
                                              (void *)arg3, (uint32_t)arg4);

        case SYS_RT_SIGSUSPEND:
            return sys_rt_sigsuspend((void *)arg1, (uint32_t)arg2);

        case SYS_SIGALTSTACK:
            return sys_sigaltstack((void *)arg1, (void *)arg2,
                                   REGS_USER_SP(regs));

        case SYS_GETPGID:
            return sys_getpgid((int)arg1);

        case SYS_FCHDIR:
            return sys_fchdir((int)arg1);

        case SYS_PERSONALITY:
            return sys_personality(arg1);

        case SYS_UTIME:
            return sys_utime((const char *)arg1, (struct utimbuf *)arg2);

        case SYS_SETFSUID32:
            return sys_setfsuid(arg1);

        case SYS_SETFSGID32:
            return sys_setfsgid(arg1);

        case SYS_GETDENTS64:
            return sys_getdents64((int)arg1, (void *)arg2, (unsigned int)arg3);

        case SYS_READV:
            return sys_readv((int)arg1, (struct iovec *)arg2, (int)arg3);

        case SYS_WRITEV:
            return sys_writev((int)arg1, (struct iovec *)arg2, (int)arg3);

        case SYS_GETSID:
            return sys_getsid((int)arg1);

        case SYS_FDATASYNC:
            return sys_fdatasync((int)arg1);

        case SYS_MLOCK:
            return sys_mlock(arg1, (size_t)arg2);

        case SYS_MUNLOCK:
            return sys_munlock(arg1, (size_t)arg2);

        case SYS_MLOCKALL:
            return sys_mlockall((int)arg1);

        case SYS_MUNLOCKALL:
            return sys_munlockall();

        case SYS_SCHED_SETPARAM:
            return sys_sched_setparam((int)arg1, (void *)arg2);

        case SYS_SCHED_GETPARAM:
            return sys_sched_getparam((int)arg1, (void *)arg2);

        case SYS_SCHED_GETSCHEDULER:
            return sys_sched_getscheduler((int)arg1);

        case SYS_SCHED_YIELD:
            return sys_sched_yield();

        case SYS_SCHED_GET_PRIORITY_MAX:
            return sys_sched_get_priority_max((int)arg1);

        case SYS_SCHED_GET_PRIORITY_MIN:
            return sys_sched_get_priority_min((int)arg1);

        case SYS_SCHED_RR_GET_INTERVAL:
            return sys_sched_rr_get_interval((int)arg1, (void *)arg2);

        case SYS_POLL:
            return sys_poll((struct pollfd *)arg1, (int)arg2, (int)arg3);

        case SYS_PRCTL:
            return sys_prctl((int)arg1, arg2, arg3, arg4, arg5);

        case SYS_PREAD:
            return sys_pread((int)arg1, (void *)arg2, (size_t)arg3, arg4);

        case SYS_PWRITE:
            return sys_pwrite((int)arg1, (const void *)arg2, (size_t)arg3, arg4);

        case SYS_GETCWD:
            return sys_getcwd((char *)arg1, (size_t)arg2);

        case SYS_SENDFILE:
            return sys_sendfile((int)arg1, (int)arg2, (void *)arg3, (size_t)arg4);

        case SYS_FADVISE64:
            return sys_fadvise64((int)arg1, arg2, arg3, (int)arg4);

        case SYS_EXIT_GROUP:
            return sys_exit_group((int)arg1);

        case SYS_SET_TID_ADDRESS:
            return sys_set_tid_address((void *)arg1);

        case SYS_SET_THREAD_AREA:
            return sys_set_thread_area((void *)arg1);

        case SYS_GET_THREAD_AREA:
            return sys_get_thread_area((void *)arg1);

        case SYS_CLOCK_GETTIME:
            return sys_clock_gettime((int)arg1, (timespec_t *)arg2);

        case SYS_CLOCK_GETRES:
            return sys_clock_getres((int)arg1, (timespec_t *)arg2);

        case SYS_CLOCK_GETTIME64:
            return sys_clock_gettime64((int)arg1,
                                       (struct linux_timespec64 *)arg2);

        case SYS_CLOCK_GETRES_TIME64:
            return sys_clock_getres_time64((int)arg1,
                                           (struct linux_timespec64 *)arg2);

        case SYS_CLOCK_SETTIME64:
            return sys_clock_settime64((int)arg1, (void *)arg2);

        case SYS_CLOCK_NANOSLEEP:
            return sys_clock_nanosleep((int)arg1, (int)arg2,
                                       (void *)arg3, (void *)arg4);

        case SYS_CLOCK_NANOSLEEP_TIME64:
            return sys_clock_nanosleep_time64((int)arg1, (int)arg2,
                                              (void *)arg3, (void *)arg4);

        case SYS_TKILL:
            return sys_tkill((int)arg1, (int)arg2);

        case SYS_TGKILL:
            return sys_tgkill((int)arg1, (int)arg2, (int)arg3);

        case SYS_RT_TGSIGQUEUEINFO:
            return sys_rt_tgsigqueueinfo((int)arg1, (int)arg2, (int)arg3,
                                         (const void *)arg4);

        case SYS_RSEQ:
            return sys_rseq((void *)arg1, (uint32_t)arg2, (int)arg3,
                            (uint32_t)arg4);

        case SYS_FUTEX_WAITV:
            return sys_futex_waitv((void *)arg1, (uint32_t)arg2,
                                   (uint32_t)arg3, (void *)arg4,
                                   (uint32_t)arg5);

        case SYS_UTIMES:
            return sys_utimes((const char *)arg1, (void *)arg2);

        case SYS_FUTIMESAT:
            return sys_futimesat((int)arg1, (const char *)arg2, (void *)arg3);

        case SYS_UTIMENSAT:
            return sys_utimensat((int)arg1, (const char *)arg2,
                                 (void *)arg3, (int)arg4);

        case SYS_UTIMENSAT_TIME64:
            return sys_utimensat_time64((int)arg1, (const char *)arg2,
                                        (void *)arg3, (int)arg4);

        case SYS_SYNCFS:
            return sys_syncfs((int)arg1);

        case SYS_GETCPU:
            return sys_getcpu((void *)arg1, (void *)arg2, (void *)arg3);

        case SYS_UNSHARE:
            return sys_unshare((uint32_t)arg1);

        case SYS_CLONE3:
            return sys_clone3(regs, (void *)arg1, (uint32_t)arg2);

        case SYS_DUP3:
            return sys_dup3((int)arg1, (int)arg2, (int)arg3);

        case SYS_PIPE2:
            return sys_pipe2((int *)arg1, (int)arg2);

        case SYS_MEMBARRIER:
            return sys_membarrier((int)arg1, (int)arg2);

        case SYS_GETRANDOM:
            return sys_getrandom((void *)arg1, (size_t)arg2, (unsigned int)arg3);

        case SYS_CLOSE_RANGE:
            return sys_close_range(arg1, arg2, (int)arg3);

        case SYS_SETRESUID32:
            return sys_setresuid(arg1, arg2, arg3);

        case SYS_GETRESUID32:
            return sys_getresuid((void *)arg1, (void *)arg2, (void *)arg3);

        case SYS_SETRESGID32:
            return sys_setresgid(arg1, arg2, arg3);

        case SYS_GETRESGID32:
            return sys_getresgid((void *)arg1, (void *)arg2, (void *)arg3);

        case SYS_CHOWN32:
            return sys_chown((const char *)arg1, arg2, arg3);

        case SYS_INIT_MODULE: {
            if (!task_capable(current, CAP_SYS_MODULE))
                return -EPERM;
            char path[MAX_PATH_LEN];
            int r = copy_path_from_user((const char *)arg1, path, sizeof(path));
            if (r < 0)
                return r;
            int rc = kmod_insmod(path);
            return rc < 0 ? rc : 0;
        }
        case SYS_DELETE_MODULE: {
            if (!task_capable(current, CAP_SYS_MODULE))
                return -EPERM;
            char name[64];
            int r = copy_path_from_user((const char *)arg1, name, sizeof(name));
            if (r < 0)
                return r;
            int rc = kmod_rmmod(name);
            return rc < 0 ? rc : 0;
        }
        case SYS_SWAPON:
        case SYS_SWAPOFF: {
            char path[MAX_PATH_LEN];
            int r = copy_path_from_user((const char *)arg1, path,
                                        sizeof(path));
            if (r < 0)
                return r;
            if (!task_capable(current, CAP_SYS_ADMIN))
                return -EPERM;
            int sr = (num == SYS_SWAPON) ? swap_enable(path)
                                          : swap_disable(path);
            return sr < 0 ? sr : 0;   /* functions return -errno */
        }


        /* ---- Phase 1 deprecated / legacy ABI ---- */
        case SYS_BREAK: return 0;
        case SYS_OLDSTAT: return legacy_oldstat_common((const char *)arg1, -1, (void *)arg2, 0);
        case SYS_OLDFSTAT: return legacy_oldstat_common(NULL, (int)arg1, (void *)arg2, 2);
        case SYS_OLDLSTAT: return legacy_oldstat_common((const char *)arg1, -1, (void *)arg2, 1);
        case SYS_SETUID: return sys_setuid(arg1);
        case SYS_GETUID: return sys_getuid();
        case SYS_STIME: return sys_stime_old((uint32_t *)arg1);
        case SYS_OLDOLDUNAME: return sys_oldolduname((void *)arg1);
        case SYS_STTY: case SYS_GTTY: case SYS_LOCK: case SYS_MPX: case SYS_USELIB:
        case SYS_VM86OLD: case SYS_PROFIL: case SYS_PROF:
            return -ENOSYS;
        case SYS__SYSCTL: return sys_sysctl_legacy((void *)arg1);
        case SYS_ULIMIT: return sys_ulimit_legacy((long)arg1, (long)arg2);
        case SYS_FTIME: return sys_ftime_old((void *)arg1);
        case SYS_SETGID: return sys_setgid(arg1);
        case SYS_GETGID: return sys_getgid();
        case SYS_SIGNAL: return sys_signal_old((int)arg1, arg2);
        case SYS_GETEUID: return sys_geteuid();
        case SYS_GETEGID: return sys_getegid();
        case SYS_SIGACTION: return sys_sigaction_old((int)arg1, (void *)arg2, (void *)arg3);
        case SYS_SGETMASK: return (int)(current->blocked & 0xFFFFFFFFULL);
        case SYS_SSETMASK: { uint32_t old = (uint32_t)(current->blocked & 0xFFFFFFFFULL);
            current->blocked = arg1;
            current->blocked &= ~(SIG_BIT(SIGKILL) | SIG_BIT(SIGSTOP)); return (int)old; }
        case SYS_SETREUID: return sys_setreuid(arg1, arg2);
        case SYS_SETREGID: return sys_setregid(arg1, arg2);
        case SYS_SIGSUSPEND: return sys_sigsuspend_old(arg1);
        case SYS_SIGPENDING: return sys_sigpending_old((void *)arg1);
        case SYS_GETGROUPS: return sys_getgroups((int)arg1, (void *)arg2);
        case SYS_SETGROUPS: return sys_setgroups((int)arg1, (void *)arg2);
        case SYS_READDIR: return sys_old_getdents((int)arg1, (void *)arg2, arg3, 1);
        case SYS_GETDENTS: return sys_old_getdents((int)arg1, (void *)arg2, arg3, 0);
        case SYS_MMAP: return sys_mmap_old(arg1, arg2, arg3, arg4, arg5, arg6);
        case SYS_FCHOWN: return sys_fchown((int)arg1, arg2, arg3);
        case SYS_STATFS: return legacy_statfs_common((const char *)arg1, -1, (void *)arg2);
        case SYS_FSTATFS: return legacy_statfs_common(NULL, (int)arg1, (void *)arg2);
        case SYS_IOPERM: return sys_ioperm(arg1, arg2, (int)arg3);
        case SYS_IOPL: return sys_iopl((int)arg1);
        case SYS_STAT: return legacy_stat_common((const char *)arg1, -1, (void *)arg2, 0);
        case SYS_LSTAT: return legacy_stat_common((const char *)arg1, -1, (void *)arg2, 1);
        case SYS_FSTAT: return legacy_stat_common(NULL, (int)arg1, (void *)arg2, 2);
        case SYS_OLDUNAME: return sys_olduname((void *)arg1);
        case SYS_VHANGUP: return sys_vhangup();
        case SYS_IDLE: return sys_idle();
        case SYS_SIGPROCMASK: return sys_sigprocmask_old((int)arg1, (void *)arg2, (void *)arg3);
        case SYS_SETFSGID: return sys_setfsgid(arg1);
        case SYS_SETFSUID: return sys_setfsuid(arg1);
        case SYS__NEWSELECT: return sys_select((int)arg1, (void *)arg2, (void *)arg3, (void *)arg4, (void *)arg5);
        case SYS_SETRESUID: return sys_setresuid(arg1, arg2, arg3);
        case SYS_GETRESUID: return sys_getresuid((void *)arg1, (void *)arg2, (void *)arg3);
        case SYS_SETRESGID: return sys_setresgid(arg1, arg2, arg3);
        case SYS_GETRESGID: return sys_getresgid((void *)arg1, (void *)arg2, (void *)arg3);
        case SYS_CHOWN: return sys_chown((const char *)arg1, arg2, arg3);
        case SYS_LCHOWN: return sys_lchown((const char *)arg1, arg2, arg3);
        case SYS_SENDFILE64: return sys_sendfile64_legacy((int)arg1, (int)arg2, (void *)arg3, (size_t)arg4);
        case SYS_FADVISE64_64: return sys_fadvise64_64_legacy((int)arg1, arg2, arg3, arg4, arg5, (int)arg6);


        /* ---- Phase 2 memory / VFS / xattr ---- */
        case SYS_MSYNC: return sys_msync_legacy(arg1, arg2, (int)arg3);
        case SYS_MREMAP: return sys_mremap_legacy(arg1, arg2, arg3, (int)arg4, arg5);
        case SYS_MINCORE: return sys_mincore_legacy(arg1, arg2, (unsigned char *)arg3);
        case SYS_MADVISE1: return sys_madvise_legacy(arg1, arg2, (int)arg3);
        case SYS_READAHEAD: return sys_readahead_legacy((int)arg1, arg2, arg3);
        case SYS_SETXATTR: return sys_xattr_legacy(-100, (const char *)arg1, (const char *)arg2, (void *)arg3, arg4, (int)arg5, 0);
        case SYS_LSETXATTR: return sys_xattr_legacy(-100, (const char *)arg1, (const char *)arg2, (void *)arg3, arg4, (int)arg5, 1);
        case SYS_FSETXATTR: return sys_xattr_legacy((int)arg1, NULL, (const char *)arg2, (void *)arg3, arg4, (int)arg5, 2);
        case SYS_GETXATTR: return sys_xattr_legacy(-100, (const char *)arg1, (const char *)arg2, (void *)arg3, arg4, 0, 3);
        case SYS_LGETXATTR: return sys_xattr_legacy(-100, (const char *)arg1, (const char *)arg2, (void *)arg3, arg4, 0, 4);
        case SYS_FGETXATTR: return sys_xattr_legacy((int)arg1, NULL, (const char *)arg2, (void *)arg3, arg4, 0, 5);
        case SYS_LISTXATTR: return sys_xattr_legacy(-100, (const char *)arg1, NULL, (void *)arg2, arg3, 0, 6);
        case SYS_LLISTXATTR: return sys_xattr_legacy(-100, (const char *)arg1, NULL, (void *)arg2, arg3, 0, 7);
        case SYS_FLISTXATTR: return sys_xattr_legacy((int)arg1, NULL, NULL, (void *)arg2, arg3, 0, 8);
        case SYS_REMOVEXATTR: return sys_xattr_legacy(-100, (const char *)arg1, (const char *)arg2, NULL, 0, 0, 9);
        case SYS_LREMOVEXATTR: return sys_xattr_legacy(-100, (const char *)arg1, (const char *)arg2, NULL, 0, 0, 10);
        case SYS_FREMOVEXATTR: return sys_xattr_legacy((int)arg1, NULL, (const char *)arg2, NULL, 0, 0, 11);
        case SYS_LOOKUP_DCOOKIE: return -ENOSYS;
        case SYS_REMAP_FILE_PAGES: return sys_remap_file_pages_legacy(arg1, arg2, arg3, arg4, (int)arg5);
        case SYS_SPLICE: return sys_splice_legacy((int)arg1, (void *)arg2, (int)arg3, (void *)arg4, (size_t)arg5, arg6);
        case SYS_SYNC_FILE_RANGE: return sys_sync_file_range_legacy((int)arg1, arg2, arg3, arg4, arg5, arg6);
        case SYS_TEE: return sys_tee_legacy((int)arg1, (int)arg2, (size_t)arg3, (unsigned)arg4);
        case SYS_VMSPLICE: return sys_vmsplice_legacy((int)arg1, (struct iovec *)arg2, (unsigned long)arg3, (unsigned)arg4);
        case SYS_FALLOCATE: return sys_fallocate_legacy((int)arg1, (int)arg2, arg3, arg4, arg5, arg6);
        case SYS_PREADV: return sys_preadv_legacy((int)arg1, (struct iovec *)arg2, (int)arg3, arg4, arg5, 0);
        case SYS_PWRITEV: return sys_preadv_legacy((int)arg1, (struct iovec *)arg2, (int)arg3, arg4, arg5, 1);
        case SYS_NAME_TO_HANDLE_AT: case SYS_OPEN_BY_HANDLE_AT: return -EOPNOTSUPP;


        /* ---- Phase 3 events/timers/IPC/process extension surface ---- */
        case SYS_RESTART_SYSCALL: return -EINTR;
        case SYS_PTRACE: return sys_ptrace((int)arg1, (int)arg2, (void *)arg3, (void *)arg4);
        case SYS_RT_SIGQUEUEINFO: return sys_rt_sigqueueinfo_legacy((int)arg1, (int)arg2, (void *)arg3);
        case SYS_SCHED_SETSCHEDULER: return sys_sched_setscheduler_legacy((int)arg1, (int)arg2, (void *)arg3);
        case SYS_CAPGET: return sys_capget_legacy((void *)arg1, (void *)arg2);
        case SYS_CAPSET: return sys_capset_legacy((void *)arg1, (void *)arg2);
        case SYS_IOPRIO_SET: return sys_ioprio_set_legacy((int)arg1, (int)arg2, (int)arg3);
        case SYS_IOPRIO_GET: return sys_ioprio_get_legacy((int)arg1, (int)arg2);
        case SYS_CLOCK_SETTIME: return sys_clock_settime_legacy((int)arg1, (void *)arg2);
        case SYS_CLOCK_ADJTIME: return sys_clock_adjtime_legacy((int)arg1, (void *)arg2);
        case SYS_CLOCK_ADJTIME64: return sys_clock_adjtime64((int)arg1, (void *)arg2);
        case SYS_ACCT: return sys_acct_legacy((const char *)arg1);
        case SYS_SYSLOG: return sys_syslog_legacy((int)arg1, (void *)arg2, (int)arg3);
        case SYS_SECCOMP: return sys_seccomp((unsigned int)arg1, (unsigned int)arg2, (void *)arg3);
        case SYS_BPF: return sys_bpf((int)arg1, (void *)arg2, (unsigned int)arg3);
        case SYS_ADJTIMEX: return sys_adjtimex_legacy((void *)arg1);
        case SYS_PERF_EVENT_OPEN: return sys_perf_event_open_legacy((void *)arg1, (int)arg2, (int)arg3, (int)arg4, (unsigned long)arg5);
        case SYS_PSELECT6: return sys_pselect6_legacy((int)arg1, (void *)arg2, (void *)arg3, (void *)arg4, (void *)arg5, (void *)arg6);
        case SYS_PSELECT6_TIME64: return sys_pselect6_time64((int)arg1, (void *)arg2, (void *)arg3, (void *)arg4, (void *)arg5, (void *)arg6);
        case SYS_PPOLL: return sys_ppoll_legacy((struct pollfd *)arg1, (int)arg2, (void *)arg3, (void *)arg4, (size_t)arg5);
        case SYS_PPOLL_TIME64: return sys_ppoll_time64((struct pollfd *)arg1, (int)arg2, (void *)arg3, (void *)arg4, (size_t)arg5);
        case SYS_FUTEX_TIME64: return sys_futex_time64((uint32_t *)arg1, (int)arg2, arg3, (void *)arg4, (uint32_t *)arg5, arg6);
        case SYS_SCHED_RR_GET_INTERVAL_TIME64: return sys_sched_rr_get_interval_time64((int)arg1, (void *)arg2);
        case SYS_PROCESS_VM_READV: return sys_process_vm_legacy((int)arg1, (struct iovec *)arg2, (int)arg3, (struct iovec *)arg4, (int)arg5, (unsigned long)arg6, 0);
        case SYS_PROCESS_VM_WRITEV: return sys_process_vm_legacy((int)arg1, (struct iovec *)arg2, (int)arg3, (struct iovec *)arg4, (int)arg5, (unsigned long)arg6, 1);
        case SYS_SETNS: return sys_setns((int)arg1, (int)arg2);
        case SYS_BDFLUSH: return sys_bdflush((int)arg1, (long)arg2);
        case SYS_SYSFS: return sys_sysfs_legacy((int)arg1, arg2, arg3);
        case SYS_PIVOT_ROOT: return sys_pivot_root((const char *)arg1,
                                                   (const char *)arg2);
        case SYS_KEXEC_LOAD: return sys_kexec_load((unsigned long)arg1,
                                                   (unsigned long)arg2,
                                                   (void *)arg3,
                                                   (unsigned long)arg4);
        case SYS_QUERY_MODULE: return sys_query_module((const char *)arg1,
                                                       (int)arg2, (void *)arg3,
                                                       (size_t)arg4,
                                                       (size_t *)arg5);
        case SYS_GET_KERNEL_SYMS: return sys_get_kernel_syms_legacy((void *)arg1);
                case SYS_CREATE_MODULE: case SYS_QUOTACTL:
        case SYS_AFS_SYSCALL: case SYS_VM86:
        case SYS_NFSSERVCTL: case SYS_GETPMSG:
        case SYS_PUTPMSG:
        case SYS_VSERVER:
            return sys_phase3_unavailable();

        case SYS_EVENTFD: return sys_eventfd(arg1, (int)arg2);
        case SYS_EVENTFD2: return sys_eventfd2(arg1, (int)arg2);
        case SYS_EPOLL_CREATE: return sys_epoll_create((int)arg1);
        case SYS_EPOLL_CREATE1: return sys_epoll_create1((int)arg1);
        case SYS_EPOLL_CTL: return sys_epoll_ctl((int)arg1, (int)arg2, (int)arg3, (void *)arg4);
        case SYS_EPOLL_WAIT: return sys_epoll_wait((int)arg1, (void *)arg2, (int)arg3, (int)arg4);
        case SYS_EPOLL_PWAIT: return sys_epoll_pwait((int)arg1, (void *)arg2, (int)arg3, (int)arg4, (void *)arg5);
        case SYS_TIMERFD_CREATE: return sys_timerfd_create((int)arg1, (int)arg2);
        case SYS_TIMERFD_SETTIME: return sys_timerfd_settime((int)arg1, (int)arg2, (void *)arg3, (void *)arg4);
        case SYS_TIMERFD_GETTIME: return sys_timerfd_gettime((int)arg1, (void *)arg2);
        case SYS_TIMERFD_SETTIME64: return sys_timerfd_settime64((int)arg1, (int)arg2, (void *)arg3, (void *)arg4);
        case SYS_TIMERFD_GETTIME64: return sys_timerfd_gettime64((int)arg1, (void *)arg2);
        case SYS_MQ_OPEN: return sys_mq_open((const char *)arg1, (int)arg2, (int)arg3, (void *)arg4);
        case SYS_MQ_UNLINK: return sys_mq_unlink((const char *)arg1);
        case SYS_MQ_TIMEDSEND: return sys_mq_timedsend((int)arg1, (const char *)arg2, (size_t)arg3, (unsigned)arg4, (void *)arg5);
        case SYS_MQ_TIMEDRECEIVE: return sys_mq_timedreceive((int)arg1, (char *)arg2, (size_t)arg3, (unsigned *)arg4, (void *)arg5);
        case SYS_MQ_NOTIFY: return sys_mq_notify((int)arg1, (void *)arg2);
        case SYS_MQ_GETSETATTR: return sys_mq_getsetattr((int)arg1, (void *)arg2, (void *)arg3);
        case SYS_IPC: return sys_ipc_call((int)arg1, (int)arg2, (int)arg3, (int)arg4, (void *)arg5, (long)arg6);
        case SYS_SEMGET: return sys_semget((int)arg1, (int)arg2, (int)arg3);
        case SYS_SEMCTL: return sys_semctl((int)arg1, (int)arg2, (int)arg3, (unsigned long)arg4);
        case SYS_SEMTIMEDOP_TIME64: return sys_semtimedop_time64((int)arg1, (void *)arg2, (unsigned)arg3, (void *)arg4);
        case SYS_SHMGET: return sys_shmget((int)arg1, (size_t)arg2, (int)arg3);
        case SYS_SHMCTL: return sys_shmctl((int)arg1, (int)arg2, (void *)arg3);
        case SYS_SHMAT: { uint32_t a = 0; int r = sys_shmat((int)arg1, (uint32_t)(uintptr_t)arg2, (int)arg3, &a); return r < 0 ? r : (int)a; }
        case SYS_SHMDT: return sys_shmdt((uint32_t)arg1);
        case SYS_MSGGET: return sys_msgget((int)arg1, (int)arg2);
        case SYS_MSGSND: return sys_msgsnd((int)arg1, (void *)arg2, (size_t)arg3, (int)arg4);
        case SYS_MSGRCV: return sys_msgrcv((int)arg1, (void *)arg2, (size_t)arg3, (long)arg4, (int)arg5);
        case SYS_MSGCTL: return sys_msgctl((int)arg1, (int)arg2, (void *)arg3);
        case SYS_MEMFD_CREATE: return sys_memfd_create((const char *)arg1, (unsigned)arg2);
        case SYS_IO_URING_SETUP: return sys_io_uring_setup((unsigned)arg1, (void *)arg2);
        case SYS_IO_URING_ENTER: return sys_io_uring_enter((int)arg1, (unsigned)arg2, (unsigned)arg3, (unsigned)arg4, (void *)arg5, (size_t)arg6);
        case SYS_IO_URING_REGISTER: return sys_io_uring_register((int)arg1, (unsigned)arg2, (void *)arg3, (unsigned)arg4);
        case SYS_IO_SETUP: return sys_io_setup(arg1, (void *)arg2);
        case SYS_IO_DESTROY: return sys_io_destroy((unsigned long)arg1);
        case SYS_IO_SUBMIT: return sys_io_submit((unsigned long)arg1, (long)arg2, (void *)arg3);
        case SYS_IO_GETEVENTS: return sys_io_getevents((unsigned long)arg1, (long)arg2, (long)arg3, (void *)arg4, (void *)arg5);
        case SYS_IO_CANCEL: return sys_io_cancel((unsigned long)arg1, (void *)arg2, (void *)arg3);
        case SYS_ADD_KEY: return sys_add_key((const char *)arg1, (const char *)arg2, (const void *)arg3, (size_t)arg4, (int)arg5);
        case SYS_REQUEST_KEY: return sys_request_key((const char *)arg1, (const char *)arg2, (const char *)arg3, (int)arg4);
        case SYS_KEYCTL: return sys_keyctl((int)arg1, arg2, arg3, arg4, arg5);
        case SYS_INOTIFY_INIT: return sys_inotify_init();
        case SYS_INOTIFY_INIT1: return sys_inotify_init1((int)arg1);
        case SYS_INOTIFY_ADD_WATCH: return sys_inotify_add_watch((int)arg1, (const char *)arg2, (uint32_t)arg3);
        case SYS_INOTIFY_RM_WATCH: return sys_inotify_rm_watch((int)arg1, (int)arg2);
        case SYS_FANOTIFY_INIT: return sys_fanotify_init(arg1, arg2);
        case SYS_FANOTIFY_MARK: return sys_fanotify_mark((int)arg1, arg2, ((uint64_t)arg3 | ((uint64_t)arg4 << 32)), (int)arg5, (const char *)arg6);
        case SYS_TIMER_CREATE: return sys_timer_create((int)arg1, (void *)arg2, (void *)arg3);
        case SYS_TIMER_SETTIME: return sys_timer_settime((int)arg1, (int)arg2, (void *)arg3, (void *)arg4);
        case SYS_TIMER_SETTIME64: return sys_timer_settime64((int)arg1, (int)arg2, (void *)arg3, (void *)arg4);
        case SYS_TIMER_GETTIME: return sys_timer_gettime((int)arg1, (void *)arg2);
        case SYS_TIMER_GETTIME64: return sys_timer_gettime64((int)arg1, (void *)arg2);
        case SYS_TIMER_GETOVERRUN: return sys_timer_getoverrun((int)arg1);
        case SYS_TIMER_DELETE: return sys_timer_delete((int)arg1);
        case SYS_SIGNALFD: return sys_signalfd((int)arg1, (void *)arg2, (size_t)arg3);
        case SYS_SIGNALFD4: return sys_signalfd4((int)arg1, (void *)arg2, (int)arg3, (size_t)arg4);

        /* ---- Phase 4 remaining legacy calls ---- */
        case SYS_USTAT: return sys_ustat_legacy(arg1, (void *)arg2);
        case SYS_MODIFY_LDT: return -ENOSYS;

        default:
            printk("[SYSCALL] Unknown syscall number: %d\n", num);
            return -ENOSYS;
    }
}

int syscall_handler(registers_t *regs, int num, uint32_t arg1, uint32_t arg2,
                    uint32_t arg3, uint32_t arg4, uint32_t arg5, uint32_t arg6)
{
    task_struct_t *t = current;
    (void)arg1; (void)arg2; (void)arg3; (void)arg4; (void)arg5; (void)arg6;

    t->syscall_nr = (uint32_t)num;
    t->syscall_eip = regs->eip;
    t->syscall_active = 1;
    t->ptrace_orig_eax = (uint32_t)num;
    { extern void aio_progress(void); if (num != SYS_IO_CANCEL) aio_progress(); }

    if (t->ptrace_traced)
        ptrace_syscall_entry(t, regs);

    if (t->ptrace_traced && t->ptrace_syscall_trace && t->ptrace_sysemu) {
        /* PTRACE_SYSEMU: skip the syscall entirely and report -ENOSYS; the
         * next stop is the next syscall-entry stop. */
        regs->eax = (uint32_t)-ENOSYS;
        t->ptrace_syscall_phase = 0;
        return (int)regs->eax;
    }
    if (t->ptrace_traced && t->ptrace_syscall_trace)
        t->ptrace_syscall_phase = 1;
    else
        t->ptrace_syscall_phase = 0;

    int n = (int)t->ptrace_orig_eax;
    int ret;
    if (n < 0 || n >= 4096) {
        ret = -ENOSYS;
    } else {
        uint32_t a1 = regs->ebx, a2 = regs->ecx, a3 = regs->edx;
        uint32_t a4 = regs->esi, a5 = regs->edi, a6 = regs->ebp;
        int sval = 0;
        if (seccomp_check_syscall(t, n, a1, a2, a3, a4, a5, a6, &sval))
            ret = sval;
        else
            ret = syscall_dispatch(regs, n, a1, a2, a3, a4, a5, a6);
    }
    regs->eax = (uint32_t)ret;
    /* iopl(2) stores the I/O privilege level in the saved EFLAGS IOPL bits. */
    regs->eflags = (regs->eflags & ~(uint32_t)0x3000u) |
                   ((uint32_t)(t->iopl_level & 3u) << 12);

    if (t->ptrace_traced && t->ptrace_syscall_trace &&
        t->ptrace_syscall_phase == 1) {
        ptrace_syscall_exit(t, regs);
        t->ptrace_syscall_phase = 0;
    }
    return (int)regs->eax;
}
