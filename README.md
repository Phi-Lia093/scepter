# Scepter

A small hobby operating system for **32-bit x86 (486 and later)**.

This tree has been consolidated onto that single target: the amd64 port, the
`arch/<arch>` abstraction layer, GRUB/multiboot and the Linux-only build
scripts are gone.  Everything needed to build, make a bootable disk image and
boot in QEMU now runs from Python + CMake + Ninja + Clang/LLD, on Windows,
Linux or macOS.

The current ABI, CPU, boot and hardware plan is in
[docs/roadmap.md](docs/roadmap.md).  Current implementation references:
[driver/CPU/memory reference](docs/drivers.md),
[syscall reference](docs/syscalls.md) and
[Linux UAPI support on x86](docs/linux-cap.md).

## Requirements

| Tool | Needed for |
| --- | --- |
| Python 3.9+ | build driver, ext2 image writer |
| CMake 3.22+ | build configuration |
| Ninja | build backend |
| LLVM: `clang`, `ld.lld`, `llvm-objdump` | kernel, boot loader, musl sysroot, userland; ISA check |
| MSYS2 (Windows) or POSIX `bash` + `make` | building the musl sysroot |
| QEMU: `qemu-system-i386` | running the image |

The driver searches `PATH` and the usual install locations (on Windows,
`C:\Program Files\LLVM\bin`, `C:\Program Files\qemu`,
`C:\Program Files\cmake-*\bin`, …).  Override any of them with environment
variables `SCEPTER_CLANG`, `SCEPTER_LLD`, `SCEPTER_OBJDUMP`,
`SCEPTER_CMAKE`, `SCEPTER_NINJA`, `SCEPTER_QEMU`.

## Musl sysroot

The pinned musl source is vendored at `third_party/musl`.  The i486 static and
shared sysroot for the Linux ABI userland is built into the ignored
`build-musl/` directory:

```text
python tools/build_musl.py
```

The installed layout is `build-musl/sysroot/usr/include`,
`build-musl/sysroot/usr/lib/libc.a`, `build-musl/sysroot/usr/lib/libc.so`, and
`build-musl/sysroot/lib/ld-musl-i386.so.1`.

The standard userland is **BusyBox 1.36.1**, a git submodule at
`third_party/busybox` pinned by the superproject.  Fetch it with the other
sources:

```text
git submodule update --init --recursive
```

BusyBox is built statically against the musl sysroot (`libc.a`); the pinned
configuration is `tools/busybox.config` (static, fast-func disabled for
clang, BusyBox login/su disabled because Scepter keeps its own setuid
login/su/sudo).  `userland/` now contains only Scepter-specific programs:
`init.c` (PID 1), `initramfs_init.c`, `login.c`, `su.c`, `sudo.c` and
`testmod.c`; these are dynamic musl binaries.  The removed coreutils are
provided by BusyBox applets.

```text
python tools/build_busybox.py        # build BusyBox -> build/busybox-root
python tools/build_musl_userland.py  # BusyBox + Scepter-specific programs
```

`build_musl_userland.py` runs `build_busybox.py` first.  BusyBox applet
symlinks are stored as a list in `build/busybox.links` and materialised by
`tools/mkimage.py` (fast ext2 symlinks) and `tools/mkinitramfs.py` (cpio
symlinks) instead of being created on the host, so Windows builds need no
symlink privilege.  BusyBox compiles against the Linux UAPI headers vendored
in `third_party/linux-uapi` (Alpine linux-headers 6.6, x86).

Windows build prerequisites for BusyBox: MSYS2 (`C:\msys64`) with `make`,
`gcc` and `diffutils` (`pacman -S make gcc diffutils`); clang/lld come from
the normal LLVM installation.  Linux/macOS use the system make/gcc.

`scepter.py build` builds the musl sysroot automatically when it is missing,
then rebuilds `build/musl-root` (BusyBox plus the Scepter-specific programs)
on every build.

## Build and run

```text
python tools/scepter.py            # build everything + make scepter.img
python tools/scepter.py build      # CMake kernel/boot + musl userland
python tools/scepter.py image      # make scepter.img from the last build
python tools/scepter.py run        # build + image + boot QEMU (VGA window)
python tools/scepter.py clean      # remove build/, build-musl/, boot/kernel.elf, scepter.img
```

`run` opens a normal QEMU window (the OS console is the VGA text/graphics
console).  Serial output — including the boot loader's messages and the
kernel log — is written to `build/serial.log`.

For unattended runs or CI:

```text
python tools/scepter.py run --headless --timeout 15
```

This runs QEMU without a window, stops it after 15 seconds and prints the tail
of the serial log.  `--gdb` adds QEMU's GDB stub on `tcp::1234` and starts
paused; `--no-build` boots the existing `scepter.img`.

### Serial console

The kernel command line is stored in the `bcb` file of the boot volume
filesystem.  `--cmdline` writes it; `--serial-console` is shorthand for
`console=ttyS0`.  A raw initramfs can be stored in the boot volume's
`initrd.img` file extent with `--initramfs` (it is readable/writable in place
through `/mnt/initrd.img` when the volume is mounted as `bootvol`):

```text
python tools/scepter.py run --cmdline "console=ttyS0"
python tools/scepter.py run --serial-console
python tools/scepter.py image --initramfs build/initramfs.bin
python tools/scepter.py image --force-chs --force-e820
```

