# FilmBox Native 1.1

**A retro C++20 pocket film camera for M5Stack Cardputer Zero.**
Full-resolution 8 MP stills with 3D `.cube` film simulation, native **iPhone / Android ISO 21496-1 Ultra HDR**, hardware EV & White Balance controls, authentic 35mm film ritual & low-latency mechanical Foley audio, hardware H.264+AAC video, and a token-protected Wi-Fi QR gallery — all running smoothly at **25 fps** on the Raspberry Pi CM0 (`512 MB` RAM, `320×170` RGB565 LCD, IMX219 8 MP sensor).

[简体中文](README.zh-CN.md) · [M5Stack Store Listing](docs/STORE-LISTING.md) · [LUT Pack License](luts/README.md) · [StickS3 Viewfinder Guide](docs/STICKS3-VIEWFINDER.md)

![FilmBox X-Pro3 Sub-LCD Viewfinder](screenshots/01-viewfinder.png)

| Full-Screen OVF & Corner Dial (`T`) | Live Film Simulation Picker (`5` / `L`) | Camera Settings & Ultra HDR (`S`) |
|---|---|---|
| ![OVF Viewfinder](screenshots/02-ovf-fullscreen.png) | ![Film Picker](screenshots/03-film-picker.png) | ![Settings](screenshots/04-settings.png) |

| Complete Key Shortcuts Guide (`H`) | Wi-Fi QR Share & `.cube` Upload (`W`) | 35mm Film Ritual & Quartz Date |
|---|---|---|
| ![Shortcuts](screenshots/05-shortcuts.png) | ![Wi-Fi QR](screenshots/06-wifi-qr.png) | ![Film Ritual](screenshots/07-film-ritual.png) |

---

## Highlights

- **Native C++20 Engine (`libcamera 0.8` + `libturbojpeg` + ARM64 NEON / VC4 GLES2)**
  - Boot splash on `/dev/fb0` in `< 10 ms`; live 25 fps viewfinder (`1640×1232` 2×2 binned sensor → un-zoomed `226×170` 4:3 full-FOV or `320×170` wide fill) at just `18–20 MB` RSS.
  - Full-resolution **8 MP (`3280×2464`)** capture with zero silent 2 MP downgrade; 4-core NEON CPU (`~0.55 s`) and VideoCore IV linear GBM EGLImage GPU (`~0.70 s`) pipelines both keep peak RSS under `50 MB`.
- **Native ISO 21496-1 + MPF + Ultra HDR JPEG (iPhone iOS 18+ & Android OLED HDR)**
  - Captures a real **2-frame physical `-2.0 EV` highlight bracket** directly from the already-allocated IMX219 DMA-BUF (downsampled on the fly to `820×616`, ~1.5 MB RAM, zero second 24 MB allocation).
  - Computes an anti-ghosted highlight Gain Map in `~85 ms` across 4 cores and embeds standard `APP2 ISO/TS 21496-1` binary metadata, `APP2 CIPA MPF`, and `APP1 hdrgm` XMP. Triggers native OLED highlight boost in **iPhone Photos (iOS 18+)**, macOS Preview, Android Google Photos, and Chrome, while degrading 100% cleanly to standard SDR JPEG everywhere else.
- **Exposure Compensation, Hardware White Balance & Film Recipe WB Shift**
  - Direct top-right **`O` / `P`** EV dial (`-2.0` to `+2.0 EV` in `0.5 EV` steps via hardware `controls::ExposureValue`).
  - 6 hardware ISP White Balance presets (`AUTO`, `DAYLIGHT`, `CLOUDY`, `TUNGSTEN`, `FLUOR`, `INDOOR` via `controls::AwbMode`) plus camera-style **`WB SHIFT R/B`** (`-4..+4`) fused before the 3D LUT so you can craft warm/cool recipes even on Auto WB.
