#include "fs/fs.h"
#include "fs/pipe.h"
#include "net/socket.h"
#include "kernel/sched.h"
#include "kernel/event.h"
#include "kernel/inotify.h"
#include "mm/slab.h"
#include "mm/pagecache.h"
#include "lib/printk.h"
#include "lib/string.h"
#include "errno.h"
#include <stdint.h>
#include <stddef.h>

extern void sock_unix_unlink(const char *path);
extern void sock_unix_rename(const char *old_path, const char *new_path);

/* =========================================================================
 * Internal Structures
 * ========================================================================= */

typedef struct {
    char      mount_path[MAX_PATH_LEN];
    int       fs_id;
    int       device_id;
    int       partition_id;
    void     *fs_private;
    int       in_use;
    unsigned long flags;   /* Linux MS_* mount flags (ro/nosuid/nodev/noexec) */
    uint32_t  ns_id;       /* mount namespace that created this mount */
    int       is_bind;     /* bind mount alias */
    char      bind_src[MAX_PATH_LEN]; /* resolved source for bind mount */
} mount_point_t;

typedef struct {
    uint32_t id;
    uint32_t parent;
    int      used;
} mnt_ns_entry_t;

typedef struct {
    uint32_t ns_id;
    char     path[MAX_PATH_LEN];
    int      used;
} mnt_hide_t;

#define MAX_MNT_NS 64
#define MAX_MNT_HIDES 64
static mount_point_t mount_table[MAX_MOUNT_POINTS];
static mnt_ns_entry_t mnt_ns_table[MAX_MNT_NS];
static mnt_hide_t     mnt_hides[MAX_MNT_HIDES];
static uint32_t       next_mnt_ns_id = 0x4D000001u;

uint32_t fs_mntns_create(uint32_t parent_ns)
{
    for (int i = 0; i < MAX_MNT_NS; i++) {
        if (!mnt_ns_table[i].used) {
            mnt_ns_table[i].used = 1;
            mnt_ns_table[i].id = next_mnt_ns_id++;
            mnt_ns_table[i].parent = parent_ns;
            return mnt_ns_table[i].id;
        }
    }
    return 0;
}

static int mnt_ns_distance(uint32_t entry_ns, uint32_t cur_ns)
{
    if (entry_ns == 0 || entry_ns == cur_ns)
        return entry_ns == 0 ? 1000 : 0;
    uint32_t ns = cur_ns;
    for (int depth = 1; depth < 128; depth++) {
        uint32_t parent = 0;
        int found = 0;
        for (int i = 0; i < MAX_MNT_NS; i++) {
            if (mnt_ns_table[i].used && mnt_ns_table[i].id == ns) {
                parent = mnt_ns_table[i].parent;
                found = 1;
                break;
            }
        }
        if (!found || parent == 0 || parent == ns)
            return -1;
        if (parent == entry_ns)
            return depth;
        ns = parent;
    }
    return -1;
}

static int mnt_hidden_in_chain(uint32_t cur_ns, const char *path)
{
    uint32_t ns = cur_ns;
    for (int depth = 0; depth < 128; depth++) {
        for (int h = 0; h < MAX_MNT_HIDES; h++) {
            if (mnt_hides[h].used && mnt_hides[h].ns_id == ns &&
                strcmp(mnt_hides[h].path, path) == 0)
                return 1;
        }
        uint32_t parent = 0;
        int found = 0;
        for (int i = 0; i < MAX_MNT_NS; i++) {
            if (mnt_ns_table[i].used && mnt_ns_table[i].id == ns) {
                parent = mnt_ns_table[i].parent;
                found = 1;
                break;
            }
        }
        if (!found || parent == 0 || parent == ns)
            break;
        ns = parent;
    }
    return 0;
}

static uint32_t current_mnt_ns(void)
{
    return (current && current->ns) ? current->ns->mnt_ns : 0;
}

static int mnt_entry_visible(int idx, uint32_t cur_ns)
{
    if (idx < 0 || idx >= MAX_MOUNT_POINTS || !mount_table[idx].in_use)
        return 0;
    uint32_t ens = mount_table[idx].ns_id;
    if (mnt_ns_distance(ens, cur_ns) < 0)
        return 0;
    if (ens != 0 && ens != cur_ns &&
        mnt_hidden_in_chain(cur_ns, mount_table[idx].mount_path))
        return 0;
    return 1;
}

typedef struct {
    char     fs_name[MAX_FS_NAME];
    fs_ops_t ops;
    int      flags;    /* FS_FLAG_* */
    int      in_use;
} fs_driver_t;

/* =========================================================================
 * Global State
 * ========================================================================= */

static fs_driver_t   fs_drivers[MAX_MOUNT_POINTS];

/* Wait queue for select()/poll(): any fd-state change (pipe I/O, keyboard
 * IRQ, PIT tick) wakes it so selectors re-check readiness. */
wait_queue_head_t select_wq;

/* =========================================================================
 * Path Resolution
 *
 * resolve_path: build an absolute, normalised path from cwd + input.
 *   - If input starts with '/' use it directly.
 *   - Otherwise prepend current->fs->cwd.
 *   - Collapse "." and ".." components.
 *   - Result is written into out[0..size-1] (NUL-terminated).
 *   - Returns 0 on success, -1 if the result exceeds size.
 * ========================================================================= */

static int resolve_path(const char *input, char *out, size_t size)
{
    char tmp[MAX_PATH_LEN];
    int  tlen = 0;

    /* The current process's chroot root (default "/"). */
    const char *root = current->fs->root;
    if (root[0] == '\0') root = "/";
    int rootlen = (int)strlen(root);

    /* Build raw absolute path in tmp */
    if (input[0] == '/') {
        /* Absolute: prefix with the chroot root. */
        if (rootlen > 1) {
            /* e.g. root="/jail", input="/etc" -> "/jail/etc" */
            int inlen = (int)strlen(input);
            /* Bounds check BEFORE copying: the old code concatenated first
             * and checked afterwards, overflowing tmp[] for long chroot
             * paths. */
            if (rootlen + inlen + 1 > MAX_PATH_LEN)
                return -1;
            if (strcmp(input, "/") == 0) {
                memcpy(tmp, root, (size_t)rootlen + 1);
            } else {
                memcpy(tmp, root, (size_t)rootlen);
                memcpy(tmp + rootlen, input, (size_t)inlen + 1);
            }
        } else {
            tlen = strlen(input);
            if (tlen >= MAX_PATH_LEN) return -1;
            strcpy(tmp, input);
        }
        tlen = (int)strlen(tmp);
    } else {
        /* Relative – prepend cwd */
        int cwdlen = strlen(current->fs->cwd);
        int inlen  = strlen(input);
        if (cwdlen + 1 + inlen + 1 >= MAX_PATH_LEN) return -1;

        strcpy(tmp, current->fs->cwd);
        tlen = cwdlen;
        /* Ensure separator */
        if (tlen > 0 && tmp[tlen - 1] != '/') {
            tmp[tlen++] = '/';
            tmp[tlen]   = '\0';
        }
        strcpy(tmp + tlen, input);
        tlen += inlen;
    }

    /* Normalise: process components into out using a simple stack approach.
     * We re-use out as the output buffer, writing component by component. */
    char *dst = out;
    char *end = out + size - 1;  /* reserve space for NUL */
    const char *p = tmp;

    /* Always start with '/' */
    if (dst >= end) return -1;
    *dst++ = '/';

    /* ".." may not escape the chroot root.  The root is a prefix of the
     * resolved path only when the path is under it (paths referring to a
     * cwd left outside a chroot keep "/" as their clamp, matching Linux's
     * "confused cwd" behaviour). */
    int boundary = 1;   /* at minimum the real "/" */
    if (strncmp(tmp, root, (size_t)rootlen) == 0)
        boundary = rootlen;

    /* Track output stack (each component starts at a saved position) */
    /* Simple in-place approach: scan components, handle . and .. */
    while (*p) {
        /* Skip slashes */
        while (*p == '/') p++;
        if (!*p) break;

        /* Find end of component */
        const char *comp_start = p;
        while (*p && *p != '/') p++;
        int comp_len = (int)(p - comp_start);

        if (comp_len == 1 && comp_start[0] == '.') {
            /* Current dir – skip */
            continue;
        }

        if (comp_len == 2 && comp_start[0] == '.' && comp_start[1] == '.') {
            /* Parent dir – remove last component from out, but never
             * above the chroot boundary. */
            if (dst > out + boundary) {
                dst--;  /* step over the '/' we added */
                /* Find start of previous component */
                while (dst > out + boundary && *(dst - 1) != '/')
                    dst--;
            }
            continue;
        }

        /* Regular component – append "/component" (the leading '/' is
         * already in out from initialisation or a previous component) */
        if (dst > out + 1) {
            /* Add separator (not needed for first component after root '/') */
            if (*(dst - 1) != '/') {
                if (dst >= end) return -1;
                *dst++ = '/';
            }
        }
        if (dst + comp_len > end) return -1;
        memcpy(dst, comp_start, comp_len);
        dst += comp_len;
    }

    *dst = '\0';

    /* Ensure at minimum "/" */
    if (dst == out) {
        if (size < 2) return -1;
        out[0] = '/';
        out[1] = '\0';
    }

    return 0;
}

/* =========================================================================
 * Open File Management (with reference counting)
 * ========================================================================= */

static open_file_t *alloc_open_file(int fs_id, void *fs_priv, 
                                     void *file_priv, int flags)
{
    open_file_t *file = (open_file_t *)kalloc(sizeof(open_file_t));
    if (!file) return NULL;

    file->fs_id        = fs_id;
    file->fs_private   = fs_priv;
    file->file_private = file_priv;
    file->offset       = 0;
    file->flags        = flags;
    file->owner        = 0;
    file->refcount     = 1;
    file->pipe         = NULL;   /* not a pipe end unless fs_pipe sets it */
    file->socket       = NULL;
    file->event        = NULL;
    file->event_type   = 0;
    file->flock_type   = 0;
    file->flock_owner  = 0;
    INIT_LIST_HEAD(&file->locks);

    return file;
}

static void open_file_put(open_file_t *file)
{
    if (!file) return;

    file->refcount--;
    if (file->refcount == 0) {
        /* Last reference - actually close the file */
        extern void locks_release_file(open_file_t *file);
        locks_release_file(file);
        if (file->event) {
            event_close_obj(file->event, file->event_type);
        } else if (file->socket) {
            sock_close(file->socket);
        } else if (file->pipe) {
            /* Pipe end: release our side; pipe frees itself when both
             * ends are gone.  FIFO ends may be O_RDWR (both). */
            int accmode = file->flags & O_ACCMODE;
            if (accmode == O_RDWR) {
                pipe_write_release(file->pipe);
                pipe_read_release(file->pipe);
            } else if (accmode == O_WRONLY) {
                pipe_write_release(file->pipe);
            } else {
                pipe_read_release(file->pipe);
            }
            /* FIFO ends still hold the on-disk inode handle. */
            if (file->is_fifo && fs_drivers[file->fs_id].ops.close) {
                fs_drivers[file->fs_id].ops.close(file->file_private);
            }
        } else if (fs_drivers[file->fs_id].ops.close) {
            fs_drivers[file->fs_id].ops.close(file->file_private);
        }
        kfree(file);
    }
}

/* =========================================================================
 * File Descriptor Entry Management
 * ========================================================================= */

static int alloc_fd_number(void);
static fd_entry_t *find_fd_entry(int fd);

