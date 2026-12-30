/* ============================================================================
 * Kernel module loader (.kmod = ELF32 ET_REL relocatable object)
 *
 * Loaded only through the insmod syscall (userland); the kernel never
 * hardcodes a module name or path.  A .kmod contains relocatable sections and
 * symbols; it exports `kmod_init` (int (*)(void)) and optionally `kmod_exit`
 * (void (*)(void)).  Undefined symbols are resolved only through the
 * exported KALLSYMS table.  Relocations supported: R_386_32 and R_386_PC32.
 *
 * Safety: the ELF header, section table, symbol table, relocation ranges and
 * section bounds are all validated before any relocation or call.  The module
 * is loaded into one contiguous allocation; any failure frees it and leaves
 * no module registered.  Module code runs in ring 0, so only trusted modules
 * (installed under /lib/modules with root-only write access) should be loaded.
 * ============================================================================ */

#include "kernel/kmod.h"
#include "kernel/kallsyms.h"
#include "kernel/sched.h"
#include "fs/fs.h"
#include "mm/slab.h"
#include "lib/printk.h"
#include "lib/string.h"
#include "errno.h"
#include <stdint.h>
#include <stddef.h>

#define ELF_MAGIC 0x464C457Fu
#define ET_REL    1
#define EM_386    3
#define SHT_PROGBITS 1
#define SHT_SYMTAB   2
#define SHT_RELA     4
#define SHT_STRTAB   3
#define SHT_REL      9
#define SHT_NOBITS   8
#define SHF_ALLOC  0x2
#define SHF_EXECINSTR 0x4
#define SHF_WRITE  0x1
#define R_386_32   1
#define R_386_PC32 2

typedef struct {
    uint8_t  e_ident[16];
    uint16_t e_type, e_machine;
    uint32_t e_version, e_entry, e_phoff, e_shoff, e_flags;
    uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
} __attribute__((packed)) elf32_hdr_t;

typedef struct {
    uint32_t sh_name, sh_type, sh_flags, sh_addr, sh_offset, sh_size;
    uint32_t sh_link, sh_info, sh_addralign, sh_entsize;
} __attribute__((packed)) elf32_shdr_t;

typedef struct {
    uint32_t st_name, st_value, st_size;
    uint8_t  st_info, st_other;
    uint16_t st_shndx;
} __attribute__((packed)) elf32_sym_t;

typedef struct {
    uint32_t r_offset, r_info;
} __attribute__((packed)) elf32_rel_t;

static struct kmod *kmod_head;

struct kmod *kmod_list_head(void) { return kmod_head; }

struct kmod *kmod_find(const char *name)
{
    if (!name) return NULL;
    for (struct kmod *m = kmod_head; m; m = m->next)
        if (strcmp(m->name, name) == 0)
            return m;
    return NULL;
}

const char *kmod_name_from_path(const char *path)
{
    const char *base = path;
    for (const char *p = path; *p; p++)
        if (*p == '/') base = p + 1;
    return base;
}

static int kmod_read_file(const char *path, uint8_t **out, size_t *out_len)
{
    stat_t st;
    int fd;
    uint8_t *buf;

    if (fs_stat(path, &st) != 0)
        return -ENOENT;
    if (st.type != DT_REG || st.size == 0 || st.size > 4u * 1024u * 1024u)
        return -EINVAL;
    fd = fs_open(path, O_RDONLY, 0);
    if (fd < 0)
        return -EACCES;
    buf = (uint8_t *)kalloc(st.size);
    if (!buf) {
        fs_close(fd);
        return -ENOMEM;
    }
    int got = fs_read(fd, buf, st.size);
    fs_close(fd);
    if (got != (int)st.size) {
        kfree(buf);
        return -EIO;
    }
    *out = buf;
    *out_len = st.size;
    return 0;
}

static void kmod_clear_name(char *name, const char *path)
{
    const char *base = kmod_name_from_path(path);
    size_t n = strlen(base);
    if (n > sizeof(((struct kmod *)0)->name) - 1)
        n = sizeof(((struct kmod *)0)->name) - 1;
    memcpy(name, base, n);
    name[n] = '\0';
    if (n > 5 && strcmp(name + n - 5, ".kmod") == 0)
        name[n - 5] = '\0';
}

