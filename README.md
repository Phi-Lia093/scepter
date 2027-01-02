# Scepter

A small hobby operating system for **32-bit x86 (486 and later)**.

This tree targets 32-bit x86 (486 and later).  The earlier amd64 port,
GRUB/multiboot and Linux-only build scripts are gone.  The architecture
implementation now lives under [`arch/ia32`](arch/ia32/README.md) (P1
mechanical split; see [SMP progress](docs/smp-progress.md)); the path
statement and build configuration are described below.  The canonical build
uses **GNU Make + bash** with Clang/LLD; it does not invoke CMake, Ninja or
Python.  It builds the kernel and boot loader, the pinned musl sysroot, static
BusyBox, the Scepter-specific musl userland, an initramfs, all disk parts, and
a bootable 128 MiB disk image.

Current implementation references:
[driver/CPU/memory reference](docs/drivers.md),
[syscall reference](docs/syscalls.md),
[Linux UAPI support on x86](docs/linux-cap.md), the
[networking chapter](docs/net.md) and the
[threading chapter](docs/threads.md), the
[driver UAPI parity plan](docs/driver-plan.md) with
[procfs](docs/procfs-plan.md) and [sysfs](docs/sysfs-plan.md) plans.
The [SMP + kernel preemption audit and plan](docs/smp-preempt-audit.md), the
[`/arch/ia32` split design](docs/arch-ia32.md) and the
[locking/atomic-context rules](docs/locking.md) are planning documents for
the next phase; they do not describe features enabled in this build.

## Requirements

| Tool | Needed for |
| --- | --- |
| GNU Make 4.3+ and bash | build orchestration and shell build steps |
| LLVM: `clang`, `ld.lld`, `llvm-objdump`, `llvm-nm`, `llvm-ar`, `llvm-ranlib` | kernel, boot loader, musl, userland, ISA check |
| host `gcc` + `make`, `bzip2` | BusyBox build helpers |
| `cpio`, `gzip`, `find` (GNU findutils), coreutils | initramfs and image helpers |
| `mke2fs`, `debugfs`, `e2fsck`, `fakeroot` | ext2 root filesystem and image validation |
| QEMU: `qemu-system-i386` | running the image |
| netcat-openbsd (`nc -U`) | graceful QEMU shutdown in headless runs |

On Debian/Ubuntu/WSL2 these are available from:

```sh
sudo apt-get install build-essential make clang lld llvm cpio gzip \
    e2fsprogs fakeroot bzip2 qemu-system-x86 netcat-openbsd
```

The Makefile searches `PATH` and honors both Make variables and the former
environment overrides:

```text
CLANG / SCEPTER_CLANG       ld.lld / SCEPTER_LLD      llvm-objdump / SCEPTER_OBJDUMP
llvm-nm / SCEPTER_NM        llvm-ar / SCEPTER_AR      llvm-ranlib / SCEPTER_RANLIB
HOSTCC                      QEMU / SCEPTER_QEMU        JOBS
```

For example: `make CLANG=/opt/llvm/bin/clang QEMU=/usr/local/bin/qemu-system-i386`.

## Build system overview

```text
Makefile                  kernel, boot loader, musl, userland, images, run
tools/build_musl.sh       i486 musl 1.2.6 static + shared sysroot
tools/build_busybox.sh    BusyBox 1.36.1 static against musl
tools/build_userland.sh   init/login/su/sudo/testmod + /etc user database
tools/build_initramfs.sh  gzip-compressed newc cpio initramfs
tools/build_kmods.sh      tests/*.c -> build/kmods/*.kmod
tools/gen_kallsyms.sh     linked ELF + llvm-nm -> kallsyms_data.c
tools/check_kernel_isa.sh reject compiler-generated x87/SIMD in the kernel
tools/mk_parts.sh         build/parts: MBR + 16 MiB bootfs + ext2 root
  tools/mk_mbr.sh         stage1 + partition table + 0x55AA
  tools/mk_bootpart.sh    bootfs superblock + BCB + kernel.img + initrd.img
  tools/mk_rootfs.sh      rootfs staging, BusyBox symlinks and mke2fs
tools/assemble_image.sh   copy the three parts into the 128 MiB disk
tools/mk_swap.sh          new 8 MiB disk with a type-0x82 swap partition
tools/validate_image.sh   validate MBR, bootfs, BCB, CRCs and ext2 magic
tools/run.sh              QEMU launch, swap attachment, headless serial tail
tools/run_matrix.sh       optional 486/pentium/pentium3/qemu32/max test matrix
tools/lib.sh              shared shell helpers and disk-layout constants
```

