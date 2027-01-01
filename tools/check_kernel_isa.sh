#!/usr/bin/env bash
# Fail the kernel build if generic code emitted x87 arithmetic or SIMD.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=tools/lib.sh
. "$SCRIPT_DIR/lib.sh"

[ "$#" -eq 2 ] || die "usage: check_kernel_isa.sh KERNEL.elf LLVM-OBJDUMP"
kernel=$1
objdump=$2
need_cmd "$objdump"
need_file "$kernel"

if ! "$objdump" -d --no-show-raw-insn "$kernel" | awk '
BEGIN {
    bad = 0
    allowed = " fninit fnsave frstor fxsave fxrstor fnstsw fnclex fwait "
}
/^Disassembly of section / {
    section = substr($0, 25)
    sub(/:$/, "", section)
    in_text = (section ~ /^\.text/)
    next
}
!in_text { next }
{
    # llvm-objdump lines look like "  c0100000:  pushl %ebp".
    if (match($0, /^[[:space:]]*[0-9a-fA-F]+:[[:space:]]+[A-Za-z0-9.]+/)) {
        line = substr($0, RSTART, RLENGTH)
        sub(/^[[:space:]]*[0-9a-fA-F]+:[[:space:]]+/, "", line)
        mnemonic = tolower(line)
        rest = substr($0, RSTART + RLENGTH)
        if (length(mnemonic) < 3) next
        if (rest ~ /%(xmm|ymm|zmm|mm|st)[0-9]*/) {
            print "  " $0
            bad++
            next
        }
        if (mnemonic ~ /^f/ && index(allowed, " " mnemonic " ") == 0) {
            print "  " $0
            bad++
            next
        }
        if (mnemonic == "vzeroupper" || mnemonic == "vzeroall") {
            print "  " $0
            bad++
        }
    }
}
END { exit (bad != 0) }
'; then
    printf '[isa] FAIL: x87/SIMD instruction leakage detected\n' >&2
    exit 1
fi
printf '[isa] PASS: no x87 arithmetic or SIMD instructions in kernel image\n'
