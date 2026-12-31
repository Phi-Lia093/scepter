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
    print("[scepter] provisioning users (/etc/passwd, shadow, sudoers)...")
    subprocess.run([str(sys.executable),
                    str(ROOT / "tools" / "mkusers.py")], check=True)
    if (ROOT / "tests").is_dir():
        print("[scepter] building test kmods...")
        subprocess.run([str(sys.executable),
                        str(ROOT / "tools" / "build_kmods.py")], check=True)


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

def build_initramfs(out: Path, config: str = "chroot=yes",
                    modules: bool = True) -> Path:
    """Compile userland/initramfs_init (if present) and build a gzip cpio
    initramfs from build/musl-root.  Test kmods from build/kmods are embedded
    only when modules=True (the explicit matrix/test path)."""
    root = BUILD / "musl-root"
    if not root.is_dir():
        root = MUSL_BUILD / "sysroot"
    init_bin = None
    src = ROOT / "userland" / "initramfs_init.c"
    if src.exists():
        sysroot = MUSL_BUILD / "sysroot"
        obj = BUILD / "initramfs_init.o"
        exe = BUILD / "initramfs_init"
        clang = _require(find_clang(), "clang", "Install LLVM or set SCEPTER_CLANG.")
        inc = str(sysroot / "usr" / "include")
        libdir = str(sysroot / "usr" / "lib")
        subprocess.run([str(clang), "--target=i386-linux-musl", "-march=i486",
                        "-O2", "-fno-pic", "-fno-pie", "-isystem", inc,
                        "-c", str(src), "-o", str(obj)], check=True)
        subprocess.run([str(clang), "--target=i386-linux-musl", "-march=i486",
                        "-nostdlib", "-no-pie", "-Wl,-e,_start",
                        "-Wl,--dynamic-linker,/lib/ld-musl-i386.so.1",
                        str(sysroot / "usr" / "lib" / "crt1.o"),
                        str(sysroot / "usr" / "lib" / "crti.o"), str(obj),
                        "-L", libdir, "-lc", "-lcompiler_rt",
                        str(sysroot / "usr" / "lib" / "crtn.o"), "-o", str(exe)],
                       check=True)
        init_bin = exe
    cmd = [sys.executable, str(ROOT / "tools" / "mkinitramfs.py"),
           "--root", str(root), "--output", str(out), "--config", config]
    if init_bin:
        cmd += ["--init", str(init_bin)]
    if not modules:
        cmd += ["--no-modules"]
    subprocess.run(cmd, check=True)
    return out


def build_test_kmods() -> None:
    """Build the kernel-test modules in tests/ (only used by tests/matrix)."""
    subprocess.run([sys.executable, str(ROOT / "tools" / "build_kmods.py")],
                   check=True)


def make_swap_disk(path: Path) -> Path:
    """Create a small disk image with an MBR Linux-swap partition (type 0x82)
    carrying the SWAPSPACE2 signature at the end of its last page."""
    size = 8 * 1024 * 1024
    buf = bytearray(size)
    part_start, part_count = 2048, 4096
    off = 446
    buf[off + 4] = 0x82
    buf[off + 8:off + 12] = part_start.to_bytes(4, "little")
    buf[off + 12:off + 16] = part_count.to_bytes(4, "little")
    buf[510], buf[511] = 0x55, 0xAA
    sig = b"SWAPSPACE2"
    end = (part_start + part_count) * 512
    buf[end - len(sig):end] = sig
    path.write_bytes(bytes(buf))
    return path


