#!/usr/bin/env python3
"""Provision /etc/passwd, /etc/group, /etc/shadow and /etc/sudoers into the
musl userland staging root (build/musl-root).

Default test credentials (override with SCEPTER_ROOT_PASSWORD / SCEPTER_USER_PASSWORD
by regenerating hashes with: openssl passwd -6 -salt <salt> <password>):

  root / scepter
  user / user   (uid 1000, supplementary group wheel(10), allowed to sudo)

The hashes below are SHA-512 crypt ($6$) with fixed salts.  The image builder
installs /etc/shadow with mode 0600, /etc/sudoers 0440 and /bin/su, /bin/sudo
with mode 04755.
"""
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
ETC = ROOT / "build" / "musl-root" / "etc"

ROOT_HASH = "$6$scepterroot$KX/FOm5ITnZjR0HeCfCM1mfAzyR0nyLbGdIFcbzXE7Son9WGkd3RLs4EdVTUCQVLJEChPj48CY22tPH5zcndp."
USER_HASH = "$6$scepteruser$WLBRrlzuyA2tjJ1KhE6cumNYqStU.U9Qkak2LbMLs3HXhzF4werHt09zn.j1CE/EaNycTqMPqXSUxCYTBQ1Uh/"

PASSWD = """root:x:0:0:root:/root:/bin/sh
user:x:1000:1000:Scepter user:/home/user:/bin/sh
"""
GROUP = """root:x:0:
wheel:x:10:user
user:x:1000:
"""
SHADOW = f"""root:{ROOT_HASH}:19000:0:99999:7:::
user:{USER_HASH}:19000:0:99999:7:::
"""
SUDOERS = """# Scepter sudoers: user or %group ALL=(runas) command
root ALL=(ALL) ALL
%wheel ALL=(ALL) ALL
"""


def main() -> None:
    ETC.mkdir(parents=True, exist_ok=True)
    (ETC / "passwd").write_text(PASSWD, encoding="ascii", newline="\n")
    (ETC / "group").write_text(GROUP, encoding="ascii", newline="\n")
    (ETC / "shadow").write_text(SHADOW, encoding="ascii", newline="\n")
    (ETC / "sudoers").write_text(SUDOERS, encoding="ascii", newline="\n")
    print("[users] wrote /etc/passwd, group, shadow ($6$ hashes), sudoers")


if __name__ == "__main__":
    main()
