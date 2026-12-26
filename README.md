# Scepter

A small hobby operating system for **i386 / i686** (32-bit x86).

This tree has been consolidated onto that single target: the amd64 port, the
`arch/<arch>` abstraction layer, GRUB/multiboot and the Linux-only build
scripts are gone.  Everything needed to build, make a bootable disk image and
boot in QEMU now runs from Python + CMake + Ninja + Clang/LLD, on Windows,
Linux or macOS.

## Requirements

| Tool | Needed for |
| --- | --- |
| Python 3.9+ | build driver, FAT16/ext2 image writer |
| CMake 3.22+ | build configuration |
| Ninja | build backend |
| LLVM: `clang` and `ld.lld` | kernel, boot loader, userspace |
| QEMU: `qemu-system-i386` | running the image |

The driver searches `PATH` and the usual install locations (on Windows,
`C:\Program Files\LLVM\bin`, `C:\Program Files\qemu`,
`C:\Program Files\cmake-*\bin`, …).  Override any of them with environment
variables `SCEPTER_CLANG`, `SCEPTER_LLD`, `SCEPTER_CMAKE`, `SCEPTER_NINJA`,
`SCEPTER_QEMU`.

## Build and run

```text
python tools/scepter.py            # build everything + make scepter.img
python tools/scepter.py build      # CMake + Ninja: kernel, boot loader, crt
python tools/scepter.py image      # make scepter.img from the last build
python tools/scepter.py run        # build + image + boot QEMU (VGA window)
python tools/scepter.py clean      # remove build/, boot/kernel.elf, scepter.img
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

There is no `ARCH=` variable and no Makefile: the target is always i386.

## What the build produces

```text
boot/kernel.elf          kernel ELF32 (copied here by the kernel target)
build/boot/stage1.bin    512-byte MBR boot sector
build/boot/stage2.bin    FAT16 + ELF32 loader (16-bit code, < 16 KiB)
build/crt/root/init      userspace init
build/crt/root/bin/*     coreutils (including the utility named "[")
build/kernel.map         linker map
scepter.img              bootable 128 MiB disk image
```

Top-level `CMakeLists.txt` adds three subprojects:

* `kernel/CMakeLists.txt` — links the higher-half kernel at `0xC0100000`
  (physical load address `0x00100000`) and publishes it to `boot/kernel.elf`.
* `boot/CMakeLists.txt` — builds the two raw boot-loader binaries with the
  boot-specific linker scripts.
* `crt/CMakeLists.txt` — static freestanding libc plus every coreutil as a
  static ELF32 `ET_EXEC` linked at `0x08000000`.

The CMake toolchain file is `cmake/i386-toolchain.cmake`
(`clang --target=i386-unknown-none-elf`, freestanding, no host libc).

## Disk layout and boot flow

`tools/mkimage.py` creates the image with no external tools: FAT16 and ext2
are written directly by `tools/fat16.py` and `tools/ext2.py`.

| Location | Contents |
| --- | --- |
| LBA 0 | MBR: stage 1 boot sector + partition table |
| LBA 1..32 | stage 2 (raw, loaded by stage 1) |
| partition 1, LBA 2048..22527 | FAT16 boot partition: `/boot/kernel.elf` |
| partition 2, LBA 22528..end | ext2 root filesystem: `/init`, `/bin/*`, … |

Boot sequence:

1. The BIOS loads stage 1 at `0000:7C00` in **16-bit real mode**.
2. Stage 1 uses the BIOS INT 13h LBA extensions to read stage 2 to
   `0000:7E00`.
3. Stage 2 (16-bit code, compiled with `clang -m16`) enables A20 and switches
   the data segments to flat 4 GiB "unreal mode" limits so 32-bit pointers can
   reach extended memory.  It reads the FAT16 boot partition through the BIOS
   (dropping back to plain real mode around each BIOS call), finds
   `/boot/kernel.elf`, and parses the ELF32 program headers.
4. Each `PT_LOAD` segment is copied to its physical address (`p_paddr`,
   starting at `0x00100000`) and the `.bss` tail is zeroed.
5. Stage 2 enters 32-bit protected mode (flat segments, no paging) and jumps
   to the kernel's physical entry point.
6. `kernel/boot.s` builds the boot page tables, enables paging, jumps to the
   higher half and calls `kernel_main()`.

Because the root filesystem is now partition 2, the kernel mounts
`(dev 4 / 12, partition 2)`; partition 1 is the FAT16 boot partition.

## Source layout

```text
boot/           stage1.S, stage2.S, stage2.c, linker scripts
cmake/          Clang/LLD toolchain file
include/        kernel headers; i386 headers (cpu.h, paging.h, io.h, …) now live here too
kernel/         core kernel + the former arch/i386 files (boot.s, isr.s, cpu.c, paging.c, …)
mm/ lib/        memory management, printk/string
driver/ fs/ net/  device drivers, filesystems, networking
crt/            freestanding libc, crt0, coreutils
tools/          scepter.py (driver), mkimage.py, fat16.py, ext2.py
CMakeLists.txt  top-level build
```

The former arch abstraction was flattened: i386 sources and headers are part
of the normal tree and the `arch_*` API prefix was removed (for example
`arch_cpu_init` → `cpu_init`, `arch_timer_*` → `timer_*`, `arch_mm_*` →
`mmu_*`, `arch_kernel_pgdir` → `kernel_pgdir`).  The task MMU field is now
`mm.mmu`.  Only the i386 ELF32 userspace loader remains.

## Notes

* The boot loader is tied to this disk layout: an MBR with a FAT16 boot
  partition as its first partition, and a kernel ELF32 whose program header
  table fits in the first FAT cluster (512 bytes at the current cluster size).
* The FAT16/ext2 writers produce small, clean filesystems understood by both
  the boot loader / kernel and normal host tools.  ext2 uses 4 KiB blocks, a
  single block group, 128-byte inodes and the `FILETYPE` incompat feature.
* The old `make`, `build_i386.sh`, `run_i386.sh`, `clean.sh`,
  `script/make_grub_disk.sh`, and all per-module Makefiles have been removed.
