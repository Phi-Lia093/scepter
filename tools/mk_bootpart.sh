#!/usr/bin/env bash
# Build the 16 MiB bootfs partition:
#   LBA 0       bootfs superblock
#   LBA 8       bcb (4 KiB)
#   LBA 16      kernel.img (8 MiB capacity)
#   LBA 0x4080  initrd.img (4 MiB capacity)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=tools/lib.sh
. "$SCRIPT_DIR/lib.sh"

OUT=${1:-"$SCEPTER_BUILD/parts/bootpart.img"}
KERNEL=${2:-"$SCEPTER_ROOT/boot/kernel.elf"}
STAGE2=${3:-"$SCEPTER_BUILD/boot/stage2.bin"}
CMDLINE=${4:-}
INITRAMFS=${5:-}
BOOT_FLAGS=${6:-0}

need_file "$KERNEL" "run 'make kernel' first"
need_file "$STAGE2" "run 'make bootloader' first"
if [ -n "$INITRAMFS" ]; then
    need_file "$INITRAMFS"
fi

BOOTFS_BLOCK_SIZE=512
BOOTFS_TOTAL_SECTORS=$SCEPTER_PART1_SECTORS
BOOTFS_BCB_SECTOR=8
BOOTFS_BCB_SIZE=4096
BOOTFS_KERNEL_SECTOR=16
BOOTFS_KERNEL_CAPACITY=$((8 * 1024 * 1024))
BOOTFS_INITRAMFS_SECTOR=$((0x4080))
BOOTFS_INITRAMFS_CAPACITY=$((4 * 1024 * 1024))
BCB_CMDLINE_OFFSET=48
BCB_CMDLINE_LEN=256
BCB_CRC_OFFSET=304

magic="$(od -An -tx1 -N5 "$KERNEL" | tr -d ' \n')"
[ "$magic" = "7f454c4601" ] || die "$KERNEL: not an ELF32 kernel image"
e_type="$(od -An -tu2 -j16 -N2 "$KERNEL" | tr -d ' \n')"
e_machine="$(od -An -tu2 -j18 -N2 "$KERNEL" | tr -d ' \n')"
[ "$e_type" = "2" ] && [ "$e_machine" = "3" ] ||
    die "$KERNEL: not an i386 ET_EXEC ELF"

kernel_size="$(file_size "$KERNEL")"
[ "$kernel_size" -le "$BOOTFS_KERNEL_CAPACITY" ] ||
    die "kernel is $kernel_size bytes; kernel.img is limited to $BOOTFS_KERNEL_CAPACITY bytes"
stage2_size="$(file_size "$STAGE2")"
[ "$stage2_size" -le $((SCEPTER_STAGE2_SECTORS * SCEPTER_SECTOR)) ] ||
    die "stage2 is too large ($stage2_size bytes)"

init_size=0
if [ -n "$INITRAMFS" ]; then
    init_size="$(file_size "$INITRAMFS")"
    [ "$init_size" -le "$BOOTFS_INITRAMFS_CAPACITY" ] ||
        die "initramfs does not fit in the 4 MiB initrd.img file"
fi

# The command line field is 256 bytes with a terminating NUL.
cmdline_trunc="${CMDLINE:0:255}"
cmdline_trunc="${cmdline_trunc//$'\n'/ }"

tmpdir="$(mktemp -d)"
trap 'rm -rf "$tmpdir"' EXIT
super="$tmpdir/super.bin"
bcb="$tmpdir/bcb.bin"

# bootfs superblock.  All integers are little-endian.
truncate -s "$BOOTFS_BLOCK_SIZE" "$super"
put_le32 "$super" 0 0x31464253       # "SBF1"
put_le32 "$super" 4 1                # version
put_le32 "$super" 8 "$BOOTFS_BLOCK_SIZE"
put_le32 "$super" 12 "$BOOTFS_TOTAL_SECTORS"
put_le32 "$super" 16 3               # file count

write_file_entry() {
    local index=$1 name=$2 start=$3 capacity=$4
    local off=$((32 + index * 32))
    printf '%s' "$name" | dd of="$super" bs=1 seek="$off" \
        conv=notrunc status=none
    put_le32 "$super" $((off + 16)) "$start"
    put_le32 "$super" $((off + 20)) "$capacity"
    # flags and reserved remain zero
}
write_file_entry 0 bcb "$BOOTFS_BCB_SECTOR" "$BOOTFS_BCB_SIZE"
write_file_entry 1 kernel.img "$BOOTFS_KERNEL_SECTOR" "$BOOTFS_KERNEL_CAPACITY"
write_file_entry 2 initrd.img "$BOOTFS_INITRAMFS_SECTOR" "$BOOTFS_INITRAMFS_CAPACITY"

# Boot Control Block v2.  Offsets match include/boot_control_block.h.
truncate -s "$BOOTFS_BCB_SIZE" "$bcb"
put_le32 "$bcb" 0 0x53434243         # "SCBC"
put_le32 "$bcb" 4 2                  # version
put_le32 "$bcb" 8 "$BOOTFS_BCB_SIZE" # header size
put_le32 "$bcb" 12 1                 # generation
put_le32 "$bcb" 16 "$kernel_size"
put_crc32 "$KERNEL" "$bcb" 20
put_le32 "$bcb" 24 2                 # root partition
put_le32 "$bcb" 28 "$BOOT_FLAGS"
if [ -n "$INITRAMFS" ]; then
    put_le32 "$bcb" 32 $((BOOTFS_INITRAMFS_SECTOR * SCEPTER_SECTOR))
    put_le32 "$bcb" 36 "$init_size"
    put_crc32 "$INITRAMFS" "$bcb" 40
else
    # zero already, write explicitly for clarity
    put_le32 "$bcb" 32 0
    put_le32 "$bcb" 36 0
    put_le32 "$bcb" 40 0
fi
put_le32 "$bcb" 44 0
if [ -n "${cmdline_trunc:-}" ]; then
    printf '%s' "$cmdline_trunc" | dd of="$bcb" bs=1 seek="$BCB_CMDLINE_OFFSET" \
        conv=notrunc status=none
fi
# The CRC field is covered by the CRC, so it must be zero while hashing.
zero_range "$bcb" "$BCB_CRC_OFFSET" 4
put_crc32 "$bcb" "$bcb" "$BCB_CRC_OFFSET"

mkdir -p "$(dirname "$OUT")"
rm -f "$OUT"
truncate -s $((BOOTFS_TOTAL_SECTORS * SCEPTER_SECTOR)) "$OUT"
dd if="$super" of="$OUT" bs="$BOOTFS_BLOCK_SIZE" conv=notrunc status=none
dd if="$bcb" of="$OUT" bs="$BOOTFS_BLOCK_SIZE" seek="$BOOTFS_BCB_SECTOR" \
    conv=notrunc status=none
dd if="$KERNEL" of="$OUT" bs="$BOOTFS_BLOCK_SIZE" seek="$BOOTFS_KERNEL_SECTOR" \
    conv=notrunc status=none
if [ -n "$INITRAMFS" ]; then
    dd if="$INITRAMFS" of="$OUT" bs="$BOOTFS_BLOCK_SIZE" \
        seek="$BOOTFS_INITRAMFS_SECTOR" conv=notrunc status=none
fi

info "bootfs: $OUT (kernel=$kernel_size bytes crc=$(crc32_hex "$KERNEL"), initramfs=$init_size bytes)"
