#!/usr/bin/env python3
"""
FilmBox Native — PC-to-Cardputer-Zero (aarch64-linux-gnu) cross-compilation script using Zig C++.

Does NOT touch or alter native/build.sh (device-side g++ build remains 100% unchanged).
Because libcamera.so.0.8 on Cardputer Zero (Debian 13 trixie arm64) is a C++ library built with
GNU libstdc++, linking requires a cross-sysroot containing:
  1. -dev headers (libcamera, turbojpeg, EGL/GLESv2)
  2. Real runtime .so.* files (not dangling symlinks):
       libcamera.so.0.8, libcamera-base.so.0.8, libturbojpeg.so.0,
       libEGL.so.1, libGLESv2.so.2, libstdc++.so.6, libgcc_s.so.1
  3. GNU libstdc++ headers matching the device GCC (/usr/include/c++/<ver> and
     /usr/include/aarch64-linux-gnu/c++/<ver>) so zig c++ (-nostdinc++ -nostdlib++)
     matches Debian 13 libcamera's exact libstdc++ ABI instead of LLVM libc++.

Example usage (Windows PC):
  python native/build_cross.py --zig "<path>/zig.exe" --sysroot "<path>/filmbox-sysroot"
  python native/build_cross.py --zig "<path>/zig.exe" --sysroot "<path>/filmbox-sysroot" --compile-only
  python native/build_cross.py --zig "<path>/zig.exe" --sysroot "<path>/filmbox-sysroot" --check-sysroot
"""

from __future__ import annotations

import argparse
import concurrent.futures
import os
import re
import struct
import subprocess
import sys
import time
from pathlib import Path


SCRIPT_DIR = Path(__file__).resolve().parent
SRC_DIR = SCRIPT_DIR / "src"
TESTS_DIR = SCRIPT_DIR / "tests"

# Default glibc 2.38: highest version well-supported by zig 0.13.0 (max 2.39),
# post-2.34 pthread/dl merge, matches M5Stack CPZ apps, and 100% forward-compatible
# with Cardputer Zero's Debian 13 (trixie, glibc 2.41).
DEFAULT_TARGET = "aarch64-linux-gnu.2.38"

# Runtime shared libraries required to link filmbox-native (name -> candidate filenames in libdir)
REQUIRED_RUNTIME_LIBS: list[tuple[str, list[str]]] = [
    ("libcamera", ["libcamera.so", "libcamera.so.0.8", "libcamera.so.0.7", "libcamera.so.0.6", "libcamera.so.0"]),
    ("libcamera-base", ["libcamera-base.so", "libcamera-base.so.0.8", "libcamera-base.so.0.7", "libcamera-base.so.0.6", "libcamera-base.so.0"]),
    ("libturbojpeg", ["libturbojpeg.so", "libturbojpeg.so.0"]),
    ("libEGL", ["libEGL.so", "libEGL.so.1"]),
    ("libGLESv2", ["libGLESv2.so", "libGLESv2.so.2"]),
    ("libstdc++", ["libstdc++.so", "libstdc++.so.6"]),
    ("libgcc_s", ["libgcc_s.so", "libgcc_s.so.1"]),
]

# Compile units mirroring native/build.sh exactly: (source, opt_flag, extra_inc_keys)
COMPILE_UNITS: list[tuple[str, str, tuple[str, ...]]] = [
    ("fb_lut.cpp", "-O3", ()),
    ("fb_film_cpu.cpp", "-O3", ()),
    ("fb_film_gpu.cpp", "-O3", ("gl",)),
    ("fb_jpeg.cpp", "-O2", ("tj",)),
    ("fb_camera.cpp", "-O2", ("cam",)),
    ("fb_gallery.cpp", "-O2", ("tj",)),
    ("fb_wifi_share.cpp", "-O2", ("tj",)),
    ("fb_video.cpp", "-O2", ()),
    ("main.cpp", "-O2", ("cam", "tj", "gl")),
]