The kernel is compiled with `clang --target=i386-unknown-none-elf -m32
-march=i386` and the same integer-only/hardening flags as before.  It links at
`0xC0100000` (physical load address `0x00100000`) and is copied to
`boot/kernel.elf`.  A table-less bootstrap kernel is linked first so its
exported symbols can be derived with `llvm-nm`; the final kernel is then
linked with that generated KALLSYMS table.  The stage-1 and stage-2 raw boot
binaries are linked at their BIOS load addresses with `ld.lld -m elf_i386`.

## musl sysroot

The pinned musl source is vendored at `third_party/musl`.  Build the i486
static and shared sysroot with:

```sh
make musl
```

The script copies the source into `build-musl/musl-1.2.6`, configures with
`clang --target=i386-linux-musl`, builds both `libc.a` and `libc.so` with the
project's `runtime/compiler_rt.c` included, and installs:

```text
build-musl/sysroot/usr/include
build-musl/sysroot/usr/lib/libc.a
build-musl/sysroot/usr/lib/libc.so
build-musl/sysroot/usr/lib/libcompiler_rt.a
build-musl/sysroot/lib/ld-musl-i386.so.1
```

`make -B musl` forces a clean sysroot rebuild.  The Make target tracks the
vendored musl files and the runtime source for ordinary incremental use.

## BusyBox and Scepter userland

BusyBox 1.36.1 is a git submodule at `third_party/busybox`.  Fetch it with:

```sh
git submodule update --init --recursive
```

BusyBox is built statically against the musl sysroot.  The pinned configuration
is `tools/busybox.config` (static, fast-func disabled for clang, BusyBox
login/su disabled because Scepter keeps its own setuid login/su/sudo).
Applet paths are written to `build/busybox.links`; the ext2 and initramfs
builders materialize the needed symlinks, so no host symlink privilege is
required during the build.

On Clang 22 the copied BusyBox build tree is patched to use
`XZALLOC_CONST_PTR` for applets that initialize large globals with
`SET_PTR_TO_GLOBALS(xzalloc(...))`; the submodule itself stays pristine.
BusyBox uses its built-in TLS engine (`CONFIG_FEATURE_WGET_HTTPS`), with
the external OpenSSL helper disabled; `wget https://...` works, but the
internal TLS implementation does not validate certificates.  See
[docs/net.md](docs/net.md) for the networking and TLS details.

```sh
make busybox       # build/busybox-root/busybox + build/busybox.links
make userland      # BusyBox + init/login/su/sudo/testmod + /etc users
```

`make userland` builds the Scepter-specific dynamically linked musl programs
from `userland/` into `build/musl-root`, copies the musl loader/libc, runs
`tools/mkusers.sh` for `/etc/passwd`, `/etc/group`, `/etc/shadow` and
`/etc/sudoers`, and copies BusyBox to `/bin/busybox`.  BusyBox compiles
against the Linux 2.6.32 UAPI headers vendored in `third_party/linux-uapi` (compatibility baseline lowered from 3.2 to 2.6.32).

## SMP/preemption build configuration (P0 scaffolding)

The accepted SMP/preemption plan is tracked in
[progress](docs/smp-progress.md).  P0 adds the configuration surface without
enabling any new behaviour yet:

```sh
make config             # print ARCH / CONFIG_* / QEMU topology values
make ARCH=ia32          # default (only implemented architecture)
make CONFIG_NR_CPUS=8   # reserved for later Parts
make run SMP=2          # QEMU convenience: -smp 2 (build stays UP for now)
make run QEMU_SMP=2 MACHINE=pc QEMU_EXTRA_ARGS="-cpu qemu32"
```

Defaults preserve the current single-CPU, non-preemptible kernel:
`CONFIG_SMP=0`, `CONFIG_NR_CPUS=8`, `CONFIG_PREEMPT=none`,
`CONFIG_DEBUG_LOCKS=0`, `CONFIG_SMP_BRINGUP_BKL=0`.  Requesting a reserved
non-default value currently fails early with a clear message instead of
silently building something else; future Parts lift each guard as its
implementation and test gate land.  Verification for P0 is
`bash tools/test_p0.sh` (add `P0_MATRIX=1` for the model matrix).

