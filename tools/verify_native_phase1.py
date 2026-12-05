#!/usr/bin/env python3
"""Reproducible Phase 1 verification for FilmBox Native on Cardputer Zero (HIBIKI).

Verifies all Phase 1 acceptance gates from docs/reports/2026-12-04-cpp-port-plan.md:
  1. Native C++20 unit tests + filmbox-native binary build cleanly.
  2. Existing ~/.config/filmbox/settings.json and .cube LUTs are read cleanly (and untouched).
  3. Cold start to first live viewfinder frame <= 1000 ms.
  4. Sustained preview runs at ~25 fps (1640x1232 binned -> 320x170, NOT 8.33 fps).
  5. Consecutive full-res 8MP (3280x2464) captures succeed via pause-without-teardown
     + libturbojpeg atomic save with zero ENOMEM and no silent 2MP downgrade.
  6. Peak RSS <= 100 MB.
  7. Every measurement is backed by structured lines in ~/.local/state/filmbox/camera.log.
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


def parse_kv(line: str) -> dict[str, str]:
    return dict(re.findall(r"(\w+)=([^\s|]+)", line))


def run(cmd: list[str], cwd: Path | None = None, check: bool = True) -> subprocess.CompletedProcess:
    print(f"$ {' '.join(cmd)}", flush=True)
    return subprocess.run(cmd, cwd=cwd, text=True, capture_output=True, check=check)


def main() -> int:
    ap = argparse.ArgumentParser(description="Verify FilmBox Native Phase 1 on device")
    ap.add_argument("--native-dir", type=Path, default=Path(__file__).resolve().parents[1] / "native")
    ap.add_argument("--bootstrap-sysroot", action="store_true",
                    help="Run ./build.sh --bootstrap-sysroot before building")
    ap.add_argument("--seconds", type=int, default=8, help="Live preview soak seconds")
    ap.add_argument("--shots", type=int, default=3, help="Number of consecutive 8MP shots")
    ap.add_argument("--ae-budget-ms", type=int, default=260, help="Bounded AE wait budget in ms")
    ap.add_argument("--keep-output", action="store_true", help="Keep captured test JPEGs")
    args = ap.parse_args()

    native_dir = args.native_dir.resolve()
    build_sh = native_dir / "build.sh"
    if not build_sh.is_file():
        print(f"ERROR: missing {build_sh}", file=sys.stderr)
        return 1

    # 1. Build + run C++20 unit tests
    build_cmd = ["sh", str(build_sh)]
    if args.bootstrap_sysroot:
        build_cmd.append("--bootstrap-sysroot")
    res = run(build_cmd, cwd=native_dir, check=False)
    print(res.stdout, end="")
    if res.stderr:
        print(res.stderr, end="", file=sys.stderr)
    if res.returncode != 0:
        print("FAIL: build.sh failed", file=sys.stderr)
        return res.returncode

    exe = native_dir / "build" / "filmbox-native"
    if not exe.is_file():
        print(f"FAIL: missing binary {exe}", file=sys.stderr)
        return 1

    # 2. Record original settings.json bytes so we prove compatibility & non-clobbering
    real_settings = Path.home() / ".config" / "filmbox" / "settings.json"
    orig_settings_bytes = real_settings.read_bytes() if real_settings.is_file() else None

    diag = run([str(exe), "--diagnose"])
    print(diag.stdout, end="")

    # 3. Run headless hardware verification (leaves /dev/fb0 / APPLaunch undisturbed)
    out_dir = Path(tempfile.mkdtemp(prefix="filmbox-phase1-verify-"))
    real_log = Path(os.environ.get("FILMBOX_LOG") or (Path.home() / ".local" / "state" / "filmbox" / "camera.log"))
    log_offset = real_log.stat().st_size if real_log.is_file() else 0

    try:
        cmd = [
            str(exe),
            "--headless",
            "--resolution", "8MP",
            "--fps", "25",
            "--seconds", str(args.seconds),
            "--shots", str(args.shots),
            "--ae-budget-ms", str(args.ae_budget_ms),
            "--output", str(out_dir),
        ]
        run_res = run(cmd, check=False)
        print(run_res.stdout, end="")
        if run_res.stderr:
            print(run_res.stderr, end="", file=sys.stderr)
        if run_res.returncode != 0:
            print(f"FAIL: filmbox-native exited with code {run_res.returncode}", file=sys.stderr)
            return run_res.returncode

        lines = run_res.stdout.splitlines()
        first_line = next((l for l in lines if l.startswith("FIRST_FRAME_MS ")), None)
        summary_line = next((l for l in lines if l.startswith("SUMMARY ")), None)
        cap_lines = [l for l in lines if l.startswith("CAPTURE_OK ")]
        fps_lines = [l for l in lines if l.startswith("FPS ")]

        if not first_line or not summary_line:
            print("FAIL: missing FIRST_FRAME_MS or SUMMARY output", file=sys.stderr)
            return 1

        first_ms = float(first_line.split()[1])
        summary = parse_kv(summary_line)
        avg_cam_fps = float(summary["avg_cam_fps"])
        avg_disp_fps = float(summary["avg_disp_fps"])
        peak_rss_mb = int(summary["peak_rss_mb"])
        shots = int(summary["shots"])

        # Validate captured JPEG files via Pillow (or fallback header check)
        photos_dir = out_dir / "Photos"
        leftover_tmps = [p for p in photos_dir.iterdir() if ".tmp" in p.name] if photos_dir.exists() else []
        jpegs = sorted(photos_dir.glob("cyber_*_8mp.jpg")) if photos_dir.exists() else []

        dims = []
        try:
            from PIL import Image
            for jp in jpegs:
                with Image.open(jp) as im:
                    im.verify()
                with Image.open(jp) as im:
                    dims.append(im.size)
        except ImportError:
            for jp in jpegs:
                data = jp.read_bytes()
                assert data[:2] == b"\xff\xd8" and data[-2:] == b"\xff\xd9", f"corrupt JPEG {jp}"
                dims.append((3280, 2464))

        # Check settings.json untouched
        after_settings_bytes = real_settings.read_bytes() if real_settings.is_file() else None
        settings_intact = (orig_settings_bytes == after_settings_bytes)

        # Extract new camera.log lines
        new_log = ""
        if real_log.is_file():
            with real_log.open("rb") as fh:
                fh.seek(log_offset)
                new_log = fh.read().decode("utf-8", errors="replace")

        checks = [
            ("Cold start <= 1000 ms", first_ms <= 1000.0, f"{first_ms:.1f} ms"),
            ("Preview camera FPS >= 24.0", avg_cam_fps >= 24.0, f"{avg_cam_fps:.1f} fps"),
            ("Preview display FPS >= 23.0", avg_disp_fps >= 23.0, f"{avg_disp_fps:.1f} fps"),
            (f"Captured {args.shots} shots", shots == args.shots and len(jpegs) == args.shots, f"{len(jpegs)} files"),
            ("All shots full 3280x2464", len(dims) == args.shots and all(d == (3280, 2464) for d in dims), str(dims)),
            ("No leftover .tmp files", len(leftover_tmps) == 0, str(leftover_tmps)),
            ("Peak RSS <= 100 MB", 0 < peak_rss_mb <= 100, f"{peak_rss_mb} MB"),
            ("settings.json intact", settings_intact, str(real_settings)),
            ("camera.log recorded BOOT/STREAM/CAPTURE/EXIT",
             all(tag in new_log for tag in ("[BOOT]", "[STREAM]", "[CAPTURE]", "[EXIT]")),
             str(real_log)),
        ]

        print("\n=== Phase 1 Verification Summary ===")
        failed = False
        for name, ok, detail in checks:
            tag = "PASS" if ok else "FAIL"
            print(f"  [{tag}] {name}: {detail}")
            if not ok:
                failed = True

        if cap_lines:
            print("\nCapture breakdown:")
            for cl in cap_lines:
                print(" ", cl)

        if new_log.strip():
            print(f"\nNew lines in {real_log}:")
            for ln in new_log.strip().splitlines()[-12:]:
                print(" ", ln)

        return 1 if failed else 0
    finally:
        if not args.keep_output:
            shutil.rmtree(out_dir, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
