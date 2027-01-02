#!/usr/bin/env bash
# P2: concurrency foundation + lock coverage (UP, still non-preemptible).
#
# Usage: bash tools/test_p2.sh
#        P2_MATRIX=1 bash tools/test_p2.sh          # default-config model matrix
#        P2_DEBUG_MATRIX=1 bash tools/test_p2.sh    # lockdep matrix on debug build
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=tools/lib.sh
. "$SCRIPT_DIR/lib.sh"

cd "$SCEPTER_ROOT"
mkdir -p "$SCEPTER_BUILD"
pass=0
step() { printf '[p2] %-52s ... ' "$1"; }
ok() { printf 'ok\n'; pass=$((pass + 1)); }
fail() { printf 'FAIL\n'; die "$1"; }

check_no_lock_warnings() {
    local log=$1
    local bad
    bad="$(grep -aE '\[LOCKDEP\]|\[ATOMIC\]' "$log" | grep -v -e 'order selftest PASS' -e 'disabled (CONFIG_DEBUG_LOCKS=0)' || true)"
    if [ -n "$bad" ]; then
        printf '%s\n' "$bad" >&2
        fail "lockdep/atomic warnings in $log"
    fi
    if grep -aq '\[CONC\] selftest FAIL' "$log"; then
        fail "concurrency selftest FAIL in $log"
    fi
}

step "config: P2 defaults, DEBUG_LOCKS accepted, SMP/PREEMPT still gated"
make --no-print-directory config >"$SCEPTER_BUILD/p2-config.txt"
for want in 'ARCH=ia32' 'CONFIG_SMP=0' 'CONFIG_PREEMPT=none' 'CONFIG_DEBUG_LOCKS=0'; do
    grep -qx "$want" "$SCEPTER_BUILD/p2-config.txt" || fail "missing config $want"
done
make --no-print-directory config CONFIG_DEBUG_LOCKS=1 >"$SCEPTER_BUILD/p2-config-debug.txt"
grep -qx 'CONFIG_DEBUG_LOCKS=1' "$SCEPTER_BUILD/p2-config-debug.txt" || fail "DEBUG_LOCKS=1 not accepted"
for args in 'CONFIG_SMP=1' 'CONFIG_PREEMPT=full' 'CONFIG_SMP_BRINGUP_BKL=1'; do
    # shellcheck disable=SC2086
    if make --no-print-directory config $args >/dev/null 2>&1; then
        fail "config unexpectedly accepted: $args"
    fi
done
ok

step "architecture boundary check"
if ! bash tools/check_arch_boundary.sh >"$SCEPTER_BUILD/p2-boundary.log" 2>&1; then
    cat "$SCEPTER_BUILD/p2-boundary.log" >&2
    fail "arch boundary check failed"
fi
grep -q '\[arch-boundary\] PASS' "$SCEPTER_BUILD/p2-boundary.log" || fail "boundary PASS missing"
ok

step "default clean kernel/host build + initramfs/image"
if ! make --no-print-directory -B kernel >"$SCEPTER_BUILD/p2-build.log" 2>&1 ||
    ! make --no-print-directory initramfs >"$SCEPTER_BUILD/p2-image.log" 2>&1 ||
    ! make --no-print-directory image INITRAMFS="$SCEPTER_BUILD/initramfs.cpio.gz" \
        CMDLINE=console=ttyS0 >>"$SCEPTER_BUILD/p2-image.log" 2>&1; then
    tail -n 100 "$SCEPTER_BUILD/p2-build.log" >&2 || true
    tail -n 100 "$SCEPTER_BUILD/p2-image.log" >&2 || true
    fail "default build failed"
fi
bash tools/validate_image.sh scepter.img >"$SCEPTER_BUILD/p2-validate.log" 2>&1 || {
    cat "$SCEPTER_BUILD/p2-validate.log" >&2
    fail "image validation failed"
}
ok

step "default boot: selftest PASS, no lockdep/atomic warnings"
serial="$SCEPTER_BUILD/p2-serial.log"
rm -f "$serial"
if ! env NO_BUILD=1 HEADLESS=1 TIMEOUT="${P2_BOOT_TIMEOUT:-12}" \
        NO_SWAP=1 SERIAL_CONSOLE=1 CMDLINE=console=ttyS0 SERIAL_LOG="$serial" \
        bash tools/run.sh >"$SCEPTER_BUILD/p2-run.log" 2>&1; then
    tail -n 80 "$SCEPTER_BUILD/p2-run.log" >&2
    fail "default boot command failed"
fi
grep -aq '\[KERNEL\] Initialization complete' "$serial" || { tail -n 80 "$serial" >&2; fail "boot marker missing"; }
grep -aq '\[CONC\] selftest PASS' "$serial" || { tail -n 80 "$serial" >&2; fail "concurrency selftest PASS missing"; }
check_no_lock_warnings "$serial"
if grep -aiq 'Kernel panic\|triple fault' "$serial"; then fail "panic in default boot"; fi
ok

