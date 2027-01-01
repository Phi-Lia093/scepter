#!/usr/bin/env bash
# Create the ext2 root partition from build/musl-root, materialising the
# BusyBox applet symlinks from build/busybox.links and applying the special
# ownership/modes expected by login, su, sudo and the shadow database.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=tools/lib.sh
. "$SCRIPT_DIR/lib.sh"

OUT=${1:-"$SCEPTER_BUILD/parts/rootpart.ext2"}
ROOT=${2:-"$SCEPTER_BUILD/musl-root"}
LINKS=${3:-"$SCEPTER_BUILD/busybox.links"}

need_cmd mke2fs
need_cmd debugfs
need_cmd fakeroot "install fakeroot so populated inodes are root-owned"
need_file "$ROOT/init"
need_file "$LINKS"

STAGE="$SCEPTER_BUILD/rootfs-stage"
rm -rf "$STAGE"
mkdir -p "$STAGE"
cp -a "$ROOT/." "$STAGE/"
rm -f "$STAGE/.scepter-built"

# Seed the standard root skeleton.  init creates some of these at runtime, but
# directories created only after the root inode has been read by ext2 may not
# show up in a later readdir("/"), even though the VFS can still resolve them.
# Having the mount points on disk from the start keeps ls / consistent.
for dir in bin sbin usr usr/bin usr/sbin dev proc tmp etc boot root mnt home home/user; do
    mkdir -p "$STAGE/$dir"
    if [ "$dir" = tmp ]; then
        chmod 1777 "$STAGE/$dir"
    else
        chmod 755 "$STAGE/$dir"
    fi
done

# BusyBox applets are kept as a manifest during the build.  Materialise them
# here as absolute symlinks, matching the image the kernel expects.
nlinks=0
while IFS= read -r line || [ -n "$line" ]; do
    line="${line%$'\r'}"
    case "$line" in
        /*) ;;
        *) continue ;;
    esac
    [ "$line" = "/bin/busybox" ] && continue
    rel="${line#/}"
    if [ -e "$STAGE/$rel" ] || [ -L "$STAGE/$rel" ]; then
        continue
    fi
    mkdir -p "$STAGE/$(dirname "$rel")"
    ln -s /bin/busybox "$STAGE/$rel"
    nlinks=$((nlinks + 1))
done <"$LINKS"

# Permissions that cannot be represented by the manifest alone.
[ -f "$STAGE/bin/su" ] && chmod 4755 "$STAGE/bin/su"
[ -f "$STAGE/bin/sudo" ] && chmod 4755 "$STAGE/bin/sudo"
[ -f "$STAGE/etc/shadow" ] && chmod 600 "$STAGE/etc/shadow"
[ -f "$STAGE/etc/sudoers" ] && chmod 440 "$STAGE/etc/sudoers"

mkdir -p "$(dirname "$OUT")"
rm -f "$OUT"
truncate -s "$SCEPTER_PART2_BYTES" "$OUT"

# Keep the feature set within what fs/ext2/ext2_super.c accepts: ext2, 4 KiB
# blocks, 128-byte inodes and FILETYPE entries.  Disable ext3/ext4-era
# defaults that are unnecessary for this image.
fakeroot mke2fs -q -F -t ext2 -b 4096 -I 128 -N 4096 -m 0 \
    -U 5ceb7e72-5c17-4a99-9a52-5c0e7a6c2a11 -L ScepterRoot \
    -O filetype,^resize_inode,^dir_index,^has_journal,^extent,^metadata_csum,^64bit \
    -E root_owner=0:0 -d "$STAGE" "$OUT"

# fakeroot makes every populated inode root-owned.  Keep the explicit chown
# pass as a safeguard for the security-sensitive helpers and secrets.
for path in /init /bin/busybox /bin/login /bin/su /bin/sudo /bin/testmod \
    /etc/passwd /etc/group /etc/shadow /etc/sudoers; do
    debugfs -w -R "set_inode_field $path uid 0" "$OUT" >/dev/null 2>&1 || true
    debugfs -w -R "set_inode_field $path gid 0" "$OUT" >/dev/null 2>&1 || true
done

info "root ext2: $OUT ($((SCEPTER_PART2_BYTES / 1024 / 1024)) MiB, $nlinks BusyBox applet symlinks)"
