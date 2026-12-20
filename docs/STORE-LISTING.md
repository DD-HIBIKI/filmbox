# M5Stack Cardputer Zero 商店上架文案与发布流程 / Store Listing & Publishing Guide

> 机器可读元数据以仓库根目录的 [`app-builder.json`](../app-builder.json) 为准，本文档为人工审阅文案、版本更新日志与上架核对清单（对应 **FilmBox Native v1.1.0**）。

---

## 一、商店文案（中文 / `zh-CN`）

**应用名称**：`FilmBox 胶片盒子`

**一句话简介**（51 字符，≤80 字符限制）：
> 复古原生胶片相机：8MP胶片LUT、iPhone原生Ultra HDR、EV/白平衡、有声录像与扫码传图

**详细介绍**：
> FilmBox 1.0 是专为 M5Stack Cardputer Zero 打造的 C++20 原生复古口袋胶片相机，带来 25 fps 流畅取景与满血 800 万像素（3280×2464）全画幅胶片直出体验。
>
> 核心亮点：
> • 8MP 全分辨率 3D LUT 胶片模拟：内置 9 支精选 MIT 开源胶片色彩风格（经典反转、暖调人像负片、浓郁风光、自然色彩、银盐黑白），带高光光晕、亮度调制颗粒与天空偏色修正；支持手机扫码无线上传任意自定义 .cube 文件。
> • 原生 ISO 21496-1 Ultra HDR：拍照自动连拍物理 -2 EV 高光暗帧并嵌入标准 Gain Map，导出的 JPEG 在 iPhone 相册（iOS 18+）与 Android OLED 屏幕上自动激发原生高光提亮，普通设备无缝兼容标准 SDR。
> • 专业曝光与色彩配方：键盘 O/P 键直接调曝光补偿（-2.0 至 +2.0 EV），支持 6 档硬件白平衡预设与红/蓝微调偏移（WB Shift R/B）。
> • 复古旁轴双界面与 35mm 胶片仪式感：T 键切换 X-Pro3 胶片盒副屏 / 全屏 OVF 一体化滚花转盘，配备超低延迟物理建模镜间快门与 35mm 过片音效、暗房显影动画、36 张胶卷计数与 90 年代发光橙红日期水印。
> • 有声录像、延时与扫码传图：硬件 H.264 + 板载麦克风 AAC 录制 iOS 直播 MP4、延时摄影导出 MP4、本机快速相册、W 键启动带口令保护的 Wi-Fi 二维码相册，按 H 随时查看全部 22 项快捷键（长按 ESC 3 秒安全退出）。
>
> • FilmBox LIVE 无线取景：配套开源的 M5StickS3 独立腰平取景器固件（按 W → L 直连、零电脑 X25519 双机热点配对、135×240 竖屏 MJPEG 流、远程快门、相机参数与电量 OSD、多轴电子水平仪）。
>
> 全部商店截图均由应用内置绘制代码以 320×170 原生像素渲染生成；基于 MIT 开源协议发布，9 支内置 LUT 均为 MIT 授权可再分发。

**v1.1.0 更新说明（中文）**：
> • 新增 FilmBox LIVE 无线取景与 M5StickS3 独立腰平取景器固件（W → L 一键直连、零电脑双机无线配对、专属 135×240 竖屏 MJPEG 流、远程快门、相机参数与电量 OSD、多轴电子水平仪）
> • 远程快门与回看帧、拍照保存中状态回传、mDNS 自动发现与 IP 变化自动重连、会话级临时凭证（仅 live/shoot 权限）
> • Ultra HDR 保留过曝白区纹理细节，优化双层胶片光晕与有机颗粒，8MP 拍照提速（DMA-BUF 并行读取 + HDR/JPEG 重叠）
> • 新增 StickS3 取景器文档（STICKS3-VIEWFINDER.md）与直连热点工具

**v1.1.0 更新说明（中文）**：
> • 全新 4× 超采样高清矢量富士 X100 应用图标（256×256 商店图标与 100×100 桌面图标），彻底消除缩放模糊
> • 移除全屏 OVF 画面顶部的孤立红色视差标，视野更纯净
> • 优化 Wi-Fi 二维码分享页的手机存相册体验：新增全屏 8MP 高清原图灯箱（iPhone 长按即可直存系统相册并完整保留 Ultra HDR，支持左右滑翻图）、安全环境下自动调用系统分享，以及 HTTP 206 视频在线播放与 `/api/files` 批量清单接口

