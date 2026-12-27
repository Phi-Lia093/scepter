#!/usr/bin/env python3
"""Build the musl-ported Scepter userland into build/musl-root.

The musl sysroot must already exist (run tools/build_musl.py first).  Sources
live in userland/, which is the replacement tree for the custom crt sources.
Only the programs listed in PROGRAMS are built while the port is in progress.
"""

import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SYSROOT = ROOT / "build-musl" / "sysroot"
OUT = ROOT / "build" / "musl-root"

# (source basename, destination directory)
PROGRAMS = [
    ("init", ""),
    ("sh", "bin"),
]


def find_clang() -> str:
    candidates = [
        os.environ.get("SCEPTER_CLANG"),
        shutil.which("clang"),
    ]
    if os.name == "nt":
        candidates += [
            r"C:\Program Files\LLVM\bin\clang.exe",
        ]
    for candidate in candidates:
        if candidate and Path(candidate).exists():
            return str(candidate)
    raise SystemExit("clang not found; set SCEPTER_CLANG")


def run(args):
    subprocess.run(args, check=True, cwd=ROOT)


def main() -> int:
    if not (SYSROOT / "usr" / "lib" / "libc.so").exists():
        raise SystemExit("musl sysroot missing; run python tools/build_musl.py")

    clang = find_clang()
    objdir = ROOT / "build" / "musl-objects"
    objdir.mkdir(parents=True, exist_ok=True)

    if OUT.exists():
        shutil.rmtree(OUT)
    (OUT / "lib").mkdir(parents=True)
    (OUT / "bin").mkdir(parents=True)

    shutil.copy2(SYSROOT / "lib" / "ld-musl-i386.so.1",
                 OUT / "lib" / "ld-musl-i386.so.1")
    shutil.copy2(SYSROOT / "lib" / "libc.so", OUT / "lib" / "libc.so")

    include = SYSROOT / "usr" / "include"
    libdir = SYSROOT / "usr" / "lib"
    crt1 = libdir / "crt1.o"
    crti = libdir / "crti.o"
    crtn = libdir / "crtn.o"

    for name, dest_dir in PROGRAMS:
        src = ROOT / "userland" / f"{name}.c"
        obj = objdir / f"{name}.o"
        dest = OUT / dest_dir / name if dest_dir else OUT / name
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
        print(f"built {name}")

    rc = ROOT / "userland" / "etc" / "rc"
    if rc.exists():
        (OUT / "etc").mkdir(exist_ok=True)
        shutil.copy2(rc, OUT / "etc" / "rc")

    print(f"musl userland root: {OUT}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
