#!/usr/bin/env python3
"""Run llvm-nm on a kernel ELF and generate kallsyms_data.c."""
from __future__ import annotations

import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def find_nm():
    cands = [os.environ.get("SCEPTER_NM"), shutil.which("llvm-nm")]
    for p in (Path("C:/Program Files/LLVM/bin/llvm-nm.exe"),
              Path("/usr/lib/llvm/bin/llvm-nm"),
              Path("/opt/homebrew/opt/llvm/bin/llvm-nm")):
        cands.append(str(p))
    for c in cands:
        if c and Path(c).is_file():
            return c
    return None


def main() -> int:
    if len(sys.argv) != 3:
        print("usage: gen_kallsyms_elf.py kernel.elf out.c")
        return 2
    elf, out = Path(sys.argv[1]), Path(sys.argv[2])
    nm = find_nm()
    if not nm or not elf.exists():
        out.write_text(
            "/* KALLSYMS table (empty) */\n"
            "#include \"kernel/kallsyms.h\"\n"
            "size_t kallsyms_count(void) { return 0; }\n"
            "int kallsyms_at(size_t i, const char **name, uintptr_t *addr)\n"
            "{ (void)i; (void)name; (void)addr; return 0; }\n"
            "uintptr_t kallsyms_lookup(const char *name)\n"
            "{ (void)name; return 0; }\n")
        return 0
    text = subprocess.run([nm, str(elf)], check=True,
                          capture_output=True, text=True).stdout
    nmfile = out.with_suffix(".nm")
    nmfile.write_text(text)
    subprocess.run([sys.executable, str(ROOT / "tools" / "gen_kallsyms.py"),
                    "--nm", str(nmfile), "--out", str(out)], check=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
