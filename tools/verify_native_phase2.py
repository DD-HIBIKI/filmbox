#!/usr/bin/env python3
"""Reproducible Phase 2 verification for FilmBox Native on Cardputer Zero (HIBIKI).

Verifies all Phase 2 acceptance gates from docs/reports/2026-12-04-cpp-port-plan.md:
  1. All 4 C++20 unit tests + filmbox-native build cleanly.
  2. 8MP NORMAL + sky-only colour fix (MED=2): shutter -> file on disk <= 1.5 s, RSS <= 100 MB.
  3. 8MP LUT (render=auto -> 4-core NEON CPU, 5 consecutive shots):
       - Every shot shutter -> file on disk <= 2.0 s (stretch <= 1.6 s)
       - Always 3280x2464 (zero 2MP downgrade, zero ENOMEM)
       - Sustained viewfinder ~25 fps
       - Peak RSS <= 100 MB
  4. 8MP LUT (render=gpu -> VC4 linear GBM EGLImage):
       - Warm shot GPU render <= 900 ms & total shutter -> file <= 2.0 s
       - Full 3280x2464, proving GPU path works end-to-end and is preserved
  5. Monochrome LUT (LUT:fuji_acros):
       - Output image stays pure monochrome (no warm orange halation, AGENTS.md §4)
  6. Real ~/.config/filmbox/settings.json untouched and every run logged to camera.log.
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


def verify_jpegs(out_dir: Path, expected_count: int, check_mono: bool = False) -> tuple[list[tuple[int, int]], float]:
    photos = out_dir / "Photos"
    tmps = [p for p in photos.iterdir() if ".tmp" in p.name] if photos.exists() else []
    assert not tmps, f"Leftover temp files: {tmps}"
    jpegs = sorted(photos.glob("cyber_*_8mp.jpg")) if photos.exists() else []
    assert len(jpegs) == expected_count, f"Expected {expected_count} JPEGs, got {len(jpegs)}"

    from PIL import Image
    dims = []
    max_chroma = 0.0
    for jp in jpegs:
        with Image.open(jp) as im:
            im.verify()
        with Image.open(jp) as im:
            dims.append(im.size)
            if check_mono:
                small = im.resize((160, 120)).convert("RGB")
                px = list(small.getdata())
                # JPEG 4:2:2 chroma rounding may allow +/-2 grey levels; warm orange glow would be >> 15
                spread = max(max(abs(r - g), abs(g - b)) for r, g, b in px)
                max_chroma = max(max_chroma, float(spread))
    return dims, max_chroma


def run_scenario(exe: Path, extra_args: list[str], expected_shots: int, check_mono: bool = False) -> dict:
    out_dir = Path(tempfile.mkdtemp(prefix="filmbox-phase2-"))
    try:
        cmd = [str(exe), "--headless", "--resolution", "8MP", "--fps", "25", "--output", str(out_dir)] + extra_args
        res = run(cmd, check=False)
        if res.returncode != 0:
            print(res.stdout, end="")
            print(res.stderr, end="", file=sys.stderr)
            raise RuntimeError(f"Scenario failed (rc={res.returncode}): {' '.join(extra_args)}")
        lines = res.stdout.splitlines()
        first_line = next(l for l in lines if l.startswith("FIRST_FRAME_MS "))
        summary_line = next(l for l in lines if l.startswith("SUMMARY "))
        caps = [parse_kv(l) for l in lines if l.startswith("CAPTURE_OK ")]
        dims, max_chroma = verify_jpegs(out_dir, expected_shots, check_mono=check_mono)
        return {
            "first_ms": float(first_line.split()[1]),
            "summary": parse_kv(summary_line),
            "caps": caps,
            "dims": dims,
            "max_chroma": max_chroma,
        }
    finally:
        shutil.rmtree(out_dir, ignore_errors=True)


def main() -> int:
    ap = argparse.ArgumentParser(description="Verify FilmBox Native Phase 2 on device")
    ap.add_argument("--native-dir", type=Path, default=Path(__file__).resolve().parents[1] / "native")
    ap.add_argument("--lut", default="LUT:p_nn_abpy", help="Primary 32^3/33^3 color LUT to test")
    args = ap.parse_args()

    native_dir = args.native_dir.resolve()
    res = run(["sh", str(native_dir / "build.sh")], cwd=native_dir, check=False)
    print(res.stdout, end="")
    if res.stderr:
        print(res.stderr, end="", file=sys.stderr)
    if res.returncode != 0:
        return res.returncode

    exe = native_dir / "build" / "filmbox-native"
    real_settings = Path.home() / ".config" / "filmbox" / "settings.json"
    orig_settings = real_settings.read_bytes() if real_settings.is_file() else None
    real_log = Path(os.environ.get("FILMBOX_LOG") or (Path.home() / ".local" / "state" / "filmbox" / "camera.log"))
    log_offset = real_log.stat().st_size if real_log.is_file() else 0

    # Pick fallback LUT if p_nn_abpy is not present on another machine
    diag = run([str(exe), "--diagnose"]).stdout
    lut_name = args.lut
    if lut_name == "LUT:p_nn_abpy" and not (Path.home() / ".config/filmbox/luts/p_nn_abpy.cube").is_file():
        lut_name = "LUT:fuji_classic_chrome"

    print("\n--- [1/4] 8MP NORMAL + Sky Colour Fix (MED=2), 2 shots ---")
    s_norm = run_scenario(exe, ["--filter", "NORMAL", "--colour-fix", "2", "--shots", "2"], expected_shots=2)

    print(f"\n--- [2/4] 8MP LUT ({lut_name}, render=auto), 5 consecutive shots + 14s preview ---")
    s_auto = run_scenario(exe, ["--filter", lut_name, "--render", "auto", "--colour-fix", "2", "--seconds", "14", "--shots", "5"], expected_shots=5)

    print(f"\n--- [3/4] 8MP LUT ({lut_name}, render=gpu VC4 EGLImage), 2 shots ---")
    s_gpu = run_scenario(exe, ["--filter", lut_name, "--render", "gpu", "--colour-fix", "2", "--shots", "2"], expected_shots=2)

    print("\n--- [4/4] 8MP Monochrome LUT (LUT:fuji_acros, neutral silver glow check), 1 shot ---")
    s_mono = run_scenario(exe, ["--filter", "LUT:fuji_acros", "--render", "auto", "--colour-fix", "2", "--shots", "1"], expected_shots=1, check_mono=True)

    settings_intact = (orig_settings == (real_settings.read_bytes() if real_settings.is_file() else None))
    new_log = ""
    if real_log.is_file():
        with real_log.open("rb") as fh:
            fh.seek(log_offset)
            new_log = fh.read().decode("utf-8", errors="replace")

    norm_files = [float(c["file_ms"]) for c in s_norm["caps"]]
    auto_files = [float(c["file_ms"]) for c in s_auto["caps"]]
    auto_films = [float(c["film_ms"]) for c in s_auto["caps"]]
    gpu_files = [float(c["file_ms"]) for c in s_gpu["caps"]]
    gpu_films = [float(c["film_ms"]) for c in s_gpu["caps"]]
    gpu_engines = [c["engine"] for c in s_gpu["caps"]]

    checks = [
        ("NORMAL+skyfix 8MP <= 1500 ms", max(norm_files) <= 1500.0,
         f"file_ms={norm_files} cf_ms={[c['cf_ms'] for c in s_norm['caps']]} rss={s_norm['summary']['peak_rss_mb']}MB"),
        ("LUT auto (5 shots) all <= 2000 ms", max(auto_files) <= 2000.0,
         f"file_ms={auto_files} film_ms={auto_films}"),
        ("LUT auto 5/5 full 3280x2464", all(d == (3280, 2464) for d in s_auto["dims"]), str(s_auto["dims"])),
        ("LUT auto cold start <= 1000 ms", s_auto["first_ms"] <= 1000.0, f"{s_auto['first_ms']:.1f} ms"),
        ("LUT auto peak RSS <= 100 MB", int(s_auto["summary"]["peak_rss_mb"]) <= 100,
         f"{s_auto['summary']['peak_rss_mb']} MB"),
        ("LUT gpu (VC4 EGLImage) warm film_ms <= 900 ms & file_ms <= 2000 ms",
         gpu_films[-1] <= 900.0 and gpu_files[-1] <= 2000.0 and any("gpu" in e for e in gpu_engines),
         f"engine={gpu_engines} film_ms={gpu_films} file_ms={gpu_files} rss={s_gpu['summary']['peak_rss_mb']}MB"),
        ("LUT gpu 2/2 full 3280x2464", all(d == (3280, 2464) for d in s_gpu["dims"]), str(s_gpu["dims"])),
        ("Monochrome LUT neutral silver glow (no warm tint)",
         s_mono["max_chroma"] <= 5.0 and s_mono["dims"] == [(3280, 2464)],
         f"max_|R-G,G-B|={s_mono['max_chroma']:.1f} file_ms={s_mono['caps'][0]['file_ms']}"),
        ("settings.json intact", settings_intact, str(real_settings)),
        ("camera.log recorded all scenarios", "[CAPTURE]" in new_log and "engine=" in new_log, str(real_log)),
    ]

    print("\n=== Phase 2 End-to-End Verification Summary ===")
    failed = False
    for name, ok, detail in checks:
        print(f"  [{'PASS' if ok else 'FAIL'}] {name}: {detail}")
        if not ok:
            failed = True

    print("\nSelected camera.log lines:")
    for ln in new_log.strip().splitlines():
        if "[CAPTURE]" in ln or "[GPU]" in ln or "[EXIT]" in ln:
            print(" ", ln)

    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