- **9 Curated MIT `.cube` Film LUTs + Custom `.cube` Wi-Fi Upload**
  - Ships 9 verified MIT-licensed `.cube` stocks (color slides, warm negatives, natural color, monochrome silver B&W) with halation (warm orange-red on color stocks, neutral silver bloom on monochrome), luminance-modulated grain, and 4-level sky-only magenta correction.
  - Upload your own sRGB `.cube` files directly from a phone browser via `W` Wi-Fi Share (stored in `~/.config/filmbox/luts/`).
- **Retro Rangefinder Pixel UI & 5-Piece 35mm Film Ritual**
  - Switch with `T` between **X-Pro3 Sub-LCD** (left film-carton card + animated knurled silver wheel) and **Full-Screen OVF** (seamless top-deck bar curved directly into a corner mechanical silver dial).
  - Physical-modeled **biquad bandpass mechanical Foley audio** (crisp leaf shutter, knurled dial detent, 35mm sprocket ratchet advance, 36-frame canister rewind) over an ultra-low-latency `< 25 ms` PipeWire `pw-cat` (`4 KB` pipe + `5 ms` paced feed) stream.
  - Shutter curtain blink, concurrent 35mm perforated darkroom develop animation, sprocket-advance slide into configurable Quick Review (`0.5 s – 3.0 s` or `OFF`), 36-exposure mechanical roll counter & rewind ceremony, and glowing orange-red **Quartz Date Stamp** (`'YY MM DD`, toggle `I`).
- **Hardware H.264 + AAC Video, Timelapse MP4, Native Gallery & Wi-Fi QR Share**
  - Records `h264_v4l2m2m` hardware video + onboard `ES8389` microphone AAC audio into standard `.mp4` playable natively on iOS/Android/browsers, plus interval timelapse MP4 export.
  - Fast scaled-DCT `libturbojpeg` gallery (`9` / `G`) with 2-step delete confirmation, and token-protected LAN Wi-Fi HTTP gallery + `.cube` uploader with on-screen QR code (`W`).
  - **3-second long-press `ESC`** safe exit guard matching Cardputer Zero app conventions (short-tap `ESC` closes menus immediately).

---

## Real Hardware Benchmarks (Cardputer Zero — CM0 / 512 MB / IMX219)

| Metric | Measured Result |
|---|---|
| Boot splash to `/dev/fb0` | `5.8 – 9.5 ms` |
| First live camera frame | `356 – 627 ms` |
| Live viewfinder (`226×170` 4:3 full-FOV) | **25.0 fps** steady, `18 – 20 MB` RSS |
| 8 MP LUT render (4-core NEON CPU) | `527 – 669 ms` (`glow ~100 ms`) |
| 8 MP LUT render (VC4 EGLImage GPU) | `692 – 706 ms` |
| 8 MP SDR shot total (`6` → preview resumed) | `~1.6 – 1.7 s`, peak `46 – 49 MB` RSS |
| 8 MP **Ultra HDR** 2-frame `-2 EV` shot total | `~2.7 – 2.9 s` (`+2.0 stops` physical bracket, Gain Map `84 – 91 ms`, `~12–30 KB` embedded map, peak `47 – 49 MB` RSS) |
| Audio trigger latency (`pw-cat --latency 10ms`) | `< 25 ms` (`4 KB` pipe + `5 ms` paced loop) |

---

## Keyboard Controls (Cardputer Zero — No `Fn` Required!)

Press **`H`** anytime (or open **`S` Settings → `KEY SHORTCUTS`**) to browse the built-in scrollable 22-key reference page.

