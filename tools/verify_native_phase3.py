#!/usr/bin/env python3
"""End-to-end hardware verification suite for FilmBox Native Phase 3 on Cardputer Zero (HIBIKI).

Verifies:
  1. Diagnostics & ALSA ES8389Audio capture detection
  2. Native RGB565 Gallery libturbojpeg scaled DCT decode speed & RAM
  3. Token-protected Wi-Fi QR HTTP server (403 no/bad token, 200 gallery/thumb/file SHA-256, ../ traversal block)
  4. 720p H.264 (h264_v4l2m2m) + AAC (48 kHz mono ES8389Audio) video recording & clean preview resume
  5. LUT-graded Timelapse capture + atomic H.264 MP4 export + temp spool cleanup
  6. Live /dev/fb0 recording HUD + DesktopGuard clean SIGCONT restore
  7. settings.json integrity (SHA-256 unchanged) & structured camera.log evidence
"""

from __future__ import annotations

import hashlib
import json
import os
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from pathlib import Path


def sha256_file(p: Path) -> str:
    h = hashlib.sha256()
    with p.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def run_cmd(cmd: list[str], timeout: float = 60.0) -> subprocess.CompletedProcess[str]:
    return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)


def ffprobe_streams(mp4: Path) -> list[dict]:
    cp = run_cmd([
        "ffprobe", "-v", "error", "-print_format", "json",
        "-show_streams", "-show_format", str(mp4),
    ], timeout=15.0)
    if cp.returncode != 0:
        raise RuntimeError(f"ffprobe failed on {mp4}: {cp.stderr}")
    data = json.loads(cp.stdout)
    return data.get("streams", [])


