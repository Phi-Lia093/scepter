# CPU baseline and boot redesign
> **Decision update (2026-12-27):** The CPU policy below has changed. The final
> decision is recorded in
> [the musl/CPU migration plan](musl-cpu-migration-plan.md): build the kernel
> for i386 so a 386 can be detected and rejected; support 486 (including
> 486SX/no-FPU boot) and later; use runtime CPUID/feature paths. The historical
> boot-layout analysis remains relevant.

**Date:** 2026-12-27  
**Status:** design evaluation and proposal.  
**Related:** [POSIX and 32-bit-era hardware roadmap](posix-and-hardware-roadmap.md).
The Linux i386 syscall ABI plus musl is now the chosen userspace direction. This
note evaluates what "all 32-bit x86 CPUs, i386 through i586 and later" means for
that choice, and proposes a boot architecture that removes the filesystem from
the boot loader without hard-coding a bare kernel location.
## 1. Decisions at a glance
1. **Build the kernel and all Scepter userland for the i386 instruction set.**
   Run-time CPU detection then enables optional features. Do not compile the
   common kernel or userland for i686, and do not maintain separate binaries
   for each CPU generation unless performance later justifies it.
2. **Treat CPU support as tiers, not one identical software contract.**
   An i386 can boot and run an integer/Scepter-built userland, but full musl
   plus prebuilt Linux i386 binaries is an i486+ target. A 387 or an x87
   emulator is required for floating-point software.
3. **Hard-code the location of a Boot Control Block, not the location and
   size of the kernel.** The control block describes two raw kernel slots,
   checksums, command line and initramfs.
4. **Remove FAT16 from stage 2.** The boot loader reads raw blocks described by
   the control block. The kernel image can remain ELF inside a slot, so the
   existing ELF loader is retained; no filesystem driver is needed.
5. **Keep the boot volume outside any filesystem.** The root filesystem can be
   ext2 (later FAT32, ISO9660, etc.) and is independent of kernel updates.
6. **Use GRUB/Multiboot2 only as a deliberate alternative**, not as a reason to
   teach the in-tree loader more filesystems. If loose-file booting and
   filesystem-based install media become a priority, delegating those to GRUB
   is a cleaner design than growing stage 2 into an operating system.
## 2. CPU support evaluation
### 2.1 What each CPU generation guarantees
The following are the differences that matter to a kernel, libc and compiler.
It is not a complete CPU feature table.
| CPU generation | Relevant capability | Missing or important limits |
| --- | --- | --- |
| i386 (386SX/DX, clones) | 32-bit protected mode, paging, 4 KiB pages, segmentation, x87 via 387, `xchg`, `lock` | No `cpuid`, `cmpxchg`, `xadd`, `bswap`, `invlpg`, `rdtsc`, MSRs, APIC, CMOV, PSE, PAE, PGE or SSE. `CR0.WP` does not exist. FPU is an optional 387. |
| i486 | Adds `cmpxchg`, `xadd`, `bswap`, `invlpg`, `CR0.WP`; integrated FPU on DX, optional on SX | Early 486s lack CPUID; no TSC, MSR, APIC, PSE, PAE, PGE, CMOV or SSE. |
| i586 (Pentium, Pentium MMX, K5/K6, 6x86) | CPUID, TSC, MSRs, PSE, local APIC on suitable chipsets; optional MMX | No CMOV, PAE, PGE or SSE. |
| i686 (Pentium Pro/II, and later) | CMOV/FCMOV, PAE, PGE; PIII adds SSE | SSE is not available on PII; optional features still need CPUID gating. |
| PIII/P4/Athlon and later | SSE, more PAE/PSE support, large pages, etc. | Still run i386-compiled code. Optional features remain optional. |
Notes that matter for Scepter:
- **`CR0.WP` is not available on the 386.** A 486+ kernel can enable write
  protection so supervisor writes to read-only user pages fault. A 386 kernel
  must enforce user-page writability in software and must provide a COW path
  for kernel writes to user memory. The current `copy_to_user()` already walks
  the page tables and rejects a non-writable PTE, but it does not perform COW:
  after `fork()`, a write into a shared COW page fails with `EFAULT` instead of
  copying it. That is a POSIX bug on every CPU, and the 386 makes the software
  path mandatory.
- **`INVLPG` is a 486 instruction.** The 386 must flush by reloading `CR3`
  (or otherwise conservatively flush) for every TLB invalidation. That is
  slower, not incorrect.
