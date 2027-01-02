#!/usr/bin/env bash
# P1: mechanical /arch/ia32 split verification.
#
# Usage: bash tools/test_p1.sh
#        P1_MATRIX=1 bash tools/test_p1.sh    # also run the model matrix
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=tools/lib.sh
. "$SCRIPT_DIR/lib.sh"

cd "$SCEPTER_ROOT"
mkdir -p "$SCEPTER_BUILD"
pass=0
step() { printf '[p1] %-50s ... ' "$1"; }
ok() { printf 'ok\n'; pass=$((pass + 1)); }
fail() { printf 'FAIL\n'; die "$1"; }

step "default P0 config remains unchanged"
config="$SCEPTER_BUILD/p1-config.txt"
make --no-print-directory config >"$config"
for want in 'ARCH=ia32' 'CONFIG_SMP=0' 'CONFIG_NR_CPUS=8' 'CONFIG_PREEMPT=none'; do
    grep -qx "$want" "$config" || fail "config changed: missing $want"
done
grep -q '^ARCH_DIR=.*/arch/ia32$' "$config" || fail "ARCH_DIR not set to arch/ia32"
ok

step "architecture boundary check"
if ! bash tools/check_arch_boundary.sh >"$SCEPTER_BUILD/p1-boundary.log" 2>&1; then
    cat "$SCEPTER_BUILD/p1-boundary.log" >&2
    fail "arch boundary check failed"
fi
grep -q '\[arch-boundary\] PASS' "$SCEPTER_BUILD/p1-boundary.log" || fail "boundary PASS marker missing"
ok

step "clean kernel rebuild from arch/ia32 sources"
if ! make --no-print-directory -B kernel >"$SCEPTER_BUILD/p1-build.log" 2>&1; then
    tail -n 100 "$SCEPTER_BUILD/p1-build.log" >&2
    fail "kernel build failed"
fi
need_file "$SCEPTER_BUILD/kernel/kernel.elf"
need_file "$SCEPTER_ROOT/boot/kernel.elf"
grep -q 'arch/ia32/cpu/cpu.c' "$SCEPTER_BUILD/p1-build.log" || fail "arch source was not rebuilt"
ok

step "clean bootloader rebuild from arch/ia32/boot"
if ! make --no-print-directory -B bootloader >"$SCEPTER_BUILD/p1-boot.log" 2>&1; then
    tail -n 80 "$SCEPTER_BUILD/p1-boot.log" >&2
    fail "bootloader build failed"
fi
need_file "$SCEPTER_BUILD/boot/stage1.bin"
need_file "$SCEPTER_BUILD/boot/stage2.bin"
grep -q 'arch/ia32/boot/stage2.c' "$SCEPTER_BUILD/p1-boot.log" || fail "arch boot source was not rebuilt"
ok

step "kernel test modules rebuild against P1 headers"
if ! make --no-print-directory -B -j4 kmods >"$SCEPTER_BUILD/p1-kmods.log" 2>&1; then
    tail -n 100 "$SCEPTER_BUILD/p1-kmods.log" >&2
    fail "kmods build failed"
fi
ok

step "initramfs + disk image build"
if ! make --no-print-directory initramfs >"$SCEPTER_BUILD/p1-image.log" 2>&1 ||
    ! make --no-print-directory image INITRAMFS="$SCEPTER_BUILD/initramfs.cpio.gz" \
        CMDLINE=console=ttyS0 >>"$SCEPTER_BUILD/p1-image.log" 2>&1; then
    tail -n 100 "$SCEPTER_BUILD/p1-image.log" >&2
    fail "image build failed"
fi
ok

step "image structural validation"
if ! bash tools/validate_image.sh scepter.img >"$SCEPTER_BUILD/p1-validate.log" 2>&1; then
    cat "$SCEPTER_BUILD/p1-validate.log" >&2
    fail "image validation failed"
fi
grep -q '\[validate\] PASS' "$SCEPTER_BUILD/p1-validate.log" || fail "validate PASS marker missing"
ok

step "headless UP boot smoke (arch-built kernel + bootloader)"
serial="$SCEPTER_BUILD/p1-serial.log"
rm -f "$serial"
if ! env NO_BUILD=1 HEADLESS=1 TIMEOUT="${P1_BOOT_TIMEOUT:-12}" \
        NO_SWAP=1 SERIAL_CONSOLE=1 CMDLINE=console=ttyS0 \
        SERIAL_LOG="$serial" bash tools/run.sh >"$SCEPTER_BUILD/p1-run.log" 2>&1; then
    tail -n 80 "$SCEPTER_BUILD/p1-run.log" >&2
    fail "headless boot command failed"
fi
need_file "$serial"
grep -q '\[KERNEL\] Initialization complete' "$serial" || {
    tail -n 80 "$serial" >&2 || true
    fail "boot marker missing"
}
if grep -Eqi 'Kernel panic|triple fault|\[PANIC\]|\[SYSCALL\] Unknown syscall' "$serial"; then
    tail -n 100 "$serial" >&2
    fail "panic/unknown-syscall marker in boot log"
fi
ok

if [ "${P1_MATRIX:-0}" = "1" ]; then
    step "model matrix (486/pentium/pentium3/qemu32/max)"
    if ! env NO_BUILD=1 TIMEOUT="${P1_MATRIX_TIMEOUT:-25}" \
            bash tools/run_matrix.sh >"$SCEPTER_BUILD/p1-matrix.log" 2>&1; then
        tail -n 100 "$SCEPTER_BUILD/p1-matrix.log" >&2
        fail "matrix failed (see build/p1-matrix.log)"
    fi
    grep -q '\[matrix\].*-> PASS' "$SCEPTER_BUILD/p1-matrix.log" || fail "matrix marker missing"
    ok
fi

{
    echo "part=P1"
    echo "git_rev=$(git rev-parse HEAD)"
    echo "date_utc=$(date -u +%Y-%m-%dT%H:%M:%SZ)"
    echo "kernel_sha256=$(sha256sum "$SCEPTER_BUILD/kernel/kernel.elf" | awk '{print $1}')"
    echo "image_sha256=$(sha256sum "$SCEPTER_IMAGE" | awk '{print $1}')"
    echo "matrix=${P1_MATRIX:-0}"
    cat "$config"
} >"$SCEPTER_BUILD/p1-baseline.txt"

printf '[p1] PASS (%d checks); baseline: %s\n' "$pass" "$SCEPTER_BUILD/p1-baseline.txt"
