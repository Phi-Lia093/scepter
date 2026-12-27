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

# Threads, sockets and SysV IPC belong to later milestones.  dlopen is
# included: shared-object loading is part of Milestone 1.  raise-race
# exercises pthreads + real-time signals (threads milestone).
DEFAULT_EXCLUDES = (
    "pthread*", "tls*", "socket*", "ipc_*", "sem_*",
    "raise-race*",
)

# Suffix that also covers the -static twins of an excluded test.
def _excluded(name: str) -> bool:
    stem = name[:-4] if name.endswith(".exe") else name
    if stem.endswith("-static"):
        stem = stem[:-7]
    return any(fnmatch.fnmatch(name, pattern) or
               fnmatch.fnmatch(stem, pattern) for pattern in DEFAULT_EXCLUDES)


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
    libdir = SYSROOT / "usr" / "lib"
    # Make recipes are run by /bin/sh (MSYS2 sh under Windows), which eats
    # backslashes in unquoted paths; use forward slashes everywhere.
    libdir_posix = str(libdir).replace("\\", "/")
    inc_posix = str(SYSROOT / "usr" / "include").replace("\\", "/")
    (SUITE / "config.mak").write_text(
        "CC = clang --target=i386-linux-musl -march=i486 "
        f"-isystem {inc_posix}\n"
        "CFLAGS += -O2 -fno-pic -fno-pie -isystem "
        f"{inc_posix}\n"
        "CFLAGS += -Wno-unused-function -Wno-missing-braces -Wno-unused -Wno-overflow\n"
        "CFLAGS += -Wno-unknown-pragmas -fno-builtin -frounding-math\n"
        "CFLAGS += -Werror=implicit-function-declaration -Werror=implicit-int\n"
        "CFLAGS += -Werror=pointer-sign -Werror=pointer-arith\n"
        "CFLAGS += -D_POSIX_C_SOURCE=200809L\n"
        # Shared link (plain *.exe): the musl interpreter and dynamic crt.
        "LDFLAGS += -nostdlib -no-pie -Wl,-e,_start\n"
        "LDFLAGS += -Wl,--dynamic-linker,/lib/ld-musl-i386.so.1\n"
        f"LDFLAGS += {libdir_posix}/crt1.o {libdir_posix}/crti.o\n"
        f"LDLIBS += -L {libdir_posix} -lc -lcompiler_rt -lpthread -lm -lrt\n"
        f"LDLIBS += {libdir_posix}/crtn.o\n"
        # Static twins (-static.exe): the makefile rule prepends -static to
        # LDFLAGS, so a static link must drop the dynamic interpreter and
        # link the static crt/libc.a instead.  LDFLAGS cannot branch on the
        # target, so the static rule is overridden below.
        # The api target compiles with -pedantic-errors -Werror; clang 23
        # defaults to a newer C than the tests assume (the tests expect C99
        # and the deprecated gets(), plus K&R main() prototypes), so relax
        # those for the api objects only (appended after the makefile's own
        # flags).
        "$(B)/api/%.o: CFLAGS += -std=gnu99 -Wno-strict-prototypes "
        "-Wno-deprecated-non-prototype -Wno-switch-bool -Wno-c23-extensions\n"
        # The libc-test api sources are newer than vendored musl 1.2.6 and
        # reference _PC_TIMESTAMP_RESOLUTION / _SC_XOPEN_UUCP, which musl
        # 1.2.6 does not define; provide the values later musl/POSIX uses.
        "$(B)/api/%.o: CFLAGS += -D_PC_TIMESTAMP_RESOLUTION=21 "
        "-D_SC_XOPEN_UUCP=132\n"
        # libtest.a is linked into test shared objects (dlopen_dso.so); its
        # objects must be position independent.
        "$(B)/common/%.o: CFLAGS += -fPIC\n"
        "AR = llvm-ar\nRANLIB = llvm-ranlib\n"
        # Make the static rule use a fixed, static command line.  Keep the
        # test object first, then the test support library, then libc.
        "$(B)/%-static.exe: $(B)/%.o $(B)/common/libtest.a\n"
        "\t$(CC) -static -nostdlib -no-pie -Wl,-e,_start "
        f"{libdir_posix}/crt1.o {libdir_posix}/crti.o "
        "-o $@ $(sort $< $($*-static.OBJS)) $(B)/common/libtest.a "
        f"$($*-static.LDLIBS) -L {libdir_posix} -lc -lcompiler_rt -lpthread -lm -lrt "
        f"{libdir_posix}/crtn.o 2>$@.ld.err || echo BUILDERROR $@; cat $@.ld.err\n",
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


def select_tests(suites: list[str], include_static: bool,
                 filters: list[str] | None) -> list[Path]:
    tests = []
    for suite in suites:
        if suite == "api":
            p = BUILD / "api" / "main.exe"
            if p.exists():
                tests.append(p)
            continue
        for p in sorted((BUILD / suite).glob("*.exe")):
            name = p.name
            if name.endswith("-static.exe") and not include_static:
                continue
            if _excluded(name):
                continue
            if filters and not any(fnmatch.fnmatch(name, pattern) or
                                   fnmatch.fnmatch(name[:-4], pattern) for pattern in filters):
                continue
            tests.append(p)
    return tests


def guest_name(test: Path) -> str:
    suite = test.parent.name
    if suite == "functional":
        return test.name
    if suite == "api":
        return "api-main.exe"
    return f"{suite}-{test.name}"


def make_guest(tests: list[Path], timeout: int) -> None:
    if GUEST.exists():
        shutil.rmtree(GUEST)
    shutil.copytree(ROOT / "build" / "musl-root", GUEST)
    libdir = GUEST / "usr" / "lib" / "libc-test"
    libdir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(BUILD / "common" / "runtest.exe", libdir / "runtest.exe")
    suites = {t.parent for t in tests}
    for suite in suites:
        # The tests load helper DSOs (dlopen_dso.so etc.) relative to their
        # own path, so copy the suite's shared objects next to them.
        for so in suite.glob("*.so"):
            shutil.copy2(so, libdir / so.name)
    for test in tests:
        shutil.copy2(test, libdir / guest_name(test))

    lines = ["echo LIBC-TEST-START"]
    for test in tests:
        dest = guest_name(test)
        stem = dest[:-4]
        lines += [
            f"echo TEST {stem}",
            f"/usr/lib/libc-test/runtest.exe -t {timeout} /usr/lib/libc-test/{dest}",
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
    ap.add_argument("--suites", default="functional",
                    help="comma-separated: functional,regression,math,api")
    ap.add_argument("--include-static", action="store_true",
                    help="also run *-static.exe variants")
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
    suites = [x.strip() for x in args.suites.split(",") if x.strip()]
    tests = select_tests(suites, args.include_static, filters)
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
