#!/usr/bin/env bash
# Shared helpers for the Scepter shell build system.
#
# This file is sourced by the build scripts.  It deliberately depends only on
# bash and ordinary coreutils/gzip, not on Python.

SCEPTER_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SCEPTER_BUILD="$SCEPTER_ROOT/build"
SCEPTER_MUSL_BUILD="$SCEPTER_ROOT/build-musl"
SCEPTER_SYSROOT="$SCEPTER_MUSL_BUILD/sysroot"
SCEPTER_IMAGE="$SCEPTER_ROOT/scepter.img"

# Disk layout shared by the image writer and validators.
SCEPTER_SECTOR=512
SCEPTER_DISK_MIB=128
SCEPTER_DISK_SECTORS=$((SCEPTER_DISK_MIB * 1024 * 1024 / SCEPTER_SECTOR))
SCEPTER_PART1_START=2048
SCEPTER_PART1_SECTORS=$((16 * 1024 * 1024 / SCEPTER_SECTOR))
SCEPTER_PART2_START=$((SCEPTER_PART1_START + SCEPTER_PART1_SECTORS))
SCEPTER_PART2_SECTORS=$((SCEPTER_DISK_SECTORS - SCEPTER_PART2_START))
SCEPTER_PART2_BYTES=$((SCEPTER_PART2_SECTORS * SCEPTER_SECTOR))
SCEPTER_STAGE2_SECTORS=32
SCEPTER_MAX_STAGE1_BYTES=446

die() {
    printf 'error: %s\n' "$*" >&2
    exit 1
}

warn() {
    printf 'warning: %s\n' "$*" >&2
}

info() {
    printf '[scepter] %s\n' "$*"
}

need_cmd() {
    command -v "$1" >/dev/null 2>&1 || die "'$1' not found in PATH${2:+; $2}"
}

need_file() {
    [ -f "$1" ] || die "missing required file: $1${2:+ ($2)}"
}

file_size() {
    stat -c %s "$1"
}

# Emit little-endian integers as raw bytes.  Do not capture the result in a
# shell variable: it can contain NUL bytes.
le16() {
    local v=$(( $1 & 0xffff ))
    printf "\\$(printf '%03o' $((v & 255)))\\$(printf '%03o' $(((v >> 8) & 255)))"
}

le32() {
    local v=$(( $1 & 0xffffffff ))
    printf "\\$(printf '%03o' $((v & 255)))\\$(printf '%03o' $(((v >> 8) & 255)))\\$(printf '%03o' $(((v >> 16) & 255)))\\$(printf '%03o' $(((v >> 24) & 255)))"
}

put_le16() {
    local file=$1 offset=$2 value=$3
    le16 "$value" | dd of="$file" bs=1 seek="$offset" conv=notrunc status=none
}

put_le32() {
    local file=$1 offset=$2 value=$3
    le32 "$value" | dd of="$file" bs=1 seek="$offset" conv=notrunc status=none
}

put_bytes() {
    local file=$1 offset=$2
    shift 2
    printf '%b' "$1" | dd of="$file" bs=1 seek="$offset" conv=notrunc status=none
}

zero_range() {
    local file=$1 offset=$2 length=$3
    dd if=/dev/zero of="$file" bs=1 seek="$offset" count="$length" \
        conv=notrunc status=none
}

# gzip stores the zlib/Python-compatible CRC-32 in the last eight bytes of its
# stream (CRC-32 then ISIZE, both little-endian).  This gives the shell image
# builder the same CRC values as the former Python zlib.crc32 calls.
crc32_dec() {
    gzip -n -c "$1" | tail -c 8 | od -An -tu4 -N 4 | tr -d ' \n'
}

put_crc32() {
    local src=$1 dst=$2 offset=$3
    local crc
    crc="$(crc32_dec "$src")"
    put_le32 "$dst" "$offset" "$crc"
}

crc32_hex() {
    printf '%08x' "$(crc32_dec "$1")"
}

copy_if_changed() {
    local src=$1 dst=$2
    if [ ! -f "$dst" ] || ! cmp -s "$src" "$dst"; then
        mkdir -p "$(dirname "$dst")"
        cp -f "$src" "$dst"
    fi
}