static fd_entry_t *alloc_fd_entry(open_file_t *file)
{
    /* Enforce RLIMIT_NOFILE. */
    if (current->rlimit_cur[RLIMIT_NOFILE] != RLIM_INFINITY) {
        int n = 0;
        fd_entry_t *e;
        list_for_each_entry(e, &current->files->list, node) n++;
        if (n >= (int)current->rlimit_cur[RLIMIT_NOFILE])
            return NULL;
    }

    fd_entry_t *fde = (fd_entry_t *)kalloc(sizeof(fd_entry_t));
    if (!fde) return NULL;

    fde->fd      = alloc_fd_number();
    fde->file    = file;
    fde->cloexec = 0;

    list_add_tail(&fde->node, &current->files->list);
    return fde;
}

/* Linux always hands out the lowest available descriptor. */
static int alloc_fd_number(void)
{
    for (int fd = 0; ; fd++) {
        if (!find_fd_entry(fd))
            return fd;
    }
}

static fd_entry_t *find_fd_entry(int fd)
{
    fd_entry_t *fde;
    list_for_each_entry(fde, &current->files->list, node) {
        if (fde->fd == fd) return fde;
    }
    return NULL;
}

open_file_t *fs_file_get(open_file_t *file)
{
    if (file)
        file->refcount++;
    return file;
}

void fs_file_put(open_file_t *file)
{
    open_file_put(file);
}

int fs_fd_get_flags(int fd)
{
    fd_entry_t *fde = find_fd_entry(fd);
    if (!fde || !fde->file)
        return -1;
    return fde->file->flags;
}

open_file_t *fs_get_file(int fd)
{
    fd_entry_t *fde = find_fd_entry(fd);
    if (!fde || !fde->file)
        return NULL;
    return fs_file_get(fde->file);
}

static int fs_file_io_at(open_file_t *file, void *buf, size_t count,
                         uint32_t offset, int write_op)
{
    if (!file || file->pipe)
        return -1;
    fs_ops_t *ops = &fs_drivers[file->fs_id].ops;
    if (!ops->seek || (write_op ? !ops->write : !ops->read))
        return -1;

    int64_t saved = file->offset;
    int64_t new_offset = 0;
    if (ops->seek(file->file_private, (int64_t)offset, SEEK_SET,
                  &new_offset) != 0)
        return -1;

    int n = write_op ? ops->write(file->file_private, buf, count)
                     : ops->read(file->file_private, buf, count);

    int64_t restore_off = 0;
    ops->seek(file->file_private, saved, SEEK_SET, &restore_off);
    file->offset = saved;
    return n;
}

int fs_pread_file(open_file_t *file, void *buf, size_t count, uint32_t offset)
{
    return fs_file_io_at(file, buf, count, offset, 0);
}

int fs_pwrite_file(open_file_t *file, const void *buf, size_t count,
                   uint32_t offset)
{
    return fs_file_io_at(file, (void *)buf, count, offset, 1);
}

static void free_fd_entry(int fd)
{
    fd_entry_t *fde;
    list_for_each_entry(fde, &current->files->list, node) {
        if (fde->fd == fd) {
            list_del(&fde->node);
            kfree(fde);
            return;
        }
    }
}

/* =========================================================================
 * Mount Point Helpers
 * ========================================================================= */

static int find_fs_driver(const char *fs_name)
{
    for (int i = 0; i < MAX_MOUNT_POINTS; i++) {
        if (fs_drivers[i].in_use &&
            strcmp(fs_drivers[i].fs_name, fs_name) == 0)
            return i;
    }
    return -1;
}

/* Find best (longest-prefix) mount point for abs_path.
 * Sets *match_len to the length of the matched prefix.
 * Returns NULL if no mount point matches. */
static mount_point_t *find_mount_point(const char *abs_path, int *match_len)
{
    mount_point_t *best = NULL;
    int            best_len = 0;
    int            best_dist = 100000;
    uint32_t       cur_ns = current_mnt_ns();

    for (int i = 0; i < MAX_MOUNT_POINTS; i++) {
        if (!mnt_entry_visible(i, cur_ns)) continue;
        int dist = mnt_ns_distance(mount_table[i].ns_id, cur_ns);

        int mlen = strlen(mount_table[i].mount_path);

        /* Root "/" matches everything */
        if (mlen == 1 && mount_table[i].mount_path[0] == '/') {
            if (mlen > best_len || (mlen == best_len && dist < best_dist)) {
                best_len = mlen; best = &mount_table[i]; best_dist = dist;
            }
            continue;
        }

        if (strncmp(abs_path, mount_table[i].mount_path, mlen) == 0) {
            if (abs_path[mlen] == '\0' || abs_path[mlen] == '/') {
                if (mlen > best_len || (mlen == best_len && dist < best_dist)) {
                    best_len = mlen; best = &mount_table[i]; best_dist = dist;
                }
            }
        }
    }

    if (match_len) *match_len = best_len;
    return best;
}

/* Given an absolute path, resolve its mount point and compute the
 * path relative to that mount point's root.  Bind mounts translate through
 * their source path; translated relative paths use per-task scratch slots
 * so two concurrent resolutions (rename) do not alias. */
static mount_point_t *resolve_mount(const char *abs_path,
                                    const char **rel_path)
{
    char translated[MAX_PATH_LEN];
    const char *cur = abs_path;
    int match_len = 0;
    mount_point_t *mp = NULL;
    for (int hops = 0; hops < 4; hops++) {
        mp = find_mount_point(cur, &match_len);
        if (!mp) return NULL;
        if (!mp->is_bind) break;
        const char *suffix = cur + match_len;
        size_t sl = strlen(mp->bind_src);
        size_t xl = strlen(suffix);
        if (sl + xl + 1 >= sizeof(translated)) return NULL;
        memcpy(translated, mp->bind_src, sl);
        memcpy(translated + sl, suffix, xl + 1);
        cur = translated;
    }
    const char *rp = cur + match_len;
    if (mp && mp->is_bind && cur == translated) {
        /* nested bind not fully resolved: locate real mount below */
        int ml2 = 0;
        mount_point_t *real = find_mount_point(cur, &ml2);
        if (real && !real->is_bind) { mp = real; rp = cur + ml2; }
    }
    if (cur == translated) {
        if (!current) return NULL;
        int slot = current->path_scratch_slot++ & 7;
        strncpy(current->path_scratch[slot], rp, 255);
        current->path_scratch[slot][255] = 0;
        rp = current->path_scratch[slot];
    }
    if (*rp == '\0') rp = "/";
    *rel_path = rp;
    return mp;
}

#define VFS_MS_RDONLY 1UL
#define VFS_MS_NOSUID 2UL
#define VFS_MS_NODEV  4UL
#define VFS_MS_NOEXEC 8UL

/* Linux MS_* mount flags for a resolved absolute path. */
static unsigned long vfs_msflags_abs(const char *abs)
{
    const char *rel;
    mount_point_t *mp = resolve_mount(abs, &rel);
    return mp ? mp->flags : 0;
}

int fs_mount_flags_for(const char *path)
{
    char abs[MAX_PATH_LEN];
    if (!path || resolve_path(path, abs, sizeof(abs)) != 0)
        return 0;
    return (int)vfs_msflags_abs(abs);
}

/* Resolve symbolic links in an already-normalised absolute path.
 * follow_final: follow a symlink in the last component (stat/open style) or
 * stop at it (lstat/unlink/readlink style).  Intermediate symlinks are
 * always followed.  Absolute link targets are anchored at the process
 * chroot via resolve_path(); a 40-link limit returns -ELOOP. */
static int vfs_stat_abs(const char *abs, stat_t *st);
static int vfs_resolve_links(char *abs, size_t sz, int follow_final)
{
    for (int depth = 0; depth < 40; depth++) {
        char cur[MAX_PATH_LEN];
        size_t clen = strlen(abs);
        if (clen >= sizeof(cur)) return -ENAMETOOLONG;
        memcpy(cur, abs, clen + 1);
        int replaced = 0;
        size_t pos = 1;
        while (pos <= clen) {
            size_t next = pos;
            while (next < clen && cur[next] != '/') next++;
            if (next > pos) {
                char prefix[MAX_PATH_LEN];
                if (next >= sizeof(prefix)) return -ENAMETOOLONG;
                memcpy(prefix, cur, next);
                prefix[next] = '\0';
                stat_t st;
                if (vfs_stat_abs(prefix, &st) < 0)
                    break;                  /* nonexistent component */
                if (st.type == DT_SYMLINK) {
                    int is_final = (next == clen);
                    if (is_final && !follow_final)
                        return 0;
                    const char *rel;
                    mount_point_t *mp = resolve_mount(prefix, &rel);
                    if (!mp || !fs_drivers[mp->fs_id].ops.readlink)
                        return -ELOOP;
                    char target[MAX_PATH_LEN];
                    int n = fs_drivers[mp->fs_id].ops.readlink(
                        mp->fs_private, rel, target, sizeof(target) - 1);
                    if (n < 0) return -ELOOP;
                    if ((size_t)n >= sizeof(target)) n = sizeof(target) - 1;
                    target[n] = '\0';
                    if (n == 0) return -ENOENT;

                    char joined[MAX_PATH_LEN * 2];
                    size_t jl = 0;
                    const char *base;
                    char dirbuf[MAX_PATH_LEN];
                    if (target[0] == '/') {
                        base = "";
                    } else {
                        /* dirname(prefix) */
                        char *sl = strrchr(prefix, '/');
                        if (!sl || sl == prefix) {
                            strcpy(dirbuf, "/");
                        } else {
                            size_t dl = (size_t)(sl - prefix);
                            if (dl >= sizeof(dirbuf)) return -ENAMETOOLONG;
                            memcpy(dirbuf, prefix, dl);
                            dirbuf[dl] = '\0';
                        }
                        base = dirbuf;
                    }
                    size_t bl = strlen(base), tl = (size_t)n;
                    size_t sl2 = clen - next;   /* suffix starting at '/' or 0 */
                    if (bl + tl + sl2 + 4 >= sizeof(joined))
                        return -ENAMETOOLONG;
                    if (bl) { memcpy(joined, base, bl); jl = bl; }
                    if (jl == 0 || joined[jl - 1] != '/') joined[jl++] = '/';
                    memcpy(joined + jl, target, tl); jl += tl;
                    if (sl2) { memcpy(joined + jl, cur + next, sl2); jl += sl2; }
                    joined[jl] = '\0';
                    if (resolve_path(joined, abs, sz) != 0)
                        return -ENAMETOOLONG;
                    replaced = 1;
                    break;
                }
            }
            if (next >= clen) break;
            pos = next + 1;
        }
        if (!replaced)
            return 0;
    }
    return -ELOOP;
}


/* =========================================================================
 * POSIX discretionary access control
 *
 * Credentials used for filesystem checks are fsuid/fsgid and the
 * supplementary group list (not euid; setfsuid exists for that reason).
 * Root (fsuid 0) bypasses read/write checks, but executing a regular file
 * still requires at least one execute bit (Linux semantics).
 * ========================================================================= */

#define VFS_S_ISUID 04000
#define VFS_S_ISGID 02000
#define VFS_S_ISVTX 01000

static int vfs_cred_in_group(uint32_t gid)
{
    if (current->fsgid == gid)
        return 1;
    if (current->egid == gid)
        return 1;
    if (current->gid == gid)
        return 1;
    for (uint32_t i = 0; i < current->ngroups && i < 16; i++) {
        if (current->groups[i] == gid)
            return 1;
    }
    return 0;
}

/* Look up an absolute (already chroot-resolved) path.  Returns 0 / -ENOENT. */
static int vfs_stat_abs(const char *abs, stat_t *st)
{
    const char *rel;
    mount_point_t *mp = resolve_mount(abs, &rel);
    if (!mp)
        return -1;
    int fs_id = mp->fs_id;
    if (!fs_drivers[fs_id].ops.stat)
        return -1;
    return fs_drivers[fs_id].ops.stat(mp->fs_private, rel, st);
}