The two force flags are test-only Boot Control Block switches for the stage-2
CHS and E801/AH=88 fallback paths.  For the stage-1 CHS path, configure with
`-DSCEPTER_FORCE_STAGE1_CHS=ON` before building.

With `console=ttyS0`, init opens `/dev/ttyS0` instead of the VGA `/dev/tty0`,
so the shell prompt and all userland output appear in `build/serial.log`
(use QEMU's `-serial stdio` yourself for an interactive serial terminal).
Without the option the console remains tty0.

There is no `ARCH=` variable: the kernel target is always i386 (486 minimum)
and the musl userland is built for i486.

## What the build produces

```text
boot/kernel.elf          kernel ELF32 (copied here by the kernel target)
build/boot/stage1.bin    512-byte MBR boot sector
build/boot/stage2.bin    bootfs + ELF32/initramfs loader (16-bit code, < 16 KiB)
build/musl-root/init     Scepter dynamic musl init (PID 1)
build/musl-root/bin/busybox  BusyBox 1.36.1, static musl (399 applets)
build/musl-root/bin/{login,su,sudo,testmod}  Scepter-specific dynamic musl programs
build/musl-root/lib/*    musl interpreter and libc
build/busybox.links      applet list used to create symlinks in the images
build/kernel.map         linker map
scepter.img              bootable 128 MiB disk image
```

Top-level `CMakeLists.txt` adds two subprojects:

* `kernel/CMakeLists.txt` — links the higher-half kernel at `0xC0100000`
  (physical load address `0x00100000`) and publishes it to `boot/kernel.elf`.
* `boot/CMakeLists.txt` — builds the two raw boot-loader binaries with the
  boot-specific linker scripts.

The userland is built by `tools/build_musl.py`, `tools/build_busybox.py`
and `tools/build_musl_userland.py`; there is no custom crt/libc in the tree.

The CMake toolchain file is `cmake/i386-toolchain.cmake`
(`clang --target=i386-unknown-none-elf`, freestanding, no host libc).

## Disk layout and boot flow

`tools/mkimage.py` creates the image with no external tools: the raw boot
volume and ext2 are written directly by the Python image builder.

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
6. `kernel/boot.s` builds the boot page tables, enables paging, jumps to the
   higher half and calls `kernel_main(boot_info_t *)`.

The kernel selects the root filesystem from `root=UUID=...` or
`root=LABEL=...` (or `root=/dev/...`) in the command line, falling back to the
BCB `root_partition`; it probes each registered block device/partition and
mounts the matching ext2, minix3, FAT12/16/32 or ISO9660 filesystem.
Partition 1 is the boot volume; partition 2 is the ext2 root filesystem.
Memory detection uses the E820 map: usable
RAM is summed for sizing and E820-reserved holes inside the managed span are
marked permanently allocated.  The old CMOS probe is only a fallback for a
loader that supplies no boot info.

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

## POSIX validation

The MIT-licensed musl `libc-test` suite is vendored at
`third_party/libc-test`.  Build and run the non-threaded dynamic functional
subset with:

```sh
python tools/run_libc_test.py
```

The runner cross-builds the suite with the musl sysroot, stages the test
binaries plus `runtest` in the guest root, boots QEMU headless, and parses the
`RESULT`/`FAIL` lines.  `--filter argv,fcntl` selects by test name/glob.  The
subset currently excludes pthread/TLS, socket, SysV IPC and dlopen tests,
which belong to later milestones.  Besides the dynamic subset, the suite's
static twins, math, regression and API targets, the Open POSIX Test Suite, LTP
and real POSIX programs remain to be wired in.

## Source layout

```text
boot/           stage1.S, stage2.S, stage2.c, linker scripts
cmake/          Clang/LLD toolchain file
include/        kernel headers; i386 headers (cpu.h, paging.h, io.h, …) now live here too
kernel/         core kernel + the former arch/i386 files (boot.s, isr.s, cpu.c, paging.c, …)
mm/ lib/        memory management, printk/string
driver/ fs/ net/  device drivers, filesystems, networking
userland/       Scepter-specific programs: init, initramfs_init, login/su/sudo, testmod
runtime/        compiler runtime helpers (64-bit division, shifts, complex ops)
third_party/    vendored musl 1.2.6, libc-test, Linux UAPI headers;
                busybox is a git submodule (1.36.1)
tools/          scepter.py (driver), mkimage.py, ext2.py,
                build_musl.py, build_busybox.py, build_musl_userland.py,
                busybox.config, run_libc_test.py
CMakeLists.txt  top-level kernel/boot build
```

The former arch abstraction was flattened: i386 sources and headers are part
of the normal tree and the `arch_*` API prefix was removed (for example
`arch_cpu_init` → `cpu_init`, `arch_timer_*` → `timer_*`, `arch_mm_*` →
`mmu_*`, `arch_kernel_pgdir` → `kernel_pgdir`).  The task MMU field is now
`mm.mmu`.  Only the i386 ELF32 userspace loader remains.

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
  root.  The framebuffer fields
  remain reserved.
* The ext2 writer produces a small, clean filesystem understood by both the
  kernel and normal host tools.  ext2 uses 4 KiB blocks, a single block group,
  128-byte inodes and the `FILETYPE` incompat feature.
* The old `make`, `build_i386.sh`, `run_i386.sh`, `clean.sh`,
  `script/make_grub_disk.sh`, and all per-module Makefiles have been removed.
