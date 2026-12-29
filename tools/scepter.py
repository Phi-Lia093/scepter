#!/usr/bin/env python3
"""Scepter i386 build / disk-image / run driver (Windows, Linux, macOS).

Examples:
    python tools/scepter.py build
    python tools/scepter.py image
    python tools/scepter.py run
    python tools/scepter.py run --headless --timeout 20
    python tools/scepter.py clean

The script locates Clang, ld.lld, CMake, Ninja and QEMU on PATH or in the
usual install locations (override with SCEPTER_CLANG, SCEPTER_LLD,
SCEPTER_CMAKE, SCEPTER_NINJA, SCEPTER_QEMU or the generic --* options).
"""

from __future__ import annotations

import argparse
import os
import shutil
import socket
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BUILD = ROOT / "build"
MUSL_BUILD = ROOT / "build-musl"
IMAGE = ROOT / "scepter.img"
KERNEL = ROOT / "boot" / "kernel.elf"
SERIAL_LOG = BUILD / "serial.log"


# --------------------------------------------------------------------------
# tool discovery
# --------------------------------------------------------------------------

def _exe(name: str, suffix: str = "") -> str:
    return name + suffix + (".exe" if os.name == "nt" else "")


def _first(cands):
    for c in cands:
        if not c:
            continue
        p = Path(c)
        if p.is_file():
            return p
    return None


def _program_files_glob(*parts: str):
    """Yield matches of a glob below the platform's program directories."""
    import glob
    bases = []
    for var in ("ProgramFiles", "ProgramFiles(x86)"):
        v = os.environ.get(var)
        if v:
            bases.append(v)
    bases += ["/usr", "/usr/local", "/opt", "/opt/homebrew"]
    for base in bases:
        yield from glob.glob(os.path.join(base, *parts))


def find_clang():
    return _first([
        os.environ.get("SCEPTER_CLANG"),
        shutil.which("clang"),
        shutil.which("clang-22"), shutil.which("clang-21"),
        shutil.which("clang-20"), shutil.which("clang-19"),
        "/opt/homebrew/opt/llvm/bin/clang",
        "/usr/local/opt/llvm/bin/clang",
        "/usr/lib/llvm/bin/clang",
        *_program_files_glob("LLVM", "bin", _exe("clang")),
        *_program_files_glob("llvm*", "bin", _exe("clang")),
    ])


def find_lld(clang: Path | None):
    cands = [os.environ.get("SCEPTER_LLD"), shutil.which("ld.lld")]
    if clang:
        cands.append(clang.parent / _exe("ld.lld"))
    cands += [
        "/opt/homebrew/opt/llvm/bin/ld.lld",
        "/usr/local/opt/llvm/bin/ld.lld",
        "/usr/lib/llvm/bin/ld.lld",
    ]
    cands += list(_program_files_glob("LLVM", "bin", _exe("ld.lld")))
    cands += list(_program_files_glob("llvm*", "bin", _exe("ld.lld")))
    return _first(cands)


def find_objdump(clang: Path | None):
    cands = [os.environ.get("SCEPTER_OBJDUMP"), shutil.which("llvm-objdump")]
    if clang:
        cands.append(clang.parent / _exe("llvm-objdump"))
    cands += [
        "/opt/homebrew/opt/llvm/bin/llvm-objdump",
        "/usr/local/opt/llvm/bin/llvm-objdump",
        "/usr/lib/llvm/bin/llvm-objdump",
    ]
    cands += list(_program_files_glob("LLVM", "bin", _exe("llvm-objdump")))
    cands += list(_program_files_glob("llvm*", "bin", _exe("llvm-objdump")))
    return _first(cands)


def find_cmake():
    return _first([
        os.environ.get("SCEPTER_CMAKE"),
        shutil.which("cmake"),
        *_program_files_glob("cmake-*", "bin", _exe("cmake")),
        *_program_files_glob("CMake", "bin", _exe("cmake")),
        "/opt/homebrew/bin/cmake", "/usr/local/bin/cmake",
    ])


