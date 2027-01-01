#!/usr/bin/env python3
"""Build the Scepter bootable disk image without any Linux-only tooling.

Disk layout (MBR):

    LBA 0               stage1 (MBR boot sector)
    LBA 1..32           stage2 (raw, 16 KiB)
    partition 1         boot volume (type 0xDA, 16 MiB, "bootfs"):
                          +0x0000  bootfs superblock (one 512-byte sector)
                          +0x1000  bcb file (4 KiB Boot Control Block)
                          +0x2000  kernel.img (8 MiB fixed-size file)
                          +0x810000 initrd.img file (4 MiB fixed capacity)
    partition 2         ext2 root filesystem

The boot volume exposes exactly three files, "bcb", "kernel.img" and
"initrd.img" (the last is a regular read/write extent for the gzip-cpio
initramfs image).  There is
a single kernel image and no A/B slot; a booting error is a boot failure.
Stage 2 validates the bootfs superblock, the BCB CRC, the kernel CRC and then
loads the ELF32 kernel.  There is no FAT16 boot path.
"""

from __future__ import annotations

import argparse
import posixpath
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
PART1_SECTORS = 16 * 1024 * 1024 // SECTOR        # boot volume (16 MiB)
PART2_START = PART1_START + PART1_SECTORS
PART2_SECTORS = DISK_SECTORS - PART2_START        # ext2 root

STAGE2_SECTORS = 32                              # must match boot/stage1.S
MAX_STAGE1_BYTES = 446                           # before the partition table

# Boot volume filesystem constants (include/bootfs.h).
BOOTFS_MAGIC = 0x31464253                       # "SBF1"
BOOTFS_VERSION = 1
BOOTFS_BLOCK_SIZE = SECTOR
BOOTFS_MAX_FILES = 3
BOOTFS_NAME_LEN = 16
BOOTFS_FILE_ENTRY_SIZE = 32
BOOTFS_FILES_OFFSET = 32
BOOTFS_BCB_SECTOR = 8
BOOTFS_BCB_SIZE = 4096
BOOTFS_KERNEL_SECTOR = 16
BOOTFS_KERNEL_CAPACITY = 8 * 1024 * 1024
BOOTFS_INITRAMFS_SECTOR = 0x4080                 # byte 0x810000
BOOTFS_INITRAMFS_CAPACITY = 4 * 1024 * 1024
BOOTFS_TOTAL_SECTORS = PART1_SECTORS

# Boot Control Block v2 constants (include/boot_control_block.h).
BOOT_CONTROL_BLOCK_MAGIC = 0x53434243            # "SCBC"
BOOT_CONTROL_BLOCK_VERSION = 2
BOOT_CONTROL_BLOCK_SIZE = 4096
BCB_CMDLINE_LEN = 256
BCB_CMDLINE_OFFSET = 48
BCB_CRC_OFFSET = 304

# BCB field offsets.
BCB_MAGIC = 0
BCB_VERSION = 4
BCB_HEADER_SIZE = 8
BCB_GENERATION = 12
BCB_KERNEL_SIZE = 16
BCB_KERNEL_CRC = 20
BCB_ROOT_PARTITION = 24
BCB_BOOT_FLAGS = 28
BCB_INITRAMFS_OFFSET = 32
BCB_INITRAMFS_SIZE = 36
BCB_INITRAMFS_CRC = 40

BOOT_FLAG_FORCE_CHS = 1
BOOT_FLAG_FORCE_E820 = 2
BOOT_FLAG_FRESH = 4   # historical; accepted but no longer meaningful


def read_bootfs_super(disk: Path, part_lba: int) -> bytes:
    with disk.open("rb") as f:
        f.seek(part_lba * SECTOR)
        return f.read(BOOTFS_BLOCK_SIZE)