- **Absence of CPUID is detectable safely** with the EFLAGS ID-bit test. If
  CPUID is absent, assume the i386 feature set; a Pentium cannot be present
  without CPUID. On early 486s that lack CPUID, using the i386 feature set is
  conservative and correct.
- **No 386 has a local APIC, TSC or MSR.** APIC/ACPI initialization and AHCI
  TSC calibration must be gated on CPU-detected features, not merely on the
  presence of a PCI device or ACPI table. (Common 386/486 systems also lack a
  local APIC; do not assume one exists because a chipset advertises APIC
  support.)
- **No 386/486/P5 has PAE.** The current 32-bit two-level page table remains
  the baseline. PAE is an optional later feature for P6 and later, not needed
  to boot period hardware.
- **No 386/486 has PSE or PGE.** Do not use 4 MiB pages or global TLB entries
  in generic paths.
- **The 386 has no `CMPXCHG`/`XADD`/`BSWAP`.** Kernel synchronization must use
  386-safe primitives (for example `XCHG`-based locks or interrupt-disabled
  uniprocessor operations). SMP is not possible on a 386 anyway.
- **A 386 has no SSE and may have no x87.** FSAVE/FRSTOR is the universal x87
  save format; FXSAVE/FXRSTOR is only valid after CPUID and CR4.OSFXSR setup.
  Without a 387, floating-point instructions trap. Full support then requires
  an x87 emulator; otherwise floating-point programs must be rejected or a
  387 must be a requirement.
### 2.2 What the current tree actually requires
The boot loader itself is already close to the right baseline:
- `boot/stage2.c` is compiled with `-m16 -march=i386` in
  [`boot/CMakeLists.txt`](../boot/CMakeLists.txt).
- Stage 1 is hand-written 16-bit assembly and uses no 486-specific instruction;
  its problem for old hardware is the **BIOS interface**, not the CPU: it
  requires INT 13h LBA/EDD extensions rather than falling back to CHS.
The kernel and userspace are not close:
- [`cmake/i386-toolchain.cmake`](../cmake/i386-toolchain.cmake) uses
  `-march=i686`. A disassembly of the current kernel contains hundreds of
  `cmov` instructions, and the current userland (`ls`) contains `cmov` as well.
  Those binaries cannot execute on an i586, let alone an i386.
- The boot test during this assessment reached stage 2 and the "entering
  protected mode" message on QEMU `486` and `pentium` CPU models, but produced
  no kernel output. The same image reached the shell on `pentium3`. This is
  consistent with i686 code generation being the immediate blocker.
- The kernel disassembly also contains `invlpg` (486+), `rdtsc` (P5+ in the
  AHCI timeout path), and `rdmsr`/`wrmsr` (P5+ in the LAPIC path). These must
  be replaced by feature-dependent paths. They are not 386 instructions.
- [`kernel/trap.c`](../kernel/trap.c) dumps CR4 unconditionally. CR4 does not
  exist before the 486, so an exception dump on a 386 can itself fault.
- [`mm/mminit.c`](../mm/mminit.c) initializes only at most one quarter of RAM
  (capped at 896 MiB), and the page-table walkers rely on the current
  two-level layout. CPU compatibility work should not be mixed with a highmem
  redesign; fix the memory budget first as a separate, measured change.
### 2.3 Kernel work to make the i386 baseline real
This is the minimum engineering work, independent of musl:
1. **Compiler baseline.** Build the kernel with `--target=i386 -march=i386`,
   disable SSE/MMX/x87 code generation in the kernel, and audit for compiler
   helpers (64-bit division, atomics, compiler-rt). Add a build-time
   disassembly gate that rejects 486+/P5+ instructions in generic sections,
   with an allow-list for functions that are explicitly guarded at run time.
2. **TLB operations.** Abstract page invalidation. Use `INVLPG` on 486+ and
   CR3 reload on 386; or use CR3 reload everywhere initially. The same
   abstraction can later support PCID (not needed for this era).
3. **CPU detection.** Use the EFLAGS ID-bit test before the first CPUID. Store
   a canonical feature set (`cpu_has_cpuid`, `cpu_has_pse`, `cpu_has_tsc`,
   `cpu_has_msr`, `cpu_has_apic`, `cpu_has_cmov`, `cpu_has_fxsr`, etc.) and
   make optional paths consult it. Never execute CPUID, RDTSC, RDMSR, WRMSR,
   FXSAVE, CMOV, PSE or APIC accesses without the corresponding check.
