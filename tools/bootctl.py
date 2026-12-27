#!/usr/bin/env python3
"""Scepter boot manager: inspect, install into, switch and roll back the raw
boot volume's A/B kernel slots.

The boot volume is the MBR partition of type 0xDA (see include/boot_control_block.h
and tools/mkimage.py).  This tool is the host-side boot manager called for in
the roadmap: it writes an image to the *inactive* slot, validates the CRC and
ELF header, and only then switches active/previous-good so a failed image can
always be rolled back.

  show       print both control blocks
  install    write KERNEL (and optional initramfs) to the inactive slot, then
             switch active/previous-good after validation
  rollback   switch back to previous_good (after validating it)
  validate   verify the control blocks and both slot CRCs

The test helpers --set/--active/--set-flag are for boot-bookkeeping tests.
"""

from __future__ import annotations

import argparse
import struct
import sys
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import mkimage  # noqa: E402

# Boot Control Block field offsets (see include/boot_control_block.h).
BCB_GENERATION = 12
BCB_ACTIVE = 16
BCB_PREVIOUS_GOOD = 20
BCB_ROOT_PARTITION = 24
BCB_SLOT_SIZE = 28
BCB_SLOT_OFFSETS = 32

# boot_slot_t field offsets.
SLOT_STATE = 0
SLOT_TYPE = 4
SLOT_KERNEL_OFFSET = 8
SLOT_KERNEL_SIZE = 12
SLOT_KERNEL_CRC = 16
SLOT_INITRAMFS_OFFSET = 20
SLOT_INITRAMFS_SIZE = 24
SLOT_INITRAMFS_CRC = 28
SLOT_CMDLINE = 32
SLOT_CMDLINE_LEN = 256
SLOT_BOOT_RESULT = 288
SLOT_ATTEMPT_COUNTER = 292

BOOT_SLOT_VALID = 1
BOOT_SLOT_ELF = 1


def disk_offset(part_lba: int, off: int) -> int:
    return part_lba * mkimage.SECTOR + off


def load(disk: Path, backup: bool) -> bytearray:
    base = disk_offset(mkimage.PART1_START,
                       mkimage.BOOT_CONTROL_BLOCK_BACKUP
                       if backup else 0)
    with disk.open("r+b") as f:
        f.seek(base)
        bcb = bytearray(f.read(mkimage.BOOT_CONTROL_BLOCK_SIZE))
    if len(bcb) != mkimage.BOOT_CONTROL_BLOCK_SIZE:
        raise SystemExit("short read of control block")
    return bcb


def store(disk: Path, backup: bool, bcb: bytearray) -> None:
    base = disk_offset(mkimage.PART1_START,
                       mkimage.BOOT_CONTROL_BLOCK_BACKUP
                       if backup else 0)
    with disk.open("r+b") as f:
        f.seek(base)
        f.write(bcb)


def slot_offset(slot: int) -> int:
    return mkimage.BCB_SLOTS_OFFSET + slot * mkimage.BCB_SLOT_STRUCT_SIZE


def fix_crc(bcb: bytearray) -> None:
    struct.pack_into("<I", bcb, mkimage.BCB_CRC_OFFSET, 0)
    struct.pack_into("<I", bcb, mkimage.BCB_CRC_OFFSET,
                     zlib.crc32(bcb) & 0xFFFFFFFF)


def bcb_checksum_ok(bcb: bytes) -> bool:
    saved = struct.unpack_from("<I", bcb, mkimage.BCB_CRC_OFFSET)[0]
    raw = bytearray(bcb)
    struct.pack_into("<I", raw, mkimage.BCB_CRC_OFFSET, 0)
    return (zlib.crc32(raw) & 0xFFFFFFFF) == saved


def get_u32(bcb: bytearray, off: int) -> int:
    return struct.unpack_from("<I", bcb, off)[0]


def put_u32(bcb: bytearray, off: int, value: int) -> None:
    struct.pack_into("<I", bcb, off, value)


