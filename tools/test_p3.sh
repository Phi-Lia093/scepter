#!/usr/bin/env bash
# P3.4: waitqueue/scheduler/timer + signal/delivery-state lock coverage (UP, non-preemptible).
# Extend this script as later P3 subparts add MM/VFS/IPC/driver lock coverage.
#
# Usage: bash tools/test_p3.sh
#        P3_MATRIX=1 bash tools/test_p3.sh
#        P3_DEBUG_MATRIX=1 bash tools/test_p3.sh
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=tools/lib.sh
. "$SCRIPT_DIR/lib.sh"

cd "$SCEPTER_ROOT"
mkdir -p "$SCEPTER_BUILD"
pass=0
step() { printf '[p3] %-54s ... ' "$1"; }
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

build_stress_init() {
    local S="$SCEPTER_SYSROOT"
    need_file "$S/usr/lib/crt1.o" "run 'make musl' first"
    clang --target=i386-linux-musl -march=i486 -O2 -fno-pic -fno-pie \
        -isystem "$S/usr/include" -c tests/user/p3_stress.c \
        -o "$SCEPTER_BUILD/p3-stress.o"
    clang --target=i386-linux-musl -march=i486 -O2 -nostdlib -no-pie -fuse-ld=lld \
        -Wl,-e,_start -Wl,--dynamic-linker,/lib/ld-musl-i386.so.1 \
        "$S/usr/lib/crt1.o" "$S/usr/lib/crti.o" "$SCEPTER_BUILD/p3-stress.o" \
        -L "$S/usr/lib" -lc -lcompiler_rt "$S/usr/lib/crtn.o" \
        -o "$SCEPTER_BUILD/p3-stress"
    bash tools/build_initramfs.sh --init "$SCEPTER_BUILD/p3-stress" \
        --output "$SCEPTER_BUILD/initramfs-p3.cpio.gz" --config chroot=no \
        >"$SCEPTER_BUILD/p3-initrd.log" 2>&1
    make --no-print-directory image INITRAMFS="$SCEPTER_BUILD/initramfs-p3.cpio.gz" \
        CMDLINE=console=ttyS0 >"$SCEPTER_BUILD/p3-stress-image.log" 2>&1
}

boot_stress() {
    local serial=$1 log=$2
    rm -f "$serial"
    if ! env NO_BUILD=1 HEADLESS=1 TIMEOUT="${P3_STRESS_TIMEOUT:-45}" \
            NO_SWAP=1 SERIAL_CONSOLE=1 CMDLINE=console=ttyS0 SERIAL_LOG="$serial" \
            bash tools/run.sh >"$log" 2>&1; then
        tail -n 80 "$log" >&2
        fail "stress boot command failed"
    fi
    grep -aq 'P3STRESS BEGIN' "$serial" || { tail -n 80 "$serial" >&2; fail "stress begin marker missing"; }
    grep -aq 'P3STRESS PASS' "$serial" || { tail -n 80 "$serial" >&2; fail "stress FAIL marker missing"; }
    if grep -aq 'P3STRESS FAIL' "$serial"; then fail "user stress reported failures"; fi
    if grep -aiq 'Kernel panic\|triple fault' "$serial"; then fail "panic in stress boot"; fi
    grep -aq '\[KERNEL\] Initialization complete' "$serial" || fail "boot marker missing";
    check_no_lock_warnings "$serial"
}

step "config: P3 defaults unchanged; SMP/PREEMPT still gated"
make --no-print-directory config >"$SCEPTER_BUILD/p3-config.txt"
for want in 'ARCH=ia32' 'CONFIG_SMP=0' 'CONFIG_PREEMPT=none' 'CONFIG_DEBUG_LOCKS=0'; do
    grep -qx "$want" "$SCEPTER_BUILD/p3-config.txt" || fail "missing config $want"
done
for args in 'CONFIG_SMP=1' 'CONFIG_PREEMPT=full' 'CONFIG_SMP_BRINGUP_BKL=1'; do
    # shellcheck disable=SC2086
    if make --no-print-directory config $args >/dev/null 2>&1; then
        fail "config unexpectedly accepted: $args"
    fi
done
ok

step "architecture boundary check"
if ! bash tools/check_arch_boundary.sh >"$SCEPTER_BUILD/p3-boundary.log" 2>&1; then
    cat "$SCEPTER_BUILD/p3-boundary.log" >&2
    fail "arch boundary check failed"
fi
grep -q '\[arch-boundary\] PASS' "$SCEPTER_BUILD/p3-boundary.log" || fail "boundary PASS missing"
ok

step "default clean build + default image/validate"
if ! make --no-print-directory -B -j4 kernel >"$SCEPTER_BUILD/p3-build.log" 2>&1 ||
    ! make --no-print-directory initramfs >"$SCEPTER_BUILD/p3-image.log" 2>&1 ||
    ! make --no-print-directory image INITRAMFS="$SCEPTER_BUILD/initramfs.cpio.gz" \
        CMDLINE=console=ttyS0 >>"$SCEPTER_BUILD/p3-image.log" 2>&1; then
    tail -n 100 "$SCEPTER_BUILD/p3-build.log" >&2 || true
    fail "default build failed"