/* Filesystem DAC capability helper.  Legacy root tasks (no explicit capset)
 * derive DAC privileges from fsuid==0 so setfsuid() still confines file
 * access; tasks that used capset() are governed by their effective caps. */
static int vfs_has_cap(int cap)
{
    if (!current) return 0;
    if (current->caps_set) return task_capable(current, cap);
    return current->fsuid == 0;
}

/* mask: bit 0 = execute/search, bit 1 = write, bit 2 = read. */
static int vfs_perm_check(const stat_t *st, int mask)
{
    if (mask == 0)
        return 0;
    if (vfs_has_cap(CAP_DAC_OVERRIDE)) {
        if ((mask & 1) && st->type != DT_DIR &&
            (st->mode & 0111) == 0)
            return -EACCES;      /* cannot execute a no-exec file */
        return 0;
    }
    if (vfs_has_cap(CAP_DAC_READ_SEARCH) && !(mask & 2))
        return 0;                /* read/search bypass (not write) */
    int shift;
    if (current->fsuid == st->uid)
        shift = 6;
    else if (vfs_cred_in_group(st->gid))
        shift = 3;
    else
        shift = 0;
    int bits = (int)((st->mode >> shift) & 7);
    if ((mask & 4) && !(bits & 4))
        return -EACCES;
    if ((mask & 2) && !(bits & 2))
        return -EACCES;
    if ((mask & 1) && !(bits & 1))
        return -EACCES;
    return 0;
}

/* Check execute/search (X) permission on every directory component of abs.
 * Chroot-relative abs paths are already normalised by resolve_path(). */
static int vfs_check_search(const char *abs)
{
    char prefix[MAX_PATH_LEN];
    size_t n = strlen(abs);
    if (n == 0 || n >= sizeof(prefix))
        return -ENAMETOOLONG;
    for (size_t i = 1; i < n; i++) {
        if (abs[i] != '/')
            continue;
        memcpy(prefix, abs, i);
        prefix[i] = '\0';
        stat_t dst;
        if (vfs_stat_abs(prefix, &dst) < 0)
            return -ENOENT;
        if (dst.type != DT_DIR)
            return -ENOTDIR;
        int r = vfs_perm_check(&dst, 1);
        if (r < 0)
            return r;
    }
    return 0;
}

/* Split an absolute path into its parent directory (in abs) and leaf (in leaf).
 * Returns -1 for the root directory itself. */
static int vfs_split_parent(const char *abs, char *parent, size_t psz,
                            char *leaf, size_t lsz)
{
    const char *slash = strrchr(abs, '/');
    if (!slash || slash[1] == '\0')
        return -1;
    if (slash == abs) {                 /* "/foo": parent is "/" */
        if (psz < 2 || strlen(abs + 1) >= lsz)
            return -1;
        strcpy(parent, "/");
        strcpy(leaf, abs + 1);
        return 0;
    }
    size_t plen = (size_t)(slash - abs);
    if (plen >= psz || strlen(slash + 1) >= lsz)
        return -1;
    memcpy(parent, abs, plen);
    parent[plen] = '\0';
    strcpy(leaf, slash + 1);
    return 0;
}

/* Check W|X permission on the parent directory of abs.  If sticky is set,
 * additionally require that the caller owns the directory or the victim
 * (sticky-bit deletion rules). */
static int vfs_check_parent(const char *abs, int mask, const stat_t *victim)
{
    char parent[MAX_PATH_LEN];
    char leaf[256];
    stat_t pst;
    if (vfs_split_parent(abs, parent, sizeof(parent), leaf, sizeof(leaf)) < 0)
        return -EACCES;
    if (vfs_msflags_abs(abs) & VFS_MS_RDONLY)
        return -EROFS;
    if (vfs_stat_abs(parent, &pst) < 0)
        return -ENOENT;
    if (pst.type != DT_DIR)
        return -ENOTDIR;
    int r = vfs_perm_check(&pst, mask);
    if (r < 0)
        return r;
    if (victim && (pst.mode & VFS_S_ISVTX) &&
        !vfs_has_cap(CAP_FOWNER) &&
        current->fsuid != pst.uid && current->fsuid != victim->uid)
        return -EPERM;
    return 0;
}

/* Give a freshly created object to the creating fsuid/fsgid. */
static void vfs_assign_owner(mount_point_t *mp, const char *rel)
{
    fs_ops_t *ops = &fs_drivers[mp->fs_id].ops;
    if (!ops->chown)
        return;
    if (current->fsuid == 0 && current->fsgid == 0)
        return;
    (void)ops->chown(mp->fs_private, rel, (int)current->fsuid,
                     (int)current->fsgid);
}

/* =========================================================================
 * Filesystem Registration
 * ========================================================================= */

int register_filesystem(const char *fs_name, fs_ops_t *ops)
{
    if (!fs_name || !ops) return -1;

    for (int i = 0; i < MAX_MOUNT_POINTS; i++) {
        if (!fs_drivers[i].in_use) {
            strcpy(fs_drivers[i].fs_name, fs_name);
            fs_drivers[i].ops    = *ops;
            fs_drivers[i].flags  = 0;
            fs_drivers[i].in_use = 1;
            return i;
        }
    }
    return -1;
}

int register_pseudo_filesystem(const char *fs_name, fs_ops_t *ops)
{
    int id = register_filesystem(fs_name, ops);
    if (id >= 0)
        fs_drivers[id].flags |= FS_FLAG_PSEUDO;
    return id;
}

int fs_is_pseudo_fs(const char *fs_name)
{
    for (int i = 0; i < MAX_MOUNT_POINTS; i++) {
        if (fs_drivers[i].in_use &&
            strcmp(fs_drivers[i].fs_name, fs_name) == 0) {
            return (fs_drivers[i].flags & FS_FLAG_PSEUDO) ? 1 : 0;
        }
    }
    return -1;
}

int fs_probe_volume(int device_id, int partition_id,
                    fs_volume_info_t *info)
{
    if (!info)
        return -1;
    for (int i = 0; i < MAX_MOUNT_POINTS; i++) {
        if (!fs_drivers[i].in_use ||
            (fs_drivers[i].flags & FS_FLAG_PSEUDO) ||
            !fs_drivers[i].ops.probe)
            continue;
        memset(info, 0, sizeof(*info));
        strncpy(info->fstype, fs_drivers[i].fs_name,
                sizeof(info->fstype) - 1);
        if (fs_drivers[i].ops.probe(device_id, partition_id, info) == 0)
            return 0;
    }
    memset(info, 0, sizeof(*info));
    return -1;
}

/* Internal: find exact mount slot by its canonical (global) path. */
static mount_point_t *mount_table_find(const char *global_path)
{
    if (!global_path) return NULL;
    mount_point_t *best = NULL;
    int best_dist = 100000;
    uint32_t cur_ns = current_mnt_ns();
    for (int i = 0; i < MAX_MOUNT_POINTS; i++) {
        if (!mnt_entry_visible(i, cur_ns) ||
            strcmp(mount_table[i].mount_path, global_path) != 0)
            continue;
        int dist = mnt_ns_distance(mount_table[i].ns_id, cur_ns);
        if (dist < best_dist) { best = &mount_table[i]; best_dist = dist; }
    }
    return best;
}

int fs_is_mounted(const char *mount_path)
{
    char abs[MAX_PATH_LEN];
    if (!mount_path) return 0;
    if (resolve_path(mount_path, abs, sizeof(abs)) != 0) return 0;
    return mount_table_find(abs) != NULL;
}

/* =========================================================================
 * Mount Management
 * ========================================================================= */

int fs_mount_ex(int device_id, int partition_id,
                const char *fs_type, const char *mount_path,
                unsigned long flags)
{
    char abs[MAX_PATH_LEN];
    if (!fs_type || !mount_path) return -1;

    /* Mount paths are stored in the kernel's global namespace.  Convert the
     * caller's path through its chroot/cwd first so a mount inside a chroot
     * (e.g. "/boot" after chroot("/mnt")) lands at the right global path
     * ("/mnt/boot") and lookups via resolve_mount see it. */
    if (resolve_path(mount_path, abs, sizeof(abs)) != 0)
        return -1;

    /* A filesystem is already mounted here in this mount namespace.  A
     * child namespace may shadow an ancestor namespace's mount. */
    mount_point_t *existing = mount_table_find(abs);
    uint32_t cur_ns = current_mnt_ns();
    if (existing && existing->ns_id == cur_ns) return -1;

    int fs_id = find_fs_driver(fs_type);
    if (fs_id < 0) {
        printk("[VFS] Unknown filesystem type: %s\n", fs_type);
        return -1;
    }

    int slot = -1;
    for (int i = 0; i < MAX_MOUNT_POINTS; i++) {
        if (!mount_table[i].in_use) { slot = i; break; }
    }
    if (slot < 0) { printk("[VFS] No free mount slots\n"); return -1; }

    void *fs_private = NULL;
    if (fs_drivers[fs_id].ops.mount) {
        if (fs_drivers[fs_id].ops.mount(device_id, partition_id,
                                        &fs_private) != 0) {
            printk("[VFS] Filesystem mount failed\n");
            return -1;
        }
    }

    strcpy(mount_table[slot].mount_path, abs);
    mount_table[slot].fs_id        = fs_id;
    mount_table[slot].device_id    = device_id;
    mount_table[slot].partition_id = partition_id;
    mount_table[slot].fs_private   = fs_private;
    mount_table[slot].in_use       = 1;
    mount_table[slot].flags        = flags;
    mount_table[slot].ns_id        = cur_ns;
    for (int h = 0; h < MAX_MNT_HIDES; h++) {
        if (mnt_hides[h].used && mnt_hides[h].ns_id == cur_ns &&
            strcmp(mnt_hides[h].path, abs) == 0)
            mnt_hides[h].used = 0;
    }

    printk("[VFS] Mounted %s (dev %d, part %d) at %s\n",
           fs_type, device_id, partition_id, abs);
    return 0;
}

int fs_bind_mount(const char *source, const char *target)
{
    char srcabs[MAX_PATH_LEN], dstabs[MAX_PATH_LEN];
    if (!source || !target) return -EINVAL;
    if (resolve_path(source, srcabs, sizeof(srcabs)) != 0) return -EINVAL;
    if (resolve_path(target, dstabs, sizeof(dstabs)) != 0) return -EINVAL;

    /* Target must exist and be a directory in the current mount namespace. */
    const char *rrel = NULL;
    mount_point_t *dmp = resolve_mount(dstabs, &rrel);
    if (!dmp) return -ENOENT;
    stat_t st;
    if (fs_drivers[dmp->fs_id].ops.stat &&
        fs_drivers[dmp->fs_id].ops.stat(dmp->fs_private, rrel, &st) != 0)
        return -ENOENT;
    if (st.type != DT_DIR) return -ENOTDIR;

    /* Resolve the source to its real mount and canonical absolute path. */
    const char *srel = NULL;
    mount_point_t *smp = resolve_mount(srcabs, &srel);
    if (!smp) return -ENOENT;
    char realsrc[MAX_PATH_LEN];
    {
        size_t mpl = strlen(smp->mount_path), srl = strlen(srel);
        if (srl == 1 && srel[0] == '/') {
            strncpy(realsrc, smp->mount_path, sizeof(realsrc) - 1);
            realsrc[sizeof(realsrc) - 1] = 0;
        } else if (srel[0] == '/') {
            if (mpl + srl + 1 > sizeof(realsrc)) return -ENAMETOOLONG;
            memcpy(realsrc, smp->mount_path, mpl);
            memcpy(realsrc + mpl, srel, srl + 1);
        } else {
            if (mpl + 1 + srl + 1 > sizeof(realsrc)) return -ENAMETOOLONG;
            memcpy(realsrc, smp->mount_path, mpl);
            realsrc[mpl] = '/';
            memcpy(realsrc + mpl + 1, srel, srl + 1);
        }
    }

    uint32_t cur_ns = current_mnt_ns();
    mount_point_t *existing = mount_table_find(dstabs);
    if (existing && existing->ns_id == cur_ns) return -EBUSY;

    int slot = -1;
    for (int i = 0; i < MAX_MOUNT_POINTS; i++)
        if (!mount_table[i].in_use) { slot = i; break; }
    if (slot < 0) return -ENOSPC;
    mount_point_t *m = &mount_table[slot];
    memset(m, 0, sizeof(*m));
    strcpy(m->mount_path, dstabs);
    strncpy(m->bind_src, realsrc, sizeof(m->bind_src) - 1);
    m->is_bind = 1;
    m->in_use = 1;
    m->ns_id = cur_ns;
    m->fs_id = smp->fs_id;
    m->device_id = smp->device_id;
    m->partition_id = smp->partition_id;
    m->flags = smp->flags;
    for (int h = 0; h < MAX_MNT_HIDES; h++)
        if (mnt_hides[h].used && mnt_hides[h].ns_id == cur_ns &&
            strcmp(mnt_hides[h].path, dstabs) == 0)
            mnt_hides[h].used = 0;
    printk("[VFS] Bind-mounted %s at %s\n", realsrc, dstabs);
    return 0;
}