def parse_bootfs_super(super_bytes: bytes) -> dict[str, tuple[int, int]]:
    if len(super_bytes) != BOOTFS_BLOCK_SIZE:
        raise SystemExit("short read of bootfs superblock")
    magic, version, block_size, total, count = struct.unpack_from(
        "<5I", super_bytes, 0)
    if (magic != BOOTFS_MAGIC or version != BOOTFS_VERSION or
            block_size != BOOTFS_BLOCK_SIZE or count != BOOTFS_MAX_FILES):
        raise SystemExit("invalid boot volume superblock")
    files: dict[str, tuple[int, int]] = {}
    for i in range(count):
        off = BOOTFS_FILES_OFFSET + i * BOOTFS_FILE_ENTRY_SIZE
        raw_name, start, size, flags, _res = struct.unpack_from(
            "<16s4I", super_bytes, off)
        name = raw_name.split(b"\0", 1)[0].decode("ascii", "replace")
        files[name] = (start, size)
    return files


def read_control_block(disk: Path, part_lba: int) -> bytes:
    """Read the bcb file from *disk*'s boot volume."""
    super_bytes = read_bootfs_super(disk, part_lba)
    files = parse_bootfs_super(super_bytes)
    if "bcb" not in files:
        raise SystemExit("boot volume has no bcb file")
    start_sector, size = files["bcb"]
    if size < BOOT_CONTROL_BLOCK_SIZE:
        raise SystemExit("bcb file is too small")
    with disk.open("rb") as f:
        f.seek((part_lba + start_sector) * SECTOR)
        bcb = f.read(BOOT_CONTROL_BLOCK_SIZE)
    if len(bcb) != BOOT_CONTROL_BLOCK_SIZE:
        raise SystemExit("short read of bcb file")
    return bcb


def _bcb_checksum_ok(bcb: bytes) -> bool:
    if len(bcb) != BOOT_CONTROL_BLOCK_SIZE:
        return False
    saved = struct.unpack_from("<I", bcb, BCB_CRC_OFFSET)[0]
    raw = bytearray(bcb)
    struct.pack_into("<I", raw, BCB_CRC_OFFSET, 0)
    return (zlib.crc32(raw) & 0xFFFFFFFF) == saved


def write_control_block(disk: Path, part_lba: int, bcb: bytes) -> None:
    """Write the bcb file in place (same fixed size), with a fresh CRC."""
    if len(bcb) != BOOT_CONTROL_BLOCK_SIZE:
        raise SystemExit("wrong BCB size")
    super_bytes = read_bootfs_super(disk, part_lba)
    files = parse_bootfs_super(super_bytes)
    start_sector, _size = files["bcb"]
    raw = bytearray(bcb)
    struct.pack_into("<I", raw, BCB_CRC_OFFSET, 0)
    struct.pack_into("<I", raw, BCB_CRC_OFFSET,
                     zlib.crc32(raw) & 0xFFFFFFFF)
    with disk.open("r+b") as f:
        f.seek((part_lba + start_sector) * SECTOR)
        f.write(raw)


def set_bcb_flags(disk: Path, part_lba: int, flags: int) -> None:
    """Rewrite the boot_flags word of the bcb file (test helper)."""
    bcb = bytearray(read_control_block(disk, part_lba))
    struct.pack_into("<I", bcb, BCB_BOOT_FLAGS, flags)
    write_control_block(disk, part_lba, bytes(bcb))


def print_control_block(disk: Path, part_lba: int) -> None:
    super_bytes = read_bootfs_super(disk, part_lba)
    files = parse_bootfs_super(super_bytes)
    print("bootfs files: " + ", ".join(
        f"{name}@+0x{start * SECTOR:x}({size} bytes)"
        for name, (start, size) in files.items()))
    bcb = read_control_block(disk, part_lba)
    (magic, version, header_size, generation, kernel_size, kernel_crc,
     root_partition, flags, init_off, init_size, init_crc, _res) = \
        struct.unpack_from("<12I", bcb, 0)
    ok = _bcb_checksum_ok(bcb)
    print(f"BCB: magic=0x{magic:08x} version={version} header={header_size} "
          f"generation={generation} kernel={kernel_size} bytes "
          f"crc=0x{kernel_crc:08x} root_partition={root_partition} "
          f"flags=0x{flags:x} initramfs=+0x{init_off:x}/"
          f"{init_size} crc=0x{init_crc:08x} crc={'ok' if ok else 'BAD'}")


