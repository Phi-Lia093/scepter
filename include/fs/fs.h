#ifndef FS_H
#define FS_H

#include <stdint.h>
#include <stddef.h>
#include "lib/list.h"

/* Forward declaration: completed below, used by the ops probe callback. */
struct fs_volume_info;

/* =========================================================================
 * Virtual Filesystem (VFS) Abstraction Layer
 * ========================================================================= */

/* -------------------------------------------------------------------------
 * Constants
 * ------------------------------------------------------------------------- */

#define MAX_MOUNT_POINTS  16
#define MAX_PATH_LEN      256
#define MAX_FS_NAME       32

/* File open flags -- the Linux i386 ABI values are the only open-flag set;
 * syscall handlers pass user flags straight to the VFS (no translation). */
#define O_RDONLY     00000000
#define O_WRONLY     00000001
#define O_RDWR       00000002
#define O_ACCMODE    00000003
#define O_CREAT      00000100
#define O_EXCL       00000200
#define O_NOCTTY     00000400
#define O_TRUNC      00001000
#define O_APPEND     00002000
#define O_NONBLOCK   00004000
#define O_ASYNC      00020000
#define O_NDELAY     O_NONBLOCK
#define O_DSYNC      00010000
#define O_DIRECT     00040000
#define O_LARGEFILE  00100000
#define O_DIRECTORY  00200000
#define O_NOFOLLOW   00400000
#define O_NOATIME    01000000
#define O_CLOEXEC    02000000
#define O_SYNC       04010000
#define O_PATH       010000000
#define O_TMPFILE    020200000

/* Standard file descriptors (reserved) */
#define STDIN_FD   0
#define STDOUT_FD  1
#define STDERR_FD  2

/* fs_seek whence values */
#define SEEK_SET  0   /* seek from beginning of file  */
#define SEEK_CUR  1   /* seek from current position   */
#define SEEK_END  2   /* seek from end of file        */

/* Directory entry type constants */
#define DT_UNKNOWN  0
#define DT_REG      1   /* regular file    */
#define DT_DIR      2   /* directory       */
#define DT_CHRDEV   3   /* character device */
#define DT_BLKDEV   4   /* block device    */
#define DT_SYMLINK  5   /* symbolic link   */
#define DT_FIFO     6   /* named pipe      */
#define DT_SOCK     7   /* AF_UNIX socket inode */

/* poll() event/revents bits (Linux/POSIX values) */
#define POLLIN     0x0001
#define POLLPRI    0x0002
#define POLLOUT    0x0004
#define POLLERR    0x0008
#define POLLHUP    0x0010
#define POLLNVAL   0x0020

/* -------------------------------------------------------------------------
 * dirent – one directory entry (returned by fs_readdir)
 * ------------------------------------------------------------------------- */

typedef struct dirent {
    char     name[256];   /* null-terminated entry name (not full path) */
    uint32_t inode;       /* inode number (0 if not supported)          */
    uint8_t  type;        /* DT_REG, DT_DIR, …                         */
} dirent_t;

/* -------------------------------------------------------------------------
 * stat – file / directory metadata
 * ------------------------------------------------------------------------- */

typedef struct stat {
    uint32_t size;    /* file size in bytes (0 for directories) */
    uint8_t  type;    /* DT_REG, DT_DIR, …                     */
    uint32_t inode;   /* inode number (0 if not supported)      */
    uint64_t ctime;   /* creation time  (seconds since epoch, 0 if unknown) */
    uint64_t atime;   /* access time                            */
    uint64_t mtime;   /* modification time                      */
    uint32_t ctime_nsec, atime_nsec, mtime_nsec; /* sub-second parts */
    uint32_t mode;    /* permission bits (0 if not supported)   */
    uint32_t uid;     /* owner user id (0 if unsupported)       */
    uint32_t gid;     /* owner group id (0 if unsupported)      */
} stat_t;

