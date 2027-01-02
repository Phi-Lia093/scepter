#!/usr/bin/env bash
# Build the runnable image (unless NO_BUILD=1), attach an optional swap disk,
# and start QEMU.  HEADLESS=1 uses a UNIX monitor socket for a graceful quit so
# the serial log is flushed; TIMEOUT=N stops the guest after N seconds.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=tools/lib.sh
. "$SCRIPT_DIR/lib.sh"

HEADLESS="${HEADLESS:-0}"
TIMEOUT="${TIMEOUT:-}"
GDB="${GDB:-0}"
SMP="${SMP:-1}"
MACHINE="${MACHINE:-}"
QEMU_EXTRA_ARGS="${QEMU_EXTRA_ARGS:-}"
NO_BUILD="${NO_BUILD:-0}"
NO_SWAP="${NO_SWAP:-0}"
SERIAL_CONSOLE="${SERIAL_CONSOLE:-0}"
CMDLINE="${CMDLINE:-}"
INITRAMFS="${INITRAMFS:-}"
FORCE_CHS="${FORCE_CHS:-0}"
FORCE_E820="${FORCE_E820:-0}"
FRESH="${FRESH:-0}"
QEMU="${QEMU:-${SCEPTER_QEMU:-qemu-system-i386}}"
SERIAL_LOG="${SERIAL_LOG:-$SCEPTER_BUILD/serial.log}"
RUN_INITRAMFS="${INITRAMFS:-$SCEPTER_BUILD/initramfs.cpio.gz}"

need_cmd "$QEMU" "install QEMU or set QEMU=/path/to/qemu-system-i386"
case "$SMP" in
    ''|*[!0-9]*) die "SMP must be a positive integer (got '$SMP')" ;;
esac
[ "$SMP" -ge 1 ] || die "SMP must be >= 1 (got '$SMP')"

run_cmdline="$CMDLINE"
if [ "$SERIAL_CONSOLE" = "1" ]; then
    run_cmdline="console=ttyS0${run_cmdline:+ $run_cmdline}"
fi

if [ "$NO_BUILD" != "1" ]; then
    need_file "$RUN_INITRAMFS" "run 'make initramfs' first"
    "${MAKE:-make}" --no-print-directory -C "$SCEPTER_ROOT" image \
        "INITRAMFS=$RUN_INITRAMFS" "CMDLINE=$run_cmdline" \
        "FORCE_CHS=$FORCE_CHS" "FORCE_E820=$FORCE_E820" "FRESH=$FRESH"
fi

need_file "$SCEPTER_IMAGE" "run without NO_BUILD=1 first"
use_swap=0
if [ "$NO_SWAP" != "1" ]; then
    use_swap=1
    if [ ! -f "$SCEPTER_BUILD/swapdisk.img" ]; then
        bash "$SCRIPT_DIR/mk_swap.sh" "$SCEPTER_BUILD/swapdisk.img"
    fi
fi

mkdir -p "$SCEPTER_BUILD"
rm -f "$SERIAL_LOG"

qemu_args=(
    -m 128
    -smp "$SMP"
    -drive "file=$SCEPTER_IMAGE,format=raw,if=ide,index=0"
)
if [ -n "$MACHINE" ]; then
    qemu_args+=(-M "$MACHINE")
fi
if [ "$use_swap" -eq 1 ]; then
    qemu_args+=(-drive "file=$SCEPTER_BUILD/swapdisk.img,format=raw,if=ide,index=1")
fi
qemu_args+=(
    -boot c
    -netdev user,id=net0
    -device rtl8139,netdev=net0
    -no-reboot
    -serial "file:$SERIAL_LOG"
)
if [ -n "$QEMU_EXTRA_ARGS" ]; then
    read -r -a qemu_extra <<< "$QEMU_EXTRA_ARGS"
    qemu_args+=("${qemu_extra[@]}")
fi
if [ "$GDB" = "1" ]; then
    qemu_args+=(-s -S)
fi

printf '[scepter] qemu  : %s\n' "$QEMU"
printf '[scepter] smp   : %s%s%s\n' "$SMP" \
    "${MACHINE:+ machine=$MACHINE}" "${QEMU_EXTRA_ARGS:+ extra=$QEMU_EXTRA_ARGS}"
printf '[scepter] serial: %s\n' "$SERIAL_LOG"
printf '[scepter] booting %s with %s\n' "$SCEPTER_IMAGE" "$QEMU"

if [ "$HEADLESS" != "1" ]; then
    qemu_args+=(-monitor none)
    printf '[scepter] close the QEMU window to stop\n'
    printf '[scepter] '
    printf '%q ' "$QEMU" "${qemu_args[@]}"
    printf '\n'
    exec "$QEMU" "${qemu_args[@]}"
fi

need_cmd nc "install netcat-openbsd for graceful headless QEMU shutdown"
sock="$SCEPTER_BUILD/qemu-monitor.sock"
rm -f "$sock"
qemu_args+=(-display none -monitor "unix:$sock,server,nowait")
printf '[scepter] headless mode; timeout=%s s\n' "${TIMEOUT:-none}"
printf '[scepter] '
printf '%q ' "$QEMU" "${qemu_args[@]}"
printf '\n'

"$QEMU" "${qemu_args[@]}" >/dev/null 2>&1 &
qpid=$!

qemu_running() {
    kill -0 "$qpid" 2>/dev/null || return 1
    local state=""
    if [ -r "/proc/$qpid/stat" ]; then
        state="$(awk '{print $3}' "/proc/$qpid/stat" 2>/dev/null || true)"
    fi
    [ "$state" != "Z" ]
}

cleanup_headless() {
    if qemu_running; then
        kill "$qpid" 2>/dev/null || true
        wait "$qpid" 2>/dev/null || true
    fi
}
trap 'cleanup_headless; exit 130' INT TERM

timeout_seconds="${TIMEOUT%%.*}"
case "$timeout_seconds" in
    ''|*[!0-9]*) timeout_seconds=0 ;;
esac
start=$SECONDS
timed_out=0
while qemu_running; do
    if [ "$timeout_seconds" -gt 0 ] &&
        [ $((SECONDS - start)) -ge "$timeout_seconds" ]; then
        timed_out=1
        break
    fi
    sleep 0.2
done

if qemu_running; then
    # Ask QEMU to quit through its monitor instead of killing it, so the
    # chardev backing the serial log flushes its final bytes.
    printf 'quit\n' | nc -U -w 1 "$sock" >/dev/null 2>&1 || true
    for _ in $(seq 1 60); do
        qemu_running || break
        sleep 0.1
    done
    if qemu_running; then
        kill "$qpid" 2>/dev/null || true
    fi
fi
wait "$qpid" 2>/dev/null || true

elapsed=$((SECONDS - start))
if [ "$timed_out" -eq 1 ]; then
    printf '[scepter] QEMU stopped after %ss timeout\n' "$elapsed"
else
    printf '[scepter] QEMU exited after %ss\n' "$elapsed"
fi
if [ -f "$SERIAL_LOG" ]; then
    printf '[scepter] ---- serial log (tail) ----\n'
    tail -n 60 "$SERIAL_LOG" || true
    printf '[scepter] ---- end ----\n'
else
    printf '[scepter] no serial log was produced\n'
fi
