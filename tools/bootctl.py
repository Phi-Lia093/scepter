#!/usr/bin/env python3
"""Host-side Scepter boot manager for the boot volume filesystem.

The boot volume (MBR type 0xDA) is a small filesystem with three fixed files:
"bcb", "kernel.img" and "initrd.img".  There is one kernel image and no A/B
slot; a failed boot is a boot error.

  show       print the bootfs files and the Boot Control Block
  install    write KERNEL (and optional initramfs into initrd.img), update bcb
             and its generation after validating the ELF header and CRC
  validate   verify the bootfs, bcb CRC and kernel CRC
  set-flag   set the bcb boot_flags word (test helper)
"""

from __future__ import annotations

import argparse
import struct
import sys
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import mkimage  # noqa: E402


def _validate_elf(data: bytes, name: Path) -> None:
    if data[:4] != b"\x7fELF" or data[4] != 1:
        raise SystemExit(f"{name}: not an ELF32 image")
    e_type, e_machine = struct.unpack_from("<HH", data, 16)
    if e_type != 2 or e_machine != 3:
        raise SystemExit(f"{name}: not an i386 ET_EXEC ELF")


def _bootfs_files(image: Path) -> dict[str, tuple[int, int]]:
    return mkimage.parse_bootfs_super(
        mkimage.read_bootfs_super(image, mkimage.PART1_START))


def _read_bcb(image: Path) -> bytearray:
    return bytearray(mkimage.read_control_block(image, mkimage.PART1_START))


def _write_kernel(image: Path, kernel: bytes, initramfs: bytes) -> None:
    files = _bootfs_files(image)
    if "kernel.img" not in files or "initrd.img" not in files:
        raise SystemExit("boot volume is missing kernel.img or initrd.img")
    start, capacity = files["kernel.img"]
    if len(kernel) > capacity:
        raise SystemExit(
            f"kernel is {len(kernel)} bytes; kernel.img capacity is {capacity}")
    istart, icapacity = files["initrd.img"]
    if len(initramfs) > icapacity:
        raise SystemExit(
            f"initramfs is {len(initramfs)} bytes; initrd.img capacity is "
            f"{icapacity}")
    with image.open("r+b") as f:
        f.seek((mkimage.PART1_START + start) * mkimage.SECTOR)
        f.write(kernel)
        if initramfs:
            f.seek((mkimage.PART1_START + istart) * mkimage.SECTOR)
            f.write(initramfs)


def _read_boot_file(image: Path, name: str) -> bytes:
    files = _bootfs_files(image)
    if name not in files:
        raise SystemExit(f"boot volume has no {name}")
    start, size = files[name]
    with image.open("rb") as f:
        f.seek((mkimage.PART1_START + start) * mkimage.SECTOR)
        return f.read(size)


def install(args) -> None:
    kernel = args.install.read_bytes()
    _validate_elf(kernel, args.install)
    initramfs = args.initramfs.read_bytes() if args.initramfs else b""
    if len(kernel) > mkimage.BOOTFS_KERNEL_CAPACITY:
        raise SystemExit("kernel does not fit in the 8 MiB kernel.img file")

    bcb = _read_bcb(args.image)
    if not mkimage._bcb_checksum_ok(bcb):
        raise SystemExit("bcb has a bad CRC")
    generation = struct.unpack_from("<I", bcb, mkimage.BCB_GENERATION)[0]
    root_partition = struct.unpack_from(
        "<I", bcb, mkimage.BCB_ROOT_PARTITION)[0]
    flags = struct.unpack_from("<I", bcb, mkimage.BCB_BOOT_FLAGS)[0]
    if args.cmdline is not None:
        cmdline = args.cmdline
    else:
        raw_cmd = bcb[mkimage.BCB_CMDLINE_OFFSET:
                      mkimage.BCB_CMDLINE_OFFSET + mkimage.BCB_CMDLINE_LEN]
        cmdline = raw_cmd.split(b"\0", 1)[0].decode("ascii", "replace")

    _write_kernel(args.image, kernel, initramfs)
    if args.initramfs:
        initramfs_bytes = initramfs
    else:
        initramfs_bytes = b""
    # The BCB initramfs offset points at the initrd.img extent (or 0 = none).
    files = _bootfs_files(args.image)
    istart, _icap = files["initrd.img"]
    new_bcb = bytearray(mkimage._build_control_block(
        kernel, cmdline.encode("ascii"), initramfs_bytes, flags,
        root_partition, generation + 1))
    struct.pack_into("<I", new_bcb, mkimage.BCB_INITRAMFS_OFFSET,
                     istart * mkimage.SECTOR if initramfs_bytes else 0)
    # recompute the bcb CRC after patching the initramfs offset
    struct.pack_into("<I", new_bcb, mkimage.BCB_CRC_OFFSET, 0)
    struct.pack_into("<I", new_bcb, mkimage.BCB_CRC_OFFSET,
                     zlib.crc32(new_bcb) & 0xFFFFFFFF)
    new_bcb = bytes(new_bcb)
    mkimage.write_control_block(args.image, mkimage.PART1_START, new_bcb)
    # Validate the result before reporting success.
    if validate(args) != 0:
        raise SystemExit("validation failed after install")
    print(f"installed kernel.img ({len(kernel)} bytes, crc "
          f"0x{zlib.crc32(kernel) & 0xFFFFFFFF:08x}), generation "
          f"{generation} -> {generation + 1}")


