#!/usr/bin/env bash
# Host-side structural validation of a Scepter disk image (no mount needed).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=tools/lib.sh
. "$SCRIPT_DIR/lib.sh"

IMAGE=${1:-"$SCEPTER_IMAGE"}
need_file "$IMAGE"
need_cmd od

fail() {
    printf '[validate] FAIL: %s\n' "$*" >&2
    exit 1
}

u32() {
    od -An -tu4 -j "$2" -N 4 "$1" | tr -d ' \n'
}
u16() {
    od -An -tu2 -j "$2" -N 2 "$1" | tr -d ' \n'
}

size="$(file_size "$IMAGE")"
[ "$size" -eq $((SCEPTER_DISK_SECTORS * SCEPTER_SECTOR)) ] ||
    fail "image is $size bytes, expected $((SCEPTER_DISK_SECTORS * SCEPTER_SECTOR))"
[ "$(od -An -tx1 -j 510 -N 2 "$IMAGE" | tr -d ' \n')" = "55aa" ] ||
    fail "missing 0x55AA MBR signature"
[ "$(od -An -tu1 -j 446 -N 1 "$IMAGE" | tr -d ' \n')" = "128" ] ||
    fail "partition 1 is not marked active"
[ "$(od -An -tx1 -j 450 -N 1 "$IMAGE" | tr -d ' \n')" = "da" ] ||
    fail "partition 1 is not type 0xDA"
[ "$(u32 "$IMAGE" 454)" -eq "$SCEPTER_PART1_START" ] ||
    fail "partition 1 start LBA mismatch"
[ "$(u32 "$IMAGE" 458)" -eq "$SCEPTER_PART1_SECTORS" ] ||
    fail "partition 1 sector count mismatch"
[ "$(od -An -tx1 -j 466 -N 1 "$IMAGE" | tr -d ' \n')" = "83" ] ||
    fail "partition 2 is not type 0x83"
[ "$(u32 "$IMAGE" 470)" -eq "$SCEPTER_PART2_START" ] ||
    fail "partition 2 start LBA mismatch"
[ "$(u32 "$IMAGE" 474)" -eq "$SCEPTER_PART2_SECTORS" ] ||
    fail "partition 2 sector count mismatch"

p1=$((SCEPTER_PART1_START * SCEPTER_SECTOR))
[ "$(u32 "$IMAGE" "$p1")" -eq $((0x31464253)) ] ||
    fail "bootfs magic mismatch"
[ "$(u32 "$IMAGE" $((p1 + 4)))" -eq 1 ] || fail "bootfs version mismatch"
[ "$(u32 "$IMAGE" $((p1 + 8)))" -eq 512 ] || fail "bootfs block size mismatch"
[ "$(u32 "$IMAGE" $((p1 + 12)))" -eq "$SCEPTER_PART1_SECTORS" ] ||
    fail "bootfs total-sector count mismatch"
[ "$(u32 "$IMAGE" $((p1 + 16)))" -eq 3 ] || fail "bootfs file count mismatch"

bcb_off=$((p1 + 8 * 512))
[ "$(u32 "$IMAGE" "$bcb_off")" -eq $((0x53434243)) ] || fail "BCB magic mismatch"
[ "$(u32 "$IMAGE" $((bcb_off + 4)))" -eq 2 ] || fail "BCB version mismatch"
[ "$(u32 "$IMAGE" $((bcb_off + 8)))" -eq 4096 ] || fail "BCB header size mismatch"

tmpdir="$(mktemp -d)"
trap 'rm -rf "$tmpdir"' EXIT
bcb="$tmpdir/bcb.bin"
dd if="$IMAGE" of="$bcb" bs=1M iflag=skip_bytes,count_bytes \
    skip="$bcb_off" count=4096 status=none
saved_crc="$(u32 "$bcb" 304)"
zero_range "$bcb" 304 4
calc_crc="$(crc32_dec "$bcb")"
[ "$saved_crc" = "$calc_crc" ] ||
    fail "BCB CRC mismatch (saved=$saved_crc calculated=$calc_crc)"

kernel_size="$(u32 "$IMAGE" $((bcb_off + 16)))"
kernel_crc="$(u32 "$IMAGE" $((bcb_off + 20)))"
[ "$kernel_size" -gt 0 ] && [ "$kernel_size" -le $((8 * 1024 * 1024)) ] ||
    fail "invalid kernel size $kernel_size"
kernel_part="$tmpdir/kernel.bin"
dd if="$IMAGE" of="$kernel_part" bs=1M iflag=skip_bytes,count_bytes \
    skip=$((p1 + 16 * 512)) count="$kernel_size" status=none
calc_kernel_crc="$(crc32_dec "$kernel_part")"
[ "$kernel_crc" = "$calc_kernel_crc" ] ||
    fail "kernel CRC mismatch (saved=$kernel_crc calculated=$calc_kernel_crc)"

init_size="$(u32 "$IMAGE" $((bcb_off + 36)))"
if [ "$init_size" -gt 0 ]; then
    [ "$init_size" -le $((4 * 1024 * 1024)) ] || fail "invalid initramfs size"
    init_crc="$(u32 "$IMAGE" $((bcb_off + 40)))"
    init_off="$(u32 "$IMAGE" $((bcb_off + 32)))"
    [ "$init_off" -eq $((0x4080 * 512)) ] || fail "initramfs offset mismatch"
    init_part="$tmpdir/initramfs.bin"
    dd if="$IMAGE" of="$init_part" bs=1M iflag=skip_bytes,count_bytes \
        skip=$((p1 + init_off)) count="$init_size" status=none
    calc_init_crc="$(crc32_dec "$init_part")"
    [ "$init_crc" = "$calc_init_crc" ] ||
        fail "initramfs CRC mismatch (saved=$init_crc calculated=$calc_init_crc)"
    gzip -t "$init_part" || fail "initramfs is not a valid gzip stream"
fi

p2=$((SCEPTER_PART2_START * SCEPTER_SECTOR))
[ "$(u16 "$IMAGE" $((p2 + 1024 + 56)))" -eq $((0xEF53)) ] ||
    fail "ext2 superblock magic mismatch"

printf '[validate] PASS: MBR/bootfs/BCB/kernel%s/ext2 are structurally valid\n' \
    "$([ "$init_size" -gt 0 ] && printf /initramfs || true)"
