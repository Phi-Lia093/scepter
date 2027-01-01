#!/usr/bin/env python3
"""Build the musl userland staging root (build/musl-root).

BusyBox (third_party/busybox, linked statically against the musl sysroot)
provides the shell and the standard utilities; only Scepter-specific programs
remain in userland/: init (PID 1), initramfs_init, login, su, sudo and testmod.
BusyBox applet symlinks are emitted by the image builders from
build/busybox.links, so no host symlink privilege is needed.

The musl sysroot must already exist (run tools/build_musl.py first).
"""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SYSROOT = ROOT / "build-musl" / "sysroot"
OUT = ROOT / "build" / "musl-root"

# Scepter-specific programs that are not provided by BusyBox:
#   init        -> /init (PID 1)
#   login/su/sudo -> /bin (setuid helpers; BusyBox login/su are disabled)
#   testmod     -> /bin (kernel module test helper)
# initramfs_init is compiled on demand by tools/scepter.py build_initramfs.
PROGRAMS = {
    "init": "",          # empty destination dir = image root
    "login": "bin",
    "su": "bin",
    "sudo": "bin",
    "testmod": "bin",
}


def find_clang() -> str:
    candidates = [
        os.environ.get("SCEPTER_CLANG"),
        shutil.which("clang"),
    ]
    if os.name == "nt":
        candidates += [r"C:\Program Files\LLVM\bin\clang.exe"]
    for candidate in candidates:
        if candidate and Path(candidate).exists():
            return str(candidate)
    raise SystemExit("clang not found; set SCEPTER_CLANG")


def run(args):
    subprocess.run(args, check=True, cwd=ROOT)


def main() -> int:
    if not (SYSROOT / "usr" / "lib" / "libc.so").exists():
        raise SystemExit("musl sysroot missing; run python tools/build_musl.py")

    # Build BusyBox first (incremental; submodule + tools/busybox.config).
    run([sys.executable, str(ROOT / "tools" / "build_busybox.py")])

    clang = find_clang()
    objdir = ROOT / "build" / "musl-objects"
    objdir.mkdir(parents=True, exist_ok=True)

    # Start from an empty staging root: removes binaries left behind by older
    # custom-coreutils builds and any stale applet links.
    if OUT.exists():
        shutil.rmtree(OUT)
    (OUT / "lib").mkdir(parents=True, exist_ok=True)
    (OUT / "bin").mkdir(parents=True, exist_ok=True)

    shutil.copy2(SYSROOT / "lib" / "ld-musl-i386.so.1",
                 OUT / "lib" / "ld-musl-i386.so.1")
    shutil.copy2(SYSROOT / "lib" / "libc.so", OUT / "lib" / "libc.so")

    # BusyBox: one static musl binary; applet names are added as symlinks by
    # mkimage.py / mkinitramfs.py using build/busybox.links.
    bb = ROOT / "build" / "busybox-root" / "busybox"
    if not bb.is_file():
        raise SystemExit("busybox binary missing; build_busybox.py failed")
    shutil.copy2(bb, OUT / "bin" / "busybox")

    include = SYSROOT / "usr" / "include"
    libdir = SYSROOT / "usr" / "lib"
    crt1 = libdir / "crt1.o"
    crti = libdir / "crti.o"
    crtn = libdir / "crtn.o"

    built = 0
    for name, dest_dir in sorted(PROGRAMS.items()):
        src = ROOT / "userland" / f"{name}.c"
        if not src.is_file():
            raise SystemExit(f"missing userland source: {src}")
        obj = objdir / f"{name}.o"
        dest = OUT / dest_dir / name if dest_dir else OUT / "init"
        run([
            clang, "--target=i386-linux-musl", "-march=i486", "-O2",
            "-fno-pic", "-fno-pie", "-isystem", str(include),
            "-c", str(src), "-o", str(obj),
        ])
        run([
            clang, "--target=i386-linux-musl", "-march=i486",
            "-nostdlib", "-no-pie",
            "-Wl,-e,_start",
            "-Wl,--dynamic-linker,/lib/ld-musl-i386.so.1",
            str(crt1), str(crti), str(obj),
            "-L", str(libdir), "-lc", "-lcompiler_rt", str(crtn),
            "-o", str(dest),
        ])
        built += 1
        print(f"built {name}")

    n = sum(1 for line in (ROOT / "build" / "busybox.links").read_text().splitlines()
            if line.strip())
    print(f"[userland] {built} custom programs + busybox ({n} applets)")
    print(f"musl userland root: {OUT}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
