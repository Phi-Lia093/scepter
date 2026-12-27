#!/usr/bin/env python3
"""Build the Scepter bootable disk image without any Linux-only tooling.

Disk layout (MBR):

    LBA 0               stage1 (MBR boot sector)
    LBA 1..32           stage2 (raw, 16 KiB)
    partition 1         raw boot volume, type 0xDA:
                          +0x0000  primary Boot Control Block (4 KiB)
                          +0x1000  backup Boot Control Block (4 KiB)
                          +0x10000 slot A (4 MiB)
                          +0x410000 slot B (4 MiB)
    partition 2         ext2 root filesystem

The kernel is an ELF32 image stored in both raw slots.  Stage 2 validates the
Control Block and kernel CRC, selects the active or previous-good slot, and
loads the ELF.  There is no FAT16 boot path anymore.
"""

from __future__ import annotations

import argparse
import struct
import sys
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from ext2 import Ext2Image  # noqa: E402

SECTOR = 512
DISK_SIZE_MIB = 128
DISK_SECTORS = DISK_SIZE_MIB * 1024 * 1024 // SECTOR

PART1_START = 2048
PART1_SECTORS = 10 * 1024 * 1024 // SECTOR        # raw boot volume
PART2_START = PART1_START + PART1_SECTORS
PART2_SECTORS = DISK_SECTORS - PART2_START        # ext2 root

STAGE2_SECTORS = 32                              # must match boot/stage1.S
MAX_STAGE1_BYTES = 446                           # before the partition table

# Raw boot volume / Boot Control Block constants.
BOOT_CONTROL_BLOCK_SIZE = 4096
BOOT_CONTROL_BLOCK_BACKUP = 0x1000
BOOT_SLOT_SIZE = 4 * 1024 * 1024
BOOT_SLOT_OFFSETS = (0x010000, 0x410000)
BOOT_CONTROL_BLOCK_MAGIC = 0x53434243           # "SCBC"
BOOT_CONTROL_BLOCK_VERSION = 1
BOOT_SLOT_VALID = 1
BOOT_SLOT_TYPE_ELF = 1

# offsets in boot_control_block_t
BCB_SLOT_STRUCT_SIZE = 296
BCB_SLOTS_OFFSET = 40
BCB_CRC_OFFSET = 632
BCB_FLAGS_OFFSET = 636

BOOT_FLAG_FORCE_CHS = 1
BOOT_FLAG_FORCE_E820 = 2
BOOT_FLAG_FRESH = 4

# Boot result values mirrored from include/boot_control_block.h.
BOOT_RESULT_NAMES = {0: "unknown", 1: "ok", 2: "fail"}


