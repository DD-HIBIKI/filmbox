# FilmBox 胶片盒子 1.1 (Native C++20)

**为 M5Stack Cardputer Zero 打造的复古原生 C++20 口袋胶片相机。**
800 万像素全画幅胶片模拟、**iPhone / Android 原生 ISO 21496-1 Ultra HDR**、硬件曝光补偿与白平衡/胶片色偏配方、完整 35mm 胶片拍摄仪式感与超低延迟机械音效、硬件 H.264+AAC 有声录像、扫码传图与自定义 `.cube` 无线上传——全部在 512 MB 内存的树莓派 CM0 + `320×170` 屏幕 + IMX219 上以 **25 fps** 流畅运行。

[English](README.md) · [M5Stack 商店上架说明](docs/STORE-LISTING.md) · [LUT 授权清单](luts/README.md) · [StickS3 无线取景器文档](docs/STICKS3-VIEWFINDER.md)

![FilmBox 复古双屏取景界面](screenshots/01-viewfinder.png)

| 全屏 OVF 与一体化转盘 (`T`) | 实时胶片模拟选择器 (`5` / `L`) | 相机设置与 Ultra HDR (`S`) |
|---|---|---|
| ![全屏 OVF](screenshots/02-ovf-fullscreen.png) | ![胶片选择器](screenshots/03-film-picker.png) | ![相机设置](screenshots/04-settings.png) |

| 全功能快捷键速查页 (`H`) | Wi-Fi 扫码传图与上传 LUT (`W`) | 35mm 过片回显与日期水印 |
|---|---|---|
| ![快捷键说明](screenshots/05-shortcuts.png) | ![扫码传图](screenshots/06-wifi-qr.png) | ![胶片回显](screenshots/07-film-ritual.png) |

---

## 核心特性

- **纯 C++20 原生重构（`libcamera 0.8` + `libturbojpeg` + ARM64 NEON / VC4 GLES2）**
  - `< 10 ms` 极速点亮 `/dev/fb0` 启动画面；实时取景稳定 **25 fps**（默认 4:3 全视野无裁切 `226×170`，可选全屏填充 `320×170`），常驻内存仅 `18–20 MB` RSS。
  - 始终坚持 **800 万像素（`3280×2464`）全分辨率胶片直出**（绝不静默降级 2MP）；4 核 NEON CPU 渲染仅 `~0.55 s`，亦支持 VideoCore IV `EGLImage` 硬件 GPU 渲染（`~0.70 s`），8MP 峰值内存稳控在 `50 MB` 以内。
- **iPhone 原生 ISO 21496-1 + MPF + Ultra HDR 开关（默认开启）**
  - 拍照时复用已分配的同一块 IMX219 DMA-BUF，自动加拍一张真实物理 **`-2.0 EV` 暗部高光包围帧**，并直接从 DMA-BUF 降采样至 `820×616`（仅占约 `1.5 MB` 内存，绝不额外分配第二块 24 MB 缓冲）。
  - 4 核 `~85 ms` 计算防鬼影高光 Gain Map，按标准写入 `APP2 ISO/TS 21496-1`、`APP2 CIPA MPF` 与 `APP1 hdrgm` XMP。扫码传到 **iPhone 相册（iOS 18+）**、macOS 预览、Android 相册和 Chrome 时，OLED 屏幕会自动点亮高光区域呈现真实 HDR 层次；在普通设备上完全向后兼容为标准 SDR 胶片照片。
- **硬件曝光补偿（EV）+ 硬件白平衡预设 + 富士风格 `WB SHIFT R/B`**
  - 键盘右上角免 `Fn` 单按 **`O` / `P`** 直接拧 EV 拨盘（`-2.0 .. +2.0 EV`，`0.5 EV` 步进，驱动底层 ISP `controls::ExposureValue`）。
  - 6 档硬件白平衡预设（`AUTO / DAYLIGHT / CLOUDY / TUNGSTEN / FLUOR / INDOOR`，按 `B` 切换），叠加 **`WB SHIFT R/B`**（`-4..+4`）红青/蓝黄偏移，融合在 3D LUT 之前，即使在自动白平衡下也能调出温暖或清冷的个人胶片配方。