def _part_entry(status: int, ptype: int, start_lba: int, sectors: int) -> bytes:
    # CHS fields are filled with the "LBA only" sentinel; INT 13h LBA is used.
    return struct.pack("<B3sB3sII", status, b"\xFE\xFF\xFF", ptype,
                       b"\xFE\xFF\xFF", start_lba, sectors)


def _read_tree(root: Path):
    """Yield (relative posix path, bytes) for every file under *root*."""
    for p in sorted(root.rglob("*")):
        if p.is_file():
            yield p.relative_to(root).as_posix(), p.read_bytes()


def _build_control_block(kernel_bytes: bytes, cmdline: bytes,
                         initramfs_bytes: bytes = b"",
                         boot_flags: int = 0,
                         root_partition: int = 2,
                         generation: int = 1) -> bytes:
    """Build the 4 KiB Boot Control Block and its CRC32."""
    cmd = cmdline[:BCB_CMDLINE_LEN - 1]
    bcb = bytearray(BOOT_CONTROL_BLOCK_SIZE)
    struct.pack_into(
        "<12I", bcb, 0,
        BOOT_CONTROL_BLOCK_MAGIC,
        BOOT_CONTROL_BLOCK_VERSION,
        BOOT_CONTROL_BLOCK_SIZE,
        generation,
        len(kernel_bytes),
        zlib.crc32(kernel_bytes) & 0xFFFFFFFF,
        root_partition,
        boot_flags,
        BOOTFS_INITRAMFS_SECTOR * SECTOR if initramfs_bytes else 0,
        len(initramfs_bytes),
        zlib.crc32(initramfs_bytes) & 0xFFFFFFFF if initramfs_bytes else 0,
        0)
    bcb[BCB_CMDLINE_OFFSET:BCB_CMDLINE_OFFSET + len(cmd)] = cmd
    struct.pack_into("<I", bcb, BCB_CRC_OFFSET, 0)
    struct.pack_into("<I", bcb, BCB_CRC_OFFSET,
                     zlib.crc32(bcb) & 0xFFFFFFFF)
    return bytes(bcb)


