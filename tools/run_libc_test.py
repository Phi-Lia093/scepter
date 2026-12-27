#!/usr/bin/env python3
"""Cross-build the vendored musl libc-test and run a functional subset in QEMU.

The suite is built with the existing musl sysroot and the MSYS2 make driver.
Windows path conversion is disabled for the compiler because MSYS2 would
otherwise rewrite the ELF interpreter "/lib/ld-musl-i386.so.1" to a Windows
path, which the kernel's ELF loader correctly rejects.

Example:
    python tools/run_libc_test.py
    python tools/run_libc_test.py --filter 'argv,*scanf,fcntl'
"""

from __future__ import annotations

import argparse
import fnmatch
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SUITE = ROOT / "third_party" / "libc-test"
SYSROOT = ROOT / "build-musl" / "sysroot"
BUILD = ROOT / "build" / "libc-test"
GUEST = ROOT / "build" / "libc-test-root"
IMAGE = ROOT / "build" / "libc-test.img"
LOG = ROOT / "build" / "libc-test.log"

# Threads, sockets, SysV IPC and shared-object tests belong to later milestones.
DEFAULT_EXCLUDES = (
    "pthread*", "tls*", "socket*", "ipc_*", "sem_*", "dlopen*",
)


def find_bash() -> str:
    candidates = [os.environ.get("SCEPTER_BASH"), r"C:\msys64\usr\bin\bash.exe",
                  shutil.which("bash"), "/bin/bash"]
    for c in candidates:
        if c and Path(c).exists():
            return c
    raise SystemExit("bash not found; install MSYS2 or set SCEPTER_BASH")


def find_qemu() -> str:
    candidates = [os.environ.get("SCEPTER_QEMU"), shutil.which("qemu-system-i386"),
                  r"C:\Program Files\qemu\qemu-system-i386.exe",
                  "/usr/bin/qemu-system-i386"]
    for c in candidates:
        if c and Path(c).exists():
            return c
    raise SystemExit("qemu-system-i386 not found; set SCEPTER_QEMU")


def write_config() -> None:
    (SUITE / "config.mak").write_text(
        "CC = clang --target=i386-linux-musl -march=i486 "
        f"-isystem {SYSROOT / 'usr' / 'include'}\n"
        "CFLAGS += -O2 -fno-pic -fno-pie -isystem "
        f"{SYSROOT / 'usr' / 'include'}\n"
        "CFLAGS += -Wno-unused-function -Wno-missing-braces -Wno-unused -Wno-overflow\n"
        "CFLAGS += -Wno-unknown-pragmas -fno-builtin -frounding-math\n"
        "CFLAGS += -Werror=implicit-function-declaration -Werror=implicit-int\n"
        "CFLAGS += -Werror=pointer-sign -Werror=pointer-arith\n"
        "CFLAGS += -D_POSIX_C_SOURCE=200809L\n"
        "LDFLAGS += -nostdlib -no-pie -Wl,-e,_start\n"
        "LDFLAGS += -Wl,--dynamic-linker,/lib/ld-musl-i386.so.1\n"
        f"LDFLAGS += {SYSROOT / 'usr' / 'lib' / 'crt1.o'} "
        f"{SYSROOT / 'usr' / 'lib' / 'crti.o'}\n"
        f"LDLIBS += -L {SYSROOT / 'usr' / 'lib'} -lc -lcompiler_rt -lpthread -lm -lrt\n"
        f"LDLIBS += {SYSROOT / 'usr' / 'lib' / 'crtn.o'}\n"
        "AR = llvm-ar\nRANLIB = llvm-ranlib\n",
        encoding="ascii",
    )


def build_suite(jobs: int) -> None:
    if not SYSROOT.exists():
        raise SystemExit(f"musl sysroot missing: {SYSROOT}; run tools/scepter.py build")
    write_config()
    bash = find_bash()
    b = str(BUILD).replace("\\", "/")
    script = (
        'export PATH="/usr/bin:$PATH"; '
        'export MSYS2_ARG_CONV_EXCL="*"; '
        f'cd "{str(SUITE).replace(chr(92), "/")}" || exit 1; '
        f'make B="{b}" RUN_TEST=true -j{jobs} all'
    )
    log = BUILD.parent / "libc-test-build.log"
    with log.open("w", encoding="utf-8", errors="replace") as out:
        r = subprocess.run([bash, "-c", script], stdout=out, stderr=subprocess.STDOUT)
    if r.returncode != 0:
        print(f"libc-test build failed; see {log}", file=sys.stderr)
        raise SystemExit(r.returncode)
    print(f"[libc-test] built {BUILD}")


