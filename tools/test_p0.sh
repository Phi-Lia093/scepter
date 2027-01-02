#!/usr/bin/env bash
# P0: configuration scaffolding + baseline build/image/boot verification.
#
# Usage: bash tools/test_p0.sh
#        P0_MATRIX=1 bash tools/test_p0.sh   # also run the model matrix
#
# The test proves that the default configuration is still the single-CPU,
# non-preemptible kernel and that reserved non-default flags fail early.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=tools/lib.sh
. "$SCRIPT_DIR/lib.sh"

cd "$SCEPTER_ROOT"
mkdir -p "$SCEPTER_BUILD"
pass=0
step() { printf '[p0] %-46s ... ' "$1"; }
ok() { printf 'ok\n'; pass=$((pass + 1)); }
fail() { printf 'FAIL\n'; die "$1"; }

step "default config values"
config="$SCEPTER_BUILD/p0-config.txt"
make --no-print-directory config >"$config"
for want in \
    'ARCH=ia32' \
    'CONFIG_SMP=0' \
    'CONFIG_NR_CPUS=8' \
    'CONFIG_PREEMPT=none' \
    'CONFIG_DEBUG_LOCKS=0' \
    'CONFIG_SMP_BRINGUP_BKL=0' \
    'QEMU_SMP=1'; do
    grep -qx "$want" "$config" || fail "missing config value: $want"
done
ok

step "reserved non-default flags fail early"
for args in \
    'ARCH=arm' \
    'CONFIG_SMP=1' \
    'CONFIG_NR_CPUS=5' \
    'CONFIG_PREEMPT=full' \
    'CONFIG_PREEMPT=voluntary' \
    'CONFIG_DEBUG_LOCKS=1' \
    'CONFIG_SMP_BRINGUP_BKL=1' \
    'QEMU_SMP=0'; do
    # shellcheck disable=SC2086
    if make --no-print-directory config $args >/dev/null 2>&1; then
        fail "config unexpectedly accepted: $args"
    fi
done
ok

step "clean kernel rebuild with CONFIG_DEFINES"
if ! make --no-print-directory -B kernel >"$SCEPTER_BUILD/p0-build.log" 2>&1; then
    tail -n 80 "$SCEPTER_BUILD/p0-build.log" >&2
    fail "kernel build failed"
fi
need_file "$SCEPTER_BUILD/kernel/kernel.elf"
need_file "$SCEPTER_ROOT/boot/kernel.elf"
ok

step "initramfs + image build"
if ! make --no-print-directory initramfs >"$SCEPTER_BUILD/p0-image.log" 2>&1 ||
    ! make --no-print-directory image INITRAMFS="$SCEPTER_BUILD/initramfs.cpio.gz" \
        CMDLINE=console=ttyS0 >>"$SCEPTER_BUILD/p0-image.log" 2>&1; then
    tail -n 80 "$SCEPTER_BUILD/p0-image.log" >&2
    fail "image build failed"
fi
ok

step "image structural validation"
if ! bash tools/validate_image.sh scepter.img >"$SCEPTER_BUILD/p0-validate.log" 2>&1; then
    cat "$SCEPTER_BUILD/p0-validate.log" >&2
    fail "image validation failed"
fi
grep -q '\[validate\] PASS' "$SCEPTER_BUILD/p0-validate.log" || fail "validate marker missing"
ok

step "headless UP boot smoke"
serial="$SCEPTER_BUILD/p0-serial.log"
rm -f "$serial"
if ! env NO_BUILD=1 HEADLESS=1 TIMEOUT="${P0_BOOT_TIMEOUT:-12}" \
        NO_SWAP=1 SERIAL_CONSOLE=1 CMDLINE=console=ttyS0 \
        SERIAL_LOG="$serial" bash tools/run.sh >"$SCEPTER_BUILD/p0-run.log" 2>&1; then
    tail -n 60 "$SCEPTER_BUILD/p0-run.log" >&2
    fail "headless boot command failed"
fi
need_file "$serial"
grep -q '\[KERNEL\] Initialization complete' "$serial" || {
    tail -n 60 "$serial" >&2 || true
    fail "boot marker missing from serial log"
}
if grep -Eqi 'Kernel panic|triple fault|\[PANIC\]|\[SYSCALL\] Unknown syscall' "$serial"; then
    tail -n 80 "$serial" >&2
    fail "panic/unknown-syscall marker in boot log"
fi
ok

if [ "${P0_MATRIX:-0}" = "1" ]; then
    step "model matrix (486/pentium/pentium3/qemu32/max)"
    if ! env NO_BUILD=1 TIMEOUT="${P0_MATRIX_TIMEOUT:-25}" \
            bash tools/run_matrix.sh >"$SCEPTER_BUILD/p0-matrix.log" 2>&1; then
        tail -n 80 "$SCEPTER_BUILD/p0-matrix.log" >&2
        fail "matrix failed (see build/p0-matrix.log)"
    fi
    grep -q '\[matrix\].*-> PASS' "$SCEPTER_BUILD/p0-matrix.log" || fail "matrix output missing"
    ok
fi

{
    echo "part=P0"
    echo "git_rev=$(git rev-parse HEAD)"
    echo "date_utc=$(date -u +%Y-%m-%dT%H:%M:%SZ)"
    echo "kernel_sha256=$(sha256sum "$SCEPTER_BUILD/kernel/kernel.elf" | awk '{print $1}')"
    echo "image_sha256=$(sha256sum "$SCEPTER_IMAGE" | awk '{print $1}')"
    echo "matrix=${P0_MATRIX:-0}"
    echo "config:"
    cat "$config"
} >"$SCEPTER_BUILD/p0-baseline.txt"

printf '[p0] PASS (%d checks); baseline: %s\n' "$pass" "$SCEPTER_BUILD/p0-baseline.txt"
