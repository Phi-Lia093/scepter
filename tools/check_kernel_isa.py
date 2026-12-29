#!/usr/bin/env python3
"""Fail the kernel build if generic code emits x87 arithmetic or SIMD.

The only x87 instructions allowed in the kernel image are the explicit context
state helpers (FNINIT/FNSAVE/FRSTOR/FXSAVE/FXRSTOR/FNSTSW) used by kernel/fpu.c
and the FPU-presence probe.  The kernel must be integer-only outside those
files so 486SX-class machines and the software emulator are not accidentally
executed by compiler-generated floating point.
"""

from __future__ import annotations

import re
import subprocess
import sys

# Allowed x87 state/control instructions (memory operands, no x87 arithmetic).
ALLOWED_F = {
    "fninit", "fnsave", "frstor", "fxsave", "fxrstor", "fnstsw",
    "fnclex", "fwait",
}

LINE_RE = re.compile(r"^\s*[0-9a-fA-F]+:\s+([A-Za-z0-9.]+)\s*(.*)$")
REG_RE = re.compile(r"%(?:xmm|ymm|zmm|mm|st)\d*", re.IGNORECASE)


def main() -> int:
    if len(sys.argv) != 3:
        print("usage: check_kernel_isa.py KERNEL.elf LLVM-OBJDUMP")
        return 2
    kernel, objdump = sys.argv[1], sys.argv[2]
    text = subprocess.run(
        [objdump, "-d", "--no-show-raw-insn", kernel],
        check=True, capture_output=True, text=True,
    ).stdout

    bad = []
    in_text = False
    for line in text.splitlines():
        if line.startswith("Disassembly of section "):
            section = line[len("Disassembly of section "):].rstrip(":")
            in_text = section.startswith(".text")
            continue
        if not in_text:
            continue
        m = LINE_RE.match(line)
        if not m:
            continue
        mnemonic = m.group(1).lower()
        operands = m.group(2)
        # Data blobs embedded in .text are printed as two-digit hex byte
        # tokens.  x87 and SIMD mnemonics are all at least three letters.
        if len(mnemonic) < 3:
            continue
        if REG_RE.search(operands):
            bad.append(line.strip())
            continue
        if mnemonic.startswith("f") and mnemonic not in ALLOWED_F:
            bad.append(line.strip())
            continue
        if mnemonic in {"vzeroupper", "vzeroall"}:
            bad.append(line.strip())

    if bad:
        print("[isa] FAIL: x87/SIMD instruction leakage detected:")
        for line in bad[:40]:
            print("  " + line)
        if len(bad) > 40:
            print(f"  ... {len(bad) - 40} more")
        return 1
    print("[isa] PASS: no x87 arithmetic or SIMD instructions in kernel image")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