def matrix(timeout: float | None = 25.0, no_build: bool = False) -> int:
    """Run the maximum-feature 128 MiB matrix: initramfs root with disk-root
    chroot, swap partition attached, over the supported CPU models."""
    if not no_build:
        build()
    if not KERNEL.exists():
        raise SystemExit("error: kernel missing (run build first)")
    build_test_kmods()
    initrd = build_initramfs(BUILD / "initramfs.cpio.gz",
                             config="chroot=yes\ninsmod=/lib/modules/ksmoke.kmod\n"
                                    "insmod=/lib/modules/memsmoke.kmod\n"
                                    "insmod=/lib/modules/mmstress.kmod\n"
                                    "insmod=/lib/modules/mmtest.kmod\n"
                                    "rmmod=ksmoke\nrmmod=memsmoke\n"
                                    "rmmod=mmstress\nrmmod=mmtest\n",
                             modules=True)
    swap_disk = make_swap_disk(BUILD / "swapdisk.img")
    qemu = _require(find_qemu(), "qemu-system-i386",
                    "Install QEMU or set SCEPTER_QEMU=/path/to/qemu-system-i386.")
    # Build a disk root whose /etc/rc exercises swap before poweroff.
    mroot = BUILD / "matrix-root"
    if mroot.exists():
        shutil.rmtree(mroot)
    shutil.copytree(BUILD / "musl-root", mroot)
    (mroot / "etc").mkdir(exist_ok=True)
    (mroot / "etc" / "rc").write_text(
        "echo MATRIX-START\n"
        "swapon /dev/hdb1\n"
        "echo SWAP-ON $?\n"
        "swapoff /dev/hdb1\n"
        "echo SWAP-OFF $?\n"
        "echo MATRIX-DONE\n"
        "poweroff\n")
    models = ["486", "pentium", "pentium3", "qemu32", "max"]
    results = {}
    for model in models:
        log = BUILD / f"matrix-{model}.log"
        log.unlink(missing_ok=True)
        img = BUILD / f"matrix-{model}.img"
        subprocess.run([sys.executable, str(ROOT / "tools" / "mkimage.py"),
                        "--kernel", str(KERNEL),
                        "--crt-root", str(mroot),
                        "--stage1", str(BUILD / "boot" / "stage1.bin"),
                        "--stage2", str(BUILD / "boot" / "stage2.bin"),
                        "--output", str(img), "--cmdline", "console=ttyS0",
                        "--initramfs", str(initrd)], check=True,
                       stdout=subprocess.DEVNULL)
        cmd = [str(qemu), "-m", "128", "-cpu", model,
               "-drive", f"file={img},format=raw,if=ide,index=0",
               "-drive", f"file={swap_disk},format=raw,if=ide,index=1",
               "-boot", "c", "-display", "none",
               "-serial", f"file:{log}", "-monitor", "none", "-no-reboot"]
        proc = subprocess.Popen(cmd)
        try:
            proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        text = log.read_text(errors="ignore") if log.exists() else ""
        ok = ("MATRIX-DONE" in text) and ("Kernel panic" not in text)
        results[model] = ok
        print(f"[matrix] {model:10s} -> {'PASS' if results[model] else 'FAIL'}"
              f" ({log})")
    return 0 if all(results.values()) else 1


def run(headless: bool, timeout: float | None, gdb: bool, no_build: bool,
        cmdline: str = "", initramfs: str | None = None,
        force_chs: bool = False, force_e820: bool = False,
        fresh: bool = False, use_swap: bool = True) -> int:
    if not no_build:
        build()
    # Default full-featured run: gzip-cpio initramfs root (initramfs /init
    # chroots to the disk root) + a swap partition.  No test kmods are built
    # into the initramfs for a normal run; test kmods live under tests/ and
    # are loaded explicitly by `scepter.py matrix` or `insmod`.
    swap_disk = None
    if use_swap:
        swap_disk = make_swap_disk(BUILD / "swapdisk.img")
    if initramfs is None:
        cfg = "chroot=yes"
        if use_swap:
            cfg += "\nswapon=/dev/hdb1"
        initramfs = str(build_initramfs(BUILD / "initramfs.cpio.gz", config=cfg,
                                        modules=False))
    if not no_build or not IMAGE.exists():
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
    ]
    if swap_disk is not None:
        cmd += ["-drive", f"file={swap_disk},format=raw,if=ide,index=1"]
    cmd += [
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
    p_run.add_argument("--no-swap", action="store_true",
                       help="do not attach a swap partition to the run")
    p_matrix = sub.add_parser("matrix", help="run the 128 MiB maximum-feature CPU matrix")
    p_matrix.add_argument("--timeout", type=float, default=25.0,
                          help="per-CPU timeout in seconds")
    p_matrix.add_argument("--no-build", action="store_true",
                          help="use the existing kernel without rebuilding")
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
                       getattr(args, "fresh", False),
                       not getattr(args, "no_swap", False))
        elif cmd == "matrix":
            return matrix(getattr(args, "timeout", 25.0),
                          getattr(args, "no_build", False))
        elif cmd == "clean":
            clean()
    except subprocess.CalledProcessError as exc:
        print(f"\n[scepter] command failed with exit code {exc.returncode}", file=sys.stderr)
        return exc.returncode
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