## Build and run

```sh
make                    # kernel, boot loader, musl, userland, kmods + scepter.img
make kernel             # build/kernel/kernel.elf, publish boot/kernel.elf
make bootloader         # build/boot/stage1.bin + stage2.bin
make musl               # build-musl/sysroot
make busybox            # static BusyBox + applet manifest
make userland           # BusyBox + Scepter-specific musl programs
make initramfs          # build/initramfs.cpio.gz (chroot=yes + swapon=/dev/hdb1)
make parts              # build/parts/{mbr,stage2,bootpart,rootpart,layout}
make swap               # build/swapdisk.img, 8 MiB raw disk, type-0x82 partition
make assemble           # scepter.img from the existing build/parts (no rebuild)
make image              # parts + assemble (plain ext2-root image unless INITRAMFS=...)
make run                # build + initramfs + swap + image + boot QEMU
make clean              # remove build/, build-musl/, boot/kernel.elf, scepter.img
```

`make` is the default aggregate target.  `make parts`, `make swap` and
`make assemble` are intentionally separate so the disk can be inspected or
rebuilt in stages.  `make image` is the one-command path from parts to
`scepter.img`.

### Running QEMU

`make run` builds the current tree, creates a gzip-cpio initramfs whose
`/etc/initramfs.conf` chroots to the ext2 disk root and enables `/dev/hdb1`,
creates the swap disk, assembles `scepter.img`, and launches QEMU with a VGA
window.  Common variables:

```sh
make run                                    # normal QEMU window
make run HEADLESS=1 TIMEOUT=15              # no window; stop after 15 s
make run HEADLESS=1 TIMEOUT=15 SERIAL_CONSOLE=1
make run GDB=1                              # paused QEMU + GDB stub on tcp::1234
make run NO_BUILD=1                         # boot the existing scepter.img
make run NO_SWAP=1                          # no swap disk / no swapon line
make run CMDLINE="console=ttyS0"            # kernel command line
make run INITRAMFS=build/my-initramfs.bin   # custom initramfs blob
make run FORCE_CHS=1 FORCE_E820=1           # stage-2 test paths
```

Headless runs write `build/serial.log`; the script quits QEMU through its
monitor socket and prints the last 60 serial lines.  `SERIAL_CONSOLE=1` puts
the boot command line in serial-console mode so the shell prompt and userland
output also appear in the log.  `TIMEOUT` is an integer number of seconds; set
it to empty/0 to wait until the guest exits.

`make image CMDLINE="..." INITRAMFS=path` stores the command line in the BCB
and the optional initrd in the fixed `initrd.img` bootfs extent.  The plain
`make image` does not inject an initramfs.  `FORCE_CHS=1`, `FORCE_E820=1` and
`FRESH=1` set the BCB test flags; `make FORCE_STAGE1_CHS=1` rebuilds stage 1
with `STAGE1_FORCE_CHS`.

> **Boot-loader compatibility note:** Clang's 16-bit code generator can fold
> a constant address above 64 KiB into a 16-bit absolute address.  The MBR
> reads in `arch/ia32/boot/stage2.c` therefore go through a small noinline byte-load
> helper so the buffer pointer stays in a 32-bit register.  This is required
> for the raw loader to work when built with the current Clang.

## What the build produces

```text
boot/kernel.elf                    kernel ELF32 (copied by the kernel target)
boot/kernel.elf -> build/kernel/kernel.elf
build/kernel/kernel.nosym.elf      bootstrap link used to generate KALLSYMS
build/kallsyms_data.c              generated exported-symbol table source
build/boot/stage1.bin              512-byte MBR boot code (before partition table)
build/boot/stage2.bin              raw bootfs + ELF32/initramfs loader (< 16 KiB)
build-musl/sysroot/                i486 musl headers, libc.a, libc.so, loader
build/busybox-root/busybox         BusyBox 1.36.1, static musl (399 applets)
build/busybox.links                applet install paths
build/musl-root/init               Scepter dynamic musl init (PID 1)
build/musl-root/bin/{login,su,sudo,testmod}
build/musl-root/lib/*              musl interpreter and libc
build/initramfs.cpio.gz            default gzip-cpio initramfs
build/parts/mbr.bin                stage1 + fixed partition table + 0x55AA
build/parts/bootpart.img           16 MiB bootfs (BCB, kernel.img, initrd.img)
build/parts/rootpart.ext2          111 MiB ext2 root filesystem
build/parts/stage2.bin             copy of the compiled stage-2 binary
build/parts/layout.env             disk layout summary
build/swapdisk.img                 8 MiB swap-test disk
scepter.img                        bootable 128 MiB disk image
```