def select_tests(filters: list[str] | None) -> list[Path]:
    tests = []
    for p in sorted((BUILD / "functional").glob("*.exe")):
        name = p.name
        if name.endswith("-static.exe"):
            continue
        if any(fnmatch.fnmatch(name, pattern) for pattern in DEFAULT_EXCLUDES):
            continue
        if filters and not any(fnmatch.fnmatch(name, pattern) or
                               fnmatch.fnmatch(name[:-4], pattern) for pattern in filters):
            continue
        tests.append(p)
    return tests


def make_guest(tests: list[Path], timeout: int) -> None:
    if GUEST.exists():
        shutil.rmtree(GUEST)
    shutil.copytree(ROOT / "build" / "musl-root", GUEST)
    libdir = GUEST / "usr" / "lib" / "libc-test"
    libdir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(BUILD / "common" / "runtest.exe", libdir / "runtest.exe")
    for test in tests:
        shutil.copy2(test, libdir / test.name)

    lines = ["echo LIBC-TEST-START"]
    for test in tests:
        stem = test.name[:-4]
        lines += [
            f"echo TEST {stem}",
            f"/usr/lib/libc-test/runtest.exe -t {timeout} /usr/lib/libc-test/{test.name}",
            f"echo RESULT {stem} $?",
        ]
    lines += ["echo LIBC-TEST-DONE", "poweroff", ""]
    (GUEST / "etc").mkdir(exist_ok=True)
    (GUEST / "etc" / "rc").write_text("\n".join(lines), encoding="ascii")


def run_qemu(cpu: str, memory: str, boot_timeout: int) -> str:
    # The initramfs/kernel image is built with the normal root and test payload.
    subprocess.run([
        sys.executable, str(ROOT / "tools" / "mkimage.py"),
        "--kernel", str(ROOT / "build" / "kernel" / "kernel.elf"),
        "--crt-root", str(GUEST),
        "--stage1", str(ROOT / "build" / "boot" / "stage1.bin"),
        "--stage2", str(ROOT / "build" / "boot" / "stage2.bin"),
        "--output", str(IMAGE),
        "--cmdline", "console=ttyS0",
    ], check=True, stdout=subprocess.DEVNULL)
    LOG.unlink(missing_ok=True)
    qemu = find_qemu()
    p = subprocess.Popen([
        qemu, "-m", memory, "-cpu", cpu,
        "-drive", f"file={IMAGE},format=raw,if=ide,index=0",
        "-boot", "c", "-display", "none", "-serial", f"file:{LOG}",
        "-monitor", "none", "-no-reboot",
    ])
    try:
        p.wait(timeout=boot_timeout)
    except subprocess.TimeoutExpired:
        p.terminate()
        try:
            p.wait(timeout=2)
        except subprocess.TimeoutExpired:
            p.kill()
    return LOG.read_text(encoding="utf-8", errors="replace") if LOG.exists() else ""


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--filter", help="comma-separated test globs (default: all)")
    ap.add_argument("--no-build", action="store_true")
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--test-timeout", type=int, default=10)
    ap.add_argument("--boot-timeout", type=int, default=300)
    ap.add_argument("--cpu", default="486")
    ap.add_argument("--memory", default="128")
    args = ap.parse_args()

    if not args.no_build or not (BUILD / "functional" / "argv.exe").exists():
        build_suite(args.jobs)
    filters = [x.strip() for x in args.filter.split(",")] if args.filter else None
    tests = select_tests(filters)
    if not tests:
        raise SystemExit("no tests selected")
    make_guest(tests, args.test_timeout)
    text = run_qemu(args.cpu, args.memory, args.boot_timeout)
    results = [l for l in text.splitlines() if l.startswith("RESULT ")]
    failures = [l for l in text.splitlines() if l.startswith("FAIL ")]
    print(f"tests selected: {len(tests)}; results: {len(results)}")
    print("\n".join(results))
    if failures:
        print("failures:")
        print("\n".join(failures))
    return 0 if len(results) == len(tests) and not failures else 1


if __name__ == "__main__":
    raise SystemExit(main())