/* Filesystem statistics (Linux statfs fields, 32-bit) */
typedef struct fs_statfs {
    uint32_t f_type;      /* filesystem type magic (minix3 super magic) */
    uint32_t f_bsize;     /* optimal transfer block size (bytes)        */
    uint32_t f_blocks;    /* total data blocks                          */
    uint32_t f_bfree;     /* free data blocks                           */
    uint32_t f_bavail;    /* free blocks available to unprivileged      */
    uint32_t f_files;     /* total inodes                               */
    uint32_t f_ffree;     /* free inodes                                */
    uint32_t f_fsid;      /* filesystem ID (device encoding)            */
    uint32_t f_namelen;   /* maximum filename length                    */
    uint32_t f_frsize;    /* fragment size (same as f_bsize)            */
    uint32_t f_spare[2];  /* reserved                                   */
} fs_statfs_t;

/* -------------------------------------------------------------------------
 * Filesystem Driver Operations
 * ------------------------------------------------------------------------- */

typedef struct fs_ops {
    /* ---- Mount / unmount ---- */
    int (*mount)(int dev_id, int part_id, void **fs_private);
    int (*unmount)(void *fs_private);

    /* ---- File open / close ---- */
    int (*open)(void *fs_private, const char *path, int flags,
                uint32_t mode, void **file_private);
    int (*close)(void *file_private);

    /* ---- File I/O ---- */
    int (*read)(void *file_private, void *buf, size_t count);
    int (*write)(void *file_private, const void *buf, size_t count);

    /* ---- Seek / truncate ---- */
    /* seek: 64-bit offsets (lseek off_t); returns new offset in *new_offset
     * and 0 on success.  int64_t so >2 GiB offsets round-trip. */
    int (*seek)(void *file_private, int64_t offset, int whence,
                int64_t *new_offset);
    int (*truncate)(void *file_private, uint32_t length);
    
    /* ---- I/O control ---- */
    int (*ioctl)(void *file_private, uint32_t cmd, uint32_t arg);

    /* ---- Directory I/O ---- */
    /* readdir: fill *dirent with next entry; return 1 if entry returned,
     *          0 at end-of-directory, -1 on error */
    int (*readdir)(void *file_private, dirent_t *dirent);

    /* ---- Path-based operations (path is relative to FS root) ---- */
    int (*mkdir)(void *fs_private, const char *path, uint32_t mode);
    int (*rmdir)(void *fs_private, const char *path);
    int (*unlink)(void *fs_private, const char *path);
    int (*rename)(void *fs_private, const char *old_path,
                  const char *new_path);
    int (*stat)(void *fs_private, const char *path, stat_t *st);
    int (*fstat)(void *file_private, stat_t *st);

    /* ---- Links / metadata ---- */
    /* link: hard-link old_path to new_path (same filesystem) */
    int (*link)(void *fs_private, const char *old_path,
                const char *new_path);
    /* symlink: create new_path as a symbolic link to target */
    int (*symlink)(void *fs_private, const char *target,
                   const char *new_path);
    /* readlink: read the target of a symbolic link into buf */
    int (*readlink)(void *fs_private, const char *path,
                    char *buf, size_t bufsize);
    /* chmod: change permission bits of path */
    int (*chmod)(void *fs_private, const char *path, uint32_t mode);
    /* fchmod: change permission bits of an open file */
    int (*fchmod)(void *file_private, uint32_t mode);
    /* mknod: create a device node (mode has S_IFCHR/S_IFBLK, dev in dev) */
    int (*mknod)(void *fs_private, const char *path, uint32_t mode,
                 uint32_t dev);
    /* utime: set access + modification times of a path */
    int (*utime)(void *fs_private, const char *path,
                 uint64_t atime, uint64_t mtime);
    /* futime: set times of an open file (works for unlinked files) */
    int (*futime)(void *file_private, uint64_t atime, uint64_t mtime);
    /* chown: change owner (uid/gid, -1 = leave unchanged) of a path */
    int (*chown)(void *fs_private, const char *path, int uid, int gid);
    /* fchown: change owner of an open file */
    int (*fchown)(void *file_private, int uid, int gid);
    /* statfs: fill in filesystem statistics */
    int (*statfs)(void *fs_private, fs_statfs_t *buf);
    /* getpath: resolve an open file back to its absolute path (for fchdir) */
    int (*getpath)(void *file_private, char *buf, size_t bufsize);

    /* ---- Poll (non-blocking readiness) ---- */
    /* Returns a POLLIN/POLLOUT/POLLERR/POLLHUP mask for the open file.
     * NULL means "always ready" (regular files). */
    int (*poll)(void *file_private);

    /* ---- Device memory mapping ---- */
    /* Fill *phys with the physical base address of the device's map-able
     * memory (framebuffer, MMIO). Returns 0 on success, -1 if the file
     * has no device mapping (regular files return -1 and are handled by
     * the generic demand-paging file path instead).  Kept at the END of
     * the struct: this Makefile has no automatic header dependencies, so
     * inserting a field in the middle would shift every later member in
     * stale objects and silently corrupt fs dispatch. */
    int (*mmap)(void *file_private, uint32_t length, uint32_t *phys);

    /* ---- Volume probe (for root=UUID/LABEL discovery) ----
     * Probe a block device/partition without mounting it.  Fill *info (fs
     * type, label and canonical UUID string when available) and return 0 on
     * a match, -1 if this filesystem is not present. */
    int (*probe)(int dev_id, int part_id, struct fs_volume_info *info);

    /* Optional nanosecond-precision utime hooks; appended to preserve ABI of
     * existing driver-ops initializers. */
    int (*utime_ns)(void *fs_private, const char *path,
                    uint64_t atime, uint32_t atime_nsec,
                    uint64_t mtime, uint32_t mtime_nsec);
    int (*futime_ns)(void *file_private,
                     uint64_t atime, uint32_t atime_nsec,
                     uint64_t mtime, uint32_t mtime_nsec);
    /* Optional hole-punch/zero-range hook (tmpfs and other sparse filesystems). */
    int (*punch_hole)(void *file_private, uint32_t offset, uint32_t length);
} fs_ops_t;