fi
bash tools/validate_image.sh scepter.img >"$SCEPTER_BUILD/p3-validate.log" 2>&1 || {
    cat "$SCEPTER_BUILD/p3-validate.log" >&2
    fail "image validation failed"
}
ok

step "build P3 user stress init + custom initramfs"
if ! build_stress_init; then
    tail -n 80 "$SCEPTER_BUILD/p3-initrd.log" >&2 || true
    fail "P3 stress initramfs build failed"
fi
ok

step "default boot + P3 stress: wait/pipe/signal/ITIMER/kill/RT/frame"
boot_stress "$SCEPTER_BUILD/p3-stress-serial.log" "$SCEPTER_BUILD/p3-stress-run.log"
grep -aq '\[CONC\] selftest PASS' "$SCEPTER_BUILD/p3-stress-serial.log" || fail "concurrency selftest missing"
ok

if [ "${P3_MATRIX:-0}" = "1" ]; then
    step "default model matrix"
    if ! env NO_BUILD=1 TIMEOUT="${P3_MATRIX_TIMEOUT:-25}" \
            bash tools/run_matrix.sh >"$SCEPTER_BUILD/p3-matrix.log" 2>&1; then
        tail -n 100 "$SCEPTER_BUILD/p3-matrix.log" >&2
        fail "default matrix failed"
    fi
    grep -q '\[matrix\].*-> PASS' "$SCEPTER_BUILD/p3-matrix.log" || fail "matrix PASS missing"
    for m in 486 pentium pentium3 qemu32 max; do
        check_no_lock_warnings "$SCEPTER_BUILD/matrix-$m.log"
    done
    ok
fi

step "DEBUG_LOCKS build + stress boot (lockdep waitqueue/sched checks)"
if ! make --no-print-directory -B -j4 kernel CONFIG_DEBUG_LOCKS=1 >"$SCEPTER_BUILD/p3-dbg-build.log" 2>&1 ||
    ! make --no-print-directory initramfs >"$SCEPTER_BUILD/p3-dbg-image.log" 2>&1; then
    tail -n 100 "$SCEPTER_BUILD/p3-dbg-build.log" >&2 || true
    fail "DEBUG_LOCKS build failed"
fi
if ! build_stress_init; then
    tail -n 80 "$SCEPTER_BUILD/p3-initrd.log" >&2 || true
    fail "DEBUG_LOCKS stress image build failed"
fi
boot_stress "$SCEPTER_BUILD/p3-stress-debug-serial.log" "$SCEPTER_BUILD/p3-stress-debug-run.log"
grep -aq '\[LOCKDEP\] order selftest PASS' "$SCEPTER_BUILD/p3-stress-debug-serial.log" || fail "lockdep selftest missing"
grep -aq '\[CONC\] selftest PASS' "$SCEPTER_BUILD/p3-stress-debug-serial.log" || fail "debug concurrency selftest missing"
ok

if [ "${P3_DEBUG_MATRIX:-0}" = "1" ]; then
    step "DEBUG_LOCKS model matrix"
    if ! env NO_BUILD=1 TIMEOUT="${P3_MATRIX_TIMEOUT:-25}" \
            bash tools/run_matrix.sh >"$SCEPTER_BUILD/p3-debug-matrix.log" 2>&1; then
        tail -n 100 "$SCEPTER_BUILD/p3-debug-matrix.log" >&2
        fail "DEBUG_LOCKS matrix failed"
    fi
    grep -q '\[matrix\].*-> PASS' "$SCEPTER_BUILD/p3-debug-matrix.log" || fail "debug matrix PASS missing"
    for m in 486 pentium pentium3 qemu32 max; do
        check_no_lock_warnings "$SCEPTER_BUILD/matrix-$m.log"
    done
    ok
fi

step "restore default-config kernel/default initramfs/image"
if ! make --no-print-directory -B -j4 kernel >"$SCEPTER_BUILD/p3-restore-build.log" 2>&1 ||
    ! make --no-print-directory initramfs >"$SCEPTER_BUILD/p3-restore-image.log" 2>&1 ||
    ! make --no-print-directory image INITRAMFS="$SCEPTER_BUILD/initramfs.cpio.gz" \
        CMDLINE=console=ttyS0 >>"$SCEPTER_BUILD/p3-restore-image.log" 2>&1; then
    tail -n 80 "$SCEPTER_BUILD/p3-restore-build.log" >&2 || true
    fail "restore default build failed"
fi
ok

{
    echo "part=P3.4"
    echo "git_rev=$(git rev-parse HEAD)"
    echo "date_utc=$(date -u +%Y-%m-%dT%H:%M:%SZ)"
    echo "kernel_sha256=$(sha256sum "$SCEPTER_BUILD/kernel/kernel.elf" | awk '{print $1}')"
    echo "image_sha256=$(sha256sum "$SCEPTER_IMAGE" | awk '{print $1}')"
    echo "stress_init_sha256=$(sha256sum "$SCEPTER_BUILD/p3-stress" | awk '{print $1}')"
    echo "matrix=${P3_MATRIX:-0}"
    echo "debug_matrix=${P3_DEBUG_MATRIX:-0}"
} >"$SCEPTER_BUILD/p3-baseline.txt"

printf '[p3] PASS (%d checks); baseline: %s\n' "$pass" "$SCEPTER_BUILD/p3-baseline.txt"