| Key | Action | Key | Action |
|---|---|---|---|
| `6` / `ENTER` / `SPACE` | Shutter / Start-Stop Rec | `O` / `P` | **EV Dial** (`-2.0` to `+2.0 EV`, also `Sym -/+`) |
| `1` / `3` / `4` | Photo / Video / Timelapse | `B` | Cycle Hardware White Balance preset |
| `0` | Drive Mode Dial Menu | `U` | Toggle **Ultra HDR** (`ISO 21496-1`) |
| `7` | Photo Size / Video Res / Interval | `I` | Toggle Quartz Date Stamp (`'YY MM DD`) |
| `Z` | Digital Zoom (`1× / 1.5× / 2× / 3×`) | `C` | Sky-only Colour Fix (`OFF / LOW / MED / HIGH`) |
| `A` / `D` (or `, /`) | Previous / Next Film LUT | `S` | Camera Settings Menu (EV / WB Shift / HDR / Review) |
| `5` / `L` | Live Split-Screen Film Picker | `T` | Switch **Sub-LCD** / **Full-Screen OVF** view |
| `N` | Reset Filter to `NORMAL` | `8` | Toggle X100 Sound / Video Mic |
| `9` / `G` | Native Photo & Video Gallery | `W` | **Wi-Fi QR Share** & `.cube` LUT Upload |
| `E` / `R` | Render Engine (`AUTO/GPU/CPU`) / Rotate | `H` | Scrollable Key Shortcuts Guide |
| `FN + F/X/Z/C` | Hardware Arrows (`;` `.` `,` `/` on `Sym`) | `HOLD ESC 3S` | Safe Exit (or press `Q`) |

---

## StickS3 Standalone Wireless Viewfinder

A dedicated, direct-AP-only waist-level viewfinder firmware for **M5StickS3 (SKU: K150)** lives in [`sticks3-viewfinder/`](sticks3-viewfinder/) — see the complete guide in [**STICKS3-VIEWFINDER.md**](docs/STICKS3-VIEWFINDER.md). **No external Joystick HAT, no home Wi-Fi, and no PC setup required**: boot straight into a 15 fps live viewfinder.