/* Filled by fs_probe_volume() and filesystem probe callbacks. */
typedef struct fs_volume_info {
    char fstype[MAX_FS_NAME];
    char label[64];
    char uuid[40];       /* canonical string, or "" when not available */
    int  has_uuid;
} fs_volume_info_t;

/* -------------------------------------------------------------------------
 * Open File Description (shared between processes after fork)
 *
 * This structure represents an open file and can be shared by multiple
 * file descriptors (potentially across different processes).
 * ------------------------------------------------------------------------- */

/* Simple advisory lock held on this open file description (flock(2)). */
#define LOCK_SH 1   /* shared lock  */
#define LOCK_EX 2   /* exclusive lock */
#define LOCK_NB 4   /* don't block when locking */
#define LOCK_UN 8   /* remove lock  */

typedef struct open_file {
    int          fs_id;         /* index into fs_drivers[]                 */
    void        *fs_private;    /* filesystem-level mount data             */
    void        *file_private;  /* file-specific data (inode, etc.)        */
    int64_t      offset;        /* current read/write position (SHARED!)   */
    char         path[MAX_PATH_LEN]; /* resolved absolute path when opened  */
    int          flags;         /* open flags (O_RDONLY, etc.)             */
    int          owner;         /* F_SETOWN owner pid (SIGIO not yet sent) */
    int          refcount;      /* number of fd_entry's referencing this   */
    struct pipe *pipe;          /* non-NULL if this is a pipe end          */
    void        *socket;        /* non-NULL for an AF_INET socket fd       */
    void        *event;         /* eventfd/epoll/timerfd object            */
    int          event_type;    /* EVENT_TYPE_* when event != NULL         */
    int          flock_type;    /* LOCK_SH / LOCK_EX / 0 if not held       */
    uint32_t     flock_owner;   /* pid that holds the flock lock           */
    list_head_t  locks;         /* fcntl record locks (list of flock_rec)  */
    int          is_fifo;       /* non-zero if this is a named-pipe end    */
} open_file_t;

/* -------------------------------------------------------------------------
 * File Descriptor Entry (per-process)
 *
 * Allocated per open file descriptor, stored in task_struct.files list.
 * Points to a potentially-shared open_file_t.
 * ------------------------------------------------------------------------- */

typedef struct fd_entry {
    list_head_t  node;          /* embedded in task_struct.files           */
    int          fd;            /* file descriptor number                  */
    int          cloexec;       /* FD_CLOEXEC (closed on exec)             */
    open_file_t *file;          /* pointer to shared open file description */
} fd_entry_t;

/* -------------------------------------------------------------------------
 * Filesystem Registration
 * ------------------------------------------------------------------------- */

int register_filesystem(const char *fs_name, fs_ops_t *ops);

