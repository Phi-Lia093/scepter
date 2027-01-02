# Memory Management

This chapter was split out of [drivers.md](drivers.md). It covers the x86
physical-memory model, virtual address split, allocators, highmem, DMA,
swapping and the block-device page cache.

Last updated: 2027-01-02.

## 1. Runtime layout descriptor (single source of truth)

The virtual address plan and physical discovery are described by one runtime
struct (`include/mm/layout.h`, `struct mm_layout`), filled early in
`mm_init()` by `mm_layout_init()` from the CPU's paging mode and the E820
top:

| Field | Meaning / derivation |
| --- | --- |
| `kernel_virt_base` | `KERNEL_VMA` (0xC0000000): 3 GiB user / 1 GiB kernel split |
| `user_virt_limit`, `user_stack_top` | same as `kernel_virt_base` |
| `user_text_default` | 0x08000000 (ELF load hint) |
| `max_phys_pae` / `max_phys_nonpae` | hardware caps: 64 GiB (PAE), 4 GiB (32-bit PTE) |
| `managed_end` | `min(E820 highest usable end, mode physical cap)` |
| `direct_map_base` | physical base of the direct map (0) |
| `direct_map_limit` | available window `kernel_virt_base - direct_map_base`; the live `mem_direct_map_size` is `min(managed_end, direct_map_limit)` |
| `vmalloc_start` | `align_up(direct_map_base + direct_map_limit, paging granule)` |
| `vmalloc_end` | `fixmap_start - 1` |
| `fixmap_start` | top of the 32-bit space minus `fixmap_slots * PAGE_SIZE` |
| `fixmap_end` | 0xFFFFFFFF |
| `fixmap_slots` | kmap window size (16 pages) |
| `dma_limit` | ISA DMA physical cap 16 MiB, used by buddy zone carving and metadata placement |
| `dma_bounce_bytes` / `dma_bounce_pages` | bounce pool desired bytes / pages |
| `max_order` | buddy `MAX_ORDER` (order 10 = 4 MiB max block) |

The layout is computed at boot: the direct-map window is what remains of the
3 GiB kernel half, vmalloc begins at the aligned end of that window, and
fixmap sits at the top of the 32-bit address space. Named macros
(`KERNEL_VMA`, `KERNEL_DIRECT_MAP_LIMIT`, `KERNEL_VMALLOC_BASE`,
`KERNEL_FIXMAP_BASE`, `ISA_DMA_LIMIT`, `KMAP_SLOTS`, `MAX_ORDER`, ...) are
compile-time defaults/aliases for the same values so hot paths and the boot
page tables stay constant-folded.

The buddy metadata is allocated dynamically from usable lowmem, preferring
above `dma_limit` and never over the boot-protocol initramfs range. Metadata
size is computed from the actual managed page count (`buddy_metadata_size`),
and the 64 GiB PAE limit is checked against `max_phys_pae`.

## 2. Physical memory and paging

`arch/ia32/mm/mminit.c` derives managed memory from the boot protocol E820 map. It
reserves the complement of the usable regions (unlisted PCI/MMIO holes), E820
reserved ranges and the initramfs handoff range, then hands the rest to the
buddy allocator. `mem_detect_highest_end()` returns the top of usable RAM;
`managed_end` is that value clamped by the paging-mode physical cap. The boot
loader selects PAE (64-bit PTEs) from CPUID; 486 without PAE keeps the legacy
two-level path and is limited to 4 GiB. The temporary boot identity map is
dropped after the far jump.

- **Address split:** kernel virtual base 0xC0000000 (3 GiB); user space below
  it; user stack top at `KERNEL_VMA`; default user text at 0x08000000.
- **Direct map:** covers physical RAM up to `min(managed_end, direct_map_limit)`
  at `KERNEL_VMA + phys`. On Pentium+ CR4.PSE maps it with 2 MiB PAE pages or
  4 MiB non-PAE pages above the first 16 MiB; the low 16 MiB and the tail stay
  4 KiB. Kernel mappings are global (CR4.PGE). A kernel-stack guard page in a
  huge direct-map page splits to 4 KiB on demand.
- **Highmem:** physical RAM above the direct map is highmem. User pages and
  COW prefer highmem; page tables, DMA buffers and kernel objects stay lowmem.
- **NX:** on PAE CPUs with CPUID.80000001:EDX.NX, EFER.NXE is set and user
  mappings that are not executable get PTE bit 63; ELF, mmap, stack, COW and
  mprotect maintain it. Non-PAE has no NX.