int fs_mount(int device_id, int partition_id,
             const char *fs_type, const char *mount_path)
{
    return fs_mount_ex(device_id, partition_id, fs_type, mount_path, 0);
}

int fs_unmount(const char *mount_path)
{
    char abs[MAX_PATH_LEN];
    const char *root;

    if (!mount_path) return -1;
    if (resolve_path(mount_path, abs, sizeof(abs)) != 0)
        return -1;

    /* Never unmount the caller's chroot root or any mount that contains it
     * (e.g. the disk root mounted at /mnt after chroot("/mnt"), or the
     * initramfs at /).  Tearing those down would destroy the live root. */
    root = current->fs->root;
    if (root[0] == '\0') root = "/";
    {
        size_t abslen = strlen(abs);
        /* abs is the chroot root itself or an ancestor of it: the chroot
         * root starts with abs followed by '/' or NUL. */
        int protects_root =
            (strncmp(abs, root, abslen) == 0 &&
             (root[abslen] == '\0' || root[abslen] == '/')) ||
            strcmp(abs, "/") == 0;
        if (protects_root) {
            printk("[VFS] refusing to unmount root/ancestor %s\n", abs);
            return -1;
        }
    }

    mount_point_t *mp = mount_table_find(abs);
    if (!mp) return -1;
    uint32_t cur_ns = current_mnt_ns();
    if (mp->ns_id == cur_ns) {
        int fs_id = mp->fs_id;
        if (!mp->is_bind && fs_drivers[fs_id].ops.unmount)
            fs_drivers[fs_id].ops.unmount(mp->fs_private);
        mp->in_use     = 0;
        mp->fs_private = NULL;
        printk("[VFS] Unmounted %s\n", abs);
        return 0;
    }
    /* An ancestor namespace's mount: hide it only in this namespace. */
    int slot = -1;
    for (int h = 0; h < MAX_MNT_HIDES; h++) {
        if (mnt_hides[h].used && mnt_hides[h].ns_id == cur_ns &&
            strcmp(mnt_hides[h].path, abs) == 0)
            return 0;
        if (!mnt_hides[h].used && slot < 0) slot = h;
    }
    if (slot < 0) return -1;
    mnt_hides[slot].used = 1;
    mnt_hides[slot].ns_id = cur_ns;
    strncpy(mnt_hides[slot].path, abs, MAX_PATH_LEN - 1);
    mnt_hides[slot].path[MAX_PATH_LEN - 1] = '\0';
    printk("[VFS] Detached %s in mount namespace\n", abs);
    return 0;
}

/* =========================================================================
 * File Operations
 * ========================================================================= */

static int fs_open_impl(const char *path, int flags, uint32_t mode,
                        stat_t *exec_st, int is_exec)
{
    if (!path) return -1;

    /* Check the descriptor limit before touching the filesystem: Linux
     * returns EMFILE and does not create/open the file. */
    if (current->rlimit_cur[RLIMIT_NOFILE] != RLIM_INFINITY) {
        int n = 0;
        fd_entry_t *e;
        list_for_each_entry(e, &current->files->list, node) n++;
        if (n >= (int)current->rlimit_cur[RLIMIT_NOFILE])
            return -EMFILE;
    }

    char abs[MAX_PATH_LEN];
    if (resolve_path(path, abs, sizeof(abs)) != 0) return -1;
    {
        int lr = vfs_resolve_links(abs, sizeof(abs), !(flags & O_NOFOLLOW));
        if (lr < 0) return lr;
    }

    const char *rel_path;
    mount_point_t *mp = resolve_mount(abs, &rel_path);

    int   fs_id        = mp->fs_id;
    void *file_private = NULL;
    stat_t ost;
    {
        int sr = vfs_check_search(abs);
        if (sr < 0)
            return sr;
    }
    int existed = (vfs_stat_abs(abs, &ost) == 0);
    unsigned long mfl = mp->flags;

    /* ---- POSIX file permission check ---------------------------------- */
    if (is_exec) {
        if (mfl & VFS_MS_NOEXEC)
            return -EACCES;
        /* execve: regular file + execute permission (not read permission). */
        if (!existed)
            return -ENOENT;
        if (ost.type != DT_REG)
            return -EACCES;
        int pr = vfs_perm_check(&ost, 1);
        if (pr < 0)
            return pr;
        if (exec_st)
            *exec_st = ost;
        flags = O_RDONLY;
    } else if (existed) {
        int need = 0;
        int acc = flags & O_ACCMODE;
        if (acc == O_RDONLY)
            need = 4;
        else if (acc == O_WRONLY)
            need = 2;
        else if (acc == O_RDWR)
            need = 6;
        if (flags & O_TRUNC)
            need |= 2;
        if (ost.type == DT_DIR && acc != O_RDONLY)
            return -EISDIR;
        if ((mfl & VFS_MS_NODEV) &&
            (ost.type == DT_CHRDEV || ost.type == DT_BLKDEV))
            return -EACCES;
        if ((need & 2) && (mfl & VFS_MS_RDONLY))
            return -EROFS;
        int pr = vfs_perm_check(&ost, need);
        if (pr < 0)
            return pr;
    } else if (flags & O_CREAT) {
        if (mfl & VFS_MS_RDONLY)
            return -EROFS;
        /* Creating a file requires write+search on the parent directory. */
        int pr = vfs_check_parent(abs, 2 | 1, NULL);
        if (pr < 0)
            return pr;
    } else {
        return -ENOENT;
    }

    /* Open the file via filesystem driver */
    if (fs_drivers[fs_id].ops.open) {
        if (fs_drivers[fs_id].ops.open(mp->fs_private, rel_path,
                                       flags, mode, &file_private) != 0) {
            return -1;
        }
    }
    if (!existed && (flags & O_CREAT))
        vfs_assign_owner(mp, rel_path);

    /* Create shared open_file structure with refcount=1.
     * O_CLOEXEC is a per-fd flag, not part of the file description. */
    open_file_t *file = alloc_open_file(fs_id, mp->fs_private, 
                                         file_private, flags & ~O_CLOEXEC);
    if (!file) {
        /* Cleanup on allocation failure */
        if (fs_drivers[fs_id].ops.close) {
            fs_drivers[fs_id].ops.close(file_private);
        }
        return -1;
    }

    strncpy(file->path, abs, sizeof(file->path) - 1);
    file->path[sizeof(file->path) - 1] = '\0';

    /* Named pipe?  If the just-opened inode is a FIFO, route its I/O
     * through a shared in-memory pipe instead of the filesystem. */
    fs_ops_t *ops = fs_get_ops(fs_id);
    if (ops && ops->fstat) {
        stat_t st;
        if (ops->fstat(file_private, &st) == 0 && st.type == DT_FIFO) {
            int r = fifo_open_end(fs_id, mp->fs_private, st.inode,
                                  flags & ~O_CLOEXEC, file);
            if (r < 0) {
                open_file_put(file);   /* closes file_private */
                return r;
            }
        }
    }

    /* Create fd_entry pointing to the open_file */
    fd_entry_t *fde = alloc_fd_entry(file);
    if (!fde) {
        /* Cleanup on allocation failure */
        open_file_put(file);  /* Will close the file since refcount=1 */
        return -1;
    }
    fde->cloexec = (flags & O_CLOEXEC) ? 1 : 0;
    if (!existed && (flags & O_CREAT))
        inotify_notify(abs, IN_CREATE, NULL);
    inotify_notify(abs, IN_OPEN, NULL);

    return fde->fd;
}

int fs_open(const char *path, int flags, uint32_t mode)
{
    return fs_open_impl(path, flags, mode, NULL, 0);
}

/* Open an executable with execute-permission checking (used by execve). */
int fs_open_exec(const char *path, stat_t *st_out)
{
    return fs_open_impl(path, O_RDONLY, 0, st_out, 1);
}

int fs_close(int fd)
{
    fd_entry_t *fde = find_fd_entry(fd);
    if (!fde) return -1;

    { extern void epoll_notify_close(int); epoll_notify_close(fd); }
    open_file_t *closing_file = fde->file;
    if (closing_file && closing_file->path[0]) {
        uint32_t ev = ((closing_file->flags & O_ACCMODE) != O_RDONLY)
                    ? IN_CLOSE_WRITE : IN_CLOSE_NOWRITE;
        inotify_notify(closing_file->path, ev, NULL);
    }

    /* Decrement reference count on open_file (closes if last ref) */
    open_file_put(fde->file);

    /* Free the fd_entry */
    free_fd_entry(fd);
    return 0;
}

/* Accessor for fs_driver_t.ops (fs_drivers[] is static to this file). */
fs_ops_t *fs_get_ops(int fs_id)
{
    if (fs_id < 0 || fs_id >= MAX_MOUNT_POINTS || !fs_drivers[fs_id].in_use)
        return NULL;
    return &fs_drivers[fs_id].ops;
}

const char *fs_get_name(int fs_id)
{
    if (fs_id < 0 || fs_id >= MAX_MOUNT_POINTS || !fs_drivers[fs_id].in_use)
        return NULL;
    return fs_drivers[fs_id].fs_name;
}

int fs_file_punch_hole(open_file_t *file, uint32_t off, uint32_t len)
{
    if (!file || file->pipe || file->fs_id < 0 ||
        file->fs_id >= MAX_MOUNT_POINTS)
        return -EINVAL;
    fs_ops_t *ops = &fs_drivers[file->fs_id].ops;
    if (!ops->punch_hole)
        return -EOPNOTSUPP;
    return ops->punch_hole(file->file_private, off, len);
}