> **Quick links**: standalone firmware repo [`DD-HIBIKI/filmbox-sticks3-viewfinder`](https://github.com/DD-HIBIKI/filmbox-sticks3-viewfinder) · prebuilt firmware [Release `sticks3-viewfinder-v1.0.0`](https://github.com/DD-HIBIKI/filmbox/releases/tag/sticks3-viewfinder-v1.0.0) · 3D-printable stand [`hardware/S3-stand.stl`](hardware/S3-stand.stl).

1. **Zero-PC Wireless Pairing (one-time)**: Run [`tools/direct/install.py`](tools/direct/README.md) once on Cardputer Zero (generates a unique per-camera `FilmBox-xxxxxxxx` SSID and random 32-char WPA2 key). Power on an unpaired StickS3 to enter `PAIRING...` automatically (or hold **KEY2** at boot / hold **KEY1+KEY2 for 1.5 s** to re-pair). On CPZ press **`W` → `P`**, verify the matching **4-digit confirmation code** on both screens, and press **`ENTER`** — encrypted credentials are delivered once and CPZ upgrades seamlessly into Direct LIVE.
2. **Daily Direct Viewfinder**: Power on StickS3 and press **`W` → `L`** on CPZ (either order). Connects directly in `2–4 s` and retries automatically on `NO SIGNAL`.
3. **2 Onboard Buttons Only**: Front **KEY1** short press triggers instant remote shutter (280 ms blackout + `SAVING...` + automatic quick review); side **KEY2** short press toggles the multi-axis electronic level (landscape / auto `±90°` portrait / `>70°` overhead bullseye); **KEY2** long press (`0.55 s`) toggles clean view (hide/restore all overlays). Auto-dims after 2 min of `NO SIGNAL` and powers off after 10 min on battery.
4. **Live Camera Telemetry & Battery OSD**: Adjustments on CPZ (`O/P` or `-/=` EV, `B` WB, `Z` zoom, `A/D` film LUT, `N` reset to `NORMAL`) appear at the bottom-left of StickS3 for 2 seconds. StickS3 shows its own battery continuously and flashes red `CPZ xx%` when the camera reaches `≤20%`.
5. **Zero Impact on `W` Wi-Fi QR Photo Share**: Pressing **`W`** alone keeps CPZ on your home Wi-Fi for QR gallery downloads and `.cube` LUT uploads. Only **`L`** / **`P`** temporarily switch to the camera hotspot, and exiting (`L` / `W` / `ESC` / `Q`) automatically restores your saved Wi-Fi. Every LIVE session uses a fresh 24-char ephemeral key with no gallery or LUT access.

## Installation

### Option 1 — Install `.deb` Package (Recommended)

```bash
scp filmbox_1.1.0_arm64.deb pi@<cardputer-zero>:/tmp/
ssh pi@<cardputer-zero> "sudo dpkg -i /tmp/filmbox_1.1.0_arm64.deb"
```

**FilmBox** appears automatically in Cardputer Zero's APPLaunch menu (with a crisp Fuji X100 icon).

### Option 2 — Build Native C++20 Binary on Device

```bash
cd native
./build.sh --bootstrap-sysroot   # one-time userspace dev headers (no sudo required)
./build.sh                       # compiles C++20 binary + runs all 6 unit test suites
./build/filmbox-native ui --fb /dev/fb0
```

Build the `.deb` package from the repository root:

```bash
python3 packaging/make_package.py --native-bin native/build/filmbox-native
# -> ../filmbox_1.1.0_arm64.deb
```

### Diagnostic & Headless CLI

```bash
filmbox --diagnose
filmbox --headless --shots 1 --resolution 8MP --filter LUT:fuji_classic_chrome --hdr 1 --ev 0.5
filmbox --headless --record-seconds 5 --video-preset 960P
filmbox --serve-test-seconds 30 --wifi-port 8765
```

---

## Project Structure

```
native/
  src/              C++20 native engine (camera, NEON/VC4 GPU LUT, ISO 21496-1 Ultra HDR,
                    biquad Foley audio, RGB565 pixel UI, gallery, H.264+AAC video, QR HTTP share)
  tests/            6 portable C++20 unit test suites (settings, geometry, canvas, LUT, QR, HDR)
  config/           low-memory.yaml (min_unicam_buffers: 2 for 512 MB CM0)
  build.sh          Zero-CMake direct g++ build & test runner
sticks3-viewfinder/ Standalone M5StickS3 direct wireless viewfinder firmware (X25519 pairing + multi-axis level)
hardware/           3D-printable StickS3 waist-level viewfinder stand (S3-stand.stl)
tools/direct/       CPZ direct/pairing hotspot daemon (systemd socket + NetworkManager Wi-Fi restore)
luts/               9 curated MIT-licensed sRGB .cube film LUTs
packaging/          ARM64 .deb packager (make_package.py) + 256×256 store icon
screenshots/        320×170 pixel-exact store & README screenshots rendered from fb_ui.hpp
docs/               Store listing (STORE-LISTING.md), StickS3 viewfinder manual (STICKS3-VIEWFINDER.md), & tuning guides
app-builder.json    M5Stack Cardputer Zero App Store metadata (v1.1.0)
icon-100.png        100×100 crisp Fuji X100 APPLaunch icon
shutter.wav         48 kHz biquad-modeled mechanical leaf shutter WAV
```

---

## License & Credits

- **License**: **MIT** — see [LICENSE](LICENSE) and [NOTICE](NOTICE).
- **Upstream**: Originally inspired by [CyberCam v0.5.3](https://github.com/cybern0mads/CyberCam) (MIT, Cybern0mads), rewritten from scratch in C++20 for FilmBox Native 1.0.
- **Film LUTs**: All 9 bundled `.cube` files in [`luts/`](luts/README.md) are MIT-licensed and freely redistributable. Brand names appearing in LUT filenames are trademarks of their respective owners and are used purely to describe color rendering styles.
