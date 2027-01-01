#!/usr/bin/env bash
# Provision the test accounts used by the Scepter login/su/sudo helpers.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=tools/lib.sh
. "$SCRIPT_DIR/lib.sh"

ROOT="${USERLAND_ROOT:-$SCEPTER_BUILD/musl-root}"
ETC="$ROOT/etc"
ROOT_HASH='$6$scepterroot$KX/FOm5ITnZjR0HeCfCM1mfAzyR0nyLbGdIFcbzXE7Son9WGkd3RLs4EdVTUCQVLJEChPj48CY22tPH5zcndp.'
USER_HASH='$6$scepteruser$WLBRrlzuyA2tjJ1KhE6cumNYqStU.U9Qkak2LbMLs3HXhzF4werHt09zn.j1CE/EaNycTqMPqXSUxCYTBQ1Uh/'

mkdir -p "$ETC"
cat >"$ETC/passwd" <<'EOF'
root:x:0:0:root:/root:/bin/sh
user:x:1000:1000:Scepter user:/home/user:/bin/sh
EOF
cat >"$ETC/group" <<'EOF'
root:x:0:
wheel:x:10:user
user:x:1000:
EOF
printf 'root:%s:19000:0:99999:7:::\nuser:%s:19000:0:99999:7:::\n' \
    "$ROOT_HASH" "$USER_HASH" >"$ETC/shadow"
cat >"$ETC/sudoers" <<'EOF'
# Scepter sudoers: user or %group ALL=(runas) command
root ALL=(ALL) ALL
%wheel ALL=(ALL) ALL
EOF
cat >"$ETC/hosts" <<'EOF'
127.0.0.1 localhost
10.0.2.15 scepter
EOF
cat >"$ETC/resolv.conf" <<'EOF'
nameserver 10.0.2.3
EOF
printf '[users] wrote /etc/passwd, group, shadow ($6$ hashes), sudoers, hosts, resolv.conf\n'