## Disk layout and boot flow

`tools/mk_parts.sh` creates three reusable parts; `tools/assemble_image.sh`
copies them into the 128 MiB disk.  The bootfs superblock, Boot Control Block,
kernel image and initrd extent are written directly by shell helpers (their
CRCs use the CRC-32 trailer produced by `gzip`), while the ext2 root is made
with `mke2fs -d` under `fakeroot` so every populated inode is root-owned.

| Location | Contents |
| --- | --- |
| LBA 0 | MBR: stage 1 boot sector + partition table |
| LBA 1..32 | stage 2 (raw, loaded by stage 1) |
| partition 1, LBA 2048..34815 | boot volume, type `0xDA`, 16 MiB `bootfs`: `bcb`, `kernel.img` and `initrd.img` |
| partition 2, LBA 34816..end | ext2 root filesystem: `/init`, `/bin/*`, … |

Boot sequence:

1. The BIOS loads stage 1 at `0000:7C00` in **16-bit real mode**.
2. Stage 1 uses the BIOS INT 13h LBA extensions to read stage 2 to
   `0000:7E00`.
3. Stage 2 (16-bit code, compiled with `clang -m16`) enables A20 and switches
   the data segments to flat 4 GiB "unreal mode" limits so 32-bit pointers can
   reach extended memory.  It reads the MBR, finds the `0xDA` boot volume,
   reads the bootfs superblock and its three files (`bcb`, `kernel.img`, `initrd.img`),
   validates the BCB CRC, checks the kernel CRC32, loads the ELF32 segments,
   then loads and CRC-checks the optional initramfs.  There is one kernel
   image and no A/B fallback; any error is reported as a boot failure.
4. Each `PT_LOAD` segment is copied to its physical address (`p_paddr`,
   starting at `0x00100000`) and the `.bss` tail is zeroed.
5. Stage 2 enters 32-bit protected mode (flat segments, no paging) and jumps
   to the kernel's physical entry point with `EAX` pointing at a
   `boot_info_t` in low memory.  The structure carries the BIOS drive,
   boot/root partition numbers, the E820 memory map and the command line.
6. `arch/ia32/boot/start.s` builds the boot page tables, enables paging, jumps to the
   higher half and calls `kernel_main(boot_info_t *)`.

The kernel selects the root filesystem from `root=UUID=...` or
`root=LABEL=...` (or `root=/dev/...`) in the command line, falling back to the
BCB `root_partition`; it probes each registered block device/partition and
mounts the matching ext2, minix3, FAT12/16/32 or ISO9660 filesystem.
Partition 1 is the boot volume; partition 2 is the ext2 root filesystem.
Memory detection uses the E820 map: usable RAM is summed for sizing and
E820-reserved holes inside the managed span are marked permanently allocated.
The old CMOS probe is only a fallback for a loader that supplies no boot info.

## Storage and filesystems

- IDE/ATA is the default boot and test disk.  The driver uses LBA48 and
  bus-master DMA with PIO fallback.  AHCI remains in the tree but is not the
  default disk and is not modified.
- ATAPI CD-ROMs are exposed as `/dev/cd0` and use bus-master DMA with PIO
  fallback.  The floppy driver exposes `/dev/fd0` and `/dev/fd1` (drives A/B),
  probes media lazily on first access and detects the format (3.5" 1.44 MB/
  720 KB/2.88 MB, 5.25" 1.2 MB/360 KB/320 KB/180 KB/160 KB).  GPT (protective
  MBR + CRC-validated header/entries) and MBR/EBR partition tables are
  supported, with EBR loopback safety and a media update reprobe ioctl.
- `fat` supports read/write FAT12/FAT16/FAT32, including 8.3 and VFAT long
  names, create/write/append/truncate, mkdir/rmdir, unlink and rename, FAT32
  FSInfo updates, DOS creation/access/write timestamps (with `chmod`/`utime`
  hooks) and read-only attribute enforcement.  `iso9660` is read-only
  (basic PVD, no Joliet/Rock Ridge).