int fs_pipe(int fds[2])
{
    if (!fds) return -1;

    /* Enforce RLIMIT_NOFILE (pipe creates 2 fds). */
    if (current->rlimit_cur[RLIMIT_NOFILE] != RLIM_INFINITY) {
        int n = 0;
        fd_entry_t *e;
        list_for_each_entry(e, &current->files->list, node) n++;
        if (n + 1 >= (int)current->rlimit_cur[RLIMIT_NOFILE])
            return -1;
    }

    pipe_t *pipe = pipe_create();
    if (!pipe) {
        return -1;
    }

    /* Read end */
    open_file_t *rfile = alloc_open_file(-1, NULL, NULL, O_RDONLY);
    if (!rfile) { pipe_read_release(pipe); return -1; }
    rfile->pipe = pipe;

    fd_entry_t *rfde = (fd_entry_t *)kalloc(sizeof(fd_entry_t));
    if (!rfde) { kfree(rfile); pipe_read_release(pipe); return -1; }
    rfde->fd      = alloc_fd_number();
    rfde->file    = rfile;
    rfde->cloexec = 0;
    list_add_tail(&rfde->node, &current->files->list);

    /* Write end */
    open_file_t *wfile = alloc_open_file(-1, NULL, NULL, O_WRONLY);
    if (!wfile) { fs_close(rfde->fd); pipe_write_release(pipe); return -1; }
    wfile->pipe = pipe;

    fd_entry_t *wfde = (fd_entry_t *)kalloc(sizeof(fd_entry_t));
    if (!wfde) { kfree(wfile); fs_close(rfde->fd); pipe_write_release(pipe); return -1; }
    wfde->fd      = alloc_fd_number();
    wfde->file    = wfile;
    wfde->cloexec = 0;
    list_add_tail(&wfde->node, &current->files->list);

    fds[0] = rfde->fd;
    fds[1] = wfde->fd;
    return 0;
}

int fs_alloc_socket_fd(void *sock, int flags, int cloexec)
{
    open_file_t *file = alloc_open_file(-1, NULL, NULL, flags);
    if (!file)
        return -ENOMEM;
    file->socket = sock;
    fd_entry_t *fde = alloc_fd_entry(file);
    if (!fde) {
        kfree(file);
        return -ENOMEM;
    }
    fde->cloexec = cloexec ? 1 : 0;
    return fde->fd;
}

int fs_alloc_event_fd(void *obj, int type, int flags, int cloexec)
{
    open_file_t *file = alloc_open_file(-1, NULL, NULL, flags);
    if (!file) return -ENOMEM;
    file->event = obj;
    file->event_type = type;
    fd_entry_t *fde = alloc_fd_entry(file);
    if (!fde) { kfree(file); return -ENOMEM; }
    fde->cloexec = cloexec ? 1 : 0;
    return fde->fd;
}

void *fs_get_event_object(int fd, int *type)
{
    fd_entry_t *fde = find_fd_entry(fd);
    if (!fde || !fde->file || !fde->file->event) return NULL;
    if (type) *type = fde->file->event_type;
    return fde->file->event;
}

int fs_read(int fd, void *buf, size_t count)
{
    if (!buf) return -1;

    fd_entry_t *fde = find_fd_entry(fd);
    if (!fde || !fde->file) return -1;
    
    open_file_t *file = fde->file;
    if ((file->flags & O_ACCMODE) == O_WRONLY) return -1;

    if (file->event)
        return event_read(file->event, file->event_type, buf, count,
                          (file->flags & O_NONBLOCK) != 0);

    /* Pipe read (may block until data or EOF) */
    if (file->pipe) {
        if (file->flags & O_NONBLOCK)
            return pipe_read_nonblock(file->pipe, buf, count);
        return pipe_read(file->pipe, buf, count);
    }

    if (file->socket) {
        int sf = (file->flags & O_NONBLOCK) ? MSG_DONTWAIT : 0;
        return sock_read(file->socket, buf, count, sf);
    }

    if (pagecache_file_eligible(file)) {
        int n = pagecache_file_read(file, buf, count);
        if (n > 0)
            inotify_notify(file->path, IN_ACCESS, NULL);
        return n;
    }

    int n = -1;
    if (fs_drivers[file->fs_id].ops.read) {
        n = fs_drivers[file->fs_id].ops.read(file->file_private, buf, count);
        if (n > 0) {
            file->offset += n;  /* Shared offset updated! */
            inotify_notify(file->path, IN_ACCESS, NULL);
        }
    }
    return n;
}

int fs_write(int fd, const void *buf, size_t count)
{
    if (!buf) {
        return -1;
    }

    fd_entry_t *fde = find_fd_entry(fd);
    if (!fde) {
        return -1;
    }
    
    if (!fde->file) {
        return -1;
    }
    
    open_file_t *file = fde->file;
    if ((file->flags & O_ACCMODE) == O_RDONLY) {
        return -1;
    }
    { extern int memfd_write_allowed(open_file_t *); if (!memfd_write_allowed(file)) return -EPERM; }

    if (file->event)
        return event_write(file->event, file->event_type, buf, count,
                           (file->flags & O_NONBLOCK) != 0);

    /* Pipe write (may block until space or EPIPE) */
    if (file->pipe) {
        if (file->flags & O_NONBLOCK)
            return pipe_write_nonblock(file->pipe, buf, count);
        return pipe_write(file->pipe, buf, count);
    }

    if (file->socket) {
        int sf = (file->flags & O_NONBLOCK) ? MSG_DONTWAIT : 0;
        return sock_write(file->socket, buf, count, sf);
    }

    if (pagecache_file_eligible(file)) {
        int n = pagecache_file_write(file, buf, count);
        if (n > 0)
            inotify_notify(file->path, IN_MODIFY, NULL);
        return n;
    }

    int n = -1;
    if (fs_drivers[file->fs_id].ops.write) {
        n = fs_drivers[file->fs_id].ops.write(file->file_private, buf, count);
        if (n > 0) {
            file->offset += n;  /* Shared offset updated! */
            inotify_notify(file->path, IN_MODIFY, NULL);
        }
    } else {
    }
    return n;
}

int64_t fs_seek(int fd, int64_t offset, int whence)
{
    fd_entry_t *fde = find_fd_entry(fd);
    if (!fde || !fde->file) return -1;
    
    open_file_t *file = fde->file;
    if (file->socket || file->pipe || file->fs_id < 0 || file->fs_id >= MAX_MOUNT_POINTS)
        return -ESPIPE;

    if (fs_drivers[file->fs_id].ops.seek) {
        int64_t new_offset = 0;
        if (fs_drivers[file->fs_id].ops.seek(file->file_private, offset,
                                              whence, &new_offset) != 0)
            return -1;
        file->offset = (uint32_t)new_offset;  /* Shared offset updated! */
        return new_offset;
    }

    /* Generic fallback – only SEEK_SET / SEEK_CUR supported without FS help */
    int64_t new_off;
    switch (whence) {
    case SEEK_SET:
        if (offset < 0) return -1;
        new_off = offset;
        break;
    case SEEK_CUR:
        new_off = (int64_t)file->offset + offset;
        if (new_off < 0) return -1;
        break;
    case SEEK_END:
        /* Need FS cooperation for SEEK_END – return error if not supported */
        return -1;
    default:
        return -1;
    }
    file->offset = (uint32_t)new_off;  /* Shared offset updated! */
    return new_off;
}

int fs_truncate(int fd, uint32_t length)
{
    fd_entry_t *fde = find_fd_entry(fd);
    if (!fde || !fde->file) return -1;
    
    open_file_t *file = fde->file;
    if (file->pipe || file->fs_id < 0 || file->fs_id >= MAX_MOUNT_POINTS)
        return -EINVAL;
    if (file->path[0] && (vfs_msflags_abs(file->path) & VFS_MS_RDONLY))
        return -EROFS;
    if ((file->flags & O_ACCMODE) == O_RDONLY) return -1;
    { extern int memfd_truncate_allowed(open_file_t *, int, uint32_t);
      if (file->path[0] && !memfd_truncate_allowed(file, fd, length)) return -EPERM; }

    if (fs_drivers[file->fs_id].ops.truncate) {
        int r = fs_drivers[file->fs_id].ops.truncate(file->file_private, length);
        if (r == 0)
            pagecache_truncate(file);
        return r;
    }

    return -1;  /* FS driver does not support truncate */
}

int fs_readdir(int fd, dirent_t *dirent)
{
    if (!dirent) return -1;

    fd_entry_t *fde = find_fd_entry(fd);
    if (!fde || !fde->file) return -1;
    
    open_file_t *file = fde->file;
    if (file->pipe || file->fs_id < 0 || file->fs_id >= MAX_MOUNT_POINTS)
        return -ENOTDIR;

    if (fs_drivers[file->fs_id].ops.readdir)
        return fs_drivers[file->fs_id].ops.readdir(file->file_private, dirent);

    return -1;
}

int fs_ioctl(int fd, uint32_t cmd, uint32_t arg)
{
    fd_entry_t *fde = find_fd_entry(fd);
    if (!fde || !fde->file) return -EBADF;
    
    open_file_t *file = fde->file;
    if (file->socket)
        return sock_ioctl(file->socket, cmd, arg);
    if (file->event) {
        extern int event_ioctl(void *, int, uint32_t, uint32_t);
        return event_ioctl(file->event, file->event_type, cmd, arg);
    }
    if (file->pipe || file->fs_id < 0 || file->fs_id >= MAX_MOUNT_POINTS)
        return -ENOTTY;

    if (fs_drivers[file->fs_id].ops.ioctl)
        return fs_drivers[file->fs_id].ops.ioctl(file->file_private, cmd, arg);

    return -ENOTTY;  /* FS driver does not support ioctl */
}

int fs_mmap(int fd, uint32_t length, uint32_t *phys, uint32_t offset)
{
    fd_entry_t *fde = find_fd_entry(fd);
    if (!fde || !fde->file) return -1;
    
    open_file_t *file = fde->file;
    if (file->socket)
        return sock_mmap(file->socket, length, phys);
    if (file->event) {
        extern int event_mmap(void *, int, uint32_t, uint32_t *, uint32_t);
        return event_mmap(file->event, file->event_type, length, phys, offset);
    }
    if (file->pipe || file->fs_id < 0 || file->fs_id >= MAX_MOUNT_POINTS)
        return -1;

    if (fs_drivers[file->fs_id].ops.mmap)
        return fs_drivers[file->fs_id].ops.mmap(file->file_private,
                                                length, phys);

    return -1;  /* FS driver does not support device mappings */
}

/* -------------------------------------------------------------------------
 * Mount table enumeration (for /proc/mounts)
 * ------------------------------------------------------------------------- */

int vfs_get_mount(int index, vfs_mount_info_t *info)
{
    if (!info)
        return 0;

    static const char *hd[] = { "hda", "hdb", "hdc", "hdd" };

    const char *root = current->fs->root;
    size_t rootlen;
    if (root[0] == '\0') root = "/";
    rootlen = strlen(root);
    uint32_t cur_ns = current_mnt_ns();
    for (int i = 0; i < MAX_MOUNT_POINTS; i++) {
        if (!mnt_entry_visible(i, cur_ns))
            continue;
        if (mount_table_find(mount_table[i].mount_path) != &mount_table[i])
            continue;
        /* Only mounts at or below the caller's chroot root are visible. */
        if (rootlen > 1) {
            if (strncmp(mount_table[i].mount_path, root, rootlen) != 0 ||
                (mount_table[i].mount_path[rootlen] != '\0' &&
                 mount_table[i].mount_path[rootlen] != '/'))
                continue;
        }
        if (index-- > 0)
            continue;

        /* Device name: block-backed mounts get hdaN, pseudo filesystems
         * get "none".  dev 0-3 are whole disks hda-hdd; dev 4-7 are the
         * partition pseudo-devices (hda1..hdd4, partition_id is 1-based). */
        int dev = mount_table[i].device_id;
        if (dev >= 0 && dev < 4) {
            strcpy(info->m_device, hd[dev]);
        } else if (dev >= 4 && dev < 8) {
            const char *base = hd[dev - 4];
            int plen = (int)strlen(base);
            if (plen < (int)sizeof(info->m_device) - 2) {
                memcpy(info->m_device, base, (size_t)plen);
                info->m_device[plen] =
                    (char)('0' + mount_table[i].partition_id);
                info->m_device[plen + 1] = '\0';
            } else {
                strcpy(info->m_device, "hdx");
            }
        } else {
            strcpy(info->m_device, "none");
        }

        if (rootlen > 1) {
            const char *rel = mount_table[i].mount_path + rootlen;
            if (*rel == '\0')
                strcpy(info->m_path, "/");
            else
                strncpy(info->m_path, rel, MAX_PATH_LEN - 1);
            info->m_path[MAX_PATH_LEN - 1] = '\0';
        } else {
            strcpy(info->m_path, mount_table[i].mount_path);
        }
        strcpy(info->m_fstype,
               fs_drivers[mount_table[i].fs_id].fs_name);
        return 1;
    }
    return 0;
}

