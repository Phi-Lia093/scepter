#!/usr/bin/env bash
# Create an 8 MiB raw disk with one Linux-swap MBR partition (type 0x82)
# and the SWAPSPACE2 signature at the end of that partition.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=tools/lib.sh
. "$SCRIPT_DIR/lib.sh"

OUT="${1:-$SCEPTER_BUILD/swapdisk.img}"
part_start=2048
part_sectors=4096
size=$((8 * 1024 * 1024))
end=$(((part_start + part_sectors) * SCEPTER_SECTOR))

need_cmd dd
need_cmd truncate
mkdir -p "$(dirname "$OUT")"
rm -f "$OUT"
truncate -s "$size" "$OUT"

# MBR partition entry 1: bootable=0, CHS="LBA only", type=0x82, LBA extents.
put_bytes "$OUT" 446 '\000\376\377\377\202\376\377\377'
put_le32 "$OUT" 454 "$part_start"
put_le32 "$OUT" 458 "$part_sectors"
put_bytes "$OUT" 510 '\125\252'

# The kernel's swap probe looks for a Linux swap v1 signature in the last ten
# bytes of the partition.  mkswap's page-header bookkeeping is not required by
# Scepter, matching the former make_swap_disk helper byte-for-byte.
printf 'SWAPSPACE2' | dd of="$OUT" bs=1 seek=$((end - 10)) \
    conv=notrunc status=none

info "swap disk: $OUT (8 MiB, MBR partition 1 type 0x82, SWAPSPACE2)"