/* Validate and load a .kmod image held in `buf`. */
static struct kmod *kmod_load_image(const char *image_name, uint8_t *buf,
                                    size_t len)
{
    const elf32_hdr_t *eh = (const elf32_hdr_t *)buf;
    const elf32_shdr_t *sh;
    struct kmod *m = NULL;
    uint32_t alloc_size = 0;
    uint8_t *arena;
    uint32_t sec_off[64];
    int nsect;

    if (len < sizeof(*eh) || *(const uint32_t *)eh->e_ident != ELF_MAGIC) {
        printk("[kmod] bad magic len=%u\n", (uint32_t)len);
        return NULL;
    }
    if (eh->e_type != ET_REL || eh->e_machine != EM_386) {
        printk("[kmod] bad type=%u machine=%u\n", eh->e_type, eh->e_machine);
        return NULL;
    }
    if (eh->e_shoff == 0 || eh->e_shentsize != sizeof(elf32_shdr_t) ||
        eh->e_shnum == 0 || eh->e_shnum > 64) {
        printk("[kmod] bad shdr off=%u ent=%u num=%u\n", eh->e_shoff,
               eh->e_shentsize, eh->e_shnum);
        return NULL;
    }
    if (eh->e_shoff + (uint32_t)eh->e_shnum * sizeof(elf32_shdr_t) > len)
        return NULL;
    sh = (const elf32_shdr_t *)(buf + eh->e_shoff);
    nsect = eh->e_shnum;

    /* Compute arena size for allocatable sections. */
    for (int i = 0; i < nsect; i++) {
        if (!(sh[i].sh_flags & SHF_ALLOC) || sh[i].sh_size == 0)
            continue;
        if (sh[i].sh_type != SHT_PROGBITS && sh[i].sh_type != SHT_NOBITS)
            continue;
        alloc_size = (alloc_size + 15u) & ~15u;
        alloc_size += sh[i].sh_size;
        if (alloc_size > 8u * 1024u * 1024u || alloc_size < sh[i].sh_size) {
            printk("[kmod] arena too big\n");
            return NULL;
        }
    }
    if (alloc_size == 0) {
        printk("[kmod] no alloc sections shnum=%d\n", nsect);
        return NULL;
    }

    arena = (uint8_t *)kalloc(alloc_size);
    if (!arena)
        return NULL;
    {
        uint32_t pos = 0;
        for (int i = 0; i < nsect; i++) {
            sec_off[i] = 0;
            if (!(sh[i].sh_flags & SHF_ALLOC) || sh[i].sh_size == 0)
                continue;
            pos = (pos + 15u) & ~15u;
            sec_off[i] = pos;
            if (sh[i].sh_type == SHT_NOBITS) {
                memset(arena + pos, 0, sh[i].sh_size);
            } else {
                if (sh[i].sh_offset + sh[i].sh_size > len) {
                    kfree(arena);
                    return NULL;
                }
                memcpy(arena + pos, buf + sh[i].sh_offset, sh[i].sh_size);
            }
            pos += sh[i].sh_size;
        }
    }

    /* Resolve symbols from the symtab, then apply relocations. */
    {
        const elf32_shdr_t *symsh = NULL;
        const elf32_sym_t *syms = NULL;
        uint32_t nsyms = 0;
        const char *strtab = NULL;

        for (int i = 0; i < nsect; i++) {
            if (sh[i].sh_type != SHT_SYMTAB)
                continue;
            if (sh[i].sh_offset + sh[i].sh_size > len ||
                sh[i].sh_entsize != sizeof(elf32_sym_t) ||
                sh[i].sh_link >= (uint32_t)nsect)
                goto fail;
            symsh = &sh[i];
            syms = (const elf32_sym_t *)(buf + sh[i].sh_offset);
            nsyms = sh[i].sh_size / sizeof(elf32_sym_t);
            strtab = (const char *)buf + sh[sh[i].sh_link].sh_offset;
            if (sh[i].sh_link < (uint32_t)nsect &&
                sh[sh[i].sh_link].sh_offset + sh[sh[i].sh_link].sh_size > len)
                goto fail;
            break;
        }
        if (!syms)
            goto fail;

        /* Patch each symbol's st_value to its resolved address. */
        for (uint32_t i = 1; i < nsyms; i++) {
            elf32_sym_t *s = (elf32_sym_t *)&syms[i];
            const char *name = (s->st_name < (sh[symsh->sh_link].sh_size))
                                   ? strtab + s->st_name : "";
            if (s->st_shndx == 0) {
                if (name[0] == '\0')
                    continue;
                uintptr_t addr = kallsyms_lookup(name);
                if (addr == 0) {
                    printk("[kmod] unresolved symbol '%s'\n", name);
                    goto fail;
                }
                s->st_value = (uint32_t)addr;
            } else if (s->st_shndx < (uint16_t)nsect) {
                uint32_t idx = s->st_shndx;
                if (sh[idx].sh_flags & SHF_ALLOC)
                    s->st_value += sec_off[idx] + (uint32_t)(uintptr_t)arena;
            }
        }

        for (int i = 0; i < nsect; i++) {
            const elf32_rel_t *rels;
            uint32_t nrel;
            uint32_t target;
            if (sh[i].sh_type != SHT_RELA && sh[i].sh_type != SHT_REL)
                continue;
            if (sh[i].sh_offset + sh[i].sh_size > len ||
                sh[i].sh_entsize != sizeof(elf32_rel_t) ||
                sh[i].sh_info >= (uint32_t)nsect)
                goto fail;
            rels = (const elf32_rel_t *)(buf + sh[i].sh_offset);
            nrel = sh[i].sh_size / sizeof(elf32_rel_t);
            target = sh[i].sh_info;
            for (uint32_t r = 0; r < nrel; r++) {
                uint32_t rinfo = rels[r].r_info;
                uint32_t type = rinfo & 0xffu;
                uint32_t symidx = rinfo >> 8;
                uint32_t off = rels[r].r_offset;
                uint32_t *loc;
                uint32_t addend;

                if (!(sh[target].sh_flags & SHF_ALLOC) || symidx >= nsyms)
                    goto fail;
                if (off + 4 > sh[target].sh_size)
                    goto fail;
                loc = (uint32_t *)(arena + sec_off[target] + off);
                addend = *loc;
                {
                    uint32_t sval = syms[symidx].st_value;
                    if (type == R_386_32)
                        *loc = sval + addend;
                    else if (type == R_386_PC32)
                        *loc = sval + addend - (uint32_t)(uintptr_t)loc;
                    else
                        goto fail;
                }
            }
        }

        /* Find kmod_init / kmod_exit by symbol name. */
        {
            int (*init_fn)(void) = NULL;
            void (*exit_fn)(void) = NULL;
            for (uint32_t i = 0; i < nsyms; i++) {
                const char *name = (syms[i].st_name < sh[symsh->sh_link].sh_size)
                                       ? strtab + syms[i].st_name : "";
                if (strcmp(name, "kmod_init") == 0)
                    init_fn = (int (*)(void))(uintptr_t)syms[i].st_value;
                else if (strcmp(name, "kmod_exit") == 0)
                    exit_fn = (void (*)(void))(uintptr_t)syms[i].st_value;
            }
            if (!init_fn) {
                printk("[kmod] no kmod_init\n");
                goto fail;
            }

            m = (struct kmod *)kalloc(sizeof(struct kmod));
            if (!m)
                goto fail;
            memset(m, 0, sizeof(*m));
            strncpy(m->name, image_name, sizeof(m->name) - 1);
            m->base = arena;
            m->size = alloc_size;
            m->init_fn = init_fn;
            m->exit_fn = exit_fn;
            m->next = NULL;
        }
    }
    return m;

fail:
    kfree(arena);
    return NULL;
}