def validate_slot(disk: Path, bcb: bytearray, slot: int) -> bool:
    """Check that a slot is valid, in bounds and its kernel CRC matches."""
    off = slot_offset(slot)
    state = get_u32(bcb, off + SLOT_STATE)
    stype = get_u32(bcb, off + SLOT_TYPE)
    koff = get_u32(bcb, off + SLOT_KERNEL_OFFSET)
    ksize = get_u32(bcb, off + SLOT_KERNEL_SIZE)
    kcrc = get_u32(bcb, off + SLOT_KERNEL_CRC)
    slot_size = get_u32(bcb, BCB_SLOT_SIZE)
    slot_base = get_u32(bcb, BCB_SLOT_OFFSETS + slot * 4)
    if state != BOOT_SLOT_VALID or stype != BOOT_SLOT_ELF:
        return False
    if ksize == 0 or koff > slot_size or ksize > slot_size - koff:
        return False
    kernel = disk_offset(mkimage.PART1_START, slot_base + koff)
    with disk.open("rb") as f:
        f.seek(kernel)
        data = f.read(ksize)
    return len(data) == ksize and (zlib.crc32(data) & 0xFFFFFFFF) == kcrc


def write_slot(disk: Path, bcb: bytearray, slot: int, kernel_path: Path,
               initramfs_path: Path | None, cmdline: str) -> None:
    """Write KERNEL/initramfs into *slot* and update its control fields."""
    kernel = kernel_path.read_bytes()
    if kernel[:4] != b"\x7fELF" or kernel[4] != 1:
        raise SystemExit(f"{kernel_path}: not an ELF32 image")
    e_type, e_machine = struct.unpack_from("<HH", kernel, 16)
    if e_type != 2 or e_machine != 3:
        raise SystemExit(f"{kernel_path}: not an i386 ET_EXEC ELF")
    initramfs = initramfs_path.read_bytes() if initramfs_path else b""

    slot_size = get_u32(bcb, BCB_SLOT_SIZE)
    slot_base = get_u32(bcb, BCB_SLOT_OFFSETS + slot * 4)
    init_offset = ((len(kernel) + mkimage.SECTOR - 1) // mkimage.SECTOR
                   * mkimage.SECTOR) if initramfs else 0
    if len(kernel) > slot_size or (initramfs and
                                   init_offset + len(initramfs) > slot_size):
        raise SystemExit("kernel/initramfs does not fit in the slot")

    base = disk_offset(mkimage.PART1_START, slot_base)
    with disk.open("r+b") as f:
        f.seek(base)
        f.write(kernel)
        if initramfs:
            f.seek(base + init_offset)
            f.write(initramfs)

    off = slot_offset(slot)
    put_u32(bcb, off + SLOT_STATE, BOOT_SLOT_VALID)
    put_u32(bcb, off + SLOT_TYPE, BOOT_SLOT_ELF)
    put_u32(bcb, off + SLOT_KERNEL_OFFSET, 0)
    put_u32(bcb, off + SLOT_KERNEL_SIZE, len(kernel))
    put_u32(bcb, off + SLOT_KERNEL_CRC, zlib.crc32(kernel) & 0xFFFFFFFF)
    put_u32(bcb, off + SLOT_INITRAMFS_OFFSET, init_offset)
    put_u32(bcb, off + SLOT_INITRAMFS_SIZE, len(initramfs))
    put_u32(bcb, off + SLOT_INITRAMFS_CRC,
            (zlib.crc32(initramfs) & 0xFFFFFFFF) if initramfs else 0)
    cmd = cmdline.encode("ascii")[:SLOT_CMDLINE_LEN - 1]
    bcb[off + SLOT_CMDLINE:off + SLOT_CMDLINE + SLOT_CMDLINE_LEN] = b"\0" * SLOT_CMDLINE_LEN
    bcb[off + SLOT_CMDLINE:off + SLOT_CMDLINE + len(cmd)] = cmd
    put_u32(bcb, off + SLOT_BOOT_RESULT, 0)
    put_u32(bcb, off + SLOT_ATTEMPT_COUNTER, 0)


def install(args) -> None:
    bcb = load(args.image, backup=False)
    if not bcb_checksum_ok(bcb):
        raise SystemExit("primary control block has a bad CRC")
    active = get_u32(bcb, BCB_ACTIVE)
    slot = 1 - active
    write_slot(args.image, bcb, slot, args.install, args.initramfs,
               args.cmdline or "")
    # Validate what was just written before touching the active slot.
    if not validate_slot(args.image, bcb, slot):
        raise SystemExit("validation of the new slot failed; boot volume unchanged")
    put_u32(bcb, BCB_PREVIOUS_GOOD, active)
    put_u32(bcb, BCB_ACTIVE, slot)
    put_u32(bcb, BCB_GENERATION, get_u32(bcb, BCB_GENERATION) + 1)
    fix_crc(bcb)
    for backup in (False, True):
        store(args.image, backup, bcb)
    print(f"installed kernel into slot {'AB'[slot]}; active {active} -> {slot}, "
          f"previous_good {active}")


