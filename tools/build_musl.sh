#!/usr/bin/env bash
# Build the pinned i486 musl sysroot into build-musl/sysroot.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=tools/lib.sh
. "$SCRIPT_DIR/lib.sh"

CLANG="${CLANG:-${SCEPTER_CLANG:-clang}}"
LLVM_AR="${LLVM_AR:-llvm-ar}"
LLVM_RANLIB="${LLVM_RANLIB:-llvm-ranlib}"
HOSTCC="${HOSTCC:-gcc}"
JOBS="${JOBS:-$(nproc 2>/dev/null || printf 4)}"
SRC="$SCEPTER_ROOT/third_party/musl"
BUILD="$SCEPTER_MUSL_BUILD"
MUSL_SRC="$BUILD/musl-1.2.6"
SYSROOT="$SCEPTER_SYSROOT"

need_cmd "$CLANG" "set CLANG=... or SCEPTER_CLANG=..."
need_cmd "$LLVM_AR"
need_cmd "$LLVM_RANLIB"
need_cmd make
need_cmd "$HOSTCC"
[ -f "$SRC/configure" ] || die "missing vendored musl source at $SRC"

info "building musl 1.2.6 sysroot (i486, static + shared)"
rm -rf "$BUILD"
mkdir -p "$BUILD"
cp -a "$SRC" "$MUSL_SRC"
# The vendored tree may have lost executable bits; restore every helper
# script before running musl's configure/install machinery.
find "$MUSL_SRC" -type f \( -name "*.sh" -o -name configure \) \
    -exec chmod +x {} +
cd "$MUSL_SRC"

CC_TARGET="$CLANG --target=i386-linux-musl"
CFLAGS_TARGET="-march=i486 -O2"

# musl's configure takes the compiler as a string; keep that interface so the
# target triple and flags survive into config.mak.  The vendored file may not
# retain its executable bit, so invoke it through sh.
CC="$CC_TARGET" CFLAGS="$CFLAGS_TARGET" \
    sh ./configure --target=i386 --prefix=/usr --syslibdir=/lib

# First compile objects.  musl's own libc.so link fails here on i386 because
# the compiler runtime is project-supplied; -k still builds every object and
# the final archives are rebuilt explicitly below.
set +e
make -j"$JOBS" AR="$LLVM_AR" RANLIB="$LLVM_RANLIB" -k \
    >"$BUILD/make-first.log" 2>&1
first_rc=$?
set -e
if [ "$first_rc" -ne 0 ] && [ ! -d obj/src ]; then
    tail -n 80 "$BUILD/make-first.log" >&2 || true
    die "musl object compilation failed (see $BUILD/make-first.log)"
fi

# compiler_rt.c includes limits.h/stdint.h.  Point clang at the musl headers
# in the build copy, since the sysroot is not installed yet.
"$CLANG" --target=i386-linux-musl -march=i486 -O2 -ffreestanding -fPIC \
    -isystem "$MUSL_SRC/obj/include" -isystem "$MUSL_SRC/include" \
    -isystem "$MUSL_SRC/arch/i386" \
    -isystem "$MUSL_SRC/arch/generic" \
    -c "$SCEPTER_ROOT/runtime/compiler_rt.c" -o "$BUILD/compiler_rt.o"

# Rebuild libc.a and libc.so with compiler_rt included.  This is the same
# response-file pass as the former Python driver.
find obj/src obj/compat -name '*.lo' -print | LC_ALL=C sort >libc-objs.rsp
[ -s libc-objs.rsp ] || die "no musl objects were produced"
"$LLVM_AR" rc lib/libc.a @libc-objs.rsp
"$LLVM_RANLIB" lib/libc.a

find obj/src obj/compat obj/ldso -name '*.lo' -print | LC_ALL=C sort \
    >libc-so.rsp
"$CLANG" --target=i386-linux-musl -march=i486 -O2 -nostdlib -shared \
    -fuse-ld=lld -Wl,-e,_dlstart -o lib/libc.so @libc-so.rsp \
    "$BUILD/compiler_rt.o"

# Now the normal musl build can finish (both libraries are newer than their
# inputs), followed by the sysroot install.
make -j"$JOBS" AR="$LLVM_AR" RANLIB="$LLVM_RANLIB"
make install DESTDIR="$SYSROOT" AR="$LLVM_AR" RANLIB="$LLVM_RANLIB"

mkdir -p "$SYSROOT/lib" "$SYSROOT/usr/lib"
cp -f lib/libc.a "$SYSROOT/usr/lib/libc.a"
cp -f lib/libc.so "$SYSROOT/usr/lib/libc.so"
rm -f "$SYSROOT/lib/ld-musl-i386.so.1" "$SYSROOT/lib/libc.so"
cp lib/libc.so "$SYSROOT/lib/ld-musl-i386.so.1"
cp lib/libc.so "$SYSROOT/lib/libc.so"

"$LLVM_AR" rc "$SYSROOT/usr/lib/libcompiler_rt.a" "$BUILD/compiler_rt.o"
"$LLVM_RANLIB" "$SYSROOT/usr/lib/libcompiler_rt.a"

need_file "$SYSROOT/usr/lib/libc.a"
need_file "$SYSROOT/usr/lib/libc.so"
need_file "$SYSROOT/lib/ld-musl-i386.so.1"
touch "$BUILD/.scepter-built"

info "musl sysroot ready: $SYSROOT"
printf '  headers: %s\n  static:  %s\n  shared:  %s\n' \
    "$SYSROOT/usr/include" "$SYSROOT/usr/lib/libc.a" \
    "$SYSROOT/lib/ld-musl-i386.so.1"