int kmod_insmod(const char *path)
{
    uint8_t *buf;
    size_t len;
    char name[64];
    struct kmod *m;

    if (!path || !*path)
        return -EINVAL;
    kmod_clear_name(name, path);
    if (kmod_find(name))
        return -EEXIST;

    int r = kmod_read_file(path, &buf, &len);
    if (r < 0)
        return r;
    m = kmod_load_image(name, buf, len);
    kfree(buf);
    if (!m)
        return -ENOEXEC;

    if (m->init_fn() != 0) {
        printk("[kmod] %s: init failed\n", m->name);
        kfree(m->base);
        kfree(m);
        return -ENOEXEC;
    }
    m->next = kmod_head;
    kmod_head = m;
    printk("[kmod] loaded %s (%u bytes)\n", m->name, (uint32_t)m->size);
    return 0;
}

int kmod_rmmod(const char *name)
{
    struct kmod **pp = &kmod_head;
    struct kmod *m;

    if (!name || !*name)
        return -EINVAL;
    while ((m = *pp) != NULL) {
        if (strcmp(m->name, name) == 0)
            break;
        pp = &m->next;
    }
    if (!m)
        return -ENOENT;
    if (m->exit_fn)
        m->exit_fn();
    *pp = m->next;
    kfree(m->base);
    kfree(m);
    printk("[kmod] removed %s\n", name);
    return 0;
}