4. **Paging and COW.** Set `CR0.WP` only on 486+. Implement a software-checked
   `copy_to_user()` path that performs COW if the destination is a private
   read-only COW page. Ensure all kernel writes to user virtual addresses go
   through that path. Audit kernel writes through user pointers; direct stores
   must not bypass the check.
5. **Atomics and locking.** Define an i386-safe atomic layer that does not use
   `cmpxchg` or `xadd` on 386. Keep the current uniprocessor assumptions
   explicit; do not pretend a 386 kernel is SMP-capable.
6. **FPU/SSE.** Add per-task x87 state with FSAVE/FRSTOR on 386/486. On CPUID
   FXSR-capable CPUs, use FXSAVE/FXRSTOR and enable CR4.OSFXSR. Handle a
   missing FPU deliberately: either emulate x87 or deliver the appropriate
   signal and document that floating-point programs require a 387.
7. **Interrupts and clocks.** Gate APIC, ACPI and MSR paths on CPU/chipset
   capability. On 386/486, use PIC, PIT and RTC. The AHCI driver must not use
   RDTSC unconditionally on a CPU without TSC; it can use PIT-based timeouts
   until a TSC is detected.
8. **Boot-time reporting.** Print the detected CPU generation and feature mask
   early to serial, before any optional feature is used. This makes CPU test
   failures diagnosable.
### 2.4 musl and binary compatibility
The Linux i386 **syscall ABI is not an instruction-set guarantee**. It specifies
which system calls exist and their argument/register conventions; it does not
make a binary compiled for i686 run on a 386.
musl's i386 port is normally a 486 target:
- The musl installation notes state that the minimum CPU model for i386 is
  "actually 80486 unless kernel emulation of the `cmpxchg` instruction is
  added" (musl `INSTALL`, "Supported Targets").
- musl's i386 atomic implementation uses `lock cmpxchg` for compare-and-swap
  and `lock xadd` for fetch-add. These are 486 instructions. The musl source
  explicitly relies on them for locks, futex operations and pthread support.
- `pause` in the spin path is treated as a repetition prefix on older CPUs,
  but that is not the important constraint; the 486-only atomic instructions
  are.
Consequences:
- **A normal musl build cannot run on an i386.** It will trap at the first
  atomic operation, likely in libc startup or the dynamic linker, even for a
  single-threaded program.
- **A Scepter-built i386 userland can avoid this** by building musl with
  `-march=i386` and replacing its i386 atomic primitives with 386-safe
  implementations (for example XCHG-based serialization) or by implementing
  CMPXCHG/XADD emulation in the kernel. The former is simpler for Scepter's own
  binaries; the latter is what gives some compatibility with prebuilt
  i486+ musl binaries.
- **Prebuilt Linux i386 binaries are a separate tier.** Common 32-bit
  Linux userlands are built for i686 or i586. Running a prebuilt i686 binary
  on a 386 would require emulating CMOV and other i686 instructions, not just
  CMPXCHG. That is an instruction emulator project, not an ABI detail.
- **No FPU:** musl x86 floating-point code expects x87 or SSE. On a no-387
  i386/486SX, floating-point code cannot be made to work by a libc build
  flag alone without changing the ABI or adding kernel emulation.
**Recommended CPU policy:**
- Build all kernel and first-party userland for i386.
- Define **i386 Tier C**: kernel, integer userland and Scepter-built programs;
  x87 hardware or an optional emulator for floating point; single-threaded
  baseline. Prebuilt i486+ binaries are not guaranteed.
- Define **i486 Tier B**: normal musl atomics, threads, x87 (486DX) or 387;
  full POSIX userspace should be achievable here.
- Define **i586+ Tier A**: full supported POSIX/musl target, with optional
  APIC/TSC/PSE and later PAE on P6+.
- Do not promise "any Linux i386 binary" across all CPUs. Promise Scepter-built
  i386 binaries on 386+, and prebuilt Linux binaries only at the ISA level
  they were actually built for.