def find_ninja(cmake: Path | None):
    cands = [os.environ.get("SCEPTER_NINJA"), shutil.which("ninja")]
    if cmake:
        cands.append(cmake.parent / _exe("ninja"))
    cands += list(_program_files_glob("cmake-*", "bin", _exe("ninja")))
    return _first(cands)


def find_qemu():
    return _first([
        os.environ.get("SCEPTER_QEMU"),
        shutil.which("qemu-system-i386"),
        *_program_files_glob("qemu", _exe("qemu-system-i386")),
        "/usr/bin/qemu-system-i386", "/usr/local/bin/qemu-system-i386",
        "/opt/homebrew/bin/qemu-system-i386",
    ])


def _require(value, what: str, hint: str):
    if not value:
        raise SystemExit(f"error: {what} not found. {hint}")
    return value


def tool_env(clang: Path, lld: Path, cmake: Path, ninja: Path) -> dict:
    env = os.environ.copy()
    parts = [str(clang.parent), str(lld.parent), str(cmake.parent), str(ninja.parent)]
    env["PATH"] = os.pathsep.join(parts + [env.get("PATH", "")])
    return env


# --------------------------------------------------------------------------
# build
# --------------------------------------------------------------------------

def build() -> None:
    clang = _require(find_clang(), "clang",
                     "Install LLVM or set SCEPTER_CLANG=/path/to/clang.")
    lld = _require(find_lld(clang), "ld.lld",
                   "Install LLVM's LLD or set SCEPTER_LLD=/path/to/ld.lld.")
    cmake = _require(find_cmake(), "cmake",
                     "Install CMake or set SCEPTER_CMAKE=/path/to/cmake.")
    ninja = _require(find_ninja(cmake), "ninja",
                     "Install Ninja or set SCEPTER_NINJA=/path/to/ninja.")
    objdump = _require(find_objdump(clang), "llvm-objdump",
                       "Install LLVM's objdump or set SCEPTER_OBJDUMP.")

    env = tool_env(clang, lld, cmake, ninja)
    BUILD.mkdir(parents=True, exist_ok=True)

    cache = BUILD / "CMakeCache.txt"
    if cache.exists():
        cache_text = cache.read_text(encoding="utf-8", errors="ignore")
        if ("i386-toolchain.cmake" not in cache_text
                or "SCEPTER_LLD:" not in cache_text):
            # A cache from an incompatible (e.g. old host) configure.
            shutil.rmtree(BUILD)
            BUILD.mkdir(parents=True, exist_ok=True)

    print(f"[scepter] clang : {clang}")
    print(f"[scepter] lld   : {lld}")
    print(f"[scepter] cmake : {cmake}")
    print(f"[scepter] ninja : {ninja}")
    print(f"[scepter] objdump: {objdump}")
    print("[scepter] configuring...")
    subprocess.run([
        str(cmake), "-S", str(ROOT), "-B", str(BUILD), "-G", "Ninja",
        f"-DCMAKE_MAKE_PROGRAM={ninja}",
        f"-DCMAKE_TOOLCHAIN_FILE={ROOT / 'cmake' / 'i386-toolchain.cmake'}",
        f"-DCMAKE_C_COMPILER={clang}",
        f"-DCMAKE_ASM_COMPILER={clang}",
        f"-DSCEPTER_LLD={lld}",
    ], check=True, env=env)

    print("[scepter] building kernel and boot loader...")
    subprocess.run([str(cmake), "--build", str(BUILD)], check=True, env=env)
    if not KERNEL.exists():
        raise SystemExit(f"error: build finished but {KERNEL} is missing")
    print(f"[scepter] kernel ready: {KERNEL}")
    subprocess.run([str(sys.executable),
                    str(ROOT / "tools" / "check_kernel_isa.py"),
                    str(KERNEL), str(objdump)], check=True)

    sysroot = MUSL_BUILD / "sysroot"
    if not (sysroot / "usr" / "lib" / "libc.so").exists():
        print("[scepter] building musl sysroot...")
        subprocess.run([sys.executable, str(ROOT / "tools" / "build_musl.py")],
                       check=True)
    print("[scepter] building musl userland...")
    subprocess.run([str(sys.executable),
                    str(ROOT / "tools" / "build_musl_userland.py")],
                   check=True)