/* Filesystem flags */
#define FS_FLAG_PSEUDO  0x1   /* no backing block device (devfs, procfs...) */

/**
 * Register a pseudo filesystem (no block device backing, e.g. devfs).
 * Mounting it requires no source device.
 */
int register_pseudo_filesystem(const char *fs_name, fs_ops_t *ops);

/**
 * Returns:
 *   1  if fs_name is a registered pseudo filesystem,
 *   0  if it is a registered block-backed filesystem,
 *  -1  if it is not registered at all.
 */
int fs_is_pseudo_fs(const char *fs_name);

/**
 * Probe a block device/partition in the registered block-backed filesystem
 * drivers (no mount is kept).  On success fills *info (fstype, label, UUID)
 * and returns 0; returns -1 when nothing recognised the volume.
 */
int fs_probe_volume(int device_id, int partition_id,
                    fs_volume_info_t *info);

/* -------------------------------------------------------------------------
 * Mount Management
 * ------------------------------------------------------------------------- */

int fs_mount(int device_id, int partition_id, const char *fs_type,
             const char *mount_path);
int fs_bind_mount(const char *source, const char *target);
/* Same, with Linux MS_* flags (ro/nosuid/nodev/noexec are enforced). */
int fs_mount_ex(int device_id, int partition_id, const char *fs_type,
                const char *mount_path, unsigned long flags);
/* MS_* flags of the mount containing path (0 if unknown). */
int fs_mount_flags_for(const char *path);
int fs_unmount(const char *mount_path);

/** Returns 1 if a filesystem is mounted at the given path, else 0. */
int fs_is_mounted(const char *mount_path);
uint32_t fs_mntns_create(uint32_t parent_ns);

/* -------------------------------------------------------------------------
 * File Operations
 * ------------------------------------------------------------------------- */

/** Open a file or directory. Returns fd >= 3 on success, -1 on error. */
int fs_open(const char *path, int flags, uint32_t mode);
/* Access mode flags of an open fd (-1 if invalid). */
int fs_fd_get_flags(int fd);

/* Open an executable with execute-permission checking; fills the inode
 * attributes (for setuid/setgid handling by execve). */
int fs_open_exec(const char *path, struct stat *st_out);

/**
 * Create an anonymous pipe.
 * @param fds On success holds [read_end, write_end].
 * @return 0 on success, -1 on error.
 */
int fs_pipe(int fds[2]);

/** Install an already-created socket object as a new file descriptor. */
int fs_alloc_socket_fd(void *sock, int flags, int cloexec);
int fs_alloc_event_fd(void *obj, int type, int flags, int cloexec);
void *fs_get_event_object(int fd, int *type);

/** Close an open fd. */
int fs_close(int fd);

/** Read up to count bytes. Returns bytes read, 0 = EOF, -1 = error. */
int fs_read(int fd, void *buf, size_t count);

/** Write up to count bytes. Returns bytes written, -1 = error. */
int fs_write(int fd, const void *buf, size_t count);

/**
 * Reposition the file offset (64-bit, lseek off_t).
 * whence: SEEK_SET / SEEK_CUR / SEEK_END
 * Returns new absolute offset on success, -1 on error (or -errno).
 */
int64_t fs_seek(int fd, int64_t offset, int whence);

/**
 * Truncate/extend an open file to exactly length bytes.
 * Returns 0 on success, -1 on error.
 */
int fs_truncate(int fd, uint32_t length);

/**
 * Read the next directory entry from an open directory fd.
 * Returns 1 if an entry was returned, 0 at end-of-directory, -1 on error.
 */
int fs_readdir(int fd, dirent_t *dirent);

/**
 * Perform device-specific I/O control operation.
 * Returns 0 on success, device-specific value, or -1 on error.
 */
int fs_ioctl(int fd, uint32_t cmd, uint32_t arg);

/* -------------------------------------------------------------------------
 * Path-Based Operations
 * ------------------------------------------------------------------------- */

/** Create a directory. mode is passed to the FS driver (0 = default). */
int fs_mkdir(const char *path, uint32_t mode);

/** Remove an empty directory. */
int fs_rmdir(const char *path);

/** Delete a file. */
int fs_unlink(const char *path);
void xattr_remove_path(const char *path);
void xattr_rename_path(const char *old_path, const char *new_path);