- **9 支精选 MIT `.cube` 胶片 LUT + 手机无线上传自定义 LUT**
  - 内置 9 支清晰可再分发的 MIT 授权 `.cube`（反转片、人像负片、高饱和负片、自然色彩、银盐黑白），带彩色暖光晕 / 黑白中性银盐光晕、亮度调制胶片颗粒与 4 档仅针对天空的偏色修正。
  - 按 `W` 打开局域网相册后，可直接用手机浏览器上传任意 sRGB `.cube` 文件到 `~/.config/filmbox/luts/` 即刻生效。
- **复古旁轴像素 UI 与 5 件套 35mm 胶片仪式感**
  - 按 `T` 在 **X-Pro3 左侧胶片盒 Sub-LCD** 与 **全屏 OVF 一体化顶栏 + 右上角滚花银色转盘** 之间自由切换。
  - **物理建模超低延迟机械音效**：用二阶 Biquad 带通滤波 + 宽带微脉冲还原干脆的 X100 镜间快门、金属拨盘棘轮声、35mm 过片棘轮与 36 张倒片声；通过 `4 KB` 管道 + `5 ms` 节拍写入 + PipeWire `pw-cat --latency 10ms` 实现 `< 25 ms` 跟手零滞后。
  - 完整胶片仪式：机械快门帘眨眼、后台显影同步播放 35mm 齿孔暗房显影波纹动画、10 帧齿孔横移过片无缝衔接 35mm 成片回显（默认 `1.0 s`，设置里可调 `0.5 s–3.0 s` 或关闭）、36 张机械胶卷计数器与满卷倒片动画、90 年代发光橙红 **Quartz 日期水印**（`'YY MM DD`，按 `I` 开关）。
- **硬件 H.264 + AAC 有声录像、延时摄影、原生相册与扫码传图**
  - 调用 `h264_v4l2m2m` 硬件编码 + 板载 `ES8389` 麦克风录制标准 `.mp4`（iOS / 微信 / 浏览器直接可播），支持延时摄影自动导出 MP4。
  - 原生 `libturbojpeg` 缩略图解码相册（`9` / `G`，二次确认删除）、口令保护的局域网 Wi-Fi 二维码相册（`W`）、以及符合 Cardputer Zero 习惯的 **长按 `ESC` 3 秒安全退出**（短按 `ESC` 立即关闭弹窗）。

---

## Cardputer Zero 真机实测数据（CM0 / 512 MB / IMX219）

| 项目 | 真机实测 |
|---|---|
| 冷启动首屏亮屏 (`/dev/fb0`) | `5.8 – 9.5 ms` |
| 相机出首帧 | `356 – 627 ms` |
| 实时取景 (`226×170` 4:3 全视野) | 稳定 **25.0 fps**，常驻内存 `18 – 20 MB` RSS |
| 8MP 胶片渲染（4 核 NEON CPU） | `527 – 669 ms`（其中光晕 `~100 ms`） |
| 8MP 胶片渲染（VC4 EGLImage GPU） | `692 – 706 ms` |
| 8MP 标准 SDR 拍照总耗时 | `~1.6 – 1.7 s`，峰值内存 `46 – 49 MB` RSS |
| 8MP **Ultra HDR** 双帧 `-2 EV` 拍照总耗时 | `~2.7 – 2.9 s`（实测 `+2.0 stops` 物理动态范围，Gain Map `84 – 91 ms`，嵌入 `~12–30 KB`，峰值 `47 – 49 MB` RSS） |
| 按键/快门音频触发延迟 | `< 25 ms`（PipeWire `pw-cat --latency 10ms`） |

---

## 按键说明（全适配 Cardputer Zero，免 `Fn` 单手操作）

取景时随时按 **`H`**，或在 **`S` 设置菜单** 最底部进入 **`KEY SHORTCUTS`**，即可翻看完整 22 项可滚动大字体快捷键速查页。