def is_valid_elf_file(path: Path) -> bool:
    """Return True if path resolves to a readable non-empty ELF file (rejects dangling symlinks)."""
    try:
        if not path.is_file():
            return False
        with path.open("rb") as f:
            return f.read(4) == b"\x7fELF"
    except OSError:
        return False


def resolve_runtime_lib(libdir: Path, candidates: list[str]) -> Path | None:
    """Resolve a real ELF shared library file in libdir (works even when Windows lacks symlinks)."""
    for name in candidates:
        cand = libdir / name
        if is_valid_elf_file(cand):
            return cand
    # Also scan versioned prefixes like libcamera.so.0.8.*
    if candidates:
        stem = candidates[0]  # e.g. libcamera.so
        if libdir.is_dir():
            for entry in sorted(libdir.iterdir()):
                if entry.name.startswith(stem + ".") and is_valid_elf_file(entry):
                    return entry
    return None


def find_libstdcxx_headers(sysroot: Path) -> tuple[Path, Path] | None:
    """Locate Debian GCC libstdc++ headers (<sysroot>/usr/include/c++/<ver> and arch dir)."""
    cxx_root = sysroot / "usr" / "include" / "c++"
    arch_root = sysroot / "usr" / "include" / "aarch64-linux-gnu" / "c++"
    if not cxx_root.is_dir():
        return None
    versions: list[tuple[int, str]] = []
    for entry in cxx_root.iterdir():
        if entry.is_dir() and entry.name.isdigit():
            versions.append((int(entry.name), entry.name))
    versions.sort(reverse=True)
    for _, ver in versions:
        inc_cxx = cxx_root / ver
        inc_arch = arch_root / ver
        if (inc_cxx / "vector").is_file() and (inc_arch / "bits" / "c++config.h").is_file():
            return inc_cxx, inc_arch
    return None


def inspect_elf(path: Path) -> dict:
    """Pure-Python ELF64 inspector (works on Windows without readelf/objdump)."""
    data = path.read_bytes()
    if len(data) < 64 or data[:4] != b"\x7fELF":
        raise ValueError(f"not an ELF file: {path}")
    elf_class = data[4]
    elf_data = data[5]
    if elf_class != 2 or elf_data != 1:
        raise ValueError(f"expected ELF64 little-endian, got class={elf_class} data={elf_data}")
    e_type, e_machine = struct.unpack_from("<HH", data, 16)
    e_phoff, e_shoff = struct.unpack_from("<QQ", data, 32)
    e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHHHH", data, 54)

    interp = ""
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        p_type, _, p_offset, _, _, p_filesz = struct.unpack_from("<IIQQQQ", data, off)
        if p_type == 3:  # PT_INTERP
            interp = data[p_offset : p_offset + p_filesz].rstrip(b"\x00").decode("ascii", "ignore")
            break

    shdrs = [
        struct.unpack_from("<IIQQQQIIQQ", data, e_shoff + i * e_shentsize)
        for i in range(e_shnum)
    ]
    shstr_off = shdrs[e_shstrndx][4]

    def gstr(tbl_off: int, idx: int) -> str:
        end = data.index(b"\x00", tbl_off + idx)
        return data[tbl_off + idx : end].decode("ascii", "ignore")

    needed: list[str] = []
    dyn = next((s for s in shdrs if gstr(shstr_off, s[0]) == ".dynamic"), None)
    dynstr = next((s for s in shdrs if gstr(shstr_off, s[0]) == ".dynstr"), None)
    if dyn and dynstr:
        for off in range(dyn[4], dyn[4] + dyn[5], 16):
            tag, val = struct.unpack_from("<qQ", data, off)
            if tag == 1:  # DT_NEEDED
                needed.append(gstr(dynstr[4], val))

    # Scan version requirements and check for accidental LLVM libc++ (NSt3__1) leaks
    glibc_vers = sorted(
        set(m.group(0).decode("ascii") for m in re.finditer(rb"GLIBC_2\.[0-9]+", data)),
        key=lambda s: tuple(int(x) for x in s.split("_")[1].split(".")),
    )
    glibcxx_vers = sorted(
        set(m.group(0).decode("ascii") for m in re.finditer(rb"GLIBCXX_3\.4\.[0-9]+", data)),
        key=lambda s: tuple(int(x) for x in s.split("_")[1].split(".")),
    )
    libcxx_cam_leaks = sorted(
        set(m.group(0).decode("ascii") for m in re.finditer(rb"_ZN9libcamera[^\x00]*NSt3__1[^\x00]*", data))
    )

    return {
        "size": len(data),
        "e_type": e_type,
        "e_machine": e_machine,
        "interp": interp,
        "needed": needed,
        "glibc_max": glibc_vers[-1] if glibc_vers else "none",
        "glibcxx_max": glibcxx_vers[-1] if glibcxx_vers else "none",
        "libcxx_cam_leaks": libcxx_cam_leaks,
    }