- **Kmap window:** `fixmap_start..fixmap_end` holds `fixmap_slots` 16 pages
  (LIFO, interrupts disabled); `kmap_page()` returns the direct map for lowmem
  and maps highmem pages into a slot. Blocking I/O uses a lowmem scratch page
  and copies through the kmap window.

## 3. Allocators

- **Buddy:** `mm/buddy.c` has per-order free bitmaps, split/coalesce with the
  buddy XOR relation, explicit DMA/lowmem/highmem zones (no cross-zone
  coalescing), 16-bit per-page refcounts and block-order metadata.
  `max_order` is 10 (4 MiB maximum single allocation). `page_alloc_user_page()`
  prefers highmem; `page_alloc_flags()`/`page_alloc_dma()` cover lowmem/ISA DMA.
- **Slab:** `mm/slab.c` provides small kernel objects over buddy pages.
- **vmalloc/ioremap:** `mm/vmalloc.c` manages the vmalloc region
  (`vmalloc_start..vmalloc_end`) for MMIO and kernel virtual mappings.
  `ioremap()` maps physical pages; `iounmap()` unmaps them.
- **ISA DMA bounce pool:** `mm/dma.c` carves `dma_bounce_pages` pages from the
  DMA zone at `mm_init()` and shares them across DMA drivers. Floppy uses a
  512-byte bounce slot; IDE/AHCI allocate own physically contiguous buffers.
- **VMAs/page faults:** `mm/pagefault.c` handles demand allocation, COW,
  write-protect, mlock and NX faults; `mm/vma.c` manages per-process regions.
- **mlock:** `mlock`/`munlock` split VMAs, mark `VM_LOCKED` and fault pages
  resident; `mlockall` supports `MCL_CURRENT`/`MCL_FUTURE`; `MAP_LOCKED`
  populates on mmap.  `RLIMIT_MEMLOCK` is enforced through the per-mm
  `locked_vm` accounting (including `MAP_LOCKED` and `MCL_FUTURE` mappings);
  unmapping/munlock/munlockall and exec release the charge.  As on Linux,
  memory locks and `MCL_FUTURE` are not inherited by fork and are cleared on
  exec.
- **Hugepages:** `MADV_HUGEPAGE`/`MADV_NOHUGEPAGE` set per-VMA policy flags
  (`VM_HUGEPAGE`/`VM_NOHUGEPAGE`).  A page fault inside a VMA-aligned hugepage
  range allocates a physically contiguous buddy block (2 MiB order-9 with PAE,
  4 MiB order-10 otherwise), zeroes it and maps all 4 KiB subpages; the block
  is tracked by `mm/hugepage.c`, participates in fork/COW/munmap/mprotect and
  is reported in `/proc/meminfo` as `AnonHugePages`/`Hugepagesize`.
  `MADV_HUGEPAGE` is advisory; already-faulted pages are not collapsed.

## 4. File page cache and block-device page cache

### Unified file page cache

`mm/pagecache.c` implements a unified regular-file page cache keyed by
`(fs_id, absolute path, page-aligned file offset)` over the block-backed
filesystems plus tmpfs/initramfs (up to 2048 cached 4 KiB pages, LRU
eviction of unmapped entries).  A cache entry owns one buddy reference and
every user PTE mapping owns another.  `MAP_SHARED` file mappings map the
cache page directly, so writes are immediately visible to `read`/`pread` and
to other mappings of the same file; `MAP_PRIVATE` file faults copy into an
anonymous page so COW and fork isolation are preserved.  Fork shares present
shared pages (including cache pages) with reference-counted COW for private
pages; untouched shared file pages are populated from the cache.

Dirty cache pages are written back by `msync`, `fsync`/`fdatasync`, `sync`,
`sync_file_range`, on unmapping a shared VMA, on LRU eviction, and when an
inode is truncated/unlinked/renamed.  `MADV_DONTNEED` zaps PTEs while keeping
file-cache contents (so dirty shared writes survive and private mappings
reload the latest cache data); `MADV_WILLNEED` and `readahead` populate the
cache; `mincore` reports mapped or cached pages.  `MADV_REMOVE` and
`FALLOC_FL_PUNCH_HOLE|ZERO_RANGE` punch holes through the filesystem hook
(tmpfs) and zero/drop affected cache pages.  `fsync` flushes the path's dirty
cache pages before returning, and `MADV_HUGEPAGE`/`NOHUGEPAGE` policies and
other madvise flags (DONTFORK/DOFORK, DONTDUMP/DODUMP) are applied per VMA.

