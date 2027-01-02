#!/usr/bin/env bash
# P1 architecture-boundary check for the /arch/ia32 split.
#
# Fails if generic code carries x86 assembly/private headers, if moved files
# still exist in their old locations, or if required arch files are missing.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=tools/lib.sh
. "$SCRIPT_DIR/lib.sh"

cd "$SCEPTER_ROOT"
failed=0
fail() { printf '[arch-boundary] FAIL: %s\n' "$*" >&2; failed=1; }

# 1. Required architecture files.
required=(
    arch/ia32/linker.ld
    arch/ia32/boot/start.s
    arch/ia32/boot/stage1.S
    arch/ia32/boot/stage1.ld
    arch/ia32/boot/stage2.S
    arch/ia32/boot/stage2.c
    arch/ia32/boot/stage2.ld
    arch/ia32/entry/context.s
    arch/ia32/entry/isr.s
    arch/ia32/entry/trap.c
    arch/ia32/cpu/cpu.c
    arch/ia32/cpu/cpu_detect.c
    arch/ia32/cpu/cpu_probe.s
    arch/ia32/cpu/tls.c
    arch/ia32/cpu/percpu.c
    arch/ia32/cpu/machine.c
    arch/ia32/fpu/fpu.c
    arch/ia32/fpu/fpu_emu.c
    arch/ia32/irq/irq.c
    arch/ia32/irq/pic.c
    arch/ia32/irq/lapic.c
    arch/ia32/irq/ioapic.c
    arch/ia32/time/timer.c
    arch/ia32/time/clock.c
    arch/ia32/mm/paging.c
    arch/ia32/mm/mminit.c
    arch/ia32/mm/highmem.c
    arch/ia32/mm/mem.c
    arch/ia32/include/cpu.h
    arch/ia32/include/paging.h
    arch/ia32/include/irq.h
    arch/ia32/include/gdt.h
    arch/ia32/include/io.h
    arch/ia32/include/msr.h
    arch/ia32/include/abi.h
    arch/ia32/include/arch/machine.h
    arch/ia32/include/arch/atomic.h
    arch/ia32/include/arch/percpu.h
    arch/ia32/include/arch/ldt.h
    arch/ia32/include/mm/layout.h
    arch/ia32/include/mm/highmem.h
)
for f in "${required[@]}"; do
    [ -e "$f" ] || fail "missing required arch path: $f"
done

# 2. Old locations must be gone (moves, not copies).
old=(
    kernel/boot.s kernel/context.s kernel/isr.s kernel/cpu_probe.s
    kernel/cpu.c kernel/cpu_detect.c kernel/tls.c kernel/fpu.c kernel/fpu_emu.c
    kernel/irq.c kernel/pic.c kernel/lapic.c kernel/ioapic.c
    kernel/timer.c kernel/clock.c kernel/paging.c kernel/trap.c
    kernel/stackframe.c kernel/stackprot.c kernel/mem.c
    mm/mminit.c mm/highmem.c
    kernel/linker.ld
    include/cpu.h include/paging.h include/irq.h include/gdt.h
    include/lapic.h include/ioapic.h include/pic.h include/io.h include/msr.h
    include/mem.h include/timer.h include/uaccess.h include/abi.h
    include/asm/ldt.h include/mm/layout.h include/mm/highmem.h
)
for f in "${old[@]}"; do
    [ ! -e "$f" ] || fail "old location still exists (duplicate): $f"
done

# 3. No inline x86 assembly in generic C code.
if grep -RnE '__asm__|asm[[:space:]]+volatile' \
        kernel mm fs lib net driver include \
        --include='*.c' --include='*.h' >"$SCEPTER_BUILD/arch-boundary-asm.txt" 2>/dev/null; then
    cat "$SCEPTER_BUILD/arch-boundary-asm.txt" >&2
    fail "inline asm found outside arch/ia32"
fi

# 4. No private asm/ or arch/ia32/ include paths in generic code.
if grep -RnE '#include[[:space:]]*["<](asm/|arch/ia32/)' \
        kernel mm fs lib net driver include \
        --include='*.c' --include='*.h' >"$SCEPTER_BUILD/arch-boundary-inc.txt" 2>/dev/null; then
    cat "$SCEPTER_BUILD/arch-boundary-inc.txt" >&2
    fail "private arch include found in generic code"
fi

# 5. No assembly source under generic directories.
asm_left="$(find kernel mm fs lib net driver include -type f \( -name '*.s' -o -name '*.S' \) -print 2>/dev/null || true)"
if [ -n "$asm_left" ]; then
    printf '%s\n' "$asm_left" >&2
    fail "assembly files remain outside arch/ia32"
fi

if [ "$failed" -ne 0 ]; then
    exit 1
fi
printf '[arch-boundary] PASS: /arch/ia32 split is clean (no inline asm/private includes outside arch)\n'