**v1.0.0 更新说明（中文）**：
> • 全新 C++20 原生引擎（libcamera 0.8 + libturbojpeg + 4 核 NEON / VC4 GPU），8MP 胶片出图提速至 ~0.6 秒，峰值内存仅 ~49 MB
> • 新增原生 ISO 21496-1 + MPF Ultra HDR 物理双帧包围开关，支持 iPhone iOS 18+ 相册原生 HDR 显示
> • 新增 O/P 硬件 EV 曝光补偿拨盘、6 档硬件白平衡与 WB Shift R/B 色彩偏移
> • 重做复古旁轴双屏/全屏 OVF 一体化转盘 UI、大字体设置菜单与 22 项可滚动快捷键说明页（H）
> • 新增超低延迟物理建模机械音效、35mm 过片回显动画、36 张胶卷计数、橙红日期水印与 H.264+AAC 有声录像

**分类**：`Media`、`Creative & Office`
**权限**：相机 ✓、网络 ✓、麦克风 ✓（用于有声 MP4 录像）、IMU ✗、其他硬件 ✗、后台服务 ✗、外接显示 ✗
**分享码**：`CYBK`

---

## 二、Store Listing (English / Default)

**Title**: `FilmBox`

**Summary** (77 chars, ≤80 char limit):
> Retro C++20 film camera: 8MP LUTs, ISO Ultra HDR, EV/WB, H.264+AAC & QR share

**Description**:
> FilmBox 1.0 turns your M5Stack Cardputer Zero into a fast, native C++20 pocket film camera with a steady 25 fps viewfinder and full-resolution 8 MP (3280x2464) film stills on the IMX219 sensor.
>
> Key features:
> - 8 MP 3D LUT Film Simulation: 9 curated MIT-licensed color and monochrome film styles (warm negative, vivid slide, classic muted chrome, natural color, B&W silver) with halation, luminance-modulated grain, and sky colour fix — plus wireless upload for your own .cube LUTs.
> - Native ISO 21496-1 Ultra HDR: Captures a real 2-frame -2 EV highlight bracket and embeds a standard MPF + ISO 21496-1 + hdrgm Gain Map JPEG that triggers true OLED highlight boost in iPhone Photos (iOS 18+), Android, and Chrome while staying 100% SDR compatible everywhere.
> - Hardware Exposure & Color Recipe Controls: Live O/P EV dial (-2.0 to +2.0 EV), 6 hardware ISP White Balance presets, and R/B WB Shift (-4..+4) fused before the 3D LUT.
> - Retro Rangefinder Pixel UI & 35mm Ritual: Toggle with T between the left film-carton Sub-LCD and full-screen OVF with a seamless corner knurled dial. Includes <25 ms physical-modeled mechanical shutter/dial/film-wind audio, darkroom develop & 35mm sprocket Quick Review, 36-frame roll counter, and glowing orange-red Quartz Date Stamp.
> - H.264+AAC Video, Timelapse & Wi-Fi QR Gallery: Hardware H.264 video with onboard mic AAC audio playable directly on phones, timelapse MP4 export, fast native gallery, token-protected Wi-Fi QR transfer + .cube uploader (W), built-in 22-key Shortcuts Guide (H), and 3-second hold-ESC safe exit.
> - FilmBox LIVE Wireless Viewfinder: token-scoped MJPEG live feed (W → L) for the open-source M5StickS3 waist-level viewfinder firmware — zero-PC X25519 Wi-Fi pairing, dedicated 135×240 portrait stream, remote shutter, camera telemetry & battery OSD, and multi-axis electronic level.
>
> All 320x170 store screenshots are rendered directly from the app's native UI engine. MIT licensed; all 9 bundled LUTs are MIT and redistributable.

**v1.1.0 Release Notes (English)**:
> - New FilmBox LIVE wireless viewfinder and standalone M5StickS3 waist-level viewfinder firmware (W → L direct connect, zero-PC X25519 wireless pairing, dedicated 135×240 portrait MJPEG stream, remote shutter, camera telemetry & battery OSD, multi-axis electronic level)
> - Remote shutter with quick-review frames, LIVE saving-state cues, mDNS discovery with automatic reconnection on IP change, and per-session ephemeral keys scoped to live/shoot only
> - Ultra HDR keeps clipped-highlight texture detail; refined dual-layer halation/bloom & organic grain; faster 8 MP capture (parallel DMA reads overlapping HDR and JPEG)
> - New StickS3 viewfinder manual (docs/STICKS3-VIEWFINDER.md) and direct Wi-Fi pairing tools

**v1.1.0 Release Notes (English)**:
> - Upgraded app icon to a crisp 4×-supersampled Fuji X100 vector icon (256×256 store + 100×100 APPLaunch)
> - Removed the stray floating red parallax dot at the top center of the Full-Screen OVF view
> - Upgraded Wi-Fi QR gallery for effortless phone Photos saving: full-screen 8 MP original lightbox (iPhone long-press Save to Photos preserving full 8 MP & Ultra HDR, swipe navigation), automatic Web Share API fallback on HTTPS, HTTP 206 byte-range MP4 playback in Safari, and `/api/files` JSON manifest

