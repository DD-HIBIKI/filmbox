#!/usr/bin/env python3
"""Study §3.3: Measure CyberCam v0.8.1 native C++ end-to-end latency on Cardputer Zero.

Runs an extracted CyberCam v0.8.1 binary (from cybercam_0.8.1_arm64.deb via dpkg-deb -x,
no system installation or root required) in --headless --shots mode so the LCD/APPLaunch
is untouched, and captures 1 warmup + N measured 8 MP (3280x2464) shots per look.

Measures (3280x2464, 5 reps per look, median):
  - snapshot_copy_ms   : CyberCam SNAPSHOT_COPY_MS (DMA-BUF -> 12 MB YUV420 RAM)
  - jpeg_saved_ms      : CyberCam JPEG_SAVED_MS (frame grab -> filter -> libjpeg -> link() on SD)
  - est_shutter_ms     : jpeg_saved_ms + 0.5*(1000/fps) (expected shutter-press -> visible file
                         including half-frame arrival wait at live 8 MP stream cadence)
  - first_frame_ms     : camera open -> first 8 MP frame
  - live_fps           : 8 MP continuous stream FPS reported by CyberCam
  - rss_mb             : CyberCam process RSS while streaming & encoding 8 MP

Note: CyberCam v0.8.1's interactive UI defaults to save_original=1, which calls write_jpeg()
twice sequentially on the same in-memory YUV420 frame (native/src/filters.hpp:102):
  save_original=0 (measured directly here): copy + filter + 1x write_jpeg
  save_original=1 (dual capture):           copy + 1x write_jpeg(NORMAL) + filter + 1x write_jpeg(LOOK)

Usage on Cardputer Zero (stop FilmBox UI first):
  python3 tools/bench_study_3_3_cybercam.py /tmp/cybercam081/usr/lib/cybercam/bin/cybercam-native
"""
import argparse
import json
import os
import re
import shutil
import signal
import statistics
import subprocess
import sys
import time
from pathlib import Path


def med(vals):
    return round(statistics.median(vals), 1)


def proc_rss_mb(pid):
    try:
        for ln in Path(f"/proc/{pid}/status").read_text().splitlines():
            if ln.startswith("VmRSS:"):
                return round(int(ln.split()[1]) / 1024.0, 1)
    except OSError:
        pass
    return None


def cma_avail():
    info = {}
    for ln in Path("/proc/meminfo").read_text().splitlines():
        k = ln.split(":")[0]
        if k in ("MemAvailable", "CmaFree"):
            info[k] = round(int(ln.split()[1]) / 1024.0, 1)
    return info


