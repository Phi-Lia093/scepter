# Scepter decisions and support policy

## 1. Decisions

1. **Userspace C library: musl 1.2.6, vendored in-tree.**
   - The custom static libc and its headers are removed from the build.
   - The standard shell and utilities are BusyBox 1.36.1, a pinned git
     submodule at `third_party/busybox`, linked statically against musl
     `libc.a` (2027-01-01: the custom coreutils were removed).  Scepter keeps
     its own dynamic-musl `init`, `initramfs_init`, `login`, `su`, `sudo` and
     `testmod` in `userland/`.  BusyBox compiles with the Linux UAPI headers
     vendored in `third_party/linux-uapi` (Alpine linux-headers 6.6, x86).
   - The musl source is pinned at [third_party/musl](../../third_party/musl); the
     MIT license is retained. Builds must not require network access (the
     submodule and UAPI headers are checked out with the tree).

2. **Userspace ABI: Linux i386 only.**
   - Use Linux i386 UAPI values and layouts for open flags, `struct stat64`,
     `getdents64`, `mmap2`, signals, termios, errno and time64.
   - Remove the Scepter-private ABI. Old binaries are not expected to keep
     working, and there is no compatibility shim.
   - The private ABI is not kept as a second supported interface.

3. **Time: 64-bit `time_t` (time64).**
   - musl 1.2.6 uses 64-bit `time_t` on i386. The kernel implements the matching
     time64 syscalls and 64-bit metadata paths.
   - The 2038 problem is treated as a current ABI requirement, not deferred.

4. **Linking: static bring-up, dynamic in the first milestone.**
   - Static musl binaries remain useful for isolating kernel ABI failures.
   - Dynamic linking is required in Milestone 1, including `ET_DYN`,
     `PT_INTERP`, `/lib/ld-musl-i386.so.1`, shared `libc.so`, and the auxv values
     the dynamic loader reads.
   - `init` and the Scepter-specific helpers ship as dynamic musl binaries;
     BusyBox is a static musl binary (`tools/busybox.config`).

5. **CPU policy: 486 minimum; the kernel is built for i386.**
   - Build the kernel for the i386 instruction set so a true 386 can reach CPU
     detection and be stopped. Do not use x87, MMX or SSE in the kernel.
   - Support 486 and later. CPUID-capable CPUs are classified from CPUID; early
     CPUID-less 486s use the 486 alignment-check probe.
   - 386 is outside the supported and tested matrix. The rejection path remains
     as a safety guard; QEMU cannot exercise it.
   - 486SX/no-FPU systems boot and run integer kernel code; user x87 use is
     handled by the Linux 0.11-derived software emulator.
   - Use runtime feature gates for APIC, MSR, TSC, PSE and later optional
     features. A 486 uses PIC/PIT and IDE. AHCI remains disabled on CPUs without
     a usable TSC until a PIT-based timeout path is written.

6. **Boot redesign is part of Milestone 1; simplified in 5.2.**
   - Replace the FAT16 boot path with a raw Scepter boot volume and fixed Boot
     Control Block.
   - Phase 5.2 superseded the original A/B kernel slots: the boot volume is
     now a `bootfs` filesystem with fixed files `bcb`, `kernel.img` and
     `initrd.img`.  There is no slot/fallback policy; a failed validation or
     load is a boot error.
   - Keep the root filesystem separate from the boot volume. The root remains
     ext2 for now; later root/media filesystems are separate work.
   - The raw boot volume, Boot Control Block and bootfs replace the FAT16
     stage 2 path; the temporary FAT16 fallback partition has been removed.

7. **FPU/SSE context is required before POSIX/FP validation.**
   - Add per-task x87 state and SSE state where the CPU supports it.
   - No-FPU 486SX systems remain bootable; floating-point support is not added
     through emulation in this milestone.

8. **Post-milestone priority: correctness first.**
   - After Milestone 1: use all usable low RAM, build the clock/timer
     abstraction and the IRQ/resource/DMA layer, then proceed to storage,
     networking, threads and wider hardware.
   - The correctness phase originally managed low RAM below the 896 MiB
     direct-map ceiling; the follow-up memory work now uses PAE/highmem on
     capable CPUs and a real buddy allocator for the full E820 usable range
     (see [Current state](current-state.md)).
   - Threads and SMP are separate milestones. Threads are a compatibility
     requirement; SMP is a scaling feature.

9. **Commands: drop incompatible Scepter-only tools, do not shim them.**
   - Drop `ifconfig`, `ping` and `beep`.
   - Adapt `init`, `sh`, `clear`, `top` and `watch` away from the custom
     TTY-clear/foreground-PID interfaces. Use ANSI escapes and Linux tty/job
     control. `stty` uses Linux termios.
   - `mount`, `umount`, `reboot`/`poweroff`/`halt`, `sethostname`, `uname`,
     `free`, `dmesg` and the rest remain candidates where POSIX/Linux interfaces
     can express them.

10. **Testing: QEMU only.**
    - QEMU is the only emulator in the automated and manual test matrix.
    - It covers 486, 486SX/no-FPU, 586/686 and later CPU models plus the
      supported device set.
    - Bochs and 86Box are not used. A true 386 is not a test target, and a
      CPUID-less early 486 is a best-effort compatibility path.


## 3. Support policy and hardware baseline

- **Architecture:** 32-bit x86 only. Non-x86 ports, UEFI and x86-64 are out of
  scope until the 32-bit BIOS path is solid.
- **CPU floor:** 486. The kernel is i386-compiled for the 386 rejection guard;
  the musl userland is built for i486.
- **386:** rejected at boot as a safety guard; not tested or supported.
- **486SX/no-FPU:** boots and runs integer kernel code; user x87 instructions
  are handled by a Linux 0.11-derived software emulator instead of faulting.
- **586 and later:** full musl target; use CPUID/TSC/APIC/PSE/PGE/NX features
  when present and keep PIC/PIT fallbacks.
- **P6/Pentium III and later:** PAE is selected at boot by CPUID and enables
  64-bit page-table entries, highmem above 4 GiB, NX and global kernel pages;
  PSE maps the direct map with huge pages. SSE context is saved only when the
  CPU supports it; AVX/XSAVE is detected but not enabled.
- **Hardware target:** PC-compatible BIOS machines from the 486 era through
  roughly 1995-2005, with the 486 as the software floor. This includes ISA/PCI,
  IDE/ATAPI, PS/2, VGA/VBE, Ethernet and optional USB/audio of that period.
- **Test hardware:** QEMU only for automated and manual validation. Physical
  hardware results may be recorded later but are not a gate.
- **Prebuilt Linux binaries:** no promise beyond the ISA they were built for.
  Scepter's own musl userland targets i486; an arbitrary prebuilt i686 binary is
  not part of the contract.