def read_control_block(disk: Path, part_lba: int, backup: bool = False) -> bytes:
    """Read one Boot Control Block from *disk* (primary or backup)."""
    base = (part_lba + (BOOT_CONTROL_BLOCK_BACKUP // SECTOR if backup else 0)) * SECTOR
    with disk.open("rb") as f:
        f.seek(base)
        return f.read(BOOT_CONTROL_BLOCK_SIZE)


def _bcb_checksum_ok(bcb: bytes) -> bool:
    if len(bcb) != BOOT_CONTROL_BLOCK_SIZE:
        return False
    saved = struct.unpack_from("<I", bcb, BCB_CRC_OFFSET)[0]
    raw = bytearray(bcb)
    struct.pack_into("<I", raw, BCB_CRC_OFFSET, 0)
    return (zlib.crc32(raw) & 0xFFFFFFFF) == saved


def set_bcb_flags(disk: Path, part_lba: int, flags: int) -> None:
    """Rewrite the boot_flags word of both control blocks (test helper)."""
    for backup in (False, True):
        base = (part_lba + (BOOT_CONTROL_BLOCK_BACKUP // SECTOR
                            if backup else 0)) * SECTOR
        with disk.open("r+b") as f:
            f.seek(base)
            bcb = bytearray(f.read(BOOT_CONTROL_BLOCK_SIZE))
            if len(bcb) != BOOT_CONTROL_BLOCK_SIZE:
                raise SystemExit("short read of control block")
            struct.pack_into("<I", bcb, BCB_FLAGS_OFFSET, flags)
            struct.pack_into("<I", bcb, BCB_CRC_OFFSET, 0)
            struct.pack_into("<I", bcb, BCB_CRC_OFFSET,
                             zlib.crc32(bcb) & 0xFFFFFFFF)
            f.seek(base)
            f.write(bcb)


def print_control_block(disk: Path, part_lba: int) -> None:
    """Print the primary (and backup) control block: generation, slots,
    boot results and attempt counters.  Used to verify boot bookkeeping."""
    for backup in (False, True):
        bcb = read_control_block(disk, part_lba, backup)
        label = "backup " if backup else "primary"
        magic, version, header_size, generation, active, prev_good, root, \
            slot_size = struct.unpack_from("<8I", bcb, 0)
        flags = struct.unpack_from("<I", bcb, BCB_FLAGS_OFFSET)[0]
        ok = _bcb_checksum_ok(bcb)
        print(f"BCB {label}: magic=0x{magic:08x} version={version} "
              f"header={header_size} generation={generation} active={active} "
              f"previous_good={prev_good} root_partition={root} "
              f"slot_size=0x{slot_size:x} flags=0x{flags:x} crc={'ok' if ok else 'BAD'}")
        for i in range(2):
            off = BCB_SLOTS_OFFSET + i * BCB_SLOT_STRUCT_SIZE
            state, stype, koff, ksize, kcrc, ioff, isize, icrc = \
                struct.unpack_from("<8I", bcb, off)
            result, attempts = struct.unpack_from("<2I", bcb, off + 288)
            print(f"  slot {'AB'[i]}: state={state} type={stype} "
                  f"kernel=+0x{koff:x}/{ksize} crc=0x{kcrc:08x} "
                  f"initramfs=+0x{ioff:x}/{isize} "
                  f"boot_result={result}({BOOT_RESULT_NAMES.get(result, '?')}) "
                  f"attempts={attempts}")


def _part_entry(status: int, ptype: int, start_lba: int, sectors: int) -> bytes:
    # CHS fields are filled with the "LBA only" sentinel; INT 13h LBA is used.
    return struct.pack("<B3sB3sII", status, b"\xFE\xFF\xFF", ptype,
                       b"\xFE\xFF\xFF", start_lba, sectors)


def _read_tree(root: Path):
    """Yield (relative posix path, bytes) for every file under *root*."""
    for p in sorted(root.rglob("*")):
        if p.is_file():
            yield p.relative_to(root).as_posix(), p.read_bytes()


def _slot_layout(kernel_bytes: bytes, initramfs_bytes: bytes) -> tuple[int, int]:
    initramfs_offset = ((len(kernel_bytes) + SECTOR - 1) // SECTOR) * SECTOR
    if initramfs_bytes and initramfs_offset + len(initramfs_bytes) > BOOT_SLOT_SIZE:
        raise SystemExit("kernel plus initramfs does not fit in the 4 MiB slot")
    return initramfs_offset, len(initramfs_bytes)


def _build_control_block(kernel_bytes: bytes, cmdline: bytes,
                         initramfs_bytes: bytes = b"",
                         boot_flags: int = 0) -> bytes:
    """Build the 4 KiB Boot Control Block and its CRC32."""
    initramfs_offset, initramfs_size = _slot_layout(kernel_bytes,initramfs_bytes)
    bcb = bytearray(BOOT_CONTROL_BLOCK_SIZE)
    struct.pack_into("<8I", bcb, 0,
                     BOOT_CONTROL_BLOCK_MAGIC,
                     BOOT_CONTROL_BLOCK_VERSION,
                     BOOT_CONTROL_BLOCK_SIZE,
                     1,                    # generation
                     0,                    # active slot: A
                     1,                    # previous good slot: B
                     2,                    # ext2 root partition
                     BOOT_SLOT_SIZE)
    struct.pack_into("<2I", bcb, 32, *BOOT_SLOT_OFFSETS)

    for i in range(2):
        off = BCB_SLOTS_OFFSET + i * BCB_SLOT_STRUCT_SIZE
        struct.pack_into("<8I", bcb, off,
                         BOOT_SLOT_VALID,
                         BOOT_SLOT_TYPE_ELF,
                         0,                # kernel offset within slot
                         len(kernel_bytes),
                         zlib.crc32(kernel_bytes) & 0xFFFFFFFF,
                         initramfs_offset,
                         initramfs_size,
                         zlib.crc32(initramfs_bytes) & 0xFFFFFFFF
                         if initramfs_bytes else 0)
        cmd = cmdline[:255]
        bcb[off + 32:off + 32 + len(cmd)] = cmd
        # boot_result and attempt_counter remain zero.

    struct.pack_into("<I", bcb, BCB_FLAGS_OFFSET, boot_flags)
    struct.pack_into("<I", bcb, BCB_CRC_OFFSET, 0)
    crc = zlib.crc32(bcb) & 0xFFFFFFFF
    struct.pack_into("<I", bcb, BCB_CRC_OFFSET, crc)
    return bytes(bcb)


def _build_boot_volume(kernel_bytes: bytes, cmdline: bytes,
                       initramfs_bytes: bytes = b"",
                       boot_flags: int = 0) -> bytes:
    raw = bytearray(PART1_SECTORS * SECTOR)
    bcb = _build_control_block(kernel_bytes, cmdline, initramfs_bytes,
                               boot_flags)
    raw[0:BOOT_CONTROL_BLOCK_SIZE] = bcb
    raw[BOOT_CONTROL_BLOCK_BACKUP:
        BOOT_CONTROL_BLOCK_BACKUP + BOOT_CONTROL_BLOCK_SIZE] = bcb
    initramfs_offset, _ = _slot_layout(kernel_bytes, initramfs_bytes)
    for off in BOOT_SLOT_OFFSETS:
        if off + BOOT_SLOT_SIZE > PART1_SECTORS * SECTOR:
            raise SystemExit("slot does not fit in the raw boot volume")
        if off + len(kernel_bytes) > PART1_SECTORS * SECTOR:
            raise SystemExit("kernel does not fit in the raw boot slot")
        raw[off:off + len(kernel_bytes)] = kernel_bytes
        if initramfs_bytes:
            io = off + initramfs_offset
            raw[io:io + len(initramfs_bytes)] = initramfs_bytes
    return bytes(raw)


def build_image(kernel: Path, crt_root: Path, stage1: Path, stage2: Path,
                out: Path, cmdline: str = "",
                initramfs: Path | None = None, boot_flags: int = 0) -> None:
    kernel_bytes = kernel.read_bytes()
    initramfs_bytes = initramfs.read_bytes() if initramfs else b""
    if kernel_bytes[:4] != b"\x7fELF" or kernel_bytes[4] != 1:
        raise SystemExit(f"{kernel}: not an ELF32 kernel image")
    (e_type, e_machine) = struct.unpack_from("<HH", kernel_bytes, 16)
    if e_type != 2 or e_machine != 3:
        raise SystemExit(f"{kernel}: not an i386 ET_EXEC ELF")

    stage1_bytes = stage1.read_bytes()
    stage2_bytes = stage2.read_bytes()
    if len(stage1_bytes) > MAX_STAGE1_BYTES:
        raise SystemExit(
            f"stage1 is {len(stage1_bytes)} bytes; the MBR partition table "
            f"starts at {MAX_STAGE1_BYTES}")
    if len(stage2_bytes) > STAGE2_SECTORS * SECTOR:
        raise SystemExit(f"stage2 is too large ({len(stage2_bytes)} bytes)")

    cmdline_bytes = cmdline.encode("ascii")
    raw_boot = _build_boot_volume(kernel_bytes, cmdline_bytes, initramfs_bytes,
                                  boot_flags)

    # ---- root partition (ext2) ----
    root_size = PART2_SECTORS * SECTOR
    ext2 = Ext2Image(root_size, block_size=4096, inodes=4096)
    for d in ("bin", "dev", "proc", "tmp", "etc", "boot", "root", "mnt"):
        ext2.mkdir(d, 0o755 if d not in ("tmp",) else 0o1777)
    for rel, data in _read_tree(crt_root):
        ext2.add_file(rel, data, 0o755)
    ext2_bytes = ext2.finalize()
    assert len(ext2_bytes) == root_size

    # ---- assemble the disk ----
    disk = bytearray(DISK_SECTORS * SECTOR)
    disk[0:len(stage1_bytes)] = stage1_bytes
    disk[510:512] = b"\x55\xAA"
    disk[SECTOR:SECTOR + len(stage2_bytes)] = stage2_bytes

    disk[446:462] = _part_entry(0x80, 0xDA, PART1_START, PART1_SECTORS)
    disk[462:478] = _part_entry(0x00, 0x83, PART2_START, PART2_SECTORS)

    p1 = PART1_START * SECTOR
    disk[p1:p1 + len(raw_boot)] = raw_boot
    p2 = PART2_START * SECTOR
    disk[p2:p2 + len(ext2_bytes)] = ext2_bytes

    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(disk)

    files = list(_read_tree(crt_root))
    print(f"disk image       : {out} ({len(disk) // (1024 * 1024)} MiB)")
    print(f"  stage1         : {len(stage1_bytes)} bytes")
    print(f"  stage2         : {len(stage2_bytes)} bytes")
    print(f"  raw boot       : LBA {PART1_START}..{PART1_START + PART1_SECTORS - 1}, "
          f"slots A/B at +0x{BOOT_SLOT_OFFSETS[0]:x}/+0x{BOOT_SLOT_OFFSETS[1]:x}, "
          f"kernel = {len(kernel_bytes)} bytes")
    if cmdline:
        print(f"  boot cmdline   : {cmdline!r}")
    if initramfs_bytes:
        print(f"  initramfs      : {len(initramfs_bytes)} bytes "
              f"(crc 0x{zlib.crc32(initramfs_bytes) & 0xFFFFFFFF:08x})")
    if boot_flags:
        print(f"  boot flags     : 0x{boot_flags:x}")
    print(f"  ext2 root      : LBA {PART2_START}..{DISK_SECTORS - 1}, "
          f"{len(files)} userspace files")
    print(f"  MBR boot flag  : partition 1 (type 0xDA)")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    project = Path(__file__).resolve().parent.parent
    ap.add_argument("--kernel", type=Path, default=project / "boot" / "kernel.elf")
    ap.add_argument("--crt-root", type=Path, default=project / "build" / "musl-root")
    ap.add_argument("--stage1", type=Path, default=project / "build" / "boot" / "stage1.bin")
    ap.add_argument("--stage2", type=Path, default=project / "build" / "boot" / "stage2.bin")
    ap.add_argument("--output", "-o", type=Path, default=project / "scepter.img")
    ap.add_argument("--cmdline", default="",
                    help="kernel command line stored in the control block "
                         "(e.g. 'console=ttyS0')")
    ap.add_argument("--initramfs", type=Path, default=None,
                    help="optional raw initramfs blob stored after the kernel "
                         "in each slot")
    ap.add_argument("--force-chs", action="store_true",
                    help="test flag: force stage-2 CHS disk reads")
    ap.add_argument("--force-e820", action="store_true",
                    help="test flag: force the E801/AH=88 memory fallback")
    ap.add_argument("--fresh", action="store_true",
                    help="test flag: leave the control block unchanged by boots")
    ap.add_argument("--show-bcb", type=Path, default=None, metavar="IMAGE",
                    help="print the Boot Control Block of IMAGE and exit")
    ap.add_argument("--set-flag", type=int, default=None, metavar="MASK",
                    help="set the boot_flags word of an existing image and exit")
    args = ap.parse_args()
    if args.show_bcb:
        print_control_block(args.show_bcb, PART1_START)
        return
    if getattr(args, "set_flag", None) is not None:
        set_bcb_flags(args.output, PART1_START, args.set_flag)
        print(f"boot_flags set to 0x{args.set_flag:x} in {args.output}")
        return
    flags = 0
    if args.force_chs:
        flags |= BOOT_FLAG_FORCE_CHS
    if args.force_e820:
        flags |= BOOT_FLAG_FORCE_E820
    if args.fresh:
        flags |= BOOT_FLAG_FRESH
    build_image(args.kernel, args.crt_root, args.stage1, args.stage2, args.output,
                args.cmdline, args.initramfs, flags)


if __name__ == "__main__":
    main()