def _build_boot_volume(kernel_bytes: bytes, cmdline: bytes,
                       initramfs_bytes: bytes = b"",
                       boot_flags: int = 0,
                       root_partition: int = 2) -> bytes:
    if len(kernel_bytes) > BOOTFS_KERNEL_CAPACITY:
        raise SystemExit(
            f"kernel is {len(kernel_bytes)} bytes; kernel.img is limited to "
            f"{BOOTFS_KERNEL_CAPACITY} bytes")
    initramfs_offset = BOOTFS_INITRAMFS_SECTOR * SECTOR
    if len(initramfs_bytes) > BOOTFS_INITRAMFS_CAPACITY:
        raise SystemExit("initramfs does not fit in the 4 MiB initrd.img file")

    raw = bytearray(PART1_SECTORS * SECTOR)
    super_block = bytearray(BOOTFS_BLOCK_SIZE)
    struct.pack_into("<5I", super_block, 0,
                     BOOTFS_MAGIC, BOOTFS_VERSION, BOOTFS_BLOCK_SIZE,
                     BOOTFS_TOTAL_SECTORS, BOOTFS_MAX_FILES)
    for i, (name, start, size) in enumerate((
            ("bcb", BOOTFS_BCB_SECTOR, BOOTFS_BCB_SIZE),
            ("kernel.img", BOOTFS_KERNEL_SECTOR, BOOTFS_KERNEL_CAPACITY),
            ("initrd.img", BOOTFS_INITRAMFS_SECTOR, BOOTFS_INITRAMFS_CAPACITY))):
        struct.pack_into(
            "<16s4I", super_block,
            BOOTFS_FILES_OFFSET + i * BOOTFS_FILE_ENTRY_SIZE,
            name.encode("ascii").ljust(BOOTFS_NAME_LEN, b"\0"),
            start, size, 0, 0)
    raw[0:BOOTFS_BLOCK_SIZE] = super_block

    bcb = _build_control_block(kernel_bytes, cmdline, initramfs_bytes,
                               boot_flags, root_partition, generation=1)
    bcb_off = BOOTFS_BCB_SECTOR * SECTOR
    raw[bcb_off:bcb_off + BOOTFS_BCB_SIZE] = bcb

    kernel_off = BOOTFS_KERNEL_SECTOR * SECTOR
    raw[kernel_off:kernel_off + len(kernel_bytes)] = kernel_bytes
    if initramfs_bytes:
        raw[initramfs_offset:initramfs_offset + len(initramfs_bytes)] = \
            initramfs_bytes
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
    raw_boot = _build_boot_volume(kernel_bytes, cmdline_bytes,
                                  initramfs_bytes, boot_flags)

    # ---- root partition (ext2) ----
    root_size = PART2_SECTORS * SECTOR
    ext2 = Ext2Image(root_size, block_size=4096, inodes=4096)
    for d in ("bin", "sbin", "usr", "usr/bin", "usr/sbin", "dev", "proc",
              "tmp", "etc", "boot", "root", "mnt", "home", "home/user"):
        ext2.mkdir(d, 0o755 if d not in ("tmp",) else 0o1777)
    # Per-file mode/ownership policy (setuid helpers + secret files).
    SPECIAL_MODES = {
        "bin/su": 0o4755,
        "bin/sudo": 0o4755,
        "etc/shadow": 0o600,
        "etc/sudoers": 0o440,
    }
    rel_paths = set()
    for rel, data in _read_tree(crt_root):
        rel_paths.add(rel)
        mode = SPECIAL_MODES.get(rel, 0o755 if (rel == "init" or rel.startswith("bin/") or rel.startswith("lib/")) else 0o644)
        ext2.add_file(rel, data, mode)

    # BusyBox applet symlinks.  They are kept in an ignored manifest rather
    # than as host symlinks so the build works on Windows without privileges.
    # Only apply them when this root actually contains bin/busybox.
    nlinks = 0
    bb_links = Path(__file__).resolve().parent.parent / "build" / "busybox.links"
    if (crt_root / "bin" / "busybox").is_file() and bb_links.is_file():
        for line in bb_links.read_text(encoding="utf-8").splitlines():
            path = line.strip()
            if not path.startswith("/") or path == "/bin/busybox":
                continue
            rel = path.lstrip("/")
            if rel in rel_paths:
                continue   # a Scepter-specific program owns this name
            # Absolute targets: VFS resolves them against the process root
            # (so they keep working after the initramfs chroot to /mnt).
            ext2.add_symlink(rel, "/bin/busybox", 0o777)
            rel_paths.add(rel)
            nlinks += 1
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
    print(f"  boot volume    : LBA {PART1_START}..{PART1_START + PART1_SECTORS - 1} "
          f"(16 MiB bootfs: bcb + kernel.img + initrd.img, kernel = {len(kernel_bytes)} bytes)")
    if cmdline:
        print(f"  boot cmdline   : {cmdline!r}")
    if initramfs_bytes:
        print(f"  initramfs      : {len(initramfs_bytes)} bytes "
              f"(crc 0x{zlib.crc32(initramfs_bytes) & 0xFFFFFFFF:08x})")
    if boot_flags:
        print(f"  boot flags     : 0x{boot_flags:x}")
    print(f"  ext2 root      : LBA {PART2_START}..{DISK_SECTORS - 1}, "
          f"{len(files)} userspace files, {nlinks} busybox applet symlinks")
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
                    help="kernel command line stored in the bcb file "
                         "(e.g. 'console=ttyS0 root=LABEL=ScepterRoot')")
    ap.add_argument("--initramfs", type=Path, default=None,
                    help="optional raw initramfs blob stored after kernel.img")
    ap.add_argument("--force-chs", action="store_true",
                    help="test flag: force stage-2 CHS disk reads")
    ap.add_argument("--force-e820", action="store_true",
                    help="test flag: force the E801/AH=88 memory fallback")
    ap.add_argument("--fresh", action="store_true",
                    help="test flag: set BOOT_FLAG_FRESH (historic, now a no-op)")
    ap.add_argument("--show-bcb", type=Path, default=None, metavar="IMAGE",
                    help="print the boot volume files and Boot Control Block and exit")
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
