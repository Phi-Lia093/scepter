#!/usr/bin/env python3
"""Build the Scepter bootable disk image without any Linux-only tooling.

The disk image is an MBR disk with two primary partitions:

    LBA 0               stage1 (MBR boot sector)
    LBA 1..32           stage2 (raw, 16 KiB)
    LBA 2048..22527     FAT16 boot partition: /boot/kernel.elf
    LBA 22528..end      ext2 root filesystem: /init, /bin/*

The kernel comes from <project>/boot/kernel.elf; the userspace tree is the
Musl userland output directory (build/musl-root by default).
"""

from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from ext2 import Ext2Image  # noqa: E402
from fat16 import Fat16Image  # noqa: E402

SECTOR = 512
DISK_SIZE_MIB = 128
DISK_SECTORS = DISK_SIZE_MIB * 1024 * 1024 // SECTOR

PART1_START = 2048
PART1_SECTORS = 10 * 1024 * 1024 // SECTOR       # 10 MiB FAT16 boot partition
PART2_START = PART1_START + PART1_SECTORS
PART2_SECTORS = DISK_SECTORS - PART2_START

STAGE2_SECTORS = 32                              # must match boot/stage1.S
MAX_STAGE1_BYTES = 446                           # before the partition table


def _part_entry(status: int, ptype: int, start_lba: int, sectors: int) -> bytes:
    # CHS fields are filled with the "LBA only" sentinel; INT 13h LBA is used.
    return struct.pack("<B3sB3sII", status, b"\xFE\xFF\xFF", ptype,
                       b"\xFE\xFF\xFF", start_lba, sectors)


def _read_tree(root: Path):
    """Yield (relative posix path, bytes) for every file under *root*."""
    for p in sorted(root.rglob("*")):
        if p.is_file():
            yield p.relative_to(root).as_posix(), p.read_bytes()


def build_image(kernel: Path, crt_root: Path, stage1: Path, stage2: Path,
                out: Path, cmdline: str = "") -> None:
    kernel_bytes = kernel.read_bytes()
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

    # ---- boot partition (FAT16) ----
    fat = Fat16Image(total_sectors=PART1_SECTORS, root_entries=128,
                     sectors_per_cluster=1)
    fat.add_file("boot/kernel.elf", kernel_bytes)
    if cmdline:
        fat.add_file("boot/cmdline", cmdline.encode("ascii") + b"\n")
    fat_bytes = fat.build()
    assert len(fat_bytes) == PART1_SECTORS * SECTOR

    # ---- root partition (ext2) ----
    root_size = PART2_SECTORS * SECTOR
    ext2 = Ext2Image(root_size, block_size=4096, inodes=4096)
    for d in ("bin", "dev", "proc", "tmp", "etc", "boot", "root", "mnt"):
        ext2.mkdir(d, 0o755 if d not in ("tmp",) else 0o1777)
    for rel, data in _read_tree(crt_root):
        if rel == "init":
            ext2.add_file(rel, data, 0o755)
        else:
            ext2.add_file(rel, data, 0o755)
    ext2_bytes = ext2.finalize()
    assert len(ext2_bytes) == root_size

    # ---- assemble the disk ----
    disk = bytearray(DISK_SECTORS * SECTOR)
    disk[0:len(stage1_bytes)] = stage1_bytes
    disk[510:512] = b"\x55\xAA"
    disk[SECTOR:SECTOR + len(stage2_bytes)] = stage2_bytes
    # zero-fill the rest of the stage2 reservation (disk is already zeroed)

    disk[446:462] = _part_entry(0x80, 0x0E, PART1_START, PART1_SECTORS)  # FAT16 LBA
    disk[462:478] = _part_entry(0x00, 0x83, PART2_START, PART2_SECTORS)  # Linux ext2

    p1 = PART1_START * SECTOR
    disk[p1:p1 + len(fat_bytes)] = fat_bytes
    p2 = PART2_START * SECTOR
    disk[p2:p2 + len(ext2_bytes)] = ext2_bytes

    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(disk)

    files = list(_read_tree(crt_root))
    print(f"disk image       : {out} ({len(disk) // (1024 * 1024)} MiB)")
    print(f"  stage1         : {len(stage1_bytes)} bytes")
    print(f"  stage2         : {len(stage2_bytes)} bytes")
    print(f"  FAT16 boot     : LBA {PART1_START}..{PART1_START + PART1_SECTORS - 1}, "
          f"/boot/kernel.elf = {len(kernel_bytes)} bytes")
    if cmdline:
        print(f"  boot cmdline   : {cmdline!r}")
    print(f"  ext2 root      : LBA {PART2_START}..{DISK_SECTORS - 1}, "
          f"{len(files)} userspace files")
    print(f"  MBR boot flag  : partition 1 (type 0x0E)")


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
                    help="kernel command line written to /boot/cmdline "
                         "(e.g. 'console=ttyS0')")
    args = ap.parse_args()
    build_image(args.kernel, args.crt_root, args.stage1, args.stage2, args.output,
                args.cmdline)


if __name__ == "__main__":
    main()
