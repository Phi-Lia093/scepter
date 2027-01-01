#!/usr/bin/env bash
# Assemble a bootable 128 MiB Scepter disk image from build/parts.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=tools/lib.sh
. "$SCRIPT_DIR/lib.sh"

OUT=${1:-"$SCEPTER_IMAGE"}
PARTS_DIR=${2:-"$SCEPTER_BUILD/parts"}
need_file "$PARTS_DIR/mbr.bin" "run 'make parts' first"
need_file "$PARTS_DIR/stage2.bin" "run 'make parts' first"
need_file "$PARTS_DIR/bootpart.img" "run 'make parts' first"
need_file "$PARTS_DIR/rootpart.ext2" "run 'make parts' first"

bootpart_size="$(file_size "$PARTS_DIR/bootpart.img")"
rootpart_size="$(file_size "$PARTS_DIR/rootpart.ext2")"
[ "$bootpart_size" -eq $((SCEPTER_PART1_SECTORS * SCEPTER_SECTOR)) ] ||
    die "bootpart.img is $bootpart_size bytes, expected 16 MiB"
[ "$rootpart_size" -eq "$SCEPTER_PART2_BYTES" ] ||
    die "rootpart.ext2 is $rootpart_size bytes, expected $SCEPTER_PART2_BYTES"

mkdir -p "$(dirname "$OUT")"
tmp="$OUT.tmp"
rm -f "$tmp"
truncate -s $((SCEPTER_DISK_SECTORS * SCEPTER_SECTOR)) "$tmp"
dd if="$PARTS_DIR/mbr.bin" of="$tmp" bs=512 seek=0 conv=notrunc status=none
dd if="$PARTS_DIR/stage2.bin" of="$tmp" bs=512 seek=1 conv=notrunc status=none
dd if="$PARTS_DIR/bootpart.img" of="$tmp" bs=512 \
    seek="$SCEPTER_PART1_START" conv=notrunc status=none
dd if="$PARTS_DIR/rootpart.ext2" of="$tmp" bs=512 \
    seek="$SCEPTER_PART2_START" conv=notrunc status=none
mv -f "$tmp" "$OUT"

info "assembled $OUT ($((SCEPTER_DISK_MIB)) MiB: MBR + bootfs + ext2 root)"