/* =========================================================================
 * Path-Based Operations
 * ========================================================================= */

int fs_mkdir(const char *path, uint32_t mode)
{
    if (!path) return -1;

    char abs[MAX_PATH_LEN];
    stat_t st;
    if (resolve_path(path, abs, sizeof(abs)) != 0) return -1;
    { int lr = vfs_resolve_links(abs, sizeof(abs), 0); if (lr < 0) return lr; }

    const char *rel;
    mount_point_t *mp = resolve_mount(abs, &rel);
    if (!mp) return -1;

    int fs_id = mp->fs_id;
    if (!fs_drivers[fs_id].ops.mkdir) return -1;
    int pr = vfs_check_parent(abs, 2 | 1, NULL);
    if (pr < 0)
        return pr;
    if (vfs_stat_abs(abs, &st) == 0)
        return -EEXIST;
    int r = fs_drivers[fs_id].ops.mkdir(mp->fs_private, rel, mode);
    if (r == 0)
        vfs_assign_owner(mp, rel);
    return r;
}

int fs_rmdir(const char *path)
{
    if (!path) return -1;

    char abs[MAX_PATH_LEN];
    if (resolve_path(path, abs, sizeof(abs)) != 0) return -1;
    { int lr = vfs_resolve_links(abs, sizeof(abs), 0); if (lr < 0) return lr; }

    const char *rel;
    mount_point_t *mp = resolve_mount(abs, &rel);
    if (!mp) return -1;

    int fs_id = mp->fs_id;
    if (!fs_drivers[fs_id].ops.rmdir) return -1;
    {
        stat_t st;
        if (vfs_stat_abs(abs, &st) == 0) {
            int pr = vfs_check_parent(abs, 2 | 1, &st);
            if (pr < 0)
                return pr;
        }
    }
    return fs_drivers[fs_id].ops.rmdir(mp->fs_private, rel);
}

int fs_unlink(const char *path)
{
    if (!path) return -1;

    char abs[MAX_PATH_LEN];
    if (resolve_path(path, abs, sizeof(abs)) != 0) return -1;
    { int lr = vfs_resolve_links(abs, sizeof(abs), 0); if (lr < 0) return lr; }

    const char *rel;
    mount_point_t *mp = resolve_mount(abs, &rel);
    if (!mp) return -1;

    int fs_id = mp->fs_id;
    if (!fs_drivers[fs_id].ops.unlink) return -1;
    {
        stat_t st;
        if (vfs_stat_abs(abs, &st) == 0) {
            int pr = vfs_check_parent(abs, 2 | 1, &st);
            if (pr < 0)
                return pr;
        }
    }
    int ur = fs_drivers[fs_id].ops.unlink(mp->fs_private, rel);
    if (ur == 0) {
        sock_unix_unlink(abs);
        pagecache_invalidate_path(abs, 1);
        xattr_remove_path(abs);
        inotify_notify(abs, IN_DELETE, NULL);
    }
    return ur;
}

int fs_rename(const char *old_path, const char *new_path)
{
    if (!old_path || !new_path) return -1;

    char abs_old[MAX_PATH_LEN], abs_new[MAX_PATH_LEN];
    if (resolve_path(old_path, abs_old, sizeof(abs_old)) != 0) return -1;
    { int lr = vfs_resolve_links(abs_old, sizeof(abs_old), 0); if (lr < 0) return lr; }
    if (resolve_path(new_path, abs_new, sizeof(abs_new)) != 0) return -1;
    { int lr = vfs_resolve_links(abs_new, sizeof(abs_new), 0); if (lr < 0) return lr; }

    /* Both paths must be on the same filesystem */
    const char *rel_old = NULL , *rel_new = NULL;
    mount_point_t *mp_old = resolve_mount(abs_old, &rel_old);
    mount_point_t *mp_new = resolve_mount(abs_new, &rel_new);

    if (!mp_old || !mp_new || mp_old != mp_new) {
        return -1;
    }

    int fs_id = mp_old->fs_id;
    if (!fs_drivers[fs_id].ops.rename) return -1;
    {
        stat_t oldst;
        int pr = vfs_check_parent(abs_old, 2 | 1,
                                  (vfs_stat_abs(abs_old, &oldst) == 0) ? &oldst : NULL);
        if (pr < 0)
            return pr;
        pr = vfs_check_parent(abs_new, 2 | 1, NULL);
        if (pr < 0)
            return pr;
    }
    int rr = fs_drivers[fs_id].ops.rename(mp_old->fs_private, rel_old, rel_new);
    if (rr == 0) {
        sock_unix_rename(abs_old, abs_new);
        pagecache_invalidate_path(abs_old, 1);
        pagecache_invalidate_path(abs_new, 1);
        xattr_rename_path(abs_old, abs_new);
        inotify_notify_move(abs_old, abs_new);
    }
    return rr;
}

int fs_stat(const char *path, stat_t *st)
{
    if (!path || !st) return -1;
    memset(st, 0, sizeof(*st));

    char abs[MAX_PATH_LEN];
    if (resolve_path(path, abs, sizeof(abs)) != 0) return -1;
    { int lr = vfs_resolve_links(abs, sizeof(abs), 1); if (lr < 0) return lr; }

    const char *rel;
    mount_point_t *mp = resolve_mount(abs, &rel);
    if (!mp) return -1;

    int fs_id = mp->fs_id;
    if (!fs_drivers[fs_id].ops.stat) return -1;
    return fs_drivers[fs_id].ops.stat(mp->fs_private, rel, st);
}

/* lstat(2): same as fs_stat but does not follow a final symbolic link. */
int fs_lstat(const char *path, stat_t *st)
{
    if (!path || !st) return -1;
    memset(st, 0, sizeof(*st));

    char abs[MAX_PATH_LEN];
    if (resolve_path(path, abs, sizeof(abs)) != 0) return -1;
    { int lr = vfs_resolve_links(abs, sizeof(abs), 0); if (lr < 0) return lr; }

    const char *rel;
    mount_point_t *mp = resolve_mount(abs, &rel);
    if (!mp) return -1;

    int fs_id = mp->fs_id;
    if (!fs_drivers[fs_id].ops.stat) return -1;
    return fs_drivers[fs_id].ops.stat(mp->fs_private, rel, st);
}

/**
 * fs_fstat - Get status of an open file by descriptor.
 */
int fs_fstat(int fd, stat_t *st)
{
    if (!st) return -1;
    memset(st, 0, sizeof(*st));

    fd_entry_t *fde = find_fd_entry(fd);
    if (!fde || !fde->file) return -1;

    open_file_t *file = fde->file;
    if (file->pipe && !file->is_fifo) {
        /* Pipes have no real inode: synthesize a small stat */
        st->size   = 0;
        st->inode  = 0;
        st->ctime  = 0;
        st->atime  = 0;
        st->mtime  = 0;
        st->mode   = 0x2000;   /* S_IFCHR-ish: not a regular file */
        st->type   = DT_CHRDEV;
        return 0;
    }

    /* FIFO ends still have their real on-disk inode. */
    if (!fs_drivers[file->fs_id].ops.fstat)
        return -1;
    return fs_drivers[file->fs_id].ops.fstat(file->file_private, st);
}

/* =========================================================================
 * Permission checking
 * ========================================================================= */

/**
 * fs_access_perm - Check the calling process's access to a path.
 */
int fs_access_perm(const char *path, int mask)
{
    stat_t st;
    if (!path || (mask & ~7) != 0)
        return -EINVAL;
    char abs[MAX_PATH_LEN];
    if (resolve_path(path, abs, sizeof(abs)) != 0)
        return -ENOENT;
    { int lr = vfs_resolve_links(abs, sizeof(abs), 1); if (lr < 0) return lr; }
    if (vfs_stat_abs(abs, &st) < 0)
        return -ENOENT;
    if (mask & 1) {
        int sr = vfs_check_search(abs);
        if (sr < 0)
            return sr;
    }
    return vfs_perm_check(&st, mask);
}

/* =========================================================================
 * Working Directory
 * ========================================================================= */

int fs_chdir(const char *path)
{
    if (!path) return -1;

    char abs[MAX_PATH_LEN];
    if (resolve_path(path, abs, sizeof(abs)) != 0) return -1;
    { int lr = vfs_resolve_links(abs, sizeof(abs), 1); if (lr < 0) return lr; }

    {
        int sr = vfs_check_search(abs);
        if (sr < 0)
            return sr;
    }

    /* Verify the target exists and is a directory via stat */
    const char *rel;
    mount_point_t *mp = resolve_mount(abs, &rel);

    int fs_id = mp->fs_id;
    if (fs_drivers[fs_id].ops.stat) {
        stat_t st;
        if (fs_drivers[fs_id].ops.stat(mp->fs_private, rel, &st) != 0) {
            return -1;
        }
        if (st.type != DT_DIR) {
            return -1;
        }
    }
    /* If FS doesn't implement stat, we trust the caller */

    strncpy(current->fs->cwd, abs, MAX_PATH_LEN - 1);
    current->fs->cwd[MAX_PATH_LEN - 1] = '\0';
    return 0;
}

char *fs_getcwd(char *buf, size_t size)
{
    if (!buf || size == 0) return NULL;

    /* Report cwd relative to the chroot root. */
    const char *root = current->fs->root;
    if (root[0] == '\0') root = "/";
    size_t rootlen = strlen(root);

    const char *cwd = current->fs->cwd;
    if (rootlen > 1 && strncmp(cwd, root, rootlen) == 0) {
        cwd += rootlen;
        if (cwd[0] == '\0') cwd = "/";
    }

    int len = strlen(cwd);
    if ((size_t)(len + 1) > size) return NULL;

    strcpy(buf, cwd);
    return buf;
}

/* fs_chroot - Set the calling process's root directory.
 * Returns 0 on success, or a negative errno. */
int fs_chroot(const char *path)
{
    if (!path) return -ENOENT;

    char abs[MAX_PATH_LEN];
    if (resolve_path(path, abs, sizeof(abs)) != 0) return -ENOENT;

    /* Verify the target exists and is a directory. */
    const char *rel;
    mount_point_t *mp = resolve_mount(abs, &rel);
    if (!mp) return -ENOENT;

    int fs_id = mp->fs_id;
    if (fs_drivers[fs_id].ops.stat) {
        stat_t st;
        if (fs_drivers[fs_id].ops.stat(mp->fs_private, rel, &st) != 0)
            return -ENOENT;
        if (st.type != DT_DIR)
            return -ENOTDIR;
    }

    strncpy(current->fs->root, abs, MAX_PATH_LEN - 1);
    current->fs->root[MAX_PATH_LEN - 1] = '\0';
    return 0;
}

/* =========================================================================
 * Initialization
 * ========================================================================= */

