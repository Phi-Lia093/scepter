#!/usr/bin/env python3
"""Interactive serial-console test for the TTY line discipline and shell.

Boots a QEMU image with console=ttyS0 and a serial TCP chardev, then drives
the shell: checks the '$' prompt appears, types a command, sends Up arrow
(ESC [ A) for history recall, sends Ctrl-C (0x03) and verifies the shell is
still alive and printing a fresh prompt.

Usage: python tests/user/serial_shell_test.py <image> [timeout]
"""
from __future__ import annotations

import os
import socket
import subprocess
import sys
import time
from pathlib import Path

QEMU_CANDIDATES = [
    os.environ.get("SCEPTER_QEMU", ""),
    r"C:\Program Files\qemu\qemu-system-i386.exe",
    "/usr/bin/qemu-system-i386",
]


def find_qemu():
    for c in QEMU_CANDIDATES:
        if c and Path(c).is_file():
            return c
    raise SystemExit("qemu-system-i386 not found")


def main() -> int:
    image = Path(sys.argv[1])
    timeout = float(sys.argv[2]) if len(sys.argv) > 2 else 40.0
    qemu = find_qemu()
    srv = socket.socket()
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", 0))
    port = srv.getsockname()[1]
    srv.close()

    cmd = [qemu, "-m", "128", "-cpu", "max",
           "-drive", f"file={image},format=raw,if=ide,index=0",
           "-boot", "c", "-display", "none", "-no-reboot",
           "-serial", f"tcp:127.0.0.1:{port},server=on,wait=off",
           "-monitor", "none"]
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)
    buf = ""
    sock = None
    try:
        # connect
        deadline = time.time() + 15
        while time.time() < deadline:
            try:
                sock = socket.create_connection(("127.0.0.1", port), timeout=1)
                break
            except OSError:
                time.sleep(0.1)
        if sock is None:
            print("SHELLTEST: FAIL cannot connect serial")
            return 1
        sock.setblocking(False)

        def pump(seconds):
            nonlocal buf
            end = time.time() + seconds
            while time.time() < end:
                try:
                    data = sock.recv(4096)
                    if data:
                        buf += data.decode("utf-8", "replace")
                except BlockingIOError:
                    time.sleep(0.05)
                except OSError:
                    break
            return buf

        def wait_for(needle, seconds):
            end = time.time() + seconds
            while time.time() < end:
                pump(0.2)
                if needle in buf:
                    return True
            return False

        pump(0.5)
        # The disk init prints the "Scepter OS - init running" banner. Wait
        # until a shell has been executed, then prompt should appear.
        if not wait_for("Scepter OS - init", 30):
            print("SHELLTEST: no init banner; tail:")
            print(buf[-800:])
            return 1
        # Now wait for the prompt '$' (with newline) on the serial console.
        ok_prompt = wait_for("$ ", 15)
        print("SHELLTEST: prompt", "OK" if ok_prompt else "FAIL")
        sock.sendall(b"echo HELLO_SHELL\n")
        ok_echo = wait_for("HELLO_SHELL", 10)
        print("SHELLTEST: echo", "OK" if ok_echo else "FAIL")
        # Up arrow -> should recall 'echo HELLO_SHELL'; send Enter.
        buf = ""
        sock.sendall(b"\x1b[A\n")
        ok_up = wait_for("HELLO_SHELL", 10)
        print("SHELLTEST: arrow-up history", "OK" if ok_up else "FAIL")
        # Ctrl-C should not kill the shell; a new prompt follows.
        buf = ""
        sock.sendall(b"\x03")
        ok_int = wait_for("$ ", 10)
        print("SHELLTEST: ctrl-c keeps shell", "OK" if ok_int else "FAIL")
        sock.sendall(b"echo STILL_ALIVE\n")
        ok_alive = wait_for("STILL_ALIVE", 10)
        print("SHELLTEST: still alive", "OK" if ok_alive else "FAIL")

        all_ok = ok_prompt and ok_echo and ok_up and ok_int and ok_alive
        if not all_ok:
            print("---- serial buffer tail ----")
            print(buf[-1500:])
        return 0 if all_ok else 1
    finally:
        if sock:
            sock.close()
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()


if __name__ == "__main__":
    raise SystemExit(main())