def validate(args) -> int:
    ok = True
    try:
        files = _bootfs_files(args.image)
        bcb = _read_bcb(args.image)
    except SystemExit as e:
        print(f"bootfs: BAD ({e})")
        return 1
    print("bootfs files: " + ", ".join(
        f"{name}@+0x{start * mkimage.SECTOR:x}({size} bytes)"
        for name, (start, size) in files.items()))
    for required in ("bcb", "kernel.img", "initrd.img"):
        if required not in files:
            print(f"bootfs: missing {required}")
            ok = False
    crc_ok = mkimage._bcb_checksum_ok(bcb)
    print(f"bcb: crc={'ok' if crc_ok else 'BAD'}")
    ok = ok and crc_ok
    if crc_ok and "kernel.img" in files:
        kernel_size = struct.unpack_from(
            "<I", bcb, mkimage.BCB_KERNEL_SIZE)[0]
        kernel_crc = struct.unpack_from(
            "<I", bcb, mkimage.BCB_KERNEL_CRC)[0]
        start, capacity = files["kernel.img"]
        if kernel_size == 0 or kernel_size > capacity:
            print(f"kernel.img: BAD size {kernel_size}")
            ok = False
        else:
            with args.image.open("rb") as f:
                f.seek((mkimage.PART1_START + start) * mkimage.SECTOR)
                data = f.read(kernel_size)
            good = (len(data) == kernel_size and
                    (zlib.crc32(data) & 0xFFFFFFFF) == kernel_crc)
            print(f"kernel.img: {'ok' if good else 'BAD'} "
                  f"({kernel_size} bytes, crc 0x{kernel_crc:08x})")
            ok = ok and good
        init_size = struct.unpack_from(
            "<I", bcb, mkimage.BCB_INITRAMFS_SIZE)[0]
        init_crc = struct.unpack_from(
            "<I", bcb, mkimage.BCB_INITRAMFS_CRC)[0]
        if init_size:
            init_off = struct.unpack_from(
                "<I", bcb, mkimage.BCB_INITRAMFS_OFFSET)[0]
            with args.image.open("rb") as f:
                f.seek(mkimage.PART1_START * mkimage.SECTOR + init_off)
                data = f.read(init_size)
            good = (len(data) == init_size and
                    (zlib.crc32(data) & 0xFFFFFFFF) == init_crc)
            print(f"initramfs: {'ok' if good else 'BAD'}")
            ok = ok and good
    return 0 if ok else 1


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--image", type=Path, default=Path("scepter.img"))
    ap.add_argument("--show", action="store_true",
                    help="print the bootfs files and Boot Control Block")
    ap.add_argument("--install", type=Path, default=None, metavar="KERNEL",
                    help="replace kernel.img with KERNEL and update bcb")
    ap.add_argument("--initramfs", type=Path, default=None,
                    help="optional raw initramfs to store in initrd.img")
    ap.add_argument("--read-initrd", type=Path, default=None,
                    help="copy the initrd.img extent content to this file")
    ap.add_argument("--write-initrd", type=Path, default=None,
                    help="write this raw initramfs into initrd.img (in place) "
                         "and update the BCB initramfs fields")
    ap.add_argument("--cmdline", default=None,
                    help="new kernel command line (default: keep existing)")
    ap.add_argument("--validate", action="store_true",
                    help="verify bootfs, bcb CRC and kernel.img CRC")
    ap.add_argument("--set-flag", type=int, default=None, metavar="MASK",
                    help="set the boot_flags word in the bcb file")
    args = ap.parse_args()

    if args.install is not None:
        install(args)
    if args.read_initrd is not None:
        data = _read_boot_file(args.image, "initrd.img")
        args.read_initrd.write_bytes(data)
        print(f"read {len(data)} bytes from initrd.img")
    if args.write_initrd is not None:
        data = args.write_initrd.read_bytes()
        files = _bootfs_files(args.image)
        if "initrd.img" not in files:
            raise SystemExit("boot volume has no initrd.img file")
        istart, icap = files["initrd.img"]
        if len(data) > icap:
            raise SystemExit(
                f"initramfs is {len(data)} bytes; initrd.img capacity is {icap}")
        with args.image.open("r+b") as f:
            f.seek((mkimage.PART1_START + istart) * mkimage.SECTOR)
            f.write(data)
        bcb = bytearray(_read_bcb(args.image))
        struct.pack_into("<I", bcb, mkimage.BCB_INITRAMFS_OFFSET,
                         istart * mkimage.SECTOR)
        struct.pack_into("<I", bcb, mkimage.BCB_INITRAMFS_SIZE, len(data))
        struct.pack_into("<I", bcb, mkimage.BCB_INITRAMFS_CRC,
                         zlib.crc32(data) & 0xFFFFFFFF)
        struct.pack_into("<I", bcb, mkimage.BCB_CRC_OFFSET, 0)
        struct.pack_into("<I", bcb, mkimage.BCB_CRC_OFFSET,
                         zlib.crc32(bcb) & 0xFFFFFFFF)
        mkimage.write_control_block(args.image, mkimage.PART1_START, bytes(bcb))
        print(f"wrote {len(data)} bytes to initrd.img")
    if args.set_flag is not None:
        mkimage.set_bcb_flags(args.image, mkimage.PART1_START, args.set_flag)
        print(f"boot_flags set to 0x{args.set_flag:x} in {args.image}")
    if args.validate or (args.show is False and args.install is None and
                         args.set_flag is None):
        rc = validate(args)
        if rc:
            return rc
    if args.show:
        mkimage.print_control_block(args.image, mkimage.PART1_START)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
