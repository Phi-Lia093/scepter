# Scepter boot loader

A two-stage boot loader written for Scepter; GRUB/multiboot is not involved.

| File | Role |
| --- | --- |
| `stage1.S`, `stage1.ld` | 512-byte MBR sector. 16-bit real mode, BIOS INT 13h LBA read of stage 2, then `jmp 0000:7E00`. |
| `stage2.S`, `stage2.ld` | 16-bit entry, A20, unreal-mode enter/leave helpers, GDT, 32-bit protected-mode `boot_jump(entry)`. |
| `stage2.c` | bootfs/BCB reader + ELF32/initramfs loader (`clang -m16`, 16-bit code with 32-bit C pointers). |

The MBR partition table and `0x55AA` signature are written by
`tools/mk_mbr.sh` (called by `tools/mk_parts.sh`); the code/data in
`stage1.bin` must stay within the first 446 bytes.

## Memory map while stage 2 runs

| Address | Use |
| --- | --- |
| `0x03000` / `0x03400` | VBE controller/mode information |
| `0x04000` | bootfs superblock |
| `0x05000` | Boot Control Block (4 KiB) |
| `0x06000` | `boot_info_t` hand-off area (`BOOT_INFO_ADDR`) |
| `0x07C00` | stack top (grows down) |
| `0x07E00` | stage 2 code/data/bss (at most 16 KiB, 32 sectors) |
| `0x10000` | 64 KiB sector bounce buffer |
| `0x20000` | 64 KiB file/CRC buffer |
| `0x100000` | kernel ELF32 `PT_LOAD` segments |
| `0x800000` | optional initramfs blob |

## Unreal mode

Stage 2's C code is compiled with `clang -m16`: 16-bit instructions with
32-bit pointers.  To access memory above 1 MiB it keeps DS/ES/FS/GS/SS at a
flat 4 GiB limit (base 0) while still in real mode.

A BIOS call reloads DS/ES, destroying that limit, so `disk_read()` does:

1. `unreal_leave()` — reload real-mode (64 KiB) data segments.
2. `int $0x13` with a DAP on the stack (below 64 KiB).
3. `unreal_enter()` — load a flat GDT, set PE, enter a 16-bit
   protected-mode code segment (`selector 0x18`), clear PE, far-jump back to
   real mode.  The 16-bit code segment is required because a far jump's
   offset width follows `CS.D`; jumping straight back from a 32-bit segment
   would leave the CPU decoding real-mode code as 32-bit.

`unreal_enter()` preserves EAX so the caller keeps the BIOS status code.

## Kernel hand-off

`boot_jump(entry, boot_info_phys)` loads a flat GDT, enters 32-bit protected mode, sets
`ESP = 0x7C00` and jumps to the **physical** entry address (for the current
link script `0xC0100000 - 0xC0000000 = 0x00100000`) with `EAX` pointing at
the `boot_info_t` at `0x6000`.  Paging is still off; `kernel/boot.s` enables
it, switches to the higher half and passes the boot info pointer (converted
to a higher-half direct-map address) to `kernel_main()`.

`boot_info_t` (see `include/bootinfo.h`) contains the BIOS drive, the 1-based
MBR slots of the bootfs boot volume and the root filesystem, the E820 map
collected with INT 15h/EAX=E820, and the kernel command line read from the
BCB.  VBE framebuffer fields are filled when stage 2 selects a supported
linear framebuffer; text mode is the fallback.

## Building

The loader is built by the top-level `Makefile`:

```text
make bootloader       # stage1.bin + stage2.bin
make                  # kernel, loader, userspace and scepter.img
```

`stage1.bin` and `stage2.bin` end up in `build/boot/`.  Diagnostics from
stage 2 go to COM1, the same UART the kernel later uses.

Clang's 16-bit code generator may fold a constant address above 64 KiB into
a 16-bit absolute address.  The MBR byte reads in `stage2.c` therefore use a
small noinline helper so the bootfs buffer remains addressable with 32-bit
registers.