void vfs_init(void)
{
    for (int i = 0; i < MAX_MOUNT_POINTS; i++) {
        mount_table[i].in_use     = 0;
        mount_table[i].fs_private = NULL;
    }
    for (int i = 0; i < MAX_MOUNT_POINTS; i++)
        fs_drivers[i].in_use = 0;

    init_waitqueue_head(&select_wq);
    locks_init();
    fifo_init();

    printk("[VFS] Virtual filesystem initialized\n");
}

/* =========================================================================
 * Extended file operations (Phase B)
 * ========================================================================= */

/**
 * vfs_poll_wakeup - Wake processes blocked in select()/poll().
 * Safe from interrupt context (single-CPU, IF=0).
 */
void vfs_poll_wakeup(void)
{
    wake_up(&select_wq);
}

/**
 * fs_dup_min - Duplicate oldfd to the lowest free fd >= minfd.
 */
int fs_dup_min(int oldfd, int minfd, int cloexec)
{
    fd_entry_t *old_fde = find_fd_entry(oldfd);
    if (!old_fde || !old_fde->file)
        return -EBADF;

    /* Enforce RLIMIT_NOFILE: the duplicate itself needs one more slot, and
     * t_fdfill-style loops rely on dup() failing with EMFILE once full. */
    if (current->rlimit_cur[RLIMIT_NOFILE] != RLIM_INFINITY) {
        int n = 0;
        fd_entry_t *e;
        list_for_each_entry(e, &current->files->list, node) n++;
        if (n >= (int)current->rlimit_cur[RLIMIT_NOFILE])
            return -EMFILE;
    }

    /* Find the lowest free fd >= minfd. */
    int newfd = minfd;
    int found = 0;
    while (!found) {
        found = 1;
        list_head_t *pos;
        list_for_each(pos, &current->files->list) {
            fd_entry_t *fde = list_entry(pos, fd_entry_t, node);
            if (fde->fd == newfd) {
                newfd++;
                found = 0;
                break;
            }
        }
    }

    fd_entry_t *new_fde = (fd_entry_t *)kalloc(sizeof(fd_entry_t));
    if (!new_fde)
        return -ENOMEM;

    new_fde->fd      = newfd;
    new_fde->file    = old_fde->file;
    new_fde->cloexec = cloexec ? 1 : 0;
    old_fde->file->refcount++;

    /* Keep next_fd in sync so alloc_fd_entry() won't hand out the same fd. */
    if (newfd >= current->files->next_fd)
        current->files->next_fd = newfd + 1;

    INIT_LIST_HEAD(&new_fde->node);
    list_add_tail(&new_fde->node, &current->files->list);
    return newfd;
}

/**
 * fs_dup2_fd - Duplicate oldfd onto newfd (closing newfd first).
 */
int fs_dup2_fd(int oldfd, int newfd, int cloexec)
{
    if (newfd < 0)
        return -1;

    if (oldfd == newfd) {
        fd_entry_t *fde = find_fd_entry(oldfd);
        if (!fde)
            return -1;
        fde->cloexec = cloexec ? 1 : 0;
        return newfd;
    }

    fd_entry_t *old_fde = find_fd_entry(oldfd);
    if (!old_fde || !old_fde->file)
        return -1;

    /* Close newfd if it is open. */
    fd_entry_t *new_fde = find_fd_entry(newfd);
    if (new_fde) {
        open_file_put(new_fde->file);
        free_fd_entry(newfd);
    }

    new_fde = (fd_entry_t *)kalloc(sizeof(fd_entry_t));
    if (!new_fde)
        return -1;

    new_fde->fd      = newfd;
    new_fde->file    = old_fde->file;
    new_fde->cloexec = cloexec ? 1 : 0;
    old_fde->file->refcount++;

    /* Keep next_fd in sync. */
    if (newfd >= current->files->next_fd)
        current->files->next_fd = newfd + 1;

    INIT_LIST_HEAD(&new_fde->node);
    list_add_tail(&new_fde->node, &current->files->list);
    return newfd;
}

/**
 * fs_close_on_exec - Close every fd with FD_CLOEXEC set (exec time).
 */
void fs_close_on_exec(void)
{
    list_head_t *pos, *tmp;
    list_for_each_safe(pos, tmp, &current->files->list) {
        fd_entry_t *fde = list_entry(pos, fd_entry_t, node);
        if (fde->cloexec)
            fs_close(fde->fd);
    }
}

/**
 * fs_poll - Non-blocking readiness poll for an fd.
 */
int fs_poll(int fd)
{
    fd_entry_t *fde = find_fd_entry(fd);
    if (!fde || !fde->file)
        return POLLNVAL;

    open_file_t *file = fde->file;

    if (file->event)
        return event_poll_obj(file->event, file->event_type, file->flags);

    if (file->socket)
        return sock_poll(file->socket);

    if (file->pipe)
        return pipe_poll(file->pipe, file->flags);

    if (fs_drivers[file->fs_id].ops.poll)
        return fs_drivers[file->fs_id].ops.poll(file->file_private);

    /* Regular files / unknown: always readable + writable. */
    return POLLIN | POLLOUT;
}

/**
 * fs_fd_valid - Check whether an fd is open.
 */
int fs_fd_valid(int fd)
{
    return find_fd_entry(fd) != NULL;
}

int fs_get_path(int fd, char *out, size_t max)
{
    fd_entry_t *fde = find_fd_entry(fd);
    if (!fde || !fde->file || !out || max == 0) return -1;
    strncpy(out, fde->file->path, max - 1);
    out[max - 1] = 0;
    return 0;
}

/* Set the per-fd close-on-exec flag (pipe2 with O_CLOEXEC). */
int fs_fd_set_cloexec(int fd)
{
    fd_entry_t *fde = find_fd_entry(fd);
    if (!fde) return -EBADF;
    fde->cloexec = 1;
    return 0;
}

/* Set O_NONBLOCK on the shared open-file description (pipe2). */
int fs_fd_set_nonblock(int fd)
{
    fd_entry_t *fde = find_fd_entry(fd);
    if (!fde) return -EBADF;
    fde->file->flags |= O_NONBLOCK;
    return 0;
}

/**
 * fs_get_cloexec - Return 0/1 for the FD_CLOEXEC flag, or -1 if invalid.
 */
int fs_get_cloexec(int fd)
{
    fd_entry_t *fde = find_fd_entry(fd);
    if (!fde)
        return -1;
    return fde->cloexec ? 1 : 0;
}

/**
 * fs_set_cloexec - Set/clear the FD_CLOEXEC flag. Returns 0 or -1.
 */
int fs_set_cloexec(int fd, int on)
{
    fd_entry_t *fde = find_fd_entry(fd);
    if (!fde)
        return -1;
    fde->cloexec = on ? 1 : 0;
    return 0;
}

/**
 * fs_pread - Read at an explicit offset without changing the file offset.
 * Uses fs_seek so both the VFS and the FS-driver offsets stay in sync.
 */
int fs_pread(int fd, void *buf, size_t count, uint32_t offset)
{
    fd_entry_t *fde = find_fd_entry(fd);
    if (!fde || !fde->file)
        return -1;
    if (fde->file->pipe)
        return -1;   /* ESPIPE: pread is invalid on pipes */

    int64_t saved = fde->file->offset;
    if (fs_seek(fd, (int64_t)offset, SEEK_SET) < 0)
        return -1;
    int n = fs_read(fd, buf, count);
    fs_seek(fd, saved, SEEK_SET);
    return n;
}

/**
 * fs_pwrite - Write at an explicit offset without changing the file offset.
 */
int fs_pwrite(int fd, const void *buf, size_t count, uint32_t offset)
{
    fd_entry_t *fde = find_fd_entry(fd);
    if (!fde || !fde->file)
        return -1;
    if (fde->file->pipe)
        return -1;   /* ESPIPE */

    int64_t saved = fde->file->offset;
    if (fs_seek(fd, (int64_t)offset, SEEK_SET) < 0)
        return -1;
    int n = fs_write(fd, buf, count);
    fs_seek(fd, saved, SEEK_SET);
    return n;
}

/* ---- Links / metadata (VFS wrappers) ---- */

int fs_link(const char *old_path, const char *new_path)
{
    if (!old_path || !new_path) return -1;
    char abs_old[MAX_PATH_LEN], abs_new[MAX_PATH_LEN];
    if (resolve_path(old_path, abs_old, sizeof(abs_old)) != 0) return -1;
    { int lr = vfs_resolve_links(abs_old, sizeof(abs_old), 0); if (lr < 0) return lr; }
    if (resolve_path(new_path, abs_new, sizeof(abs_new)) != 0) return -1;
    { int lr = vfs_resolve_links(abs_new, sizeof(abs_new), 0); if (lr < 0) return lr; }

    const char *rel_old, *rel_new;
    mount_point_t *mp_old = resolve_mount(abs_old, &rel_old);
    mount_point_t *mp_new = resolve_mount(abs_new, &rel_new);
    if (!mp_old || !mp_new || mp_old->fs_id != mp_new->fs_id)
        return -1;

    if (!fs_drivers[mp_old->fs_id].ops.link)
        return -1;
    {
        stat_t st;
        if (vfs_stat_abs(abs_old, &st) < 0)
            return -ENOENT;
        if (st.type == DT_DIR)
            return -EPERM;
        /* Protected hardlinks (Linux fs.protected_hardlinks): only the owner
         * (or root) may hardlink a file they do not own. */
        if (!vfs_has_cap(CAP_FOWNER) && current->fsuid != st.uid)
            return -EPERM;
        int pr = vfs_check_parent(abs_new, 2 | 1, NULL);
        if (pr < 0)
            return pr;
    }
    return fs_drivers[mp_old->fs_id].ops.link(mp_old->fs_private,
                                               rel_old, rel_new);
}

int fs_symlink(const char *target, const char *new_path)
{
    if (!target || !new_path) return -1;
    char abs_new[MAX_PATH_LEN];
    if (resolve_path(new_path, abs_new, sizeof(abs_new)) != 0) return -1;
    { int lr = vfs_resolve_links(abs_new, sizeof(abs_new), 0); if (lr < 0) return lr; }

    const char *rel_new;
    mount_point_t *mp = resolve_mount(abs_new, &rel_new);
    if (!mp) return -1;

    if (!fs_drivers[mp->fs_id].ops.symlink)
        return -1;
    {
        int pr = vfs_check_parent(abs_new, 2 | 1, NULL);
        if (pr < 0)
            return pr;
    }
    {
        int r = fs_drivers[mp->fs_id].ops.symlink(mp->fs_private, target, rel_new);
        if (r == 0)
            vfs_assign_owner(mp, rel_new);
        return r;
    }
}

int fs_readlink(const char *path, char *buf, size_t bufsize)
{
    if (!path || !buf) return -1;
    char abs[MAX_PATH_LEN];
    if (resolve_path(path, abs, sizeof(abs)) != 0) return -1;
    { int lr = vfs_resolve_links(abs, sizeof(abs), 0); if (lr < 0) return lr; }

    const char *rel;
    mount_point_t *mp = resolve_mount(abs, &rel);
    if (!mp) return -1;

    if (!fs_drivers[mp->fs_id].ops.readlink)
        return -1;
    return fs_drivers[mp->fs_id].ops.readlink(mp->fs_private, rel, buf, bufsize);
}