def rollback(args) -> None:
    bcb = load(args.image, backup=False)
    if not bcb_checksum_ok(bcb):
        raise SystemExit("primary control block has a bad CRC")
    active = get_u32(bcb, BCB_ACTIVE)
    prev = get_u32(bcb, BCB_PREVIOUS_GOOD)
    if prev == active or not validate_slot(args.image, bcb, prev):
        raise SystemExit("previous-good slot is not valid; nothing to roll back to")
    put_u32(bcb, BCB_PREVIOUS_GOOD, active)
    put_u32(bcb, BCB_ACTIVE, prev)
    put_u32(bcb, BCB_GENERATION, get_u32(bcb, BCB_GENERATION) + 1)
    fix_crc(bcb)
    for backup in (False, True):
        store(args.image, backup, bcb)
    print(f"rolled back: active {active} -> {prev}")


def validate(args) -> int:
    ok = True
    for name, backup in (("primary", False), ("backup", True)):
        bcb = load(args.image, backup)
        crc = bcb_checksum_ok(bcb)
        active = get_u32(bcb, BCB_ACTIVE)
        prev = get_u32(bcb, BCB_PREVIOUS_GOOD)
        print(f"BCB {name}: crc={'ok' if crc else 'BAD'} active={active} "
              f"previous_good={prev}")
        ok = ok and crc
    primary = load(args.image, backup=False)
    for slot in (0, 1):
        good = validate_slot(args.image, primary, slot)
        print(f"slot {'AB'[slot]}: {'ok' if good else 'BAD/not loaded'}")
        ok = ok and good
    return 0 if ok else 1


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--image", type=Path, default=Path("scepter.img"))
    ap.add_argument("--show", action="store_true", help="print both blocks")
    ap.add_argument("--install", type=Path, default=None, metavar="KERNEL",
                    help="write KERNEL to the inactive slot, validate, then switch")
    ap.add_argument("--initramfs", type=Path, default=None,
                    help="optional raw initramfs to store with the kernel")
    ap.add_argument("--cmdline", default="",
                    help="kernel command line for the installed slot")
    ap.add_argument("--rollback", action="store_true",
                    help="switch back to the previous-good slot after validating it")
    ap.add_argument("--validate", action="store_true",
                    help="verify control blocks and both slot CRCs")
    ap.add_argument("--set", nargs=3, metavar=("SLOT", "FIELD", "VALUE"),
                    action="append", default=[],
                    help="set SLOT (A/B) FIELD (state|boot_result|attempts) "
                         "to VALUE in both control blocks")
    ap.add_argument("--active", type=int, default=None, metavar="SLOT",
                    help="0/1: which slot is active (also selects previous_good)")
    args = ap.parse_args()

    if args.install is not None:
        install(args)
    if args.rollback:
        rollback(args)
    if args.validate:
        rc = validate(args)
        if rc:
            return rc
    if args.active is not None:
        other = 1 - args.active
        for backup in (False, True):
            bcb = load(args.image, backup)
            put_u32(bcb, BCB_ACTIVE, args.active)
            put_u32(bcb, BCB_PREVIOUS_GOOD, other)
            fix_crc(bcb)
            store(args.image, backup, bcb)
        print(f"active slot {args.active}, previous_good {other}")

    if args.set:
        for backup in (False, True):
            bcb = load(args.image, backup)
            for slot_name, field, value in args.set:
                slot = {"A": 0, "B": 1}[slot_name.upper()]
                off = slot_offset(slot)
                field_off = {
                    "state": SLOT_STATE,
                    "type": SLOT_TYPE,
                    "boot_result": SLOT_BOOT_RESULT,
                    "attempts": SLOT_ATTEMPT_COUNTER,
                }[field]
                put_u32(bcb, off + field_off, int(value, 0))
            fix_crc(bcb)
            store(args.image, backup, bcb)
        print("updated", args.image)

    if args.show or (not args.set and args.active is None and
                     args.install is None and not args.rollback and
                     not args.validate):
        mkimage.print_control_block(args.image, mkimage.PART1_START)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
