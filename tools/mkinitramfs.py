#!/usr/bin/env python3
"""Build a gzip-compressed newc cpio initramfs for Scepter.

Usage:
    python tools/mkinitramfs.py --root build/musl-root \
        --init userland/initramfs_init --output build/initramfs.cpio.gz \
        --config 'chroot=yes'

The initramfs carries /init (the initramfs init), /bin/sh, /bin/mount,
/bin/umount, basic coreutils used during early boot, the musl dynamic loader
and libc, plus /etc/initramfs.conf.
"""

from __future__ import annotations

import argparse
import gzip
import os
from pathlib import Path

DIRS = ["bin", "lib", "etc", "proc", "sys", "dev", "mnt", "tmp"]
BINS = [
    "bin/sh", "bin/mount", "bin/umount", "bin/echo", "bin/cat", "bin/ls",
    "bin/sleep", "bin/poweroff", "bin/halt", "bin/df", "bin/free", "bin/ps",
    "bin/uname", "bin/busybox",
]


def _entry(name: str, data: bytes, mode: int) -> bytes:
    namebytes = name.encode() + b"\0"
    fields = [0, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(namebytes), 0]
    hdr = b"070701" + b"".join(b"%08x" % f for f in fields)
    out = hdr + namebytes
    out += b"\0" * ((4 - len(out) % 4) % 4)
    out += data
    out += b"\0" * ((4 - len(data) % 4) % 4)
    return out


def build(root: Path, init: Path | None, output: Path, config: str) -> None:
    entries: list[bytes] = []
    for d in DIRS:
        entries.append(_entry(d, b"", 0o040755))

    # initramfs /init
    if init and init.is_file():
        entries.append(_entry("init", init.read_bytes(), 0o100755))
    else:
        # fallback: use the root's init
        p = root / "init"
        if p.is_file():
            entries.append(_entry("init", p.read_bytes(), 0o100755))

    for name in BINS:
        p = root / name
        if p.is_file():
            entries.append(_entry(name, p.read_bytes(), 0o100755))

    libdir = root / "lib"
    if libdir.is_dir():
        for p in sorted(libdir.iterdir()):
            if p.is_file() and (p.name.endswith(".so") or "musl" in p.name):
                entries.append(_entry(f"lib/{p.name}", p.read_bytes(), 0o100755))

    entries.append(_entry("etc/initramfs.conf", config.encode() + b"\n", 0o100644))
    entries.append(_entry("TRAILER!!!", b"", 0))
    raw = b"".join(entries)
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_bytes(gzip.compress(raw, 9, mtime=0))
    print(f"[mkinitramfs] wrote {output} ({len(raw)} raw, {output.stat().st_size} gz)")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", type=Path, required=True)
    ap.add_argument("--init", type=Path, default=None)
    ap.add_argument("--output", type=Path, required=True)
    ap.add_argument("--config", default="chroot=yes")
    args = ap.parse_args()
    build(args.root, args.init, args.output, args.config)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