| 按键 | 功能 | 按键 | 功能 |
|---|---|---|---|
| `6` / `ENTER` / `SPACE` | 快门 / 开始或停止录制 | `O` / `P` | **曝光补偿拨盘**（`-2.0 .. +2.0 EV`，亦支持 `Sym -/+`） |
| `1` / `3` / `4` | 拍照 / 有声录像 / 延时摄影 | `B` | 循环切换硬件白平衡预设 |
| `0` | 驱动模式拨盘菜单 | `U` | 开关 **Ultra HDR**（`ISO 21496-1`） |
| `7` | 照片尺寸 / 视频分辨率 / 延时间隔 | `I` | 开关橙红日期水印（`'YY MM DD`） |
| `Z` | 数码变焦（`1× / 1.5× / 2× / 3×`） | `C` | 天空偏色修正（`OFF / LOW / MED / HIGH`） |
| `A` / `D`（或 `, /`） | 切换上一支 / 下一支胶片 LUT | `S` | 相机设置（HDR / EV / 白平衡偏移 / 回显时长等） |
| `5` / `L` | 分屏实时胶片模拟选择器 | `T` | 切换 **胶片盒 Sub-LCD** / **全屏 OVF** |
| `N` | 一键回到 `NORMAL` 原片 | `8` | 开关 X100 音效 / 录像麦克风 |
| `9` / `G` | 打开本机照片与视频相册 | `W` | **Wi-Fi 扫码传图** + 上传 `.cube` LUT |
| `E` / `R` | 切换渲染引擎 (`AUTO/GPU/CPU`) / 旋转 | `H` | 全功能可滚动快捷键说明页 |
| `FN + F/X/Z/C` | 方向键（或 `Sym` 层 `;` `.` `,` `/`） | `长按 ESC 3秒` | 安全退出应用（或直接按 `Q`） |

---

## StickS3 独立无线腰平取景器

专为 **M5StickS3（SKU: K150）** 打造的独立纯直连取景器固件位于 [`sticks3-viewfinder/`](sticks3-viewfinder/)，完整架构与操作手册见 [**StickS3 取景器文档**](docs/STICKS3-VIEWFINDER.md)。**无需外接摇杆 HAT、无需家庭 Wi-Fi、无需电脑配置**，开机即直连取景（15 fps）。