def image(cmdline: str = "", initramfs: str | None = None,
          force_chs: bool = False, force_e820: bool = False,
          fresh: bool = False) -> None:
    cmd = [sys.executable, str(ROOT / "tools" / "mkimage.py")]
    if cmdline:
        cmd += ["--cmdline", cmdline]
    if initramfs:
        cmd += ["--initramfs", initramfs]
    if force_chs:
        cmd += ["--force-chs"]
    if force_e820:
        cmd += ["--force-e820"]
    if fresh:
        cmd += ["--fresh"]
    subprocess.run(cmd, check=True)


# --------------------------------------------------------------------------
# run
# --------------------------------------------------------------------------

def run(headless: bool, timeout: float | None, gdb: bool, no_build: bool,
        cmdline: str = "", initramfs: str | None = None,
        force_chs: bool = False, force_e820: bool = False,
        fresh: bool = False) -> int:
    if not no_build:
        build()
        image(cmdline, initramfs, force_chs, force_e820, fresh)
    elif not IMAGE.exists():
        raise SystemExit("error: no scepter.img (run without --no-build first)")

    qemu = _require(find_qemu(), "qemu-system-i386",
                    "Install QEMU or set SCEPTER_QEMU=/path/to/qemu-system-i386.")
    SERIAL_LOG.parent.mkdir(parents=True, exist_ok=True)
    SERIAL_LOG.unlink(missing_ok=True)

    # Headless runs stop QEMU through a TCP monitor ("quit") so that the
    # serial file is flushed; TerminateProcess would lose the buffered tail.
    monitor_port = None
    monitor_arg = "none"
    if headless:
        probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        probe.bind(("127.0.0.1", 0))
        monitor_port = probe.getsockname()[1]
        probe.close()
        monitor_arg = f"tcp:127.0.0.1:{monitor_port},server,nowait"

    cmd = [
        str(qemu), "-m", "128",
        "-drive", f"file={IMAGE},format=raw,if=ide,index=0",
        "-boot", "c",
        "-netdev", "user,id=net0",
        "-device", "rtl8139,netdev=net0",
        "-no-reboot",
        "-serial", f"file:{SERIAL_LOG}",
        "-monitor", monitor_arg,
    ]
    if headless:
        cmd += ["-display", "none"]
    if gdb:
        cmd += ["-s", "-S"]

    print(f"[scepter] qemu  : {qemu}")
    print(f"[scepter] serial: {SERIAL_LOG}")
    print("[scepter] booting scepter.img with qemu-system-i386 ...")
    if not headless:
        print("[scepter] close the QEMU window to stop")
    print("[scepter] " + " ".join(str(c) for c in cmd))

    if not headless:
        try:
            return subprocess.run(cmd).returncode
        except KeyboardInterrupt:
            return 130

    proc = subprocess.Popen(cmd)
    start = time.monotonic()

    def graceful_quit(wait_seconds: float = 6.0) -> bool:
        """Ask QEMU to exit through its monitor; True if it stopped."""
        if monitor_port is None:
            return False
        deadline = time.monotonic() + 2.0
        sock = None
        while time.monotonic() < deadline:
            try:
                sock = socket.create_connection(("127.0.0.1", monitor_port),
                                                timeout=1.0)
                break
            except OSError:
                time.sleep(0.1)
        if sock is None:
            return False
        try:
            sock.sendall(b"quit\n")
            time.sleep(0.2)
        except OSError:
            pass
        finally:
            sock.close()
        try:
            proc.wait(timeout=wait_seconds)
            return True
        except subprocess.TimeoutExpired:
            return False

    try:
        if timeout is None:
            while proc.poll() is None:
                time.sleep(0.25)
        else:
            try:
                proc.wait(timeout=timeout)
            except subprocess.TimeoutExpired:
                if not graceful_quit():
                    proc.terminate()
                    try:
                        proc.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        proc.kill()
    except KeyboardInterrupt:
        if not graceful_quit():
            proc.terminate()
    finally:
        if proc.poll() is None:
            proc.kill()
        proc.wait()

    print(f"[scepter] QEMU stopped after {time.monotonic() - start:.1f}s")
    if SERIAL_LOG.exists():
        text = SERIAL_LOG.read_text(encoding="utf-8", errors="replace")
        lines = text.splitlines()
        print("[scepter] ---- serial log (tail) ----")
        for line in lines[-60:]:
            print(line)
        print("[scepter] ---- end ----")
    else:
        print("[scepter] no serial log was produced")
    return 0


