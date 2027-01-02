/* memfd_create + file seals backed by anonymous tmpfs files. */
#include "kernel/memfd.h"
#include "kernel/sched.h"
#include "fs/fs.h"
#include "uaccess.h"
#include "errno.h"
#include "lib/string.h"
#include "mm/slab.h"
#include "mm/vma.h"

#define MFD_CLOEXEC 1
#define MFD_ALLOW_SEALING 2
#ifndef F_SEAL_SEAL
#define F_SEAL_SEAL 0x0001
#define F_SEAL_SHRINK 0x0002
#define F_SEAL_GROW 0x0004
#define F_SEAL_WRITE 0x0008
#define F_SEAL_FUTURE_WRITE 0x0010
#endif
typedef struct memfd_entry {
    int used;
    char path[96];
    uint32_t seals;
    uint32_t allow_sealing;
} memfd_entry_t;
static memfd_entry_t mfds[64];
static uint32_t memfd_seq = 1;

static const char *memfd_base(const char *p)
{
    const char *b = p;
    if (!p) return "";
    for (const char *q = p; *q; q++) if (*q == '/') b = q + 1;
    return b;
}
static memfd_entry_t *memfd_find(const char *path)
{
    if (!path) return NULL;
    const char *b = memfd_base(path);
    for (int i = 0; i < 64; i++)
        if (mfds[i].used && !strcmp(memfd_base(mfds[i].path), b)) return &mfds[i];
    return NULL;
}

int memfd_write_allowed(open_file_t *file)
{
    if (!file) return 1;
    memfd_entry_t *m = memfd_find(file->path);
    if (!m) return 1;
    if (m->seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE)) return 0;
    return 1;
}

int memfd_truncate_allowed(open_file_t *file, int fd, uint32_t length)
{
    if (!file) return 1;
    memfd_entry_t *m = memfd_find(file->path);
    if (!m) return 1;
    stat_t st;
    uint32_t old = 0;
    if (fs_fstat(fd, &st) == 0) old = (uint32_t)st.size;
    if (length < old && (m->seals & F_SEAL_SHRINK)) return 0;
    if (length > old && (m->seals & F_SEAL_GROW)) return 0;
    return 1;
}

int memfd_mmap_allowed(open_file_t *file, int flags, int prot)
{
    if (!file) return 1;
    memfd_entry_t *m = memfd_find(file->path);
    if (!m) return 1;
    if ((flags & 1) && (prot & 2) &&
        (m->seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE)))
        return 0;
    return 1;
}

int memfd_add_seals(open_file_t *file, uint32_t seals)
{
    if (!file) return -EBADF;
    memfd_entry_t *m = memfd_find(file->path);
    if (!m) return -EINVAL;
    if (seals & ~(F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW |
                  F_SEAL_WRITE | F_SEAL_FUTURE_WRITE))
        return -EINVAL;
    if ((file->flags & O_ACCMODE) == O_RDONLY) return -EBADF;
    if (!m->allow_sealing) return -EPERM;
    if (m->seals & F_SEAL_SEAL) return -EPERM;
    if (seals & F_SEAL_WRITE) {
        /* Refuse while a writable shared mapping exists in this task. */
        list_head_t *pos;
        if (current && current->mm)
            list_for_each(pos, &current->mm->vma_list) {
                vma_t *v = list_entry(pos, vma_t, list);
                if ((v->vm_flags & VM_SHARED) && (v->vm_flags & VM_WRITE) &&
                    v->vm_file && !strcmp(memfd_base(v->vm_file->path), memfd_base(m->path)))
                    return -EBUSY;
            }
    }
    if ((seals & F_SEAL_SEAL) || (seals & F_SEAL_WRITE))
        m->seals |= seals;
    else
        m->seals |= seals;
    return 0;
}

int memfd_get_seals(open_file_t *file)
{
    if (!file) return -EBADF;
    memfd_entry_t *m = memfd_find(file->path);
    if (!m) return -EINVAL;
    return (int)m->seals;
}

int sys_memfd_create(const char *uname, unsigned int flags)
{
    if (flags & ~(MFD_CLOEXEC | MFD_ALLOW_SEALING)) return -EINVAL;
    if (!uname) return -EFAULT;
    char name[256];
    int n = 0;
    for (; n < 255; n++) {
        char c;
        if (copy_from_user(&c, uname + n, 1) < 0) return -EFAULT;
        name[n] = c;
        if (!c) break;
    }
    if (n == 255 && name[255 - 1] != 0) return -ENAMETOOLONG;
    name[255] = 0;
    memfd_entry_t *m = NULL;
    for (int i = 0; i < 64; i++)
        if (!mfds[i].used) { m = &mfds[i]; break; }
    if (!m) return -EMFILE;
    memset(m, 0, sizeof(*m));
    m->used = 1;
    m->allow_sealing = (flags & MFD_ALLOW_SEALING) ? 1 : 0;
    uint32_t id = memfd_seq++;
    /* Build a unique hidden path in the writable tmpfs. */
    char path[96];
    {
        const char *pre = "/tmp/.memfd_";
        int i = 0;
        for (; pre[i] && i < 80; i++) path[i] = pre[i];
        char num[16]; int k = 0; uint32_t v = id;
        do { num[k++] = (char)('0' + v % 10); v /= 10; } while (v);
        while (k > 0) path[i++] = num[--k];
        path[i] = 0;
    }
    strncpy(m->path, path, sizeof(m->path) - 1);
    int fd = fs_open(m->path, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0) { memset(m, 0, sizeof(*m)); return fd; }
    if (flags & MFD_CLOEXEC) fs_set_cloexec(fd, 1);
    return fd;
}