def print_sysroot_pull_hint() -> None:
    print(
        "\nTo pull a complete ~15-20 MB cross-sysroot from Cardputer Zero (run once):\n"
        '  ssh pi@<cardputer-zero> "tar -chzf - \\\n'
        "    -C / \\\n"
        "    usr/include/c++ usr/include/aarch64-linux-gnu/c++ \\\n"
        "    usr/lib/aarch64-linux-gnu/libcamera.so.0.8 \\\n"
        "    usr/lib/aarch64-linux-gnu/libcamera-base.so.0.8 \\\n"
        "    usr/lib/aarch64-linux-gnu/libturbojpeg.so.0 \\\n"
        "    usr/lib/aarch64-linux-gnu/libEGL.so.1 \\\n"
        "    usr/lib/aarch64-linux-gnu/libGLESv2.so.2 \\\n"
        "    usr/lib/aarch64-linux-gnu/libstdc++.so.6 \\\n"
        '    usr/lib/aarch64-linux-gnu/libgcc_s.so.1" > filmbox-runtime-sysroot.tar.gz\n'
        "Then extract it on top of your PC filmbox-sysroot directory (e.g. tar -xzf filmbox-runtime-sysroot.tar.gz -C <sysroot>).\n"
    )


def check_sysroot(sysroot: Path) -> tuple[bool, dict]:
    """Validate headers, libstdc++, and runtime .so files in sysroot."""
    inc_usr = sysroot / "usr" / "include"
    inc_arch = inc_usr / "aarch64-linux-gnu"
    inc_cam = inc_usr / "libcamera"
    libdir = sysroot / "usr" / "lib" / "aarch64-linux-gnu"

    missing_hdrs: list[str] = []
    for rel, p in [
        ("libcamera/libcamera.h", inc_cam / "libcamera" / "libcamera.h"),
        ("turbojpeg.h", inc_usr / "turbojpeg.h"),
        ("EGL/egl.h", inc_usr / "EGL" / "egl.h"),
        ("GLES2/gl2.h", inc_usr / "GLES2" / "gl2.h"),
    ]:
        if not p.is_file():
            missing_hdrs.append(rel)

    libstdcxx = find_libstdcxx_headers(sysroot)

    resolved_libs: dict[str, Path] = {}
    missing_libs: list[str] = []
    for key, cands in REQUIRED_RUNTIME_LIBS:
        found = resolve_runtime_lib(libdir, cands)
        if found:
            resolved_libs[key] = found
        else:
            missing_libs.append(f"{key} ({'/'.join(cands[:2])})")

    ok = (not missing_hdrs) and (libstdcxx is not None) and (not missing_libs)
    return ok, {
        "inc_usr": inc_usr,
        "inc_arch": inc_arch,
        "inc_cam": inc_cam,
        "libdir": libdir,
        "missing_hdrs": missing_hdrs,
        "libstdcxx": libstdcxx,
        "resolved_libs": resolved_libs,
        "missing_libs": missing_libs,
    }