def run_headless_case(bin_path, out_root, look, reps=5, size="3280x2464", buffers=1):
    tag = f"{size}_{look}"
    case_dir = out_root / tag
    if case_dir.exists():
        shutil.rmtree(case_dir)
    case_dir.mkdir(parents=True, exist_ok=True)

    shots = reps + 1  # 1 warmup + reps measured
    cmd = [
        str(bin_path),
        "--headless",
        "--size", size,
        "--camera-buffers", str(buffers),
        "--filter", look,
        "--shots", str(shots),
        "--seconds", "45",
        "--output", str(case_dir),
    ]
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                         text=True, bufsize=1, start_new_session=True)
    lines = []
    rss_samples = []
    mem_samples = []
    first_frame_ms = None
    fps_vals = []
    copies = []
    saved = []

    try:
        assert p.stdout is not None
        for ln in p.stdout:
            ln = ln.rstrip("\r\n")
            lines.append(ln)
            m = re.match(r"FIRST_FRAME_MS\s+([0-9.]+)", ln)
            if m:
                first_frame_ms = float(m.group(1))
            m = re.match(r"FPS\s+([0-9.]+)", ln)
            if m:
                fps_vals.append(float(m.group(1)))
                r = proc_rss_mb(p.pid)
                if r is not None:
                    rss_samples.append(r)
                mem_samples.append(cma_avail())
            m = re.match(r"SNAPSHOT_COPY_MS\s+([0-9.]+)", ln)
            if m:
                copies.append(float(m.group(1)))
            m = re.match(r"JPEG_SAVED_MS\s+([0-9.]+)\s+(.+)", ln)
            if m:
                ms_val = float(m.group(1))
                fpath = Path(m.group(2).strip())
                kb = round(fpath.stat().st_size / 1024.0, 1) if fpath.exists() else 0.0
                idx = len(saved)
                saved.append({"idx": idx, "jpeg_saved_ms": ms_val, "file": fpath.name, "kb": kb})
                lbl = "warm" if idx == 0 else f"rep {idx}"
                c_ms = copies[idx] if idx < len(copies) else None
                print(f"  [{tag}] {lbl}: copy={c_ms or 0:5.1f}ms  jpeg_saved={ms_val:6.1f}ms  "
                      f"file={fpath.name} ({kb}KB)")
                if len(saved) >= shots:
                    # Wait briefly for any trailing FPS line, then stop cleanly
                    time.sleep(0.2)
                    os.killpg(p.pid, signal.SIGTERM)
                    break
        try:
            p.wait(timeout=10)
        except subprocess.TimeoutExpired:
            os.killpg(p.pid, signal.SIGKILL)
            p.wait(timeout=5)
    finally:
        if p.poll() is None:
            try:
                os.killpg(p.pid, signal.SIGKILL)
            except Exception:
                pass
        shutil.rmtree(case_dir, ignore_errors=True)

    # Discard idx=0 warmup
    m_copies = copies[1:shots]
    m_saved = [s["jpeg_saved_ms"] for s in saved[1:shots]]
    if len(m_saved) < reps:
        raise RuntimeError(f"Only got {len(m_saved)}/{reps} shots; log tail:\n" + "\n".join(lines[-20:]))

    fps_med = round(statistics.median(fps_vals), 2) if fps_vals else None
    half_frame_ms = round(500.0 / fps_med, 1) if fps_med else None
    saved_med = med(m_saved)
    est_shutter = round(saved_med + half_frame_ms, 1) if half_frame_ms else None

    return {
        "tag": tag,
        "look": look,
        "size": size,
        "first_frame_ms": first_frame_ms,
        "fps_med": fps_med,
        "frame_period_ms": round(1000.0 / fps_med, 1) if fps_med else None,
        "rss_peak_mb": max(rss_samples) if rss_samples else None,
        "mem_samples": mem_samples[-2:],
        "copy_med_ms": med(m_copies) if m_copies else None,
        "copy_all_ms": m_copies,
        "jpeg_saved_med_ms": saved_med,
        "jpeg_saved_all_ms": m_saved,
        "est_shutter_to_saved_med_ms": est_shutter,
        "kb_med": med([s["kb"] for s in saved[1:shots]]),
    }


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("binary", help="Path to extracted cybercam-native binary")
    ap.add_argument("--reps", type=int, default=5)
    args = ap.parse_args()

    out_root = Path.home() / "Pictures" / "FilmBox" / ".bench_3_3_cybercam"
    out_root.mkdir(parents=True, exist_ok=True)
    results = {}

    print(f"=== Study §3.3: CyberCam v0.8.1 End-to-End Benchmark (REPS={args.reps}) ===")
    print(f"Binary: {args.binary} | mem={cma_avail()}")

    for look in ("NORMAL", "PORTRA400", "CINEMA", "GBOY"):
        print(f"\n--- 3280x2464 {look} (1 buffer, headless --shots {args.reps + 1}) ---")
        try:
            res = run_headless_case(args.binary, out_root, look, reps=args.reps)
            results[f"8mp_{look}"] = res
            print(f"  => MEDIAN 8MP {look}: copy={res['copy_med_ms']}ms  "
                  f"jpeg_saved={res['jpeg_saved_med_ms']}ms  "
                  f"est_shutter->saved={res['est_shutter_to_saved_med_ms']}ms "
                  f"(fps={res['fps_med']}, first_frame={res['first_frame_ms']}ms, "
                  f"rss_peak={res['rss_peak_mb']}MB)")
        except Exception as exc:
            print(f"  => FAILED {look}: {exc}")
            results[f"8mp_{look}"] = {"error": str(exc)}

    # Also compute dual-capture (save_original=1) estimate from measured NORMAL + LOOK
    if "8mp_NORMAL" in results and "jpeg_saved_med_ms" in results["8mp_NORMAL"]:
        norm_enc = results["8mp_NORMAL"]["jpeg_saved_med_ms"] - (results["8mp_NORMAL"]["copy_med_ms"] or 0)
        print(f"\n  Derived single write_jpeg(8MP q90) time: ~{norm_enc:.1f}ms")
        for look in ("PORTRA400", "CINEMA", "GBOY"):
            r = results.get(f"8mp_{look}", {})
            if "jpeg_saved_med_ms" in r:
                dual_saved = round(r["jpeg_saved_med_ms"] + norm_enc, 1)
                print(f"  Estimated save_original=1 (dual JPEG) {look}: "
                      f"jpeg_saved~={dual_saved}ms (+{norm_enc:.1f}ms for _NORMAL.jpg)")

    shutil.rmtree(out_root, ignore_errors=True)
    Path("/tmp/bench_3_3_results.json").write_text(json.dumps(results, indent=2), encoding="utf-8")
    print("\nJSON saved to /tmp/bench_3_3_results.json")


if __name__ == "__main__":
    main()
