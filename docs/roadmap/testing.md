# Scepter test matrix and acceptance

## 6. Test matrix and acceptance

### 6.1 QEMU matrix

- **CPU:** 486SX/no-FPU (`486,-fpu`), 486, Pentium, Pentium III. QEMU's default
  32-bit CPU may be added as an extra. Do not add a 386 target.
- **Machines:** `isapc`, i440fx/`pc`, optionally `q35` for later 32-bit systems.
- **RAM:** 32 MiB, 64 MiB, 128 MiB, 512 MiB and 1 GiB as the memory work permits.
- **Disk/boot:** IDE (default test/boot) and AHCI; bootfs volume + ext2 root;
  ATAPI CD-ROM and floppy drives A/B; USB storage is still later.
- **Devices:** VGA text, QEMU VBE/real VBE path, RTL8139, PS/2 and serial.
- **Explicitly outside the automated matrix:** true 386, CPUID-less early 486,
  Bochs and 86Box. The 386 rejection guard remains in code.

Status: the four CPU cases above boot to a shell on 486/i440fx/128 MiB with
IDE and the default VGA/VBE path.  `--force-chs`, `--force-e820`,
`-vga none`, initramfs and command-line boot were also exercised on QEMU 486.
`isapc`, AHCI, other RAM sizes and the remaining device combinations are not
re-run on every revision; treat them as matrix coverage to expand.

### 6.2 Required tests

1. Boot smoke tests for each QEMU CPU case, including 486SX/no-FPU.
2. CPU/feature reporting and PIC/APIC/PIT/IDE fallback checks.
3. Static and dynamic musl builds; interpreter and shared library loading.
4. Shell, coreutils smoke commands, fork/exec, wait and process/signal tests.
5. Linux tty tests: termios, foreground process group, job control and
   controlling terminals.
6. FPU/SSE context-switch stress tests, including `fork` and signal delivery.
7. Boot tests: bootfs/BCB and kernel.img CRC validation, boot failure on a
   corrupt image, image size > 1 MiB, initramfs, command line, missing VBE and
   486-era BIOS fallbacks.
8. ABI compile-time assertions against Linux/musl headers and a syscall
   conformance suite.
9. POSIX tests: musl libc-test, Open POSIX Test Suite subset, LTP subset and
   real POSIX programs.
10. Future memory/DMA/socket/thread tests as those phases land.

### 6.3 Milestone 1 acceptance

All met as of 2026-12-27:

- Dynamic musl `init` and coreutils boot to a shell from the raw boot volume.
- The 486, 486SX/no-FPU, Pentium and Pentium III QEMU cases pass their smoke
  tests; 486SX/no-FPU runs integer userspace.
- FPU/SSE context tests pass; 486SX/no-FPU behavior is documented.
- Boot fallback tests pass (Milestone 1; the A/B fallback was later
  superseded by the single-kernel bootfs in phase 5.2).
- No private user-visible ABI remains for the migrated userland.
- The custom crt/libc is no longer in the default build.

Test-suite status on this revision: libc-test functional + static twins pass
except `strptime` (musl 1.2.6 vs newer test expectations); regression and API
pass; math has 20 of 199 failures from i386/x87 excess precision in the
test-vendor build (not a kernel fault).  Open POSIX Test Suite and LTP are not
vendored yet.

Correctness-foundation checks on this revision: the selected clocksource was
HPET on the default 486/486,-fpu/512 MiB/1 GiB runs, calibrated TSC on an
`isapc` Pentium III run, and PIT on an `isapc` 486,-fpu run; each booted to
the shell.  A dedicated test passed for syscall writes into a forked COW
buffer and into a never-touched page, and the 32-bit identity syscall set
(`getuid32`/`setuid32`/groups/chown/fsuid) passed its identity test.

Storage checks on this revision: the bootfs boot path was verified with
`bootctl --install` (generation bump) and a corrupted `kernel.img` produced
`BOOT ERROR: boot failure: kernel.img checksum mismatch`.  A storage run with
a FAT12 floppy (drives A and B), FAT16 and FAT32 disks and an ISO9660 CD
attached to IDE passed FAT12/16/32 reads, fd0/fd1 reads, ISO9660 reads over
ATAPI DMA, bootvol mount/denial checks and in-place bootvol writes.  The ATAPI
CD path logged `ATAPI DMA read active` with no PIO fallback.  A dedicated FAT
write test (FAT12 on fd0, FAT16/FAT32 on IDE) created, wrote, appended,
truncated, renamed (including across directories and with LFN), mkdir/rmdir,
unlink and remounted successfully on all three variants.  That test also
verified nonzero DOS timestamps, `utime` timestamp setting, read-only attribute
enforcement (write-open/unlink/rename/utime denied, `chmod` toggling) and
FAT32 FSInfo free-count/next-free updates.  `ftruncate` through musl's
`ftruncate64` syscall was fixed and exercised by that test.  Root
discovery was verified with `root=LABEL=ScepterRoot` and a canonical ext2
UUID, plus FAT label/serial and ISO label matching.  The userland
`mount /dev/hda1 /mnt` auto-probe was verified for bootfs, FAT and ISO9660.
The IDE path exercised LBA48 and bus-master DMA reads/writes (no PIO fallback
was logged).