int fs_chmod(const char *path, uint32_t mode)
{
    if (!path) return -1;
    char abs[MAX_PATH_LEN];
    if (resolve_path(path, abs, sizeof(abs)) != 0) return -1;
    { int lr = vfs_resolve_links(abs, sizeof(abs), 1); if (lr < 0) return lr; }

    const char *rel;
    mount_point_t *mp = resolve_mount(abs, &rel);
    if (!mp) return -1;

    if (!fs_drivers[mp->fs_id].ops.chmod)
        return -1;
    {
        stat_t st;
        if (vfs_stat_abs(abs, &st) < 0)
            return -ENOENT;
        if (!vfs_has_cap(CAP_FOWNER) && current->fsuid != st.uid)
            return -EPERM;
        if (!vfs_has_cap(CAP_FSETID)) {
            if (mode & 02000) {
                if (!vfs_cred_in_group(st.gid))
                    mode &= ~(uint32_t)02000;
            }
        }
        mode &= 07777;
        uint32_t r = fs_drivers[mp->fs_id].ops.chmod(mp->fs_private, rel, mode);
        if (r == 0)
            inotify_notify(abs, IN_ATTRIB, NULL);
        if (r == 0 && current->fsuid != 0) {
            /* chmod by a non-owner is impossible; owner may clear suid/sgid
             * only - the driver stores exactly what we pass. */
        }
        return (int)r;
    }
}

int fs_fchmod(int fd, uint32_t mode)
{
    fd_entry_t *fde = find_fd_entry(fd);
    if (!fde || !fde->file) return -1;

    open_file_t *file = fde->file;
    if (file->pipe) return -1;
    if (!fs_drivers[file->fs_id].ops.fchmod)
        return -1;
    stat_t st;
    if (fs_drivers[file->fs_id].ops.fstat &&
        fs_drivers[file->fs_id].ops.fstat(file->file_private, &st) == 0) {
        if (!vfs_has_cap(CAP_FOWNER) && current->fsuid != st.uid)
            return -EPERM;
        if (!vfs_has_cap(CAP_FSETID) && (mode & 02000) &&
            !vfs_cred_in_group(st.gid))
            mode &= ~(uint32_t)02000;
    }
    return fs_drivers[file->fs_id].ops.fchmod(file->file_private, mode & 07777);
}

int fs_mknod(const char *path, uint32_t mode, uint32_t dev)
{
    if (!path) return -1;
    char abs[MAX_PATH_LEN];
    if (resolve_path(path, abs, sizeof(abs)) != 0) return -1;
    { int lr = vfs_resolve_links(abs, sizeof(abs), 0); if (lr < 0) return lr; }

    const char *rel;
    mount_point_t *mp = resolve_mount(abs, &rel);
    if (!mp) return -1;

    if (!fs_drivers[mp->fs_id].ops.mknod)
        return -1;
    if (((mode & 0170000) == 0060000 || (mode & 0170000) == 0020000) &&
        !vfs_has_cap(CAP_MKNOD))
        return -EPERM;      /* device nodes require CAP_MKNOD */
    if (!vfs_has_cap(CAP_FSETID))
        mode &= ~(uint32_t)(04000 | 02000);  /* no setuid/setgid without cap */
    {
        int pr = vfs_check_parent(abs, 2 | 1, NULL);
        if (pr < 0)
            return pr;
    }
    {
        int r = fs_drivers[mp->fs_id].ops.mknod(mp->fs_private, rel, mode, dev);
        if (r == 0)
            vfs_assign_owner(mp, rel);
        return r;
    }
}

int fs_utime_ns(const char *path, uint64_t atime, uint32_t atime_nsec,
                uint64_t mtime, uint32_t mtime_nsec)
{
    if (!path) return -1;
    char abs[MAX_PATH_LEN];
    if (resolve_path(path, abs, sizeof(abs)) != 0) return -1;
    { int lr = vfs_resolve_links(abs, sizeof(abs), 1); if (lr < 0) return lr; }

    const char *rel;
    mount_point_t *mp = resolve_mount(abs, &rel);
    if (!mp) return -1;
    fs_ops_t *ops = &fs_drivers[mp->fs_id].ops;
    if (!ops->utime && !ops->utime_ns)
        return -1;
    {
        stat_t st;
        if (vfs_stat_abs(abs, &st) == 0 &&
            !vfs_has_cap(CAP_FOWNER) &&
            current->fsuid != st.uid) {
            if (vfs_perm_check(&st, 2) < 0)
                return -EACCES;
        }
    }
    if (ops->utime_ns)
        return ops->utime_ns(mp->fs_private, rel, atime, atime_nsec,
                             mtime, mtime_nsec);
    return ops->utime(mp->fs_private, rel, atime, mtime);
}

int fs_utime(const char *path, uint64_t atime, uint64_t mtime)
{
    return fs_utime_ns(path, atime, 0, mtime, 0);
}

int fs_futime_ns(int fd, uint64_t atime, uint32_t atime_nsec,
                 uint64_t mtime, uint32_t mtime_nsec)
{
    fd_entry_t *fde = find_fd_entry(fd);
    if (!fde || !fde->file)
        return -EBADF;

    open_file_t *file = fde->file;
    fs_ops_t *ops = fs_get_ops(file->fs_id);
    if (ops && ops->fstat) {
        stat_t st;
        if (ops->fstat(file->file_private, &st) == 0 &&
            !vfs_has_cap(CAP_FOWNER) &&
            current->fsuid != st.uid && vfs_perm_check(&st, 2) < 0)
            return -EACCES;
    }
    if (ops && ops->futime_ns)
        return ops->futime_ns(file->file_private, atime, atime_nsec,
                              mtime, mtime_nsec);
    if (ops && ops->futime)
        return ops->futime(file->file_private, atime, mtime);
    if (file->path[0])
        return fs_utime_ns(file->path, atime, atime_nsec,
                           mtime, mtime_nsec) < 0 ? -ENOENT : 0;
    return -ENOSYS;
}

int fs_futime(int fd, uint64_t atime, uint64_t mtime)
{
    return fs_futime_ns(fd, atime, 0, mtime, 0);
}

int fs_chown(const char *path, int uid, int gid)
{
    if (!path) return -1;
    char abs[MAX_PATH_LEN];
    if (resolve_path(path, abs, sizeof(abs)) != 0) return -1;
    { int lr = vfs_resolve_links(abs, sizeof(abs), 1); if (lr < 0) return lr; }

    const char *rel;
    mount_point_t *mp = resolve_mount(abs, &rel);
    if (!mp) return -1;

    if (!fs_drivers[mp->fs_id].ops.chown)
        return -ENOSYS;
    {
        stat_t st;
        if (vfs_stat_abs(abs, &st) < 0)
            return -ENOENT;
        int cap_chown = vfs_has_cap(CAP_CHOWN);
        if (!cap_chown) {
            if (current->fsuid != st.uid)
                return -EPERM;
            if (uid != -1)
                return -EPERM;           /* only CAP_CHOWN may change owner */
            if (gid != -1 && !vfs_cred_in_group((uint32_t)gid))
                return -EPERM;           /* owner may only chgrp to own group */
        }
        int r = fs_drivers[mp->fs_id].ops.chown(mp->fs_private, rel, uid, gid);
        if (r == 0) {
            /* chown clears setuid/setgid bits unless CAP_FSETID. */
            if (!vfs_has_cap(CAP_FSETID))
                (void)fs_drivers[mp->fs_id].ops.chmod(mp->fs_private, rel,
                                                      st.mode & ~(uint32_t)(04000 | 02000));
            inotify_notify(abs, IN_ATTRIB, NULL);
        }
        return r;
    }
}

int fs_fchown(int fd, int uid, int gid)
{
    fd_entry_t *fde = find_fd_entry(fd);
    if (!fde || !fde->file) return -EBADF;
    if (fde->file->pipe || fde->file->fs_id < 0 ||
        fde->file->fs_id >= MAX_MOUNT_POINTS)
        return -EBADF;

    if (!fs_drivers[fde->file->fs_id].ops.fchown)
        return -ENOSYS;
    stat_t st;
    if (fs_drivers[fde->file->fs_id].ops.fstat &&
        fs_drivers[fde->file->fs_id].ops.fstat(fde->file->file_private, &st) == 0) {
        int cap_chown = vfs_has_cap(CAP_CHOWN);
        if (!cap_chown) {
            if (current->fsuid != st.uid)
                return -EPERM;
            if (uid != -1)
                return -EPERM;
            if (gid != -1 && !vfs_cred_in_group((uint32_t)gid))
                return -EPERM;
        }
        if (!vfs_has_cap(CAP_FSETID) &&
            fs_drivers[fde->file->fs_id].ops.fchmod)
            (void)fs_drivers[fde->file->fs_id].ops.fchmod(
                fde->file->file_private, st.mode & ~(uint32_t)(04000 | 02000));
    }
    int r = fs_drivers[fde->file->fs_id].ops.fchown(fde->file->file_private,
                                                    uid, gid);
    return r;
}

int fs_statfs(const char *path, fs_statfs_t *buf)
{
    if (!path || !buf) return -EINVAL;
    char abs[MAX_PATH_LEN];
    if (resolve_path(path, abs, sizeof(abs)) != 0) return -ENOENT;

    const char *rel;
    mount_point_t *mp = resolve_mount(abs, &rel);
    if (!mp) return -ENOENT;

    if (!fs_drivers[mp->fs_id].ops.statfs)
        return -ENOSYS;
    return fs_drivers[mp->fs_id].ops.statfs(mp->fs_private, buf);
}

int fs_fstatfs(int fd, fs_statfs_t *buf)
{
    if (!buf) return -EINVAL;
    fd_entry_t *fde = find_fd_entry(fd);
    if (!fde || !fde->file) return -EBADF;
    if (fde->file->pipe || fde->file->fs_id < 0 ||
        fde->file->fs_id >= MAX_MOUNT_POINTS)
        return -EBADF;

    if (!fs_drivers[fde->file->fs_id].ops.statfs)
        return -ENOSYS;
    return fs_drivers[fde->file->fs_id].ops.statfs(fde->file->fs_private, buf);
}

int fs_fchdir(int fd)
{
    fd_entry_t *fde = find_fd_entry(fd);
    if (!fde || !fde->file) return -EBADF;
    if (fde->file->pipe || fde->file->fs_id < 0 ||
        fde->file->fs_id >= MAX_MOUNT_POINTS)
        return -ENOTDIR;

    int fs_id = fde->file->fs_id;

    /* The fd must be a directory.  Verify via fstat. */
    if (fs_drivers[fs_id].ops.fstat) {
        stat_t st;
        if (fs_drivers[fs_id].ops.fstat(fde->file->file_private, &st) != 0)
            return -EINVAL;
        if (st.type != DT_DIR)
            return -ENOTDIR;
    }

    /* Resolve the directory back to an absolute path (fchdir on Linux
     * works even after the path is renamed/unlinked; our simple path-based
     * cwd requires a resolvable path, so support what the FS can give us). */
    if (fs_drivers[fs_id].ops.getpath) {
        char buf[MAX_PATH_LEN];
        if (fs_drivers[fs_id].ops.getpath(fde->file->file_private,
                                          buf, sizeof(buf)) != 0)
            return -ENOENT;

        /* Re-resolve so the mount prefix is correct for path lookups. */
        char abs[MAX_PATH_LEN];
        if (resolve_path(buf, abs, sizeof(abs)) != 0)
            return -ENOENT;

        strncpy(current->fs->cwd, abs, MAX_PATH_LEN - 1);
        current->fs->cwd[MAX_PATH_LEN - 1] = '\0';
        return 0;
    }

    return -ENOSYS;
}

int fs_close_range(unsigned int first, unsigned int last)
{
    int closed = 0;

    /* Collect fds first (fs_close mutates the list). */
    list_head_t *pos, *tmp;
    list_for_each_safe(pos, tmp, &current->files->list) {
        fd_entry_t *fde = list_entry(pos, fd_entry_t, node);
        if ((unsigned)fde->fd >= first && (unsigned)fde->fd <= last) {
            fs_close(fde->fd);
            closed++;
        }
    }
    return closed;
}