if [ "${P2_MATRIX:-0}" = "1" ]; then
    step "default model matrix (486/pentium/pentium3/qemu32/max)"
    if ! env NO_BUILD=1 TIMEOUT="${P2_MATRIX_TIMEOUT:-25}" \
            bash tools/run_matrix.sh >"$SCEPTER_BUILD/p2-matrix.log" 2>&1; then
        tail -n 100 "$SCEPTER_BUILD/p2-matrix.log" >&2
        fail "default matrix failed"
    fi
    grep -q '\[matrix\].*-> PASS' "$SCEPTER_BUILD/p2-matrix.log" || fail "matrix PASS missing"
    for m in 486 pentium pentium3 qemu32 max; do
        check_no_lock_warnings "$SCEPTER_BUILD/matrix-$m.log"
    done
    ok
fi

step "DEBUG_LOCKS kernel build + image"
if ! make --no-print-directory -B -j4 kernel CONFIG_DEBUG_LOCKS=1 >"$SCEPTER_BUILD/p2-dbg-build.log" 2>&1 ||
    ! make --no-print-directory initramfs >"$SCEPTER_BUILD/p2-dbg-image.log" 2>&1 ||
    ! make --no-print-directory image INITRAMFS="$SCEPTER_BUILD/initramfs.cpio.gz" \
        CMDLINE=console=ttyS0 >>"$SCEPTER_BUILD/p2-dbg-image.log" 2>&1; then
    tail -n 100 "$SCEPTER_BUILD/p2-dbg-build.log" >&2 || true
    tail -n 100 "$SCEPTER_BUILD/p2-dbg-image.log" >&2 || true
    fail "DEBUG_LOCKS build failed"
fi
ok

step "DEBUG_LOCKS boot: lockdep selftest PASS, no lock violations"
dbg_serial="$SCEPTER_BUILD/p2-debug-serial.log"
rm -f "$dbg_serial"
if ! env NO_BUILD=1 HEADLESS=1 TIMEOUT="${P2_BOOT_TIMEOUT:-12}" \
        NO_SWAP=1 SERIAL_CONSOLE=1 CMDLINE=console=ttyS0 SERIAL_LOG="$dbg_serial" \
        bash tools/run.sh >"$SCEPTER_BUILD/p2-debug-run.log" 2>&1; then
    tail -n 80 "$SCEPTER_BUILD/p2-debug-run.log" >&2
    fail "DEBUG_LOCKS boot command failed"
fi
grep -aq '\[KERNEL\] Initialization complete' "$dbg_serial" || { tail -n 80 "$dbg_serial" >&2; fail "debug boot marker missing"; }
grep -aq '\[LOCKDEP\] order selftest PASS' "$dbg_serial" || { tail -n 80 "$dbg_serial" >&2; fail "lockdep selftest missing"; }
grep -aq '\[CONC\] selftest PASS' "$dbg_serial" || { tail -n 80 "$dbg_serial" >&2; fail "debug concurrency selftest missing"; }
check_no_lock_warnings "$dbg_serial"
if grep -aiq 'Kernel panic\|triple fault' "$dbg_serial"; then fail "panic in DEBUG_LOCKS boot"; fi
ok

if [ "${P2_DEBUG_MATRIX:-0}" = "1" ]; then
    step "DEBUG_LOCKS model matrix (lockdep stress)"
    if ! env NO_BUILD=1 TIMEOUT="${P2_MATRIX_TIMEOUT:-25}" \
            bash tools/run_matrix.sh >"$SCEPTER_BUILD/p2-debug-matrix.log" 2>&1; then
        tail -n 100 "$SCEPTER_BUILD/p2-debug-matrix.log" >&2
        fail "DEBUG_LOCKS matrix failed"
    fi
    grep -q '\[matrix\].*-> PASS' "$SCEPTER_BUILD/p2-debug-matrix.log" || fail "debug matrix marker missing"
    for m in 486 pentium pentium3 qemu32 max; do
        check_no_lock_warnings "$SCEPTER_BUILD/matrix-$m.log"
    done
    ok
fi

step "restore default-config kernel/image"
if ! make --no-print-directory -B kernel >"$SCEPTER_BUILD/p2-restore-build.log" 2>&1 ||
    ! make --no-print-directory initramfs >"$SCEPTER_BUILD/p2-restore-image.log" 2>&1 ||
    ! make --no-print-directory image INITRAMFS="$SCEPTER_BUILD/initramfs.cpio.gz" \
        CMDLINE=console=ttyS0 >>"$SCEPTER_BUILD/p2-restore-image.log" 2>&1; then
    tail -n 80 "$SCEPTER_BUILD/p2-restore-build.log" >&2 || true
    fail "restore default build failed"
fi
ok

{
    echo "part=P2"
    echo "git_rev=$(git rev-parse HEAD)"
    echo "date_utc=$(date -u +%Y-%m-%dT%H:%M:%SZ)"
    echo "kernel_sha256=$(sha256sum "$SCEPTER_BUILD/kernel/kernel.elf" | awk '{print $1}')"
    echo "image_sha256=$(sha256sum "$SCEPTER_IMAGE" | awk '{print $1}')"
    echo "matrix=${P2_MATRIX:-0}"
    echo "debug_matrix=${P2_DEBUG_MATRIX:-0}"
} >"$SCEPTER_BUILD/p2-baseline.txt"

printf '[p2] PASS (%d checks); baseline: %s\n' "$pass" "$SCEPTER_BUILD/p2-baseline.txt"
