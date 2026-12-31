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

# Every userland/*.c is a program (test.c and reboot.c are both standalone
# programs and are also textually included by lbracket.c/poweroff.c/halt.c).
PROGRAMS = sorted(p.stem for p in (ROOT / "userland").glob("*.c"))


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
        # Incremental build: keep existing outputs; only rebuild what is
        # newer than its source or missing.
        pass
    (OUT / "lib").mkdir(parents=True, exist_ok=True)
    (OUT / "bin").mkdir(parents=True, exist_ok=True)

    def copy_if_newer(src: Path, dst: Path) -> None:
        if (not dst.exists() or
                src.stat().st_mtime > dst.stat().st_mtime):
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, dst)

    copy_if_newer(SYSROOT / "lib" / "ld-musl-i386.so.1",
                  OUT / "lib" / "ld-musl-i386.so.1")
    copy_if_newer(SYSROOT / "lib" / "libc.so", OUT / "lib" / "libc.so")

    include = SYSROOT / "usr" / "include"
    libdir = SYSROOT / "usr" / "lib"
    crt1 = libdir / "crt1.o"
    crti = libdir / "crti.o"
    crtn = libdir / "crtn.o"

    # Dependency stamp: rebuild everything when the sysroot runtime changes.
    sysroot_mt = max((p.stat().st_mtime for p in
                      (SYSROOT / "lib" / "libc.so", crt1, crti, crtn)), default=0.0)

    rebuilt = 0
    skipped = 0
    for name in PROGRAMS:
        dest_dir = "" if name == "init" else "bin"
        out_name = "[" if name == "lbracket" else name
        src = ROOT / "userland" / f"{name}.c"
        obj = objdir / f"{name}.o"
        dest = OUT / dest_dir / out_name if dest_dir else OUT / out_name
        try:
            src_mt = src.stat().st_mtime
        except OSError:
            continue
        if (dest.exists() and obj.exists() and
                dest.stat().st_mtime >= src_mt and
                dest.stat().st_mtime >= sysroot_mt):
            skipped += 1
            continue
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
        rebuilt += 1
        print(f"built {name}")
    print(f"[userland] {rebuilt} rebuilt, {skipped} up to date")

    print(f"musl userland root: {OUT}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
