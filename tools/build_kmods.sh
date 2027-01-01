#!/usr/bin/env bash
# Build every tests/*.c as an ET_REL i386 .kmod using the kernel headers.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=tools/lib.sh
. "$SCRIPT_DIR/lib.sh"

CLANG="${CLANG:-${SCEPTER_CLANG:-clang}}"
LLD="${LLD:-${SCEPTER_LLD:-ld.lld}}"
SRC_DIR="${KMOD_SRC:-$SCEPTER_ROOT/tests}"
OUT="${KMOD_OUT:-$SCEPTER_BUILD/kmods}"
need_cmd "$CLANG"
need_cmd "$LLD"

[ -d "$SRC_DIR" ] || { info "no kmod source directory $SRC_DIR"; exit 0; }
shopt -s nullglob
sources=("$SRC_DIR"/*.c)
[ "${#sources[@]}" -gt 0 ] || { info "no kmod sources in $SRC_DIR"; exit 0; }
mkdir -p "$OUT"

for src in "${sources[@]}"; do
    name="$(basename "$src" .c)"
    obj="$OUT/$name.o"
    kmod="$OUT/$name.kmod"
    "$CLANG" --target=i386-unknown-none-elf -m32 -march=i486 -O2 \
        -ffreestanding -fno-builtin -fno-pic -fno-pie -fno-stack-protector \
        -fno-asynchronous-unwind-tables -mno-80387 -mno-mmx -mno-sse -mno-sse2 \
        -mgeneral-regs-only -fno-tree-vectorize -I "$SCEPTER_ROOT/include" \
        -c "$src" -o "$obj"
    "$LLD" -r -o "$kmod" "$obj"
    printf '[kmods] built %s\n' "$kmod"
done
