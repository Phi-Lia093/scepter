#!/usr/bin/env bash
# Build the Scepter-specific dynamically linked musl programs and stage
# build/musl-root (BusyBox + init/login/su/sudo/testmod + libc).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=tools/lib.sh
. "$SCRIPT_DIR/lib.sh"

CLANG="${CLANG:-${SCEPTER_CLANG:-clang}}"
SYSROOT="$SCEPTER_SYSROOT"
OUT="$SCEPTER_BUILD/musl-root"
OBJDIR="$SCEPTER_BUILD/musl-objects"
BUSYBOX="$SCEPTER_BUILD/busybox-root/busybox"
LINKS="$SCEPTER_BUILD/busybox.links"

need_cmd "$CLANG" "set CLANG=... or SCEPTER_CLANG=..."
need_file "$SYSROOT/usr/lib/libc.so" "run 'make musl' first"
need_file "$BUSYBOX" "run 'make busybox' first"
need_file "$LINKS" "run 'make busybox' first"

libdir="$SYSROOT/usr/lib"
incdir="$SYSROOT/usr/include"
crt1="$libdir/crt1.o"
crti="$libdir/crti.o"
crtn="$libdir/crtn.o"
for f in "$crt1" "$crti" "$crtn" "$libdir/libc.a" "$libdir/libcompiler_rt.a"; do
    need_file "$f" "incomplete musl sysroot; run 'make -B musl'"
done

info "building Scepter musl userland"
rm -rf "$OUT"
mkdir -p "$OUT/bin" "$OUT/lib" "$OBJDIR"
cp "$SYSROOT/lib/ld-musl-i386.so.1" "$OUT/lib/ld-musl-i386.so.1"
cp "$SYSROOT/lib/libc.so" "$OUT/lib/libc.so"
cp "$BUSYBOX" "$OUT/bin/busybox"
chmod 755 "$OUT/bin/busybox"

# name:destination-directory (empty destination means /init)
while read -r name dest; do
    [ -n "$name" ] || continue
    src="$SCEPTER_ROOT/userland/$name.c"
    obj="$OBJDIR/$name.o"
    target="$OUT/${dest:+$dest/}$name"
    need_file "$src"
    mkdir -p "$(dirname "$target")"
    "$CLANG" --target=i386-linux-musl -march=i486 -O2 \
        -fno-pic -fno-pie -isystem "$incdir" -c "$src" -o "$obj"
    "$CLANG" --target=i386-linux-musl -march=i486 -O2 \
        -nostdlib -no-pie -fuse-ld=lld -Wl,-e,_start \
        -Wl,--dynamic-linker,/lib/ld-musl-i386.so.1 \
        "$crt1" "$crti" "$obj" -L "$libdir" -lc -lcompiler_rt "$crtn" \
        -o "$target"
    printf '[userland] built %s\n' "$name"
done <<'EOF'
init
login bin
su bin
sudo bin
testmod bin
EOF

USERLAND_ROOT="$OUT" bash "$SCRIPT_DIR/mkusers.sh"

n="$(awk 'NF { n++ } END { print n + 0 }' "$LINKS")"
info "userland root ready: $OUT (5 custom programs + busybox, $n applets)"