### Block-device cache

`driver/block/cache.c` is a 512-byte block LRU cache with dirty write-back.
The number of cache entries is sized at boot from detected memory
(`cache_init()`): about 0.5% of detected RAM in 512-byte entries, clamped to
[128, 16384] entries (64 KiB..8 MiB). A 128 MiB machine therefore uses a
1300-entry limit (~650 KiB) while larger machines scale up. Entries are
allocated on demand (not preallocated), so an idle cache costs no pages.
`cache_flush()` writes dirty entries; `cache_invalidate()` drops one entry.

## 5. Hugepage backing

`mm/hugepage.c` tracks physically contiguous hugepage blocks for private
anonymous mappings whose VMA carries `VM_HUGEPAGE` (set via `MADV_HUGEPAGE`).
Eligible faults allocate an order-9 (2 MiB, PAE) or order-10 (4 MiB, non-PAE)
buddy block, zero it and map its 4 KiB subpages through the ordinary page
tables.  The block registry counts every mapping reference; fork adds mapping
references and write faults perform per-4 KiB copy-on-write, unmapping the
last subpage returns the whole block to the buddy allocator.  Swap reclaim
skips hugepage subpages.  `MADV_NOHUGEPAGE` clears the policy; already-present
pages are not collapsed.  This is a contiguous hugepage backing/allocator
implementation (no PMD-level huge TLB entries or background khugepaged).
`/proc/meminfo` reports `AnonHugePages` and `Hugepagesize`.

## 6. Swap

`sys_swapon()` / `sys_swapoff()` (SYS_SWAPON 172 / SYS_SWAPOFF 173 in the
x86 table) configure swap. Two backing types are supported:

- **Partition-as-swap:** the argument is a device path (e.g. `/dev/hdb2`).
  The swap signature (`SWAPSPACE2` at the end of the last page, Linux style)
  is validated and the partition/block device is registered as the swap
  store.
- **File-as-swap:** the argument is a regular file path. The file must have
  the swap signature; its blocks are used through the block-device cache.

`mm/swap.c` implements one active swap area. A swap area must contain the
`SWAPSPACE2` signature at the end of its last 4 KiB page (Linux-style). Each
slot is a 4 KiB page stored through the block layer: partitions/devices use
`bread`/`bwrite` at sector offsets, regular files use `fs_pread`/`fs_pwrite`
(the same block cache). `swap_reclaim_one_page()` picks a private anonymous
`VMA_MMAP` page with refcount 1, writes it to a free slot and replaces the
PTE with a swap entry (non-present, type SWAP, slot index in bits 4..31);
`swap_fault_in()` is called by the page-fault handler for non-present PTEs and
restores the page (and frees the slot). `swapoff` refuses while slots are in
use, otherwise releases the area. There is no swap cache or priority/eviction
policy beyond the slot-bitmap allocator.

## 7. Initramfs (initial root)

The boot loader hands a gzip-compressed newc cpio archive to the kernel as the
initramfs (`boot_info.initramfs_addr/size`).  On disk the archive is the
`initrd.img` file of the boot volume (`bootfs`), a fixed 4 MiB extent exposed
as a normal read/write file by the `bootvol` driver; the BCB records the
active initramfs offset/size/CRC (see [drivers.md](drivers.md), bootvol). `lib/gzip.c` implements a small
RFC1951/1952 gzip/DEFLATE decompressor (stored, fixed and dynamic Huffman
blocks); the compressed format is dispatched through a small table so other
codecs can be added later. `fs/initramfs.c` parses the newc cpio archive and
extracts it into an in-memory tmpfs-backed root registered as `initramfs`.

Boot order with an initramfs:

1. `initramfs` is mounted at `/` as the initial root (provides `/init`,
   `/bin/busybox` with `sh`/`mount`/`umount` applet symlinks, musl
   loader/libc for the dynamic initramfs init, `/etc/...`).
2. The disk root is probed and mounted at `/mnt`; devfs/procfs/tmpfs are
   mounted at `/dev`, `/proc`, `/tmp` and mirrored at `/mnt/dev`, `/mnt/proc`,
   `/mnt/tmp`.
