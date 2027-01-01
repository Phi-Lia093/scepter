# Scepter kernel modules (kmods)

This document explains how to write, build, load and unload Scepter kernel
modules and how the module loader works.  Scepter currently has **no production
driver kmods**: modules exist so kernel hackers and tests can extend or probe
the kernel from userland.  Test modules live under `tests/` and are never
embedded into the kernel image or a normal `make run` initramfs.

## Format

A `.kmod` is an **ELF32 relocatable i386 object** (`ET_REL`, `EM_386`,
`e_type = 1`).  It is normally produced by compiling a C file and linking it
with `ld.lld -r`.

Rules enforced by the loader (`kernel/kmod.c`):

- The file must be ELF32 `ET_REL` for `EM_386`, at most 4 MiB.
- Only `SHT_PROGBITS`/`SHT_NOBITS` sections with `SHF_ALLOC` are loaded, into
  one contiguous kernel allocation; `.bss` is zeroed.
- Undefined symbols are resolved **only** against the kernel's exported
  KALLSYMS table (see below).  Null symbols and section symbols are ignored.
- Relocations supported: `R_386_32` and `R_386_PC32`.  Any other relocation,
  an out-of-range relocation offset or a missing symbol fails the load with
  `-ENOEXEC` / `-ENOENT`; nothing is registered.
- The module must define a global `kmod_init` with signature `int
  kmod_init(void)`.  It may also define `void kmod_exit(void)`.  If
  `kmod_init` returns non-zero the load fails and the module is not
  registered.
- Module names are taken from the file name (`.kmod` stripped).  Loading the
  same name twice returns `-EEXIST`; unloading unknown names returns
  `-ENOENT`.

## Lifecycle

1. `insmod /path/to/foo.kmod` — userland calls syscall **128**
   (`SYS_INIT_MODULE`).  The kernel reads the file, validates and relocates
   it, then calls `kmod_init()` in ring 0.
2. While loaded, the module appears in `/proc/modules` (`name size`).
3. `rmmod foo` — userland calls syscall **129** (`SYS_DELETE_MODULE`).  The
   kernel calls `kmod_exit()` (if defined), unlinks the module and frees its
   image.

Both syscalls require `euid == 0` (`-EPERM` otherwise).  The kernel itself
never names or loads a module: loading is always initiated by userland
(`initramfs_init` reads `insmod=`/`rmmod=` lines from `/etc/initramfs.conf`
for tests; a normal initramfs does not).

## Writing a kmod

```c
/* tests/example.c */
#include <kmod/kmod.h>

extern void *page_alloc_flags(unsigned long size, unsigned int flags);
extern void page_free(void *addr);
extern unsigned int buddy_free_pages(void);

static unsigned int saved;

int kmod_init(void)
{
    saved = buddy_free_pages();
    void *p = page_alloc_flags(4096, 0x0002);   /* MEM_MAP */
    if (!p)
        return -1;                              /* load fails cleanly */
    page_free(p);
    printk("[example] free=%u\n", saved);
    return 0;                                   /* success */
}

void kmod_exit(void)
{
    printk("[example] bye\n");
}
```

`include/kmod/kmod.h` is the small SDK header: `printk`, `kalloc`, `kfree`,
`MODULE_INFO(desc)`.  Any other kernel function can be declared `extern`
manually as long as it is exported in KALLSYMS.

### KALLSYMS

The kernel exports a table of non-internal symbols generated at build time
(`tools/gen_kallsyms.sh`, from `llvm-nm` on the bootstrap-linked kernel) and
embeds it in the kernel.  Interfaces:

- `uintptr_t kallsyms_lookup(const char *name)` — used by the loader.
- `/proc/kallsyms` — lists `AAAAXXXX T name` for each exported symbol
  (root-only, mode 0400).  Userland test drivers (e.g. `testmod sym`) parse
  this file; there is no separate non-Linux symbol-lookup syscall.

The table is rebuilt automatically by the Makefile's two-link bootstrap
dependency chain (`kernel.nosym.elf` -> generated source -> final kernel), so
modules see the current kernel symbols.

## Building kmods

The build step is `tools/build_kmods.sh` / `make kmods`.  It compiles every `*.c` in a
source directory (default `tests/`) for `i386-unknown-none-elf` with the
kernel's integer-only flags (`-march=i486 -mno-80387 -mno-mmx -mno-sse
-mno-sse2 -mgeneral-regs-only -fno-pic -fno-pie -fno-stack-protector
-ffreestanding -fno-builtin`) against `include/`, then links each object with
`ld.lld -r` into `<name>.kmod` under `build/kmods/`.

```sh
make kmods
# or, with explicit overrides:
KMOD_SRC=tests KMOD_OUT=build/kmods bash tools/build_kmods.sh
```

`tools/build_initramfs.sh` embeds `build/kmods/*.kmod` under `/lib/modules/`
only when passed `--with-modules`.  The normal `make initramfs` and `make run`
paths pass `--no-modules`.  `make matrix` builds the modules and loads them in
the initramfs init via `insmod=`/`rmmod=` config lines.

## Safety notes

- Module code executes in ring 0 with full privilege.  There is no sandbox,
  no address-space isolation and no symbol whitelist beyond what KALLSYMS
  exports.  Only load modules you trust; keep `/lib/modules` writable by root
  only, and prefer loading from the initramfs or a root-owned filesystem.
- Loader validation prevents out-of-bounds section copies and unsupported
  relocations, but a module can still crash the kernel deliberately (e.g.
  invalid pointers, infinite loops, disabling interrupts).  Modules run with
  interrupts enabled; long-running init code blocks the system like any kernel
  code.
- `rmmod` does not check for in-use resources other than removing the module
  from the list; a module must arrange its own reference counting (e.g.
  unregister devices/callbacks in `kmod_exit`) and must not leave pointers into
  its freed image behind.
- Loads are serialized in the calling process (no locking around concurrent
  insmod calls yet); do not load modules concurrently.
- `kmod_init` failing after allocating kernel resources must clean them up
  itself before returning non-zero; the loader only frees the module image.

## Tests

Current kmods under `tests/`:

- `ksmoke.c` — proves `printk` is reachable and init/exit lifecycle runs.
- `memsmoke.c` — allocates a page, checks `buddy_free_pages()` accounting and
  frees it.
- `mmstress.c` — allocates a mix of order-0..order-4 blocks, frees them and
  checks that the free count is restored.
- `mmtest.c` — port of the old in-kernel buddy self-test: order 0..8
  allocate/free, refcount sharing, ISA DMA (< 16 MiB), highmem kmap nesting
  and above-4-GiB mapping when available.

Run them with:

```sh
make matrix TIMEOUT=25
```

which boots 128 MiB on `486`, `pentium`, `pentium3`, `qemu32` and `max` with
the gzip-cpio initramfs (loading/unloading the test kmods), disk-root
chroot, and swap — all test-only code lives in `tests/` and never in the
kernel.