### 2.5 Difficulty assessment
| Goal | Relative difficulty | Main work and risk |
| --- | --- | --- |
| Compile kernel/userland for i386 and remove accidental 486/P6 codegen | Small | Build flags, 64-bit helper audit, disassembly gate, replacing compiler-generated CMOV. |
| Boot and run basic kernel on i486 (PIC/PIT, no APIC/TSC required) | Small | CPU feature gating, TLB abstraction, CR0.WP/COW fix, FPU handling; mostly straightforward. |
| Boot and run basic kernel on i386 | Medium | 386 TLB flushes, no WP, no CPUID/MSR/TSC, 386-safe atomics, x87/no-FPU policy, old BIOS fallbacks. |
| Full musl/POSIX on i386, Scepter-built userland | Large | musl atomic rewrite or kernel CMPXCHG/XADD emulation; TLS/thread/futex bring-up; dynamic linker; no-FPU policy. |
| Full musl/POSIX on i486+ | Medium | Normal musl atomics work; the work is the same Linux ABI, signal, TLS, futex and loader port as i586, without CMOV/PAE. |
| Full musl/POSIX on i586+ | Medium | Same ABI work; simpler than i386. The current i686 target must be changed, but no missing CPU feature blocks the OS. |
| Run arbitrary prebuilt i686 Linux binaries on i386 | Very large | User-mode instruction emulation (CMOV and more), plus the usual ABI work. Not recommended as a project goal. |
**Verdict:** "all 32-bit x86 CPUs" is feasible as a **boot and kernel baseline**
with disciplined i386 code generation and feature gating. It is not feasible as
one identical POSIX software image if "support" includes prebuilt i486/i686
Linux binaries or fully conformant musl on an i386. The honest design is the
three-tier policy above: one i386 baseline, full musl/POSIX from i486 or i586,
and a separately documented 386 compatibility tier. If musl compatibility on
literal 386 hardware is a hard requirement, plan for a kernel CMPXCHG/XADD
emulator or a permanently patched musl; neither is small.
## 3. Boot sequence redesign
### 3.1 The actual requirement
The boot loader must do only these things:
- find the kernel and optional initramfs;
- verify and load them into memory;
- collect the memory map, command line and (when available) VBE framebuffer
  information;
