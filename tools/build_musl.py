#!/usr/bin/env python3
"""Build the pinned static musl sysroot for Scepter.

The source is vendored at third_party/musl.  Build products live in the ignored
build-musl/ directory.  On Windows the script uses the MSYS2 bash/make tools;
the compiler and archiver are still LLVM's clang/llvm-ar.  A response file is
used for libc.a because the Windows command line is too short for all objects.
"""

import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

SHELL_SCRIPT = r"""
set -eu

ROOT="$PWD"

# Keep the MSYS2 core tools available when invoked as a non-login shell.
export PATH="/usr/local/bin:/usr/bin:/bin:/mingw64/bin:$PATH"

if [ -d "/c/Program Files/LLVM/bin" ]; then
    export PATH="/c/Program Files/LLVM/bin:$PATH"
fi

command -v clang >/dev/null 2>&1 || {
    echo "clang not found in PATH" >&2
    exit 1
}
command -v llvm-ar >/dev/null 2>&1 || {
    echo "llvm-ar not found in PATH" >&2
    exit 1
}

rm -rf "$ROOT/build-musl"
mkdir -p "$ROOT/build-musl"
cp -a "$ROOT/third_party/musl" "$ROOT/build-musl/musl-1.2.6"

cd "$ROOT/build-musl/musl-1.2.6"

# Build both static and shared musl.  The interpreter must be named
# /lib/ld-musl-i386.so.1 in the final image, so syslibdir is /lib at configure
# time; DESTDIR keeps that installation inside build-musl/sysroot.
CC="clang --target=i386-linux-musl" \
CFLAGS="-march=i486 -O2" \
./configure --target=i386 \
    --prefix=/usr \
    --syslibdir=/lib

JOBS="$(nproc 2>/dev/null || echo 4)"
SYSROOT="$ROOT/build-musl/sysroot"

# The first pass compiles every object.  libc.a and libc.so may fail here on
# Windows because the llvm-ar/clang argument lists are too long; both are
# repaired below.
make -j"$JOBS" AR=llvm-ar RANLIB=llvm-ranlib -k \
    > "$ROOT/build-musl/make-first.log" 2>&1 || true

# The 64-bit division and complex helpers are supplied by the project rather
# than bundled with the compiler, matching the kernel's freestanding setup.
clang --target=i386-linux-musl -march=i486 -O2 -ffreestanding -fPIC \
    -c "$ROOT/crt/libc/compiler_rt.c" \
    -o "$ROOT/build-musl/compiler_rt.o"

find obj/src obj/compat -name '*.lo' | sort > libc-objs.rsp
llvm-ar rc lib/libc.a @libc-objs.rsp
llvm-ranlib lib/libc.a

# Link the shared libc with a response file.  Include compiler_rt.o in the
# library itself so its 64-bit division/complex helpers are always present.
find obj/src obj/compat obj/ldso -name '*.lo' | sort > libc-so.rsp
clang --target=i386-linux-musl -march=i486 -O2 -nostdlib -shared \
    -Wl,-e,_dlstart -o lib/libc.so @libc-so.rsp \
    "$ROOT/build-musl/compiler_rt.o"

make -j"$JOBS" AR=llvm-ar RANLIB=llvm-ranlib
make install DESTDIR="$SYSROOT"

# Windows' install.sh may skip the /lib symlink; provide the runtime path
# explicitly (musl's default search path includes /usr/lib for libc.so).
mkdir -p "$SYSROOT/lib"
rm -f "$SYSROOT/lib/ld-musl-i386.so.1" "$SYSROOT/lib/libc.so"
cp "$SYSROOT/usr/lib/libc.so" "$SYSROOT/lib/ld-musl-i386.so.1"
cp "$SYSROOT/usr/lib/libc.so" "$SYSROOT/lib/libc.so"

mkdir -p "$SYSROOT/usr/lib"
llvm-ar rc "$SYSROOT/usr/lib/libcompiler_rt.a" \
    "$ROOT/build-musl/compiler_rt.o"
llvm-ranlib "$SYSROOT/usr/lib/libcompiler_rt.a"

echo "musl sysroot: $SYSROOT"
echo "  headers: $SYSROOT/usr/include"
echo "  static:  $SYSROOT/usr/lib/libc.a"
echo "  shared:  $SYSROOT/lib/ld-musl-i386.so.1"
"""


def find_bash() -> str:
    candidates = []
    override = os.environ.get("SCEPTER_BASH")
    if override:
        candidates.append(override)
    if os.name == "nt":
        candidates.extend([
            r"C:\msys64\usr\bin\bash.exe",
            r"C:\msys64\usr\bin\sh.exe",
        ])
    found = shutil.which("bash")
    if found:
        candidates.append(found)

    for candidate in candidates:
        if candidate and Path(candidate).exists():
            return candidate
    raise SystemExit(
        "bash not found; install MSYS2 or set SCEPTER_BASH to a bash executable"
    )


def main() -> int:
    bash = find_bash()
    result = subprocess.run([bash, "-c", SHELL_SCRIPT], cwd=ROOT)
    return result.returncode


if __name__ == "__main__":
    sys.exit(main())