/** Rename / move old_path to new_path (must be on the same filesystem). */
int fs_rename(const char *old_path, const char *new_path);

/** Get file / directory metadata. */
int fs_stat(const char *path, stat_t *st);
/* lstat: do not follow a final symbolic link. */
int fs_lstat(const char *path, stat_t *st);

/** Get metadata of an already-open file descriptor. */
int fs_fstat(int fd, stat_t *st);

/**
 * Check whether the calling process may access a path.
 * @param path Path to check
 * @param mask POSIX access bits: 4 = R_OK, 2 = W_OK, 1 = X_OK, 0 = F_OK
 * @return 0 on success (or the file does not exist: -ENOENT), -EACCES if
 *         the current euid/egid lacks the requested permissions, 0 for
 *         files with no known permission bits (mode==0), and always 0 for
 *         uid 0 (root bypasses permission checks).
 */
int fs_access_perm(const char *path, int mask);

/* -------------------------------------------------------------------------
 * Extended file operations (Phase B)
 * ------------------------------------------------------------------------- */

/** Duplicate oldfd to the lowest free fd >= minfd. Returns new fd. */
int fs_dup_min(int oldfd, int minfd, int cloexec);

/** Duplicate oldfd onto newfd (closing newfd first). Returns newfd. */
int fs_dup2_fd(int oldfd, int newfd, int cloexec);

/** Close every fd with FD_CLOEXEC set (called from exec). */
void fs_close_on_exec(void);

/** Non-blocking readiness poll for an fd. Returns POLL* mask. */
int fs_poll(int fd);

/** 1 if fd is a valid, open file descriptor. */
int fs_fd_valid(int fd);
int fs_get_path(int fd, char *out, size_t max);

/* Set the per-fd close-on-exec flag (pipe2 O_CLOEXEC). */
int fs_fd_set_cloexec(int fd);

/* Set O_NONBLOCK on the shared open-file description (pipe2 O_NONBLOCK). */
int fs_fd_set_nonblock(int fd);

/** Return 0/1 for the FD_CLOEXEC flag, or -1 if fd is invalid. */
int fs_get_cloexec(int fd);

/** Set/clear the FD_CLOEXEC flag. Returns 0 or -1. */
int fs_set_cloexec(int fd, int on);

/** Read at an explicit offset without changing the file offset. */
int fs_pread(int fd, void *buf, size_t count, uint32_t offset);

/* Reference-counted open_file helpers for VMAs.  A VMA holds its own
 * reference so an mmap survives close(fd) and fd-number reuse. */
open_file_t *fs_get_file(int fd);
open_file_t *fs_file_get(open_file_t *file);
void fs_file_put(open_file_t *file);
int fs_pread_file(open_file_t *file, void *buf, size_t count,
                  uint32_t offset);
int fs_pwrite_file(open_file_t *file, const void *buf, size_t count,
                   uint32_t offset);

/** Write at an explicit offset without changing the file offset. */
int fs_pwrite(int fd, const void *buf, size_t count, uint32_t offset);

/** Hard-link old_path to new_path. */
int fs_link(const char *old_path, const char *new_path);

/** Create new_path as a symlink to target. */
int fs_symlink(const char *target, const char *new_path);

/** Read the target of a symlink. Returns length, or -1. */
int fs_readlink(const char *path, char *buf, size_t bufsize);

/** Change permission bits of path. */
int fs_chmod(const char *path, uint32_t mode);

/** Change permission bits of an open fd. */
int fs_fchmod(int fd, uint32_t mode);

/** Create a device node. */
int fs_mknod(const char *path, uint32_t mode, uint32_t dev);

/** Set access + modification times of a path. */
int fs_utime(const char *path, uint64_t atime, uint64_t mtime);
int fs_futime(int fd, uint64_t atime, uint64_t mtime);
int fs_utime_ns(const char *path, uint64_t atime, uint32_t atime_nsec,
                uint64_t mtime, uint32_t mtime_nsec);
const char *fs_get_name(int fs_id);
int fs_file_punch_hole(open_file_t *file, uint32_t off, uint32_t len);
int fs_futime_ns(int fd, uint64_t atime, uint32_t atime_nsec,
                 uint64_t mtime, uint32_t mtime_nsec);