> **快速链接**：独立固件仓库 [`DD-HIBIKI/filmbox-sticks3-viewfinder`](https://github.com/DD-HIBIKI/filmbox-sticks3-viewfinder) · 预编译固件 [Release `sticks3-viewfinder-v1.0.0`](https://github.com/DD-HIBIKI/filmbox/releases/tag/sticks3-viewfinder-v1.0.0) · 3D 打印底座 [`hardware/S3-stand.stl`](hardware/S3-stand.stl)。

1. **首次零电脑双机无线配对**：先在 Cardputer Zero 安装一次 [`tools/direct/install.py`](tools/direct/README.md)（自动为每台相机生成随机 `FilmBox-xxxxxxxx` 与 32 位 WPA2 密码）。全新 StickS3 开机自动进入 `PAIRING...`（已配对设备按住 **KEY2** 开机，或运行中同按 **KEY1+KEY2 1.5 秒**）；在 CPZ 拍照界面按 **`W` → `P`**，核对两端屏幕相同的 **4 位确认码** 后按 **`ENTER`**，加密下发凭证并自动无缝切入直连 LIVE。
2. **日常直连取景**：StickS3 开机 + CPZ 按 **`W` → `L`**（开启顺序不限），`2–4 秒` 自动直连出图；断线出现 `NO SIGNAL` 会自动重试。
3. **仅板载两键操作**：正面 **KEY1** 短按零延迟快门拍照（280 ms 黑屏反馈 + `SAVING...` + 自动回看）；侧面 **KEY2** 短按开关多轴电子水平仪（横拍 / `±90°` 竖拍自动切换 / `>70°` 俯拍靶心）；**KEY2** 长按 `0.55 秒` 隐藏/恢复全部叠加信息（纯净视图）。离电无信号 2 分钟自动调暗背光，10 分钟自动关机省电。
4. **相机参数联动与电量监控**：在 CPZ 用 `O/P`（或 `-/=`）调 EV、`B` 切白平衡、`Z` 切变焦、`A/D` 切胶片、`N` 回 `NORMAL`，StickS3 左下角会同步提示 2 秒；左上角常显 StickS3 电量，CPZ 电量 `≤20%` 时右上角红字告警。
5. **不影响原 `W` 扫码相册分享**：在 CPZ 仅按 **`W`** 仍留在原有家庭 Wi-Fi 正常传图与上传 `.cube` LUT；仅按 `L` / `P` 时临时切热点，按 `L` / `W` / `ESC` / `Q` 退出后自动恢复家庭 Wi-Fi。每次 LIVE 使用独立 24 位临时会话密钥，无相册或 LUT 管理权限，退出即失效。

## 安装与构建

### 方式一：直接安装 `.deb` 包（推荐）

```bash
scp filmbox_1.1.0_arm64.deb pi@<设备IP>:/tmp/
ssh pi@<设备IP> "sudo dpkg -i /tmp/filmbox_1.1.0_arm64.deb"
```

安装完成后会在 Cardputer Zero 桌面启动器（APPLaunch）中出现高清富士 X100 相机图标 **FilmBox**。

### 方式二：在设备上从源码编译

```bash
cd native
./build.sh --bootstrap-sysroot   # 首次免 sudo 拉取开发头文件
./build.sh                       # 编译 C++20 原生二进制并跑完 6 套单元测试
./build/filmbox-native ui --fb /dev/fb0
```

在仓库根目录重新打包 `.deb`：

```bash
python3 packaging/make_package.py --native-bin native/build/filmbox-native
# -> ../filmbox_1.1.0_arm64.deb
```

### 诊断与命令行拍照

```bash
filmbox --diagnose
filmbox --headless --shots 1 --resolution 8MP --filter LUT:fuji_classic_chrome --hdr 1 --ev 0.5
filmbox --headless --record-seconds 5 --video-preset 960P
filmbox --serve-test-seconds 30 --wifi-port 8765
```

---

## 目录结构

```
native/
  src/              C++20 原生核心（libcamera、NEON/VC4 GPU LUT、ISO 21496-1 Ultra HDR、
                    Biquad 拟音音频、RGB565 复古 UI、相册、H.264+AAC 录像、QR 局域网传图）
  tests/            6 套可移植 C++20 单元测试（settings / geometry / canvas / lut / qr / hdr）
  config/           low-memory.yaml（适配 512 MB CM0 的低内存 libcamera 管线配置）
  build.sh          免 CMake 直接 g++ 编译与测试脚本
sticks3-viewfinder/ M5StickS3 独立无线腰平取景器固件（纯直连、X25519 无线配对、多轴水平仪）
hardware/           3D 打印 StickS3 腰平取景器底座（S3-stand.stl）
tools/direct/       CPZ 侧直连/配对热点守护（systemd socket + NetworkManager 自动回连）
luts/               9 支精选 MIT 授权 sRGB .cube 胶片 LUT
packaging/          ARM64 .deb 打包脚本（make_package.py）与 256×256 商店图标
screenshots/        由 C++20 UI 引擎直接渲染的 320×170 商店与文档截图
docs/               商店上架文案（STORE-LISTING.md）、StickS3 取景器完整文档（STICKS3-VIEWFINDER.md）等
app-builder.json    M5Stack 商店元数据清单（v1.1.0）
icon-100.png        100×100 高清富士 X100 APPLaunch 图标
shutter.wav         48 kHz 物理建模镜间快门音效
```

---

## 许可与致谢

- **开源协议**：**MIT**，详见 [LICENSE](LICENSE) 与 [NOTICE](NOTICE)。
- **上游致谢**：早期原型参考自 [CyberCam v0.5.3](https://github.com/cybern0mads/CyberCam)（MIT，Cybern0mads），FilmBox 1.0 已使用 C++20 完整重写。
- **胶片 LUT 与商标**：[`luts/`](luts/README.md) 中 9 支 `.cube` 均为 MIT 许可、可自由再分发。文件名中出现的胶片与相机品牌为各自权利人注册商标，仅用于描述色彩模拟风格。
