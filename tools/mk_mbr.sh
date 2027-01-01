#!/usr/bin/env bash
# Create the 512-byte MBR: stage 1 code followed by the fixed Scepter
# partition table and 0x55AA signature.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=tools/lib.sh
. "$SCRIPT_DIR/lib.sh"

OUT=${1:-"$SCEPTER_BUILD/parts/mbr.bin"}
STAGE1=${2:-"$SCEPTER_BUILD/boot/stage1.bin"}
need_file "$STAGE1" "run 'make bootloader' first"
stage1_size="$(file_size "$STAGE1")"
[ "$stage1_size" -le "$SCEPTER_MAX_STAGE1_BYTES" ] ||
    die "stage1 is $stage1_size bytes; the partition table starts at byte $SCEPTER_MAX_STAGE1_BYTES"

mkdir -p "$(dirname "$OUT")"
rm -f "$OUT"
truncate -s 512 "$OUT"
dd if="$STAGE1" of="$OUT" bs=1 conv=notrunc status=none

# Entry 1: active, type 0xDA (bootfs), LBA 2048, 16 MiB.
put_bytes "$OUT" 446 '\200\376\377\377\332\376\377\377'
put_le32 "$OUT" 454 "$SCEPTER_PART1_START"
put_le32 "$OUT" 458 "$SCEPTER_PART1_SECTORS"

# Entry 2: inactive, type 0x83 (Linux ext2), remainder of the 128 MiB disk.
put_bytes "$OUT" 462 '\000\376\377\377\203\376\377\377'
put_le32 "$OUT" 470 "$SCEPTER_PART2_START"
put_le32 "$OUT" 474 "$SCEPTER_PART2_SECTORS"

put_bytes "$OUT" 510 '\125\252'
info "MBR: $OUT (stage1=$stage1_size bytes, bootfs LBA $SCEPTER_PART1_START, root LBA $SCEPTER_PART2_START)"
