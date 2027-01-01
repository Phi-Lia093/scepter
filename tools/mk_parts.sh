#!/usr/bin/env bash
# Build the three reusable disk parts under build/parts:
#   mbr.bin       512-byte MBR (stage1 + partition table)
#   bootpart.img  16 MiB bootfs (superblock + bcb + kernel + initramfs)
#   rootpart.ext2 111 MiB ext2 root filesystem
# The later assemble step only copies these files into the 128 MiB disk at the
# fixed offsets.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=tools/lib.sh
. "$SCRIPT_DIR/lib.sh"

OUT_DIR="${PARTS_DIR:-$SCEPTER_BUILD/parts}"
KERNEL="${KERNEL:-$SCEPTER_ROOT/boot/kernel.elf}"
STAGE1="${STAGE1:-$SCEPTER_BUILD/boot/stage1.bin}"
STAGE2="${STAGE2:-$SCEPTER_BUILD/boot/stage2.bin}"
USERLAND_ROOT="${USERLAND_ROOT:-$SCEPTER_BUILD/musl-root}"
BUSYBOX_LINKS="${BUSYBOX_LINKS:-$SCEPTER_BUILD/busybox.links}"
CMDLINE="${CMDLINE:-}"
INITRAMFS="${INITRAMFS:-}"
BOOT_FLAGS="${BOOT_FLAGS:-0}"

need_file "$KERNEL" "run 'make kernel' first"
need_file "$STAGE1" "run 'make bootloader' first"
need_file "$STAGE2" "run 'make bootloader' first"
need_file "$USERLAND_ROOT/init" "run 'make userland' first"
need_file "$BUSYBOX_LINKS" "run 'make busybox' first"
if [ -n "$INITRAMFS" ]; then
    need_file "$INITRAMFS"
fi

mkdir -p "$OUT_DIR"
rm -f "$OUT_DIR/mbr.bin" "$OUT_DIR/bootpart.img" "$OUT_DIR/rootpart.ext2" \
    "$OUT_DIR/stage2.bin" "$OUT_DIR/layout.env"

bash "$SCRIPT_DIR/mk_mbr.sh" "$OUT_DIR/mbr.bin" "$STAGE1"
cp -f "$STAGE2" "$OUT_DIR/stage2.bin"
bash "$SCRIPT_DIR/mk_bootpart.sh" "$OUT_DIR/bootpart.img" "$KERNEL" "$STAGE2" \
    "$CMDLINE" "$INITRAMFS" "$BOOT_FLAGS"
bash "$SCRIPT_DIR/mk_rootfs.sh" "$OUT_DIR/rootpart.ext2" "$USERLAND_ROOT" \
    "$BUSYBOX_LINKS"

cat >"$OUT_DIR/layout.env" <<EOF
DISK_MIB=$SCEPTER_DISK_MIB
DISK_SECTORS=$SCEPTER_DISK_SECTORS
MBR_LBA=0
STAGE2_LBA=1
PART1_START=$SCEPTER_PART1_START
PART1_SECTORS=$SCEPTER_PART1_SECTORS
PART2_START=$SCEPTER_PART2_START
PART2_SECTORS=$SCEPTER_PART2_SECTORS
CMDLINE=$CMDLINE
INITRAMFS=$INITRAMFS
BOOT_FLAGS=$BOOT_FLAGS
EOF

info "parts ready in $OUT_DIR"
printf '  %s\n' "mbr.bin, stage2.bin, bootpart.img, rootpart.ext2, layout.env"
