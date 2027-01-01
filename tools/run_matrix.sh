#!/usr/bin/env bash
# Run the maximum-feature initramfs + disk-root + swap kernel test matrix.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=tools/lib.sh
. "$SCRIPT_DIR/lib.sh"

QEMU="${QEMU:-${SCEPTER_QEMU:-qemu-system-i386}}"
TIMEOUT="${TIMEOUT:-25}"
NO_BUILD="${NO_BUILD:-0}"
MODELS="${MODELS:-486 pentium pentium3 qemu32 max}"
BUILD="$SCEPTER_BUILD"
need_cmd "$QEMU"
need_file "$BUILD/musl-root/init" "run 'make userland' first"
need_file "$BUILD/busybox.links" "run 'make busybox' first"

if [ ! -f "$BUILD/swapdisk.img" ]; then
    bash "$SCRIPT_DIR/mk_swap.sh" "$BUILD/swapdisk.img"
fi

matrix_initrd="$BUILD/initramfs-matrix.cpio.gz"
matrix_config="chroot=yes
insmod=/lib/modules/ksmoke.kmod
insmod=/lib/modules/memsmoke.kmod
insmod=/lib/modules/mmstress.kmod
insmod=/lib/modules/mmtest.kmod
rmmod=ksmoke
rmmod=memsmoke
rmmod=mmstress
rmmod=mmtest"
bash "$SCRIPT_DIR/build_initramfs.sh" --root "$BUILD/musl-root" \
    --output "$matrix_initrd" --config "$matrix_config" --with-modules

# Disk root whose /etc/rc exercises swap before Power off.
mroot="$BUILD/matrix-root"
rm -rf "$mroot"
cp -a "$BUILD/musl-root" "$mroot"
mkdir -p "$mroot/etc"
cat >"$mroot/etc/rc" <<'EOF'
echo MATRIX-START
swapon /dev/hdb1
echo SWAP-ON $?
swapoff /dev/hdb1
echo SWAP-OFF $?
echo MATRIX-DONE
poweroff
EOF
chmod 644 "$mroot/etc/rc"

parts="$BUILD/matrix-parts"
failed=0
for model in $MODELS; do
    img="$BUILD/matrix-$model.img"
    log="$BUILD/matrix-$model.log"
    rm -f "$img" "$log"
    env KERNEL="$BUILD/kernel/kernel.elf" \
        STAGE1="$BUILD/boot/stage1.bin" STAGE2="$BUILD/boot/stage2.bin" \
        USERLAND_ROOT="$mroot" BUSYBOX_LINKS="$BUILD/busybox.links" \
        PARTS_DIR="$parts" CMDLINE="console=ttyS0" INITRAMFS="$matrix_initrd" \
        BOOT_FLAGS=0 bash "$SCRIPT_DIR/mk_parts.sh" >/dev/null
    bash "$SCRIPT_DIR/assemble_image.sh" "$img" "$parts" >/dev/null

    timeout --signal=TERM --kill-after=5 "${TIMEOUT}s" "$QEMU" \
        -m 128 -cpu "$model" \
        -drive "file=$img,format=raw,if=ide,index=0" \
        -drive "file=$BUILD/swapdisk.img,format=raw,if=ide,index=1" \
        -boot c -display none -serial "file:$log" -monitor none -no-reboot \
        >/dev/null 2>&1 || true

    if [ -f "$log" ] && grep -q 'MATRIX-DONE' "$log" &&
        ! grep -q 'Kernel panic' "$log"; then
        printf '[matrix] %-10s -> PASS (%s)\n' "$model" "$log"
    else
        printf '[matrix] %-10s -> FAIL (%s)\n' "$model" "$log"
        failed=1
    fi
done
exit "$failed"