def clean() -> None:
    for target in (BUILD, MUSL_BUILD, IMAGE, KERNEL):
        try:
            if target.is_dir():
                shutil.rmtree(target)
            else:
                target.unlink(missing_ok=True)
        except OSError as exc:
            print(f"warning: could not remove {target}: {exc}")
    print("[scepter] cleaned build/, build-musl/, boot/kernel.elf and scepter.img")


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Scepter i386 build, image and QEMU driver",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=__doc__,
    )
    sub = ap.add_subparsers(dest="command")

    sub.add_parser("build", help="configure with CMake and build everything")
    p_run = sub.add_parser("run", help="build, make the disk and boot in QEMU")
    p_run.add_argument("--headless", action="store_true",
                       help="no QEMU window; serial output goes to build/serial.log")
    p_run.add_argument("--timeout", type=float, default=None,
                       help="with --headless: stop QEMU after N seconds (default: never)")
    p_run.add_argument("--gdb", action="store_true",
                       help="start QEMU paused with a GDB stub on tcp::1234")
    p_run.add_argument("--no-build", action="store_true",
                       help="boot the existing scepter.img without rebuilding")
    p_run.add_argument("--cmdline", default="",
                       help="kernel command line for the bcb file")
    p_run.add_argument("--initramfs", default=None,
                       help="optional raw initramfs blob stored after kernel.img")
    p_run.add_argument("--force-chs", action="store_true",
                       help="test flag: force stage-2 CHS disk reads")
    p_run.add_argument("--force-e820", action="store_true",
                       help="test flag: force E801/AH=88 memory fallback")
    p_run.add_argument("--fresh", action="store_true",
                       help="historic test flag (no-op; kept for compatibility)")
    p_run.add_argument("--serial-console", action="store_true",
                       help="set cmdline 'console=ttyS0' (shell on the serial port; "
                            "output goes to build/serial.log)")
    sub.add_parser("clean", help="remove build/, boot/kernel.elf and scepter.img")
    sub.add_parser("all", help="build + image (same as no command)")
    p_image = sub.add_parser("image", help="build scepter.img from the current build")
    p_image.add_argument("--cmdline", default="",
                         help="kernel command line written to the bcb file")
    p_image.add_argument("--initramfs", default=None,
                         help="optional raw initramfs blob stored after kernel.img")
    p_image.add_argument("--force-chs", action="store_true",
                         help="test flag: force stage-2 CHS disk reads")
    p_image.add_argument("--force-e820", action="store_true",
                         help="test flag: force E801/AH=88 memory fallback")
    p_image.add_argument("--fresh", action="store_true",
                         help="historic test flag (no-op; kept for compatibility)")

    args = ap.parse_args()
    cmd = args.command or "all"
    try:
        if cmd == "build":
            build()
        elif cmd == "all":
            build()
            image()
        elif cmd == "image":
            image(getattr(args, "cmdline", ""), getattr(args, "initramfs", None),
                  getattr(args, "force_chs", False),
                  getattr(args, "force_e820", False),
                  getattr(args, "fresh", False))
        elif cmd == "run":
            boot_cmdline = args.cmdline
            if args.serial_console:
                boot_cmdline = ("console=ttyS0 " + boot_cmdline).strip()
            return run(args.headless, args.timeout, args.gdb, args.no_build,
                       boot_cmdline, getattr(args, "initramfs", None),
                       getattr(args, "force_chs", False),
                       getattr(args, "force_e820", False),
                       getattr(args, "fresh", False))
        elif cmd == "clean":
            clean()
    except subprocess.CalledProcessError as exc:
        print(f"\n[scepter] command failed with exit code {exc.returncode}", file=sys.stderr)
        return exc.returncode
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