/** Change owner (uid/gid, -1 = unchanged) of a path. */
int fs_chown(const char *path, int uid, int gid);

/** Change owner of an open fd. */
int fs_fchown(int fd, int uid, int gid);

/** Get filesystem statistics for the fs containing path. */
int fs_statfs(const char *path, fs_statfs_t *buf);

/** Get filesystem statistics for an open fd. */
int fs_fstatfs(int fd, fs_statfs_t *buf);

/** Return the ops struct for a registered filesystem driver (or NULL). */
fs_ops_t *fs_get_ops(int fs_id);

/** Change working directory to an open directory fd. */
int fs_fchdir(int fd);

/** Close all fds in [first, last]. */
int fs_close_range(unsigned int first, unsigned int last);

/**
 * Wake all processes blocked in select()/poll() so they re-check fd
 * readiness.  Called by pipe I/O, the keyboard IRQ, and the PIT tick.
 */
void vfs_poll_wakeup(void);

/**
 * Map an open file's device memory (framebuffer, MMIO).
 * On success returns 0 and stores the physical base in *phys; the caller
 * creates a VM_IO VMA that maps those physical pages directly. Returns -1
 * when the file has no device mapping (regular files).
 */
int fs_mmap(int fd, uint32_t length, uint32_t *phys, uint32_t offset);

/* -------------------------------------------------------------------------
 * Mount table enumeration (used by /proc/mounts)
 * ------------------------------------------------------------------------- */

/* One row of the mount table, rendered for /proc/mounts. */
typedef struct {
    char m_device[MAX_PATH_LEN];   /* "hda1", "none", ... */
    char m_path[MAX_PATH_LEN];     /* mount point          */
    char m_fstype[MAX_FS_NAME];    /* "minix3", "devfs", ... */
} vfs_mount_info_t;

/* Enumerate mounted filesystems.  Call with index 0, 1, ...; returns 1 and
 * fills *info while a mount exists, 0 once the list is exhausted. */
int vfs_get_mount(int index, vfs_mount_info_t *info);

/* -------------------------------------------------------------------------
 * Working Directory (stored in task_struct.cwd)
 * ------------------------------------------------------------------------- */

/**
 * Change the current working directory.
 * The path must resolve to an existing directory.
 * Returns 0 on success, -1 on error.
 */
int fs_chdir(const char *path);

/**
 * Copy the current working directory path into buf (up to size bytes).
 * Returns buf on success, NULL on error (buffer too small, etc.).
 */
char *fs_getcwd(char *buf, size_t size);

/**
 * Change the calling process's root directory (chroot).
 * The path must resolve to an existing directory.
 * Returns 0 on success, or a negative errno.
 */
int fs_chroot(const char *path);

/* -------------------------------------------------------------------------
 * Advisory Locks (fs/locks.c)
 * ------------------------------------------------------------------------- */

/* Linux i386 struct flock64 (used with the F_GETLK64/F_SETLK64/F_SETLKW64
 * command values reached via fcntl64). */
struct flock64 {
    short  l_type;    /* F_RDLCK / F_WRLCK / F_UNLCK          */
    short  l_whence;  /* SEEK_SET / SEEK_CUR / SEEK_END       */
    int64_t l_start;  /* starting offset                       */
    int64_t l_len;    /* length (0 = to EOF)                   */
    int32_t l_pid;    /* owning pid                            */
};

/** flock(2): whole-file advisory lock on the open file description. */
int fs_flock(int fd, int op);

/** fcntl(2) F_GETLK / F_SETLK / F_SETLKW record-lock handling. */
int fs_fcntl_lock(int fd, int cmd, struct flock64 *user_flk);

/** Initialize the lock subsystem (called at boot). */
void locks_init(void);

/** Initialize the FIFO (named pipe) subsystem (called at boot). */
void fifo_init(void);

/**
 * Attach a FIFO pipe to a freshly opened open_file, applying POSIX open
 * side semantics (block until the matching side opens; O_NONBLOCK rules).
 * Returns 0 on success or a negative errno (caller closes file_private on
 * failure).
 */
int fifo_open_end(int fs_id, void *fs_private, uint32_t inode,
                  int flags, open_file_t *file);

/* -------------------------------------------------------------------------
 * Initialisation
 * ------------------------------------------------------------------------- */

void vfs_init(void);

#endif /* FS_H */