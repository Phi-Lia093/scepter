#!/usr/bin/env python3
"""Host-side generator for storage test disks (not part of the kernel build).

Builds:
  - gpt.img: 32 MiB disk with a protective MBR and a 16 MiB GPT partition
             holding an ext2 filesystem with /hello.txt
  - ebrloop.img: disk with an extended container whose EBR chain links back
             to itself (loopback) plus one valid logical partition (ext2)
  - fd1440.img / fd720.img / fd1200.img / fd360.img: zero-filled floppy images
             (media format detection tests only)

Usage: python tests/mkdisk_tests.py build/storage-tests
"""
from __future__ import annotations

import struct
import sys
import uuid
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
from ext2 import Ext2Image  # noqa: E402

SECTOR = 512


def part_entry(status: int, ptype: int, start: int, count: int) -> bytes:
    return struct.pack("<B3sB3sII", status, b"\xFE\xFF\xFF", ptype,
                       b"\xFE\xFF\xFF", start, count)


def make_ext2(size_bytes: int, text: bytes) -> bytes:
    image = Ext2Image(size_bytes, block_size=4096, inodes=256)
    image.add_file("hello.txt", text, 0o644)
    return image.finalize()


def write_mbr(path: Path, entries: list[tuple], total_sectors: int,
              payload: bytes | None = None) -> None:
    raw = bytearray(total_sectors * SECTOR)
    if payload:
        raw[:len(payload)] = payload
    raw[510] = 0x55
    raw[511] = 0xAA
    for i, (status, ptype, start, count) in enumerate(entries):
        raw[446 + i * 16:446 + (i + 1) * 16] = part_entry(status, ptype, start, count)
    path.write_bytes(raw)


def build_gpt(out: Path) -> None:
    total_sectors = 65536            # 32 MiB
    part_first = 256                 # 128 KiB offset
    part_last = total_sectors - 257  # 16 MiB partition? no: ~31.6 MiB
    # use a 16 MiB partition: 32768 sectors
    part_last = part_first + 32768 - 1
    entries_lba = 2
    entries_count = 128
    entries_size = 128
    entries = bytearray(entries_count * entries_size)
    type_guid = uuid.UUID("0FC63DAF-8483-4772-8E79-3D69D8477DE4").bytes_le
    unique = uuid.uuid4().bytes_le
    name = "testroot".encode("utf-16le").ljust(72, b"\0")
    first = part_first
    last = part_last
    raw_entry = type_guid + unique + struct.pack("<QQQ", first, last, 0) + name
    entries[0:len(raw_entry)] = raw_entry
    entries_crc = zlib.crc32(entries) & 0xFFFFFFFF

    disk = bytearray(total_sectors * SECTOR)
    # protective MBR
    disk[446:462] = part_entry(0, 0xEE, 1, min(total_sectors - 1, 0xFFFFFFFF))
    disk[510] = 0x55
    disk[511] = 0xAA

    # GPT header at LBA 1
    hdr = bytearray(512)
    hdr[0:8] = b"EFI PART"
    struct.pack_into("<I", hdr, 8, 0x00010000)   # revision
    struct.pack_into("<I", hdr, 12, 92)          # header size
    struct.pack_into("<I", hdr, 16, 0)           # crc placeholder
    struct.pack_into("<I", hdr, 20, 0)
    struct.pack_into("<Q", hdr, 24, 1)           # current LBA
    struct.pack_into("<Q", hdr, 32, total_sectors - 1)  # backup LBA
    struct.pack_into("<Q", hdr, 40, 256)         # first usable
    struct.pack_into("<Q", hdr, 48, total_sectors - 257)  # last usable
    hdr[56:72] = uuid.uuid4().bytes_le
    struct.pack_into("<Q", hdr, 72, entries_lba)
    struct.pack_into("<I", hdr, 80, entries_count)
    struct.pack_into("<I", hdr, 84, entries_size)
    struct.pack_into("<I", hdr, 88, entries_crc)
    crc = zlib.crc32(hdr[:92]) & 0xFFFFFFFF
    struct.pack_into("<I", hdr, 16, crc)
    disk[1 * SECTOR:2 * SECTOR] = hdr

    # entries
    off = entries_lba * SECTOR
    disk[off:off + len(entries)] = entries

    # backup entries + backup header at last LBA
    backup_entries_lba = total_sectors - 33
    boff = backup_entries_lba * SECTOR
    disk[boff:boff + len(entries)] = entries
    bh = bytearray(hdr)
    struct.pack_into("<Q", bh, 24, total_sectors - 1)
    struct.pack_into("<Q", bh, 32, 1)
    struct.pack_into("<Q", bh, 72, backup_entries_lba)
    struct.pack_into("<I", bh, 16, 0)
    struct.pack_into("<I", bh, 16, zlib.crc32(bh[:92]) & 0xFFFFFFFF)
    disk[(total_sectors - 1) * SECTOR:total_sectors * SECTOR] = bh

    # ext2 payload in the partition
    ext2 = make_ext2(16 * 1024 * 1024, b"gpt-hello\n")
    disk[first * SECTOR:first * SECTOR + len(ext2)] = ext2
    (out / "gpt.img").write_bytes(disk)


def build_ebr_loop(out: Path) -> None:
    """Extended container at LBA 2048; logical entry 1 at +2048 (ext2); the
    chain entry points BACK to the first EBR (self-loop), which the scanner
    must recognise and stop."""
    ext_base = 2048
    ext_len = 4096
    total = 10000
    disk = bytearray(total * SECTOR)
    disk[510] = 0x55
    disk[511] = 0xAA
    disk[446:462] = part_entry(0, 0x05, ext_base, ext_len)   # extended
    # EBR at ext_base
    ebr = memoryview(disk)[ext_base * SECTOR:(ext_base + 1) * SECTOR]
    ebr[510] = 0x55
    ebr[511] = 0xAA
    # logical partition entry[0]: start relative to ebr (+2048), 2048 sectors
    ebr[446:462] = part_entry(0, 0x83, 2048, 2048)
    # next EBR link: relative to ext_base = 0 -> back to the first EBR (loop!)
    ebr[462:478] = part_entry(0, 0x05, 0, 4096)
    ext2 = make_ext2(1 * 1024 * 1024, b"ebr-hello\n")
    lstart = ext_base + 2048
    disk[lstart * SECTOR:lstart * SECTOR + len(ext2)] = ext2
    (out / "ebrloop.img").write_bytes(disk)


def build_floppies(out: Path) -> None:
    for name, kib in (("fd1440.img", 1440), ("fd720.img", 720),
                      ("fd1200.img", 1200), ("fd360.img", 360)):
        # QEMU floppy emulation needs a boot-sector-free raw image; zero data
        # is sufficient for geometry detection.
        (out / name).write_bytes(b"\0" * (kib * 1024))


def main() -> int:
    out = Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / "build" / "storage-tests"
    out.mkdir(parents=True, exist_ok=True)
    build_gpt(out)
    build_ebr_loop(out)
    build_floppies(out)
    print(f"[storage-tests] generated test disks in {out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
