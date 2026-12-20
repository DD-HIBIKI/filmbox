#!/usr/bin/env python3
"""Build a Debian/Raspberry Pi OS ARM64 package for FilmBox 1.1.0 (Native C++20).

Stages `/usr/bin/filmbox` (compiled native C++20 binary), the 11 curated `.cube`
LUTs under `/usr/share/filmbox/luts/`, `low-memory.yaml`, `shutter.wav`, MIT
LICENSE/NOTICE, and the Fujifilm retro pixel-art APPLaunch icon & `.desktop`.
"""
from __future__ import annotations

import argparse
import math
import random
import shutil
import struct
import subprocess
import wave
from pathlib import Path

VERSION = "1.1.0"


def write_synthetic_shutter(dst: Path) -> None:
    """Synthesize a physically modeled Fujifilm X100 leaf shutter sound (48 kHz mono, biquad impulses)."""
    rate = 48000
    random.seed(37)
    n = int(rate * 0.076)

    def make_bp(freq: float, q: float):
        w0 = 2.0 * math.pi * freq / rate
        alpha = math.sin(w0) / (2.0 * q)
        inv = 1.0 / (1.0 + alpha)
        return [alpha * inv, -alpha * inv, -2.0 * math.cos(w0) * inv, (1.0 - alpha) * inv, 0.0, 0.0]

    def step_bp(f, x: float) -> float:
        y = f[0] * x + f[4]
        f[4] = -f[2] * y + f[5]
        f[5] = f[1] * x - f[3] * y
        return y

    bp_body = make_bp(680.0, 2.2)
    bp_mid = make_bp(1420.0, 2.6)
    bp_blade = make_bp(3100.0, 3.2)
    bp_air = make_bp(6100.0, 2.4)
    bp2_body = make_bp(920.0, 2.1)
    bp2_blade = make_bp(3750.0, 3.4)
    bp2_air = make_bp(6900.0, 2.3)

    buf = [0.0] * n
    reopen_idx = int(rate * 0.0195)
    for i in range(n):
        t = i / rate
        imp1 = (1.0 - i * 0.22) if i < 4 else 0.0
        n1 = random.uniform(-1.0, 1.0)
        exc1_b = imp1 * 0.85 + n1 * math.exp(-440.0 * t) * 0.65
        exc1_h = imp1 * 1.15 + n1 * math.exp(-1150.0 * t) * 1.10
        v = (
            0.72 * step_bp(bp_body, exc1_b)
            + 0.68 * step_bp(bp_mid, exc1_b)
            + 1.05 * step_bp(bp_blade, exc1_h)
            + 0.82 * step_bp(bp_air, exc1_h)
        )
        if i >= reopen_idx:
            si = i - reopen_idx
            s = t - 0.0195
            imp2 = (0.85 - si * 0.25) if si < 3 else 0.0
            n2 = random.uniform(-1.0, 1.0)
            exc2_b = imp2 * 0.55 + n2 * math.exp(-560.0 * s) * 0.42
            exc2_h = imp2 * 0.95 + n2 * math.exp(-1380.0 * s) * 0.92
            v += (
                0.45 * step_bp(bp2_body, exc2_b)
                + 0.88 * step_bp(bp2_blade, exc2_h)
                + 0.72 * step_bp(bp2_air, exc2_h)
            )
        if 0.035 <= t < 0.044:
            v += 0.14 * random.uniform(-1.0, 1.0) * math.exp(-1600.0 * (t - 0.035))
        tail = max(0.0, (0.076 - t) / 0.008) if t > 0.068 else 1.0
        buf[i] = v * tail

    prev_in = 0.0
    prev_out = 0.0
    hp = []
    for v in buf:
        y = 0.93 * (prev_out + v - prev_in)
        prev_in, prev_out = v, y
        hp.append(y)
    pk = max((abs(v) for v in hp), default=1.0) or 1.0
    scale = 0.95 / pk
    samples = [int(max(-0.98, min(0.98, v * scale)) * 32767) for v in hp]
    with wave.open(str(dst), "wb") as f:
        f.setnchannels(1)
        f.setsampwidth(2)
        f.setframerate(rate)
        f.writeframes(struct.pack("<%dh" % len(samples), *samples))