**v1.0.0 Release Notes (English)**:
> - Rewritten in native C++20 (libcamera 0.8 + libturbojpeg + 4-core NEON & VC4 GPU): ~0.6 s 8 MP LUT rendering under 50 MB peak RAM
> - Added native ISO 21496-1 + MPF Ultra HDR with real -2 EV physical highlight bracketing for iPhone iOS 18+ & Android
> - Added live O/P hardware EV dial, 6 hardware WB presets, and R/B WB Shift recipe controls
> - Redesigned retro rangefinder Sub-LCD & seamless Full-Screen OVF UI, large-font Settings menu, and 22-key scrollable Shortcuts Guide (H)
> - Added <25 ms biquad mechanical Foley audio, 35mm film-advance Quick Review, Quartz Date Stamp, and H.264+AAC video recording

**Categories**: `Media`, `Creative & Office`
**Permissions**: `camera: true`, `network: true`, `microphone: true` (H.264+AAC video), all others `false`
**Share Code**: `CYBK`

---

## 三、商店截图清单（6 张标准 `320×170` PNG + 256×256 图标）

| 文件 | 尺寸 | 展示内容 |
|---|---|---|
| `screenshots/01-viewfinder.png` | `320×170` | 默认 X-Pro3 胶片盒 Sub-LCD 取景 + 4:3 全视野 + `EV` / `DATE` / `HDR` 状态灯 |
| `screenshots/02-ovf-fullscreen.png` | `320×170` | 全屏 OVF 模式 + 一体化顶栏咬合右上角银色滚花转盘 |
| `screenshots/03-film-picker.png` | `320×170` | 分屏实时胶片模拟选择器（左侧胶片色卡 + 右侧实时黑白预览） |
| `screenshots/04-settings.png` | `320×170` | 大号 `5×7` 字体设置菜单（Ultra HDR / EV / 白平衡 / WB Shift R/B） |
| `screenshots/05-shortcuts.png` | `320×170` | 22 项可滚动全功能快捷键说明页（`H` 键或设置内打开） |
| `screenshots/06-wifi-qr.png` | `320×170` | 带口令保护的 Wi-Fi 二维码相册与 `.cube` 无线上传界面 |
| `packaging/icon-256.png` | `256×256` | 4× 超采样高清银黑富士 X100 商店图标 |

> 另附 `screenshots/07-film-ritual.png`（`320×170`）供 GitHub README 展示 35mm 齿孔胶片回显与发光橙红日期水印，不包含在 `app-builder.json` 的 6 图上限清单中。

---

## 四、上架提交步骤

### 路线 A — 网页端（<https://dev.cardputer.cc>，推荐）

1. 使用 GitHub 账号登录 <https://dev.cardputer.cc>，进入「上传 / 管理」页。
2. 拖入 ARM64 安装包 **`filmbox_1.1.0_arm64.deb`**，页面自动解析包名 `filmbox` 与版本 `1.1.0`。
3. 选择仓库根目录的 **`app-builder.json`** 自动填充英文/中文标题、简介、详情、分类、权限（含 `microphone: true`）与分享码 `CYBK`。
4. 上传 **`screenshots/01-viewfinder.png` ~ `06-wifi-qr.png`**（6 张 `320×170` PNG）以及 **`packaging/icon-256.png`**（`256×256` PNG）。
5. 核对权限勾选无误后提交，生成 metadata PR 并自动上传 `.deb` 到 Release。

### 路线 B — 命令行 `czdev`

```bash
# 1. 在 Cardputer Zero 上编译并打包最新 ARM64 .deb
cd cybercam/native && ./build.sh
cd .. && python3 packaging/make_package.py --native-bin native/build/filmbox-native
# -> ../filmbox_1.1.0_arm64.deb

# 2. 使用 CardputerZero-AppBuilder 发布
cd CardputerZero-AppBuilder
./czdev publish --deb /path/to/filmbox_1.1.0_arm64.deb
```

---

## 五、发布前合规自检清单

```bash
# 1. 隐私检查：文档与配置中不得出现个人局域网 IP、本机路径或私钥
rg -n '192\.168\.|/home/|C:\\|Users\\|BEGIN .*PRIVATE|ghp_' --glob '!screenshots/**' README.md README.zh-CN.md app-builder.json docs/STORE-LISTING.md

# 2. LUT 授权检查：luts/ 仅含 9 支 MIT 公开 LUT，严禁夹带未授权 p_*_abpy
ls luts/*.cube | wc -l        # 期望 9
ls luts/p_* 2>/dev/null       # 期望无输出

# 3. 截图尺寸与图标检查（全部 320x170 + 256x256）
python3 -c "from PIL import Image; import json; cfg=json.load(open('app-builder.json')); \
print('summary_len:', len(cfg['store']['summary']), 'zh_len:', len(cfg['store']['locales']['zh-CN']['summary'])); \
print('shots:', [(p, Image.open(p).size) for p in cfg['store']['screenshots']]); \
print('icon:', Image.open(cfg['store']['icon']).size)"
```