- `mount` without `-t` probes the filesystem type, so
  `mount /dev/hda1 /mnt` mounts the bootfs volume as `bootvol`.  The mount
  syscall also accepts an empty or `auto` type.
- Root discovery, `root=UUID=...`/`root=LABEL=...` probing and the boot volume
  are described above.

## Kernel hardening and diagnostics

* `fork()` uses copy-on-write: private pages are shared read-only with
  reference-counted frames and the first write fault makes a private copy.
* Every task has an unmapped guard page below its 32 KiB kernel stack; the
  boot (PID 0) stack gets one too.
* The kernel is compiled with `-fstack-protector-strong`
  (`-mstack-protector-guard=global`) and `-fno-omit-frame-pointer`.
* `panic()`, `panicf()`, `KASSERT()` and `dump_stack()` print a source
  location and EBP-chain stack trace before halting.
* The scheduler ages waiting READY tasks: one nice step per 0.5 s spent
  waiting (capped at nice -20), so low-priority tasks cannot starve.
* `/dev/ttyS0` is a serial tty with canonical line editing, echo, signals and
  termios ioctls; `/dev/kmsg` now has its own device ID (16), separate from
  the raw `serial0` device (10).  `tty0`/`ttyS0` track controlling sessions
  (`TIOCSCTTY`/`TIOCNOTTY`), enforce background `SIGTTIN` and `TOSTOP`
  `SIGTTOU`, and hang up on session-leader exit.

## Optional validation targets

```sh
make check-image                       # validate MBR, bootfs, BCB/CRCs, ext2
make matrix TIMEOUT=25                 # 486/pentium/pentium3/qemu32/max matrix
make matrix NO_BUILD=1                 # reuse the existing kernel/userland
```

`make matrix` builds the test kmods, an initramfs with the kmods, a disk root
whose `/etc/rc` runs `swapon`/`swapoff`, and boots each CPU model.  It writes
`build/matrix-*.log` and exits non-zero if any model lacks `MATRIX-DONE` or
panics.  `tests/user/serial_shell_test.py` remains an optional standalone
Python interactive-serial test helper; it is not part of `make`.

## Source layout

```text
Makefile        kernel/boot/userland/image/run orchestration
boot/           stage1.S, stage2.S, stage2.c, linker scripts
include/        kernel headers; i386 headers (cpu.h, paging.h, io.h, …)
kernel/         core kernel + former arch/i386 files
mm/ lib/        memory management, printk/string
driver/ fs/ net/ device drivers, filesystems, networking
userland/       Scepter-specific programs: init, initramfs_init, login/su/sudo, testmod
runtime/        compiler runtime helpers (64-bit division, shifts, complex ops)
third_party/    vendored musl 1.2.6, libc-test, Linux UAPI headers;
                busybox is a git submodule (1.36.1)
tools/          shell build scripts, image/run helpers, busybox.config
```

The former arch abstraction was flattened: i386 sources and headers are part
of the normal tree and the `arch_*` API prefix was removed.  Only the i386
ELF32 userspace loader remains.

## Notes

* The boot loader is tied to this disk layout: an MBR with a type-`0xDA` 16 MiB
  boot volume formatted as `bootfs` with fixed files `bcb`, `kernel.img` and
  `initrd.img`.  There is a single kernel image and no A/B rollback; a
  validation or load error is a boot failure.  Stage 2 verifies the BCB and
  kernel CRCs and fills boot protocol v2.  The boot volume can be mounted as
  `bootvol` and its files updated in place, but creation, deletion and
  size changes are denied.  The raw initramfs is the `initrd.img` bootfs
  file (4 MiB fixed extent), readable and writable in place for self-update;
  the bootloader hands it off to the kernel, which unpacks it as the initial
  root.  The framebuffer fields remain reserved.
* The ext2 root is created with 4 KiB blocks, 128-byte inodes and the
  `FILETYPE` feature understood by the Scepter ext2 driver.  It is validated
  with `e2fsck -fn` and contains BusyBox applet symlinks, `/init`, the
  Scepter-specific helpers and the default test accounts.  `mk_rootfs.sh`
  seeds `bin`, `sbin`, `usr`, `usr/bin`, `usr/sbin`, `dev`, `proc`, `tmp`,
  `etc`, `boot`, `root`, `mnt`, `home` and `home/user` before `mke2fs`, so the
  mount points are visible in `ls /` as well as resolvable by path.