def main() -> int:
    parser = argparse.ArgumentParser(description=f"Build FilmBox {VERSION} ARM64 .deb package")
    parser.add_argument("--native-bin", type=Path, default=None,
                        help="Path to compiled ARM64 filmbox-native binary")
    parser.add_argument("--out", type=Path, default=None,
                        help="Output .deb file path")
    args = parser.parse_args()

    project = Path(__file__).resolve().parents[1]
    root = project / "packaging" / "stage"
    if root.exists():
        shutil.rmtree(root)

    (root / "DEBIAN").mkdir(parents=True)
    (root / "usr/bin").mkdir(parents=True)
    (root / "usr/share/filmbox/luts").mkdir(parents=True)
    (root / "usr/share/filmbox/config").mkdir(parents=True)
    (root / "usr/share/APPLaunch/applications").mkdir(parents=True)
    (root / "usr/share/APPLaunch/share/images").mkdir(parents=True)

    # 1. Native C++20 binary -> /usr/bin/filmbox
    bin_cands = [
        args.native_bin,
        project / "native" / "build" / "filmbox-native",
    ]
    native_bin = next((p for p in bin_cands if p is not None and p.is_file()), None)
    if native_bin is not None:
        shutil.copy2(native_bin, root / "usr/bin/filmbox")
        (root / "usr/bin/filmbox").chmod(0o755)
    else:
        # Stage mode on non-ARM64 host (e.g. Windows CI syntax/staging check)
        (root / "usr/bin/filmbox").write_text(
            "#!/bin/sh\necho 'Build native/build/filmbox-native on ARM64 first' >&2; exit 1\n",
            encoding="utf-8",
        )
        (root / "usr/bin/filmbox").chmod(0o755)

    # 2. Curated .cube film LUT pack -> /usr/share/filmbox/luts/
    luts = sorted((project / "luts").glob("*.cube"))
    for cube in luts:
        shutil.copy2(cube, root / "usr/share/filmbox/luts" / cube.name)
    if (project / "luts" / "README.md").exists():
        shutil.copy2(project / "luts" / "README.md", root / "usr/share/filmbox/luts/README.md")

    # 3. Low-memory libcamera pipeline config + optional VC4 tuning + MIT legal notices
    lowmem_src = project / "native" / "config" / "low-memory.yaml"
    if lowmem_src.is_file():
        shutil.copy2(lowmem_src, root / "usr/share/filmbox/config/low-memory.yaml")
    for tuning_src in (project / "tuning" / "imx219.json", project / "imx219.json"):
        if tuning_src.is_file():
            shutil.copy2(tuning_src, root / "usr/share/filmbox/imx219.json")
            break
    for doc_name in ("LICENSE", "NOTICE"):
        doc_src = project / "native" / doc_name
        if doc_src.is_file():
            shutil.copy2(doc_src, root / "usr/share/filmbox" / doc_name)

    # 4. Shutter sound -> /usr/share/filmbox/shutter.wav
    shutter_src = project / "shutter.wav"
    if shutter_src.exists():
        shutil.copy2(shutter_src, root / "usr/share/filmbox/shutter.wav")
    else:
        write_synthetic_shutter(root / "usr/share/filmbox/shutter.wav")

    # 5. Fujifilm retro pixel-art APPLaunch icon & desktop entry
    icon_src = project / "packaging" / "icon.png"
    if not icon_src.exists():
        icon_src = project / "icon-100.png"
    shutil.copy2(icon_src, root / "usr/share/APPLaunch/share/images/filmbox.png")

    (root / "usr/share/APPLaunch/applications/filmbox.desktop").write_text(
        f"""[Desktop Entry]
Type=Application
Name=FilmBox
Comment=Fujifilm retro pixel camera: {len(luts)} film LUTs, 8MP, H.264+AAC, QR share
Exec=/usr/bin/filmbox ui
Icon=share/images/filmbox.png
Terminal=false
Categories=Graphics;
StartupNotify=false
""",
        encoding="utf-8",
    )

    # 6. Debian package metadata (smoothly upgrades filmbox 0.9.x / 1.0.x -> 1.1.0 arm64)
    (root / "DEBIAN/control").write_text(
        f"""Package: filmbox
Version: {VERSION}
Section: graphics
Priority: optional
Architecture: arm64
Maintainer: HIBIKI <DD-HIBIKI@users.noreply.github.com>
Depends: libcamera0.8 | libcamera0.7 | libcamera0.6 | libcamera0.5 | libcamera0.4 | libcamera0.3, libturbojpeg0, libegl1, libgles2, alsa-utils, ffmpeg
Description: FilmBox {VERSION} - Native C++20 Fujifilm retro pixel-art camera for Cardputer Zero
 25fps live OVF & X-Pro3 Sub-LCD viewfinder, full-resolution 8MP 3D LUT film
 simulation (4-core NEON CPU & VC4 zero-copy EGLImage GPU), native RGB565
 gallery, H.264+AAC video recording, timelapse MP4 export, token-protected
 Wi-Fi QR gallery with .cube LUT upload, and a LIVE MJPEG viewfinder feed for
 the M5StickS3 waist-level viewfinder (zero-PC Wi-Fi pairing, remote shutter).
""",
        encoding="utf-8",
    )

    for item in root.rglob("*"):
        if item.is_dir():
            item.chmod(0o755)
        elif item != root / "usr/bin/filmbox":
            item.chmod(0o644)
    (root / "DEBIAN").chmod(0o755)
    (root / "DEBIAN/control").chmod(0o644)

    output = args.out if args.out is not None else (project.parent / f"filmbox_{VERSION}_arm64.deb")
    if shutil.which("dpkg-deb") and native_bin is not None:
        subprocess.run(["dpkg-deb", "--build", "--root-owner-group", str(root), str(output)], check=True)
        print(f"Built {output} ({output.stat().st_size} bytes, {len(luts)} LUTs)")
    else:
        print(f"Staged FilmBox {VERSION} package tree at {root} ({len(luts)} LUTs; native_bin={'yes' if native_bin else 'no'})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