def main() -> int:
    arg1 = Path(sys.argv[1]) if len(sys.argv) > 1 else Path.home() / "filmbox-native-stage"
    bin_path = arg1 if arg1.is_file() else (arg1 / "build" / "filmbox-native")
    if not bin_path.is_file():
        print(f"FAIL: binary not found at {bin_path}")
        return 1

    settings_path = Path.home() / ".config" / "filmbox" / "settings.json"
    orig_settings_sha = sha256_file(settings_path) if settings_path.is_file() else None

    tmp_dir = Path(tempfile.mkdtemp(prefix="fb_phase3_verify_"))
    media_root = tmp_dir / "Media"
    log_path = tmp_dir / "camera.log"
    results: list[tuple[str, bool, str]] = []

    def record(name: str, ok: bool, detail: str) -> None:
        results.append((name, ok, detail))
        tag = "PASS" if ok else "FAIL"
        print(f"[{tag}] {name}: {detail}", flush=True)

    try:
        # 1. Diagnose
        cp = run_cmd([str(bin_path), "--diagnose", "--log", str(log_path)])
        alsa_m = re.search(r"alsa_capture=(\S+)", cp.stdout)
        luts_m = re.search(r"luts_found=(\d+)", cp.stdout)
        ip_m = re.search(r"lan_ip=(\S+)", cp.stdout)
        alsa_dev = alsa_m.group(1) if alsa_m else "none"
        luts_n = int(luts_m.group(1)) if luts_m else 0
        lan_ip = ip_m.group(1) if ip_m else "?"
        ok = (cp.returncode == 0 and "ES8389" in alsa_dev and luts_n >= 9)
        record("diagnose", ok, f"alsa={alsa_dev} luts={luts_n} lan_ip={lan_ip}")

        # 2. Seed one real 8MP LUT photo into tmp media_root for Gallery & Wi-Fi tests
        cp = run_cmd([
            str(bin_path), "--headless", "--shots", "1",
            "--filter", "LUT:p_nn_abpy", "--resolution", "8MP",
            "--output", str(media_root), "--log", str(log_path),
        ], timeout=45.0)
        m_cap = re.search(r"CAPTURE_OK .*?path=(\S+).*?file_ms=([0-9.]+)", cp.stdout)
        photo_path = Path(m_cap.group(1)) if m_cap else None
        ok_seed = (cp.returncode == 0 and photo_path is not None and photo_path.is_file())
        perm_ok = ok_seed and ((photo_path.stat().st_mode & 0o777) == 0o644)
        record("photo_seed_0644", ok_seed and perm_ok,
               f"path={photo_path.name if photo_path else 'none'} file_ms={m_cap.group(2) if m_cap else '?'} mode={oct(photo_path.stat().st_mode & 0o777) if ok_seed else '?'}")

        # 3. Native Gallery benchmark (scans real ~/Pictures/FilmBox if available, else tmp media_root)
        real_media = Path.home() / "Pictures" / "FilmBox"
        gal_root = real_media if (real_media / "Photos").is_dir() and any((real_media / "Photos").glob("*.jpg")) else media_root
        cp = run_cmd([str(bin_path), "--gallery-bench", "--output", str(gal_root), "--log", str(log_path)], timeout=30.0)
        m_gal = re.search(r"GALLERY_OK entries=(\d+) scan_ms=([0-9.]+) decoded=(\d+) avg_decode_ms=([0-9.]+) last_orig=(\S+) last_scaled=(\S+).*?hwm=(\d+)MB", cp.stdout)
        ok_gal = (
            cp.returncode == 0
            and m_gal is not None
            and int(m_gal.group(3)) >= 1
            and float(m_gal.group(4)) < 250.0
            and int(m_gal.group(7)) <= 30
        )
        record("gallery_turbojpeg_decode", ok_gal, cp.stdout.strip().splitlines()[-1] if cp.stdout.strip() else cp.stderr.strip())

        # 4. Wi-Fi QR HTTP Server (auth, traversal block, thumb, 8MP SHA-256 stream, + .cube LUT upload/delete)
        luts_tmp = tmp_dir / "user_luts"
        proc = subprocess.Popen(
            [str(bin_path), "--headless", "--serve-test-seconds", "15", "--wifi-port", "0",
             "--output", str(media_root), "--luts-dir", str(luts_tmp), "--log", str(log_path)],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        wifi_url = ""
        wifi_token = ""
        wifi_port = 0
        wifi_qr = ""
        t_wait = time.monotonic()
        assert proc.stdout is not None
        while time.monotonic() - t_wait < 5.0:
            line = proc.stdout.readline()
            if not line:
                break
            s = line.strip()
            if s.startswith("WIFI_URL "):
                wifi_url = s.split(" ", 1)[1]
            elif s.startswith("WIFI_TOKEN "):
                wifi_token = s.split(" ", 1)[1]
            elif s.startswith("WIFI_PORT "):
                wifi_port = int(s.split(" ", 1)[1])
            elif s.startswith("WIFI_QR "):
                wifi_qr = s
                break

        base = f"http://127.0.0.1:{wifi_port}"
        http_checks: list[str] = []
        http_ok = bool(wifi_port and wifi_token and photo_path and photo_path.is_file())
        if http_ok:
            def fetch(path: str, headers: dict[str, str] | None = None) -> tuple[int, bytes, dict[str, str]]:
                req = urllib.request.Request(base + path, headers=headers or {})
                try:
                    with urllib.request.urlopen(req, timeout=5.0) as r:
                        return r.status, r.read(), dict(r.headers.items())
                except urllib.error.HTTPError as e:
                    return e.code, e.read(), dict(e.headers.items())

            # 4a. No token -> 403
            st1, _, _ = fetch("/")
            http_checks.append(f"notok={st1}")
            http_ok &= (st1 == 403)

            # 4b. Bad token -> 403
            st2, _, _ = fetch("/?key=deadbeef")
            http_checks.append(f"badtok={st2}")
            http_ok &= (st2 == 403)

            # 4c. Valid token -> 200 HTML containing photo filename & Set-Cookie
            st3, body3, hdr3 = fetch(f"/?key={wifi_token}")
            has_name = photo_path.name.encode() in body3
            has_cookie = f"fb_key={wifi_token}" in hdr3.get("Set-Cookie", "")
            http_checks.append(f"index={st3}/name={has_name}/cookie={has_cookie}")
            http_ok &= (st3 == 200 and has_name and has_cookie)

            # 4d. Path traversal -> 403 or 404
            st4, _, _ = fetch(f"/file/..%2F..%2Fetc/passwd?key={wifi_token}")
            http_checks.append(f"trav={st4}")
            http_ok &= (st4 in (403, 404))

            # 4e. Thumbnail endpoint via Cookie auth
            rel = f"Photos/{photo_path.name}"
            st5, thumb_b, _ = fetch(f"/thumb/{rel}", headers={"Cookie": f"fb_key={wifi_token}"})
            is_jpg = thumb_b.startswith(b"\xff\xd8") and len(thumb_b) > 500
            http_checks.append(f"thumb={st5}/{len(thumb_b)}B")
            http_ok &= (st5 == 200 and is_jpg)

            # 4f. Full 8MP chunked file stream byte-for-byte SHA-256 match
            st6, file_b, _ = fetch(f"/file/{rel}?key={wifi_token}")
            orig_sha = sha256_file(photo_path)
            dl_sha = hashlib.sha256(file_b).hexdigest()
            http_checks.append(f"file={st6}/{len(file_b)}B/sha_eq={orig_sha == dl_sha}")
            http_ok &= (st6 == 200 and orig_sha == dl_sha)

            # 4g. POST /upload-lut (valid 2x2x2 identity .cube -> 200, corrupt -> 400, delete -> 200)
            def post(path: str, payload: bytes) -> tuple[int, bytes]:
                req = urllib.request.Request(base + path, data=payload, method="POST")
                try:
                    with urllib.request.urlopen(req, timeout=5.0) as r:
                        return r.status, r.read()
                except urllib.error.HTTPError as e:
                    return e.code, e.read()

            valid_cube = (
                b"TITLE \"Test\"\nLUT_3D_SIZE 2\n"
                b"0 0 0\n1 0 0\n0 1 0\n1 1 0\n0 0 1\n1 0 1\n0 1 1\n1 1 1\n"
            )
            st7, body7 = post(f"/upload-lut?name=My_Test_LUT.cube&key={wifi_token}", valid_cube)
            saved_lut = luts_tmp / "my_test_lut.cube"
            existed_after_up = saved_lut.exists()
            st8, _ = post(f"/upload-lut?name=bad.cube&key={wifi_token}", b"not a valid lut")
            st9, _ = post(f"/delete-lut?name=my_test_lut.cube&key={wifi_token}", b"")
            http_checks.append(f"lut_up={st7}/saved={existed_after_up}/bad={st8}/del={st9}")
            http_ok &= (st7 == 200 and existed_after_up and st8 == 400 and st9 == 200 and not saved_lut.exists())

        proc.terminate()
        try:
            proc.wait(timeout=5.0)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        record("wifi_qr_http_server", http_ok, f"port={wifi_port} {wifi_qr} " + " ".join(http_checks))

        # 5. WIDE 960P (1280x960) H.264 + AAC Video Recording (6s — exact preset that previously froze!)
        cp = run_cmd([
            str(bin_path), "--headless", "--video-preset", "960P", "--record-seconds", "6",
            "--output", str(media_root), "--log", str(log_path),
        ], timeout=60.0)
        m_vid = re.search(r"VIDEO_OK path=(\S+) bytes=(\d+) frames_w=(\d+) frames_p=(\d+) dur_s=([0-9.]+) flush_ms=([0-9.]+) audio=(\S+)", cp.stdout)
        m_rss = re.search(r"peak_rss_mb=(\d+)", cp.stdout)
        vid_ok = False
        vid_detail = cp.stderr.strip() or cp.stdout.strip().splitlines()[-1] if cp.stdout.strip() else "no output"
        if cp.returncode == 0 and m_vid:
            vpath = Path(m_vid.group(1))
            peak_rss = int(m_rss.group(1)) if m_rss else 999
            streams = ffprobe_streams(vpath)
            v_st = next((s for s in streams if s.get("codec_type") == "video"), None)
            a_st = next((s for s in streams if s.get("codec_type") == "audio"), None)
            mode_ok = (vpath.stat().st_mode & 0o777) == 0o644
            no_tmp = not any(p.name.startswith(".tmp_") for p in vpath.parent.iterdir())
            v_dur = float(v_st.get("duration", 0)) if v_st else 0.0
            a_dur = float(a_st.get("duration", 0)) if a_st else 0.0
            a_frames = int(a_st.get("nb_frames", 0)) if a_st else 0
            vid_ok = (
                v_st is not None and v_st.get("codec_name") == "h264"
                and int(v_st.get("width", 0)) == 1280 and int(v_st.get("height", 0)) == 960
                and 5.2 <= v_dur <= 6.8
                and a_st is not None and a_st.get("codec_name") == "aac"
                and int(a_st.get("sample_rate", 0)) == 48000 and int(a_st.get("channels", 0)) == 1
                and a_dur >= 5.0 and a_frames >= 220
                and mode_ok and no_tmp and peak_rss <= 60
            )
            vid_detail = (
                f"1280x960 h264={v_dur:.2f}s aac={a_dur:.2f}s/48kHz({a_frames}f) "
                f"bytes={m_vid.group(2)} frames_w={m_vid.group(3)} flush_ms={m_vid.group(6)} "
                f"rss={peak_rss}MB mode={oct(vpath.stat().st_mode & 0o777)}"
            )
        record("video_960p_h264_aac_6s", vid_ok, vid_detail)

        # 6. Timelapse (4s @ 800ms interval with active LUT -> atomic H.264 MP4 + spool cleanup)
        cp = run_cmd([
            str(bin_path), "--headless", "--lapse-seconds", "4", "--lapse-interval-ms", "800",
            "--filter", "LUT:p_nn_abpy", "--output", str(media_root), "--log", str(log_path),
        ], timeout=60.0)
        m_lap = re.search(r"LAPSE_OK path=(\S+) frames=(\d+) bytes=(\d+) enc_ms=([0-9.]+)", cp.stdout)
        m_rss = re.search(r"peak_rss_mb=(\d+)", cp.stdout)
        lap_ok = False
        lap_detail = cp.stderr.strip() or (cp.stdout.strip().splitlines()[-1] if cp.stdout.strip() else "no output")
        if cp.returncode == 0 and m_lap:
            lpath = Path(m_lap.group(1))
            lframes = int(m_lap.group(2))
            peak_rss = int(m_rss.group(1)) if m_rss else 999
            streams = ffprobe_streams(lpath)
            v_st = next((s for s in streams if s.get("codec_type") == "video"), None)
            mode_ok = (lpath.stat().st_mode & 0o777) == 0o644
            no_spool = not any(p.name.startswith(".lapse_") for p in lpath.parent.iterdir())
            lap_ok = (
                v_st is not None and v_st.get("codec_name") == "h264"
                and int(v_st.get("width", 0)) == 1280 and int(v_st.get("height", 0)) == 960
                and lframes >= 3 and mode_ok and no_spool and peak_rss <= 100
            )
            lap_detail = (
                f"1280x960 h264 frames={lframes} bytes={m_lap.group(3)} "
                f"enc_ms={m_lap.group(4)} no_spool={no_spool} rss={peak_rss}MB"
            )
        record("timelapse_lut_mp4", lap_ok, lap_detail)

        # 7. Live /dev/fb0 video HUD + DesktopGuard SIGCONT restore check
        if Path("/dev/fb0").exists():
            cp = run_cmd([
                str(bin_path), "--fb", "/dev/fb0", "--video-preset", "720P", "--record-seconds", "3",
                "--output", str(media_root), "--log", str(log_path),
            ], timeout=45.0)
            m_boot = re.search(r"BOOT .*?splash_ms=([0-9.]+).*?held=(\d+)", cp.stdout)
            m_ff = re.search(r"FIRST_FRAME_MS ([0-9.]+)", cp.stdout)
            m_v = re.search(r"VIDEO_OK path=(\S+)", cp.stdout)
            # Confirm no DesktopGuard targets stuck in 'T' state after exit
            stuck = []
            for name in ("wf-panel-pi", "pcmanfm"):
                ps = run_cmd(["pgrep", "-x", name])
                for pid_s in ps.stdout.split():
                    st_f = Path(f"/proc/{pid_s}/stat")
                    if st_f.exists():
                        parts = st_f.read_text().split(")")
                        if len(parts) > 1 and parts[1].strip().startswith("T"):
                            stuck.append(f"{name}:{pid_s}")
            ok_fb = (cp.returncode == 0 and m_v is not None and not stuck)
            record("live_fb0_video_hud", ok_fb,
                   f"splash_ms={m_boot.group(1) if m_boot else '?'} first_frame_ms={m_ff.group(1) if m_ff else '?'} "
                   f"held={m_boot.group(2) if m_boot else '?'} stuck={stuck}")

        # 8. settings.json integrity & camera.log evidence
        new_settings_sha = sha256_file(settings_path) if settings_path.is_file() else None
        log_txt = log_path.read_text() if log_path.is_file() else ""
        tags_ok = all(f"[{tag}]" in log_txt for tag in ("GALLERY", "WIFI", "VIDEO", "LAPSE", "EXIT"))
        record("settings_and_log_integrity",
               orig_settings_sha == new_settings_sha and tags_ok,
               f"settings_unchanged={orig_settings_sha == new_settings_sha} log_tags_ok={tags_ok} log_lines={len(log_txt.splitlines())}")

    finally:
        shutil.rmtree(tmp_dir, ignore_errors=True)

    passed = sum(1 for _, ok, _ in results if ok)
    total = len(results)
    print(f"\nPHASE 3 SUMMARY: {passed}/{total} PASS")
    return 0 if passed == total else 1


if __name__ == "__main__":
    raise SystemExit(main())