def make_zig_env(build_dir: Path) -> dict[str, str]:
    cache_root = build_dir / ".zig-cache"
    tmp_dir = cache_root / "tmp"
    (cache_root / "global").mkdir(parents=True, exist_ok=True)
    (cache_root / "local").mkdir(parents=True, exist_ok=True)
    tmp_dir.mkdir(parents=True, exist_ok=True)
    env = os.environ.copy()
    env.setdefault("ZIG_GLOBAL_CACHE_DIR", str(cache_root / "global"))
    env.setdefault("ZIG_LOCAL_CACHE_DIR", str(cache_root / "local"))
    # Keep linker temp files inside build_dir (avoids Permission denied / AccessDenied
    # in SSH, service, or sandboxed Windows sessions where system %TEMP% is restricted).
    env["TEMP"] = str(tmp_dir)
    env["TMP"] = str(tmp_dir)
    return env


def needs_rebuild(out_path: Path, deps: list[Path]) -> bool:
    if not out_path.is_file():
        return True
    out_mtime = out_path.stat().st_mtime
    for dep in deps:
        if dep.is_file() and dep.stat().st_mtime > out_mtime:
            return True
    return False


def main() -> int:
    ap = argparse.ArgumentParser(description="Cross-compile FilmBox Native (aarch64) using zig c++")
    ap.add_argument(
        "--zig",
        default=os.environ.get("FB_ZIG", "zig"),
        help="Path to zig executable (or set FB_ZIG)",
    )
    ap.add_argument(
        "--sysroot",
        default=os.environ.get("FB_CROSS_SYSROOT", ""),
        help="Path to Cardputer Zero aarch64 sysroot (or set FB_CROSS_SYSROOT)",
    )
    ap.add_argument(
        "--target",
        default=os.environ.get("FB_CROSS_TARGET", DEFAULT_TARGET),
        help=f"Zig target triple (default: {DEFAULT_TARGET})",
    )
    ap.add_argument(
        "--build-dir",
        default=str(SCRIPT_DIR / "build" / "cross-aarch64"),
        help="Output build directory (default: native/build/cross-aarch64)",
    )
    ap.add_argument("--out", default="", help="Override output binary path (default: <build-dir>/filmbox-native)")
    ap.add_argument("--jobs", "-j", type=int, default=max(1, min(8, os.cpu_count() or 4)), help="Parallel compile jobs")
    ap.add_argument("--clean", action="store_true", help="Clean object files before building")
    ap.add_argument("--debug-info", action="store_true", help="Keep DWARF debug info (default: -g0 matching device build.sh)")
    ap.add_argument("--check-sysroot", action="store_true", help="Validate sysroot and exit")
    ap.add_argument("--compile-only", action="store_true", help="Compile all .cpp to aarch64 .o without linking")
    ap.add_argument("--portable-tests", action="store_true", help="Also cross-compile portable aarch64 unit test binaries")
    args = ap.parse_args()

    if not args.sysroot:
        print("ERROR: --sysroot <path> (or FB_CROSS_SYSROOT) is required.", file=sys.stderr)
        return 2

    zig_exe = args.zig
    sysroot = Path(args.sysroot).resolve()
    build_dir = Path(args.build_dir).resolve()
    build_dir.mkdir(parents=True, exist_ok=True)
    out_bin = Path(args.out).resolve() if args.out else (build_dir / "filmbox-native")

    env = make_zig_env(build_dir)

    # Verify zig version
    try:
        zv = subprocess.run([zig_exe, "version"], env=env, capture_output=True, text=True, check=True)
    except (OSError, subprocess.CalledProcessError) as exc:
        print(f"ERROR: failed to execute zig ({zig_exe}): {exc}", file=sys.stderr)
        return 2
    print(f"Zig: {zv.stdout.strip()} | Target: {args.target} | Sysroot: {sysroot}")

    ok, sinfo = check_sysroot(sysroot)
    print(f"Sysroot headers: {'OK' if not sinfo['missing_hdrs'] else 'MISSING ' + ', '.join(sinfo['missing_hdrs'])}")
    if sinfo["libstdcxx"]:
        print(f"Sysroot libstdc++ headers: OK ({sinfo['libstdcxx'][0]})")
    else:
        print("Sysroot libstdc++ headers: MISSING (usr/include/c++/<ver> + usr/include/aarch64-linux-gnu/c++/<ver>)")
    print(
        f"Sysroot runtime .so: {len(sinfo['resolved_libs'])}/{len(REQUIRED_RUNTIME_LIBS)} ready"
        + ("" if not sinfo["missing_libs"] else " | MISSING: " + ", ".join(sinfo["missing_libs"]))
    )

    if args.check_sysroot:
        if not ok:
            print_sysroot_pull_hint()
            return 1
        return 0

    if sinfo["missing_hdrs"]:
        print("ERROR: Missing required -dev headers in sysroot.", file=sys.stderr)
        return 1

    if not args.compile_only and not ok:
        print(
            "\nERROR: Cannot link runnable aarch64 filmbox-native because the sysroot is incomplete.\n"
            "  - libcamera.so.0.8 on Cardputer Zero is a C++ library built with GNU libstdc++.\n"
            "  - Linking requires both the real runtime .so.* files and Debian GCC libstdc++ headers.",
            file=sys.stderr,
        )
        print_sysroot_pull_hint()
        print("Tip: pass --compile-only to verify compilation of all 9 aarch64 .o objects right now.")
        return 1

    if args.clean:
        for obj in build_dir.glob("*.o"):
            obj.unlink(missing_ok=True)
        out_bin.unlink(missing_ok=True)

    # Common C++ flags matching native/build.sh (-g0 matches stock g++ -O2 without DWARF bloat)
    common_cxx = [
        zig_exe,
        "c++",
        "-target",
        args.target,
        "-std=c++20",
        "-g" if args.debug_info else "-g0",
        "-Wall",
        "-Wextra",
        "-Wpedantic",
        f"-I{SRC_DIR}",
    ]
    use_libstdcxx = sinfo["libstdcxx"] is not None
    if use_libstdcxx:
        inc_cxx, inc_cxx_arch = sinfo["libstdcxx"]
        # Use -I (not -isystem) so GCC libstdc++ headers precede zig's built-in -isystem glibc
        # paths and `#include_next <stdlib.h>` inside <cstdlib> resolves cleanly.
        common_cxx += [
            "-nostdinc++",
            f"-I{inc_cxx}",
            f"-I{inc_cxx_arch}",
            f"-I{inc_cxx / 'backward'}",
        ]
    else:
        print("NOTE: Compiling objects with zig's built-in libc++ (--compile-only syntax/codegen check).")

    inc_map = {
        "cam": [f"-I{sinfo['inc_cam']}"],
        "tj": [f"-I{sinfo['inc_usr']}", f"-I{sinfo['inc_arch']}"],
        "gl": [f"-I{sinfo['inc_usr']}"],
    }

    all_headers = list(SRC_DIR.glob("*.hpp")) + list(SRC_DIR.glob("*.inc"))
    t0 = time.monotonic()

    def compile_one(unit: tuple[str, str, tuple[str, ...]]) -> tuple[str, Path, int, str]:
        src_name, opt_flag, inc_keys = unit
        src_path = SRC_DIR / src_name
        obj_path = build_dir / src_name.replace(".cpp", ".o")
        if not needs_rebuild(obj_path, [src_path] + all_headers):
            return src_name, obj_path, 0, "(cached)"
        cmd = list(common_cxx) + [opt_flag]
        for k in inc_keys:
            cmd += inc_map[k]
        cmd += ["-c", str(src_path), "-o", str(obj_path)]
        res = subprocess.run(cmd, env=env, capture_output=True, text=True)
        return src_name, obj_path, res.returncode, res.stderr.strip()

    objs: list[Path] = []
    failed = False
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        futs = [pool.submit(compile_one, u) for u in COMPILE_UNITS]
        for fut in futs:
            src_name, obj_path, rc, msg = fut.result()
            objs.append(obj_path)
            if rc != 0:
                print(f"  FAIL {src_name} (rc={rc}):\n{msg}", file=sys.stderr)
                failed = True
            else:
                info = inspect_elf(obj_path)
                tag = f" ({msg})" if msg and msg == "(cached)" else ""
                print(f"  CXX  {src_name:<18} -> {obj_path.name} ({info['size']:,} B, e_machine=0x{info['e_machine']:02X}){tag}")
                if msg and msg != "(cached)":
                    print(msg)

    if failed:
        return 1

    print(f"Compiled {len(objs)} aarch64 objects in {time.monotonic() - t0:.1f}s.")

    if args.compile_only:
        return 0

    # Link filmbox-native against Debian libstdc++ + runtime .so files in sysroot.
    # Note: Do NOT pass -Wl,-rpath-link here — zig 0.13.0's lld driver rejects it as an
    # unsupported linker arg; passing explicit .so paths + -Wl,--allow-shlib-undefined
    # resolves direct SONAME dependencies cleanly without needing transitive .so files on PC.
    t_link = time.monotonic()
    libdir = sinfo["libdir"]
    rlibs = sinfo["resolved_libs"]
    link_cmd = [
        zig_exe,
        "c++",
        "-target",
        args.target,
        "-nostdlib++",
        *[str(o) for o in objs],
        f"-L{libdir}",
        "-Wl,--allow-shlib-undefined",
        str(rlibs["libcamera"]),
        str(rlibs["libcamera-base"]),
        str(rlibs["libturbojpeg"]),
        str(rlibs["libEGL"]),
        str(rlibs["libGLESv2"]),
        str(rlibs["libstdc++"]),
        str(rlibs["libgcc_s"]),
        "-lm",
        "-ldl",
        "-lpthread",
        "-o",
        str(out_bin),
    ]
    res = subprocess.run(link_cmd, env=env, capture_output=True, text=True)
    if res.returncode != 0:
        print(f"LINK FAILED (rc={res.returncode}):\n{res.stderr}", file=sys.stderr)
        return res.returncode

    info = inspect_elf(out_bin)
    print(f"  LD   {out_bin} ({info['size']:,} bytes) in {time.monotonic() - t_link:.1f}s")
    print(
        f"  ELF  machine=0x{info['e_machine']:02X} (aarch64) interp={info['interp']} "
        f"glibc_max={info['glibc_max']} glibcxx_max={info['glibcxx_max']}"
    )
    print(f"  DT_NEEDED: {', '.join(info['needed'])}")

    if info["e_machine"] != 0xB7:
        print(f"ERROR: Expected e_machine=0xB7 (AArch64), got 0x{info['e_machine']:02X}", file=sys.stderr)
        return 1
    if info["libcxx_cam_leaks"]:
        print(f"ERROR: Detected libc++ ABI leak in libcamera symbols: {info['libcxx_cam_leaks'][:3]}", file=sys.stderr)
        return 1

    if args.portable_tests:
        test_specs: list[tuple[str, list[Path]]] = [
            ("settings_tests", []),
            ("geometry_tests", []),
            ("canvas_tests", []),
            ("lut_tests", [build_dir / "fb_lut.o", build_dir / "fb_film_cpu.o"]),
            ("qr_tests", []),
            ("hdr_tests", []),
            ("imu_tests", []),
            ("live_tests", []),
            ("pair_tests", []),
        ]
        for tn, extra_objs in test_specs:
            t_out = build_dir / tn
            t_cmd = list(common_cxx) + [
                "-O2",
                "-UNDEBUG",
                str(TESTS_DIR / f"{tn}.cpp"),
                *[str(o) for o in extra_objs],
                "-nostdlib++",
                str(rlibs["libstdc++"]),
                str(rlibs["libgcc_s"]),
                "-lm",
                "-lpthread",
                "-o",
                str(t_out),
            ]
            tr = subprocess.run(t_cmd, env=env, capture_output=True, text=True)
            if tr.returncode != 0:
                print(f"  FAIL test {tn}:\n{tr.stderr}", file=sys.stderr)
                return tr.returncode
            print(f"  TEST {tn:<18} -> {t_out.name} ({t_out.stat().st_size:,} B)")

    print(f"Cross-build succeeded in {time.monotonic() - t0:.1f}s.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
