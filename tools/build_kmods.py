#!/usr/bin/env python3
"""Build .kmod kernel modules from tests/ (or another directory).

A .kmod is an ELF32 relocatable i386 object built with the kernel's headers
and integer-only flags.  Usage:

    python tools/build_kmods.py --out build/kmods
    python tools/build_kmods.py --src tests --out build/kmods

The resulting .kmod files are copied into the initramfs (/lib/modules/) by
tools/mkinitramfs.py when present.
"""
from __future__ import annotations

import argparse
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
FIND_CANDIDATES = [
    "C:/Program Files/LLVM/bin/clang.exe",
    "/usr/lib/llvm/bin/clang",
    "/opt/homebrew/opt/llvm/bin/clang",
]


def find_clang() -> str:
    c = shutil.which("clang")
    if c:
        return c
    for p in FIND_CANDIDATES:
        if Path(p).is_file():
            return p
    raise SystemExit("clang not found")


def find_lld(clang: str) -> str:
    c = shutil.which("ld.lld")
    if c:
        return c
    cand = Path(clang).with_name("ld.lld.exe")
    if cand.is_file():
        return str(cand)
    cand = Path(clang).with_name("ld.lld")
    if cand.is_file():
        return str(cand)
    raise SystemExit("ld.lld not found")


def build(src: Path, out: Path) -> int:
    clang = find_clang()
    lld = find_lld(clang)
    out.mkdir(parents=True, exist_ok=True)
    count = 0
    for cfile in sorted(src.glob("*.c")):
        obj = out / (cfile.stem + ".o")
        kmod = out / (cfile.stem + ".kmod")
        cmd = [clang, "--target=i386-unknown-none-elf", "-m32", "-march=i486",
               "-O2", "-ffreestanding", "-fno-builtin", "-fno-pic",
               "-fno-pie", "-fno-stack-protector", "-fno-asynchronous-unwind-tables",
               "-mno-80387", "-mno-mmx", "-mno-sse", "-mno-sse2",
               "-mgeneral-regs-only", "-fno-tree-vectorize",
               "-I", str(ROOT / "include"), "-c", str(cfile), "-o", str(obj)]
        subprocess.run(cmd, check=True)
        # Link as a relocatable object (ET_REL): no entry point, no libs.
        subprocess.run([lld, "-r", "-o", str(kmod), str(obj)], check=True)
        print(f"[kmods] built {kmod}")
        count += 1
    print(f"[kmods] {count} module(s) built in {out}")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", type=Path, default=ROOT / "tests")
    ap.add_argument("--out", type=Path, default=ROOT / "build" / "kmods")
    args = ap.parse_args()
    if not args.src.is_dir():
        print(f"[kmods] no source dir {args.src}")
        return 0
    return build(args.src, args.out)


if __name__ == "__main__":
    raise SystemExit(main())