- enter the kernel with a defined hand-off.
It does not need to enumerate filesystems, implement directories, support
long file names, or handle fragmented files. A general filesystem in stage 2
is avoidable complexity. The useful part of the user's proposal is therefore
correct: **the boot loader should not need a filesystem.**
The boot loader does, however, need a small amount of metadata: which image is
active, where it is, how large it is, and whether it is intact. That metadata
should be a fixed, versioned boot control structure, not a bare sector number.
### 3.2 Options compared
| Option | Advantage | Disadvantage |
| --- | --- | --- |
| Current FAT16 + ELF stage 2 | Kernel is a normal file; host tools can update it; multiple files. | FAT code and cluster traversal in stage 2; every new boot filesystem must be implemented there; command line is another file; update is not atomic. |
| Bare fixed LBA plus fixed size (for example 1 MiB) | Smallest possible loader; no metadata parser. | Capacity is compiled into the loader; no checksum, version, command line, initramfs or rollback; kernel cannot grow without reflashing the loader and layout. |
| Multi-filesystem stage 2 (FAT32 + ext2 + ISO9660 + ...) | Boots from any disk layout. | Repeated filesystem code, security and test burden; stage 2 approaches an OS. Reject. |
| Raw boot volume with a Boot Control Block and A/B slots | No filesystem in the loader; self-describing image; atomic updates and rollback; supports initramfs and command line; works with a tiny BIOS loader. | Needs an installer/updater and one more layout convention; a dedicated raw partition must be handled by tooling. |
| GRUB/Multiboot2 | Filesystem drivers, VBE, modules, menus and install media are already solved. | External dependency and installation; changes the project's self-contained boot identity. Good as an alternate boot protocol. |
The recommended design is the raw boot volume. It is the smallest design that
still treats the kernel image as a versioned, updateable artifact.
### 3.3 Recommended disk layout
Use a dedicated **Scepter boot volume** partition with no filesystem. The layout
below is a concrete starting point; the control block makes slot sizes and
offsets parameters rather than hard-coded loader constants.
```text
LBA 0              stage 1 (MBR code)
LBA 1..32          stage 2 (raw 16-bit loader; current location/limit)
LBA 2048..         Scepter boot volume (dedicated MBR partition, type 0xDA)
  +0x0000          Boot Control Block, primary (4 KiB)
  +0x1000          Boot Control Block, backup  (4 KiB)
  +0x2000          reserved / alignment
  +0x010000        slot A (recommended 4 MiB)
  +0x410000        slot B (recommended 4 MiB)
  ...              future slots / filesystem-free boot data
after boot volume  root filesystem partition (ext2, later FAT32/ISO9660/etc.)
```
The boot volume can be 16 MiB or larger. For example, a 16 MiB boot partition
with a 64 KiB metadata area leaves enough room for two 4 MiB slots and future
growth. A 1 MiB kernel-only slot is possible and supported by the same format,
but it will become too small as soon as an initramfs, drivers or multiple kernel
images are added. Make the slot size a control-block field, not a stage-2
constant.
Hard-code **only** the LBA of the Boot Control Block (and stage 2's location).
Do not hard-code the kernel's LBA or length. The control block gives both, so
the layout can grow without changing executable loader code.
Use a non-filesystem partition type such as `0xDA` for the boot volume. This
keeps filesystem tools from trying to mount it and prevents the root filesystem
from colliding with raw kernel slots. The MBR must still be valid so BIOS and
partition tools understand the disk.
### 3.4 Boot Control Block
The control block should be small, fixed, versioned and checksummed. A useful
field set is:
```text
magic / format version / header size
generation / active slot / previous-good slot
root partition / root selector (partition number or UUID)
for each slot:
    state (empty / valid / pending / good)
    image type (ELF32 now; flat/custom later)
    kernel offset, length, CRC32
    initramfs offset, length, CRC32
    command line
    boot-result / attempt counter
CRC32 of the control block
```
The kernel can remain an ELF32 file inside the slot. This is not a filesystem:
the control block supplies a byte offset and length, and stage 2 still uses the
existing ELF program-header loader. Keeping ELF retains a directly usable
kernel for debuggers and symbol maps. A flat/custom image format can be added
later if the ELF parser becomes a problem; it does not need to be part of the
first raw-boot change.
The initramfs should be a separate raw blob in the slot (a newc/cpio archive or
a simple Scepter archive). The kernel receives its address and length in the
boot information. The command line is stored in the control block, replacing
`/boot/cmdline`.
### 3.5 Boot flow
1. The BIOS loads stage 1 at `0:7C00`.
2. Stage 1 loads stage 2 from its fixed location. It saves the BIOS boot drive.
   On old BIOSes without INT 13h LBA extensions, it must fall back to CHS
   reads. The current loader has no CHS path; this is required for early
   386/486-era hardware.
3. Stage 2 reads the primary Boot Control Block, validates the magic and CRC,
   and falls back to the backup copy if needed.
4. Stage 2 chooses the active slot. If its checksum is invalid, it tries the
   previous-good slot. A boot menu can offer the other slot explicitly.
5. Stage 2 collects E820 (and, on older BIOSes, falls back to E801/INT 15h
   AH=88h-style memory information rather than aborting), and sets a VBE mode
   from real mode if a suitable mode exists.
6. Stage 2 loads the kernel's ELF program segments and zeroes `.bss`, then
   loads the initramfs blob. It uses a low-memory bounce buffer and either
   unreal mode or a protected-mode copy step to reach memory above 1 MiB.
   Loading is chunked to respect BIOS transfer limits; it does not assume the
   whole image fits in one BIOS request.
7. Stage 2 fills boot information (version 2) with the command line,
   initramfs location/length, framebuffer mode, root selector and E820 map,
   then enters the kernel at the ELF entry point with the same register
   convention as today.
8. The kernel initializes devices, mounts the root filesystem and consumes
   the initramfs. After a successful boot, init marks the active slot "good"
   through a small boot-control interface.
The loader still has an ELF parser. That is not an operating-system-sized
problem; the filesystem code is what is being removed. Removing FAT16 from the
current 8 KiB stage 2 should free enough space for the control block, checksum
and fallback logic.
### 3.6 Updating and rollback
- The **image builder** writes a slot directly. The host build still produces a
  normal `disk.img`; the kernel and initramfs are no longer files in a FAT16
  partition.
- The **running system** needs a small boot manager utility (for example
  `bootctl`) that writes raw blocks to the boot volume. It reads a new kernel
  image, writes the inactive slot, flushes it, validates it and only then
  updates the active-slot field.
- Keep the previous slot valid. A CRC/metadata failure or a boot attempt limit
  selects the previous slot. This is the main reason to prefer A/B slots over a
  single hard-coded kernel region.
- Stage 2 itself is fixed and loaded by stage 1. Treat it as firmware for now:
  update it through the installer/build process. If stage 2 updates become
  frequent, give it A/B copies too, but that is a later refinement.
- A root filesystem update can be independent of the kernel image. Keep the
  kernel and its matching initramfs in the same slot.
### 3.7 What about CD, ISO9660, FAT32 and install media?
The boot loader no longer needs a filesystem, but the OS still does for its root
and for data. FAT32 and ISO9660 remain useful kernel filesystems for USB sticks
and CD-ROMs; they are not boot-loader features.
For CD-ROM boot, the same raw boot image can be placed in an El Torito boot
image. A minimal bootable CD contains the loader and the raw kernel slot; the
installer then creates the root filesystem on the target disk. Alternatively,
GRUB can boot the kernel/initramfs from an ISO9660 CD and load it via
Multiboot2. Choose one path rather than teaching stage 2 every install-media
filesystem.
If loose-file development booting (`/boot/kernel.elf` on an ext2/FAT partition)
is valuable, GRUB/Multiboot2 is the right way to get it: that is exactly the
job a general-purpose boot loader already does. It should be an **alternate
boot protocol**, not a reason to add ext2/FAT32 to stage 2.
### 3.8 Direct answer to the sector-reservation proposal
Yes to "no filesystem in the boot loader." No to a bare `kernel starts at LBA X
for exactly 1 MiB` layout.
- Reserve a raw **boot volume**, but make it self-describing.
- Hard-code the control block LBA, not the kernel LBA or length.
- Use at least two slots with checksums and fallback. 1 MiB per slot may work
  for a kernel with no initramfs, but 4 MiB per slot is a more realistic default
  and the slot size must not be a loader constant.
- Put the command line, initramfs and root selector in the control block or
  boot information rather than in files on the boot partition.
- Add CHS fallback and old memory-map fallback if "all 32-bit x86" includes
  early 386/486 BIOSes. Fixed-sector booting removes the FAT16 code, not the
  need for conservative BIOS access.
## 4. Implementation order
### Step 1: CPU baseline and early boot
- Change kernel and userland builds to `-march=i386`; add compiler-rt/helper
  audit and a disassembly gate.
- Add early CPU detection and feature mask; gate CPUID, TSC, MSR, APIC and
  FXSR paths, and keep CMOV out of the i386 baseline entirely.
- Replace unconditional `invlpg`, CR4 dumps and RDTSC timeout paths with
  feature-aware abstractions.
- Fix the FPU save/restore and the COW path for kernel writes to user pages;
  set `CR0.WP` on 486+.
- Test on QEMU `486`, `pentium`, `pentium2`, `pentium3`, `qemu32`; use a 386
  emulator or real hardware for i386 because QEMU's i386 machine does not
  provide a 386 CPU model in the current installation.
### Step 2: Raw boot volume
- Define the control-block format and boot-info version 2 in one header shared
  by stage 2, the kernel and the image tools.
- Update `tools/mkimage.py` to write the boot volume, slots and checksums.
- Remove FAT16 code from stage 2; load the ELF kernel and initramfs from the
  selected slot.
- Add primary/backup control blocks, CRC validation, active/previous-good
  selection and a boot-menu path.
- Add VBE mode setting in stage 2 and pass framebuffer information to the
  kernel.
- Add CHS and legacy memory-map fallbacks for old BIOSes.
### Step 3: Update tooling and conformance
- Write a boot manager utility that updates the inactive slot and switches
  only after validation.
- Add tests for corrupt slots, fallback boot, images larger than 1 MiB,
  initramfs, command-line handoff, missing VBE and old BIOS paths.
- Only after this is stable, add kernel FAT32, ISO9660 and El Torito support as
  root/data/install-media features.
## 5. Bottom line
- **CPU:** The all-32-bit-x86 goal is practical only as an i386-compiled kernel
  with feature tiers. Full Linux-ABI/musl POSIX should be advertised from the
  486 or 586 upward; an i386 is a valuable compatibility tier, not an identical
  software platform. True musl-on-386 requires a patched libc or kernel
  CMPXCHG/XADD emulation. No-FPU systems need a 387 or an emulator.
- **Boot:** Do not put filesystems in the boot loader. Use a fixed boot-volume
  control block plus raw A/B kernel slots. The stage-1/stage-2 split remains
  useful, but stage 2 becomes a small image loader rather than a FAT16 reader.
  If filesystem booting is later needed for convenience, use GRUB/Multiboot2
  as an alternative rather than growing the in-tree loader into an OS.
## References
- musl `INSTALL`, supported targets: <https://git.musl-libc.org/cgit/musl/plain/INSTALL>.
  The i386 entry states the minimum CPU is 80486 unless kernel emulation of
  `cmpxchg` is added.
- musl i386 atomics: <https://git.musl-libc.org/cgit/musl/tree/arch/i386/atomic_arch.h>.
  The implementation uses `lock cmpxchg` and `lock xadd`.
- The QEMU CPU-model results in section 2.2 are from booting the current
  `scepter.img` image during this assessment.