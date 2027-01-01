#!/usr/bin/env bash
# Build a gzip-compressed newc cpio initramfs from build/musl-root.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=tools/lib.sh
. "$SCRIPT_DIR/lib.sh"

CLANG="${CLANG:-${SCEPTER_CLANG:-clang}}"
ROOT_DIR="$SCEPTER_BUILD/musl-root"
INIT_SRC="$SCEPTER_ROOT/userland/initramfs_init.c"
INIT_BIN=""
OUTPUT="$SCEPTER_BUILD/initramfs.cpio.gz"
CONFIG="chroot=yes"
INCLUDE_MODULES=0
USE_SWAP=0
SWAP_DEV="/dev/hdb1"

while [ "$#" -gt 0 ]; do
    case "$1" in
        --root) [ "$#" -ge 2 ] || die "--root needs a value"; ROOT_DIR=$2; shift 2 ;;
        --init) [ "$#" -ge 2 ] || die "--init needs a value"; INIT_BIN=$2; shift 2 ;;
        --output) [ "$#" -ge 2 ] || die "--output needs a value"; OUTPUT=$2; shift 2 ;;
        --config) [ "$#" -ge 2 ] || die "--config needs a value"; CONFIG=$2; shift 2 ;;
        --with-modules) INCLUDE_MODULES=1; shift ;;
        --no-modules) INCLUDE_MODULES=0; shift ;;
        --swap) USE_SWAP=1; shift ;;
        --swap-dev) [ "$#" -ge 2 ] || die "--swap-dev needs a value"; SWAP_DEV=$2; shift 2 ;;
        -h|--help)
            printf 'usage: %s [--root DIR] [--init FILE] [--output FILE] [--config TEXT] [--swap] [--with-modules]\n' "$0"
            exit 0
            ;;
        *) die "unknown option: $1" ;;
    esac
done

[ -d "$ROOT_DIR" ] || die "missing userland root $ROOT_DIR"
need_cmd cpio
need_cmd gzip
need_cmd find

STAGE="$SCEPTER_BUILD/initramfs-root"
LINKS="$SCEPTER_BUILD/busybox.links"
rm -rf "$STAGE"
mkdir -p "$STAGE"

# initramfs_init is compiled on demand, just like the former Python driver's
# build_initramfs helper.  A caller may override it with --init.
if [ -z "$INIT_BIN" ] && [ -f "$INIT_SRC" ]; then
    need_cmd "$CLANG"
    need_file "$SCEPTER_SYSROOT/usr/lib/libc.a" "run 'make musl' first"
    obj="$SCEPTER_BUILD/initramfs_init.o"
    INIT_BIN="$SCEPTER_BUILD/initramfs_init"
    libdir="$SCEPTER_SYSROOT/usr/lib"
    "$CLANG" --target=i386-linux-musl -march=i486 -O2 \
        -fno-pic -fno-pie -isystem "$SCEPTER_SYSROOT/usr/include" \
        -c "$INIT_SRC" -o "$obj"
    "$CLANG" --target=i386-linux-musl -march=i486 -O2 \
        -nostdlib -no-pie -fuse-ld=lld -Wl,-e,_start \
        -Wl,--dynamic-linker,/lib/ld-musl-i386.so.1 \
        "$libdir/crt1.o" "$libdir/crti.o" "$obj" \
        -L "$libdir" -lc -lcompiler_rt "$libdir/crtn.o" -o "$INIT_BIN"
fi

for d in bin lib etc proc sys dev mnt tmp; do
    mkdir -p "$STAGE/$d"
    chmod 755 "$STAGE/$d"
done

if [ -n "$INIT_BIN" ] && [ -f "$INIT_BIN" ]; then
    cp "$INIT_BIN" "$STAGE/init"
elif [ -f "$ROOT_DIR/init" ]; then
    cp "$ROOT_DIR/init" "$STAGE/init"
else
    die "no initramfs init: neither an --init file nor $ROOT_DIR/init is available"
fi
chmod 755 "$STAGE/init"

applets_file="$SCEPTER_BUILD/initramfs.applets"
: >"$applets_file"
if [ -f "$LINKS" ]; then
    awk '/^\// { n=split($0,a,"/"); if (n > 1) print a[n] }' "$LINKS" |
        LC_ALL=C sort -u >"$applets_file"
fi

BINS=(
    bin/sh bin/mount bin/umount bin/echo bin/cat bin/ls bin/sleep
    bin/poweroff bin/halt bin/df bin/free bin/ps bin/uname bin/busybox
    bin/insmod bin/rmmod bin/swapon bin/swapoff bin/testmod
)
for name in "${BINS[@]}"; do
    if [ -f "$ROOT_DIR/$name" ]; then
        cp "$ROOT_DIR/$name" "$STAGE/$name"
        chmod 755 "$STAGE/$name"
    elif [ "${name#bin/}" != "$name" ] &&
        grep -Fxq "${name#bin/}" "$applets_file"; then
        mkdir -p "$(dirname "$STAGE/$name")"
        ln -s busybox "$STAGE/$name"
    fi
done

if [ -d "$ROOT_DIR/lib" ]; then
    while IFS= read -r -d '' lib; do
        base="$(basename "$lib")"
        case "$base" in
            *.so|*musl*) cp "$lib" "$STAGE/lib/$base"; chmod 755 "$STAGE/lib/$base" ;;
        esac
    done < <(find "$ROOT_DIR/lib" -maxdepth 1 -type f -print0 | LC_ALL=C sort -z)
fi

if [ "$USE_SWAP" -eq 1 ]; then
    printf '%s\n' "$CONFIG" >"$STAGE/etc/initramfs.conf"
    printf 'swapon=%s\n' "$SWAP_DEV" >>"$STAGE/etc/initramfs.conf"
else
    printf '%s\n' "$CONFIG" >"$STAGE/etc/initramfs.conf"
fi
chmod 644 "$STAGE/etc/initramfs.conf"

if [ "$INCLUDE_MODULES" -eq 1 ] && [ -d "$SCEPTER_BUILD/kmods" ]; then
    shopt -s nullglob
    kmods=("$SCEPTER_BUILD/kmods"/*.kmod)
    if [ "${#kmods[@]}" -gt 0 ]; then
        mkdir -p "$STAGE/lib/modules"
        for km in "${kmods[@]}"; do
            cp "$km" "$STAGE/lib/modules/$(basename "$km")"
            chmod 644 "$STAGE/lib/modules/$(basename "$km")"
        done
    fi
fi

mkdir -p "$(dirname "$OUTPUT")"
raw="$SCEPTER_BUILD/initramfs.cpio"
tmp="$OUTPUT.tmp"
(
    cd "$STAGE"
    find . -mindepth 1 -printf '%P\0' | LC_ALL=C sort -z |
        cpio --null -o -H newc --owner=0:0 --reproducible >"$raw"
)
gzip -9 -n -c "$raw" >"$tmp"
mv -f "$tmp" "$OUTPUT"
info "wrote $OUTPUT ($(file_size "$raw") raw, $(file_size "$OUTPUT") gz)"