3. The kernel spawns the initramfs `/init` (`userland/initramfs_init.c`). It
   reads `/etc/initramfs.conf` (`chroot=yes|no|/mnt`; default: chroot to `/mnt`
   when `/mnt/init` exists), chroots into the disk root, and execs its
   `/init`. With `chroot=no` (or no disk root) it starts a shell in the
   initramfs instead.
4. After unpacking, the physical initramfs image range is released back to
   the buddy allocator (`buddy_reserved_to_free`).

Without an initramfs the disk root is mounted at `/` exactly as before.
`tools/build_initramfs.sh` builds a gzip-cpio image from `build/musl-root`;
`make matrix` builds it, creates an 8 MiB disk with a 2 MiB swap partition
(`/dev/hdb1`, type 0x82, `SWAPSPACE2` signature), and boots the 128 MiB
maximum-feature matrix for `486`, `pentium`, `pentium3`, `qemu32` and `max`
(initramfs root → disk chroot → `swapon`/`swapoff` from the disk root).
## 8. Verification and limits

- Memory tests are `tests/` kmods (`memsmoke`, `mmstress`) which call the
  exported buddy API through KALLSYMS; they are built by
  `tools/build_kmods.sh` and loaded only during `make matrix`. The old
  in-kernel `mmtest` hook (order 0-10 split/coalesce, refcount, DMA, highmem
  kmap nesting, above-4-GiB mapping, randomized allocate/free) was removed
  from the kernel; the buddy self-test code no longer ships in the kernel.
- `memstress` maps/touches 256 MiB and forks a 64 MiB COW region.
- `mlocktest` verified mlock/munlock/unmapped ENOMEM/MAP_LOCKED/mlockall;
  `tests/user/mem_test.c` verifies RLIMIT_MEMLOCK accounting, non-inheritance
  across fork/exec, page-cache coherence (read/write/pread/pwrite vs shared
  and private mappings, fork sharing, msync/fsync, DONTNEED, MADV_REMOVE,
  fallocate punch-hole, readahead/mincore), madvise flags, RLIMIT_AS
  accounting and MADV_HUGEPAGE block allocation/COW/unmap.
- Swap is exercised from userland: swapon/swapoff use Linux i386 syscall
  numbers 87/115; `make matrix` attaches the
  2 MiB Linux-swap partition `/dev/hdb1` on a second disk and the disk
  root's rc runs `swapon`/`swapoff` (512 pages / 2 MiB), while
  `make run` enables it from `/etc/initramfs.conf` (`swapon=/dev/hdb1`).
  The old kernel `swaptest` hook was removed from the kernel tree.

Kernel modules: see [modding.md](modding.md). Test modules live under
`tests/` and are built by `tools/build_kmods.sh` (`make kmods`); the kernel never loads
hardcoded modules.

Implemented audit items (2026-12-30): gfp-style `page_alloc_gfp()` with
`ALLOC_DMA/LOW/HIGH/ATOMIC/ZERO` zone fallback; per-page owner tagging
(`page_set_owner`/`page_get_owner`, packed owner array in buddy metadata);
allocation-site counters (`buddy_dump_alloc_sites`); double-free/zero-ref/
refcount-overflow detection in the buddy free/ref paths; per-zone free/total
counters and a low watermark (`buddy_zone_watermark`, 32 pages);
a shrinker list (`mm_register_shrinker`/`mm_shrink`) with the block cache
registered as a clean-entry shrinker; `buddy_compact()` falls back to shrinkers
or swap reclaim when an allocation fails; kmap caller/depth tracking with a
slot dump on exhaustion; RLIMIT_AS enforced in mmap and RLIMIT_MEMLOCK
accounting in mlock/munlock/mlockall; the initramfs image range is released
back to the buddy allocator after unpack.  `mmtest` also dump allocation
sites (`buddy_dump_alloc_sites`) when run with mmtest.

Known limits: no swap on non-anonymous/shared mappings; swap is single-area
at a time; no swap cache; no migration-based high-order compaction (only
reclaim retry); no slab poisoning/redzones or NUMA/hotplug; **NUMA/SMP memory
policy is intentionally not implemented** (single CPU/node; `mbind`,
`get_mempolicy`, `set_mempolicy`, `migrate_pages` and `move_pages` are
excluded); hugepage backing uses contiguous blocks mapped through 4 KiB PTEs
without PMD huge mappings or background collapse; initramfs images are
gzip-only (decompression is dispatched through a small table so other codecs
can be added). The `mm_layout` descriptor currently centralizes the region
plan and named caps; the physical E820 metadata placement remains computed as
before.
