# TASK：StickS3 腰平取景器（整合进 Sidekick 固件）+ FilmBox 无线实时预览

> **日期**：2026-12-19
> **提出**：用户　｜　**整理**：Minis
> **状态**：已完成并上机验证（2026-12-20，见 `docs/HANDOFF-20261220-sticks3-viewfinder.md`）
> **涉及仓库**：
> - FilmBox（Cardputer Zero 原生端，改 `native/`）：`D:\VibeCoding\2026\2026-11\filmbox`
> - Sidekick StickS3 固件端：`D:\VibeCoding\2026\2026-06\Sidekick\sticks3`（PlatformIO 工程；只在开发仓库里，运行副本不需要）
>
> **一句话**：Filmbox 取景时，把用户手上那台**正在跑 Sidekick 的 M5StickS3** 竖着架在相机正上方当腰平取景器；屏幕显示 FilmBox 的实时取景（带当前 LUT 色彩），一个键进入/退出，和现有 Sidekick 语音功能共存于同一个固件。

---

## 0. 背景与已拍板的事

- 用户要一个腰平取景器（waist-level viewfinder）：小屏幕架在相机正上方，低头大概看一眼构图。**不追求大屏、不追求零延迟**。
- 方案对比后**选定 StickS3 无线方案**：
  - ❌ HDMI 直连：M5Stack 官方没有 HDMI 输入的屏（`Display Module 13.2`、`Atomic Display Base (GW1NR)` 都是 HDMI **输出**；`Add-on Display In for PoE-P4 (LT6911D)` 是无屏的 HDMI→CSI 采集模块）。
  - ✅ StickS3：用户**已有**（$21.5，ESP32-S3-PICO-1-N8R8，8MB Flash + 8MB OPI PSRAM，1.14" 135×240 ST7789P3，WiFi 2.4G，250mAh，BMI270，GPIO11/12 两键 + 摇杆 HAT），还在跑 Sidekick 语音固件 → **做成一份固件里的双模式**。
- 屏幕朝向：StickS3 竖着放，屏是 **135 宽 × 240 高**（rotation 0）。预览 320×170（横）旋转 90° 后是 170×320，按高 240 等比缩为 **约 127×240**，左右各 ~4px 黑边；旋转方向做成常量，上机后按实际朝向定。

### 关键现状（2026-12-19 实测核实）

| 项 | 值 |
|---|---|
| Cardputer Zero IP | **192.168.1.6**（DHCP，今天实测；旧记录 192.168.1.3 已过时）→ **必须可配置，必要时用 mDNS `hibiki.local` 兜底** |
| FilmBox 代码基线 | `native/` C++20；git 最新 `11db667`，工作树干净 |
| FilmBox 运行二进制 | `/usr/bin/filmbox`（~940 KB，2026-12-19 22:14 版）；启动脚本 `/tmp/fb_start.sh`（source `/tmp/fb_env.sh`，`exec /usr/bin/filmbox ui`）；日志 `~/.local/state/filmbox/camera.log`；设置 `~/.config/filmbox/settings.json` |
| FilmBox 预览 | `fb::PreviewFrame` 320×170（`fb_camera.hpp`）；套 LUT/colour fix/wb shift 后的 RGB888 在 `graded_preview`（`fb::grade_preview_rgb()`，`main.cpp` ≈L824） |
| FilmBox HTTP 服务 | `fb_wifi_share.cpp` 的 `WifiShareServer`，端口默认 **8765**（`--wifi-port`），token 鉴权（`?key=` / cookie `fb_key`）；**目前是单线程串行 `handle_client`，没有实时流**；打开 WiFi Share 时 `camera.pause_preview()`，主循环走“暂停相机 overlay”分支（`main.cpp` ≈L2187） |
| FilmBox 快门键 | `6` / `ENTER` / `SPACE` → `do_capture_photo()`（`main.cpp` ≈L1987；`KEY_W` 打开 WiFi Share，≈L2029） |
| Sidekick 固件 | Arduino + LVGL 8.3.11 + M5Unified + WebSockets + ArduinoJson；单文件 `src/main.cpp` ≈95 KB；分区 `ota_app.csv`：app0/app1 各 **3 MB**（ota_0/ota_1）、spiffs；现 bin ≈**1.855 MB**（2026-11 构建），余量 ≈1.2 MB |
| Sidekick 硬件接口 | 屏 135×240 rotation 0、背光默认 51（20%）；KEY1 正面（GPIO11）、KEY2 侧面（GPIO12）、**摇杆 HAT**（I2C SDA=G8 / SCL=G0，HAT 供电由 `M5.Power.setExtOutput(true)`）；LVGL 双缓冲 `buf1/buf2[135×24]`，flush 用 `M5.Display.pushImageDMA` |
| Sidekick 网络/NVS | `Preferences` namespace **`net_cfg`**：`ssid`/`pass`（默认 "1801"）、`ws_host`/`asr_host`（默认 192.168.1.110）、`ws_token`；WS 端口 8765、FunASR 10096（都是 PC 的）；OTA `ArduinoOTA` hostname `sidekick`、port **3232**、密码 `sidekick_ota` |
| Sidekick 现有按键功能 | KEY1 短=approve/shift_tab、长按>800ms=取消文本；KEY2 >300ms=录音、<300ms=approve/submit/enter；**摇杆按下：仅在语音文本编辑状态（`asrTextReady`）时=删除光标前一字（按住连删，`main.cpp` ≈L1289），空闲（idle）时无功能**；摇杆方向仅在文本编辑时移动光标 |
| Sidekick 省电 | `SLEEP_IDLE_MS` 10 分钟无操作 → `enterLightSleep()`（关屏/断 WiFi/断 WS）；`AUTO_SHUTDOWN_MS` 8 小时 → 自动关机 |
| Sidekick 的坑 | `WEBSOCKETS_TCP_TIMEOUT=1500`：WebSockets 库同步 connect 最长卡 5 秒 → “整机发卡” ⇒ **任何新增网络 IO 绝不能阻塞 `loop()`** |

⚠️ **红线**：
1. **不动** 旧 Python `filmbox.py`（商店包用），只改 `native/`；遵循根目录 `AGENTS.md`（尤其 §2 vc4、§3 512 MB 内存、§5 提交前自检）。
2. **不动** Sidekick 的 PC 运行实例 `D:\Program Files\sidekick` 和 PC 后端（本次不需要改 PC 端）。
3. Sidekick 仓库当前分支 `codex/sidekick-codex-compat`，有 2 个**与本次无关的**未提交改动（`funasr/test_external_isolation.py`、`funasr/test_hotword_context.py`）→ **不要碰、不要 commit、不要回退**。从当前 HEAD 开新分支（建议 `feat/sticks3-viewfinder`）。
4. 每次改动前拍基线（sha256 / 备份旧二进制），改动后逐项验证并把数字写进交付报告。

---

## 1. 总体架构

```
 Cardputer Zero（FilmBox native，192.168.1.6:8765）
 ┌──────────────────────────────────────────────────────┐
 │ camera 320×170 预览 ──► grade_preview_rgb (LUT)       │
 │                                │                     │
 │                        [LiveFrame 快照] ◄── viewers>0 │
 │                                │                     │
 │    本机 320×170 fb0 屏 ◄── canvas           /live.mjpg (MJPEG, token)
 └──────────────────────────────────────────────────────┘
                                     │ WiFi 2.4GHz（同 LAN）
                                     ▼
 M5StickS3（Sidekick 固件，新增 viewfinder 模式）
   HTTP GET /live.mjpg?key=…&fps=15 → 拆帧 → JPEG 解码 → 旋转 90° → fit 127×240 → ST7789 推屏
```

- 协议：**MJPEG over HTTP**（`multipart/x-mixed-replace; boundary=frame`），320×170，默认 **15 fps**，JPEG q≈72（单帧 ~8–15 KB，码率 1–2 Mbps）。
- 两个端各自独立可测：先让 `/live.mjpg` 在 PC 浏览器/ffmpeg 上跑通，再动 StickS3 固件。

---

## 2. 任务 A — FilmBox 原生端（Cardputer Zero）

### A1. 固定分享 token（必须）
现状 `WifiShareServer::start()` 里 `if (token_.empty()) token_ = generate_token(12);` —— 每次启动都换，StickS3 没法长期配对。
- 新增持久化 token，优先级：`FILMBOX_SHARE_TOKEN` 环境变量 > `~/.config/filmbox/share_token`（不存在则生成并 0600 落盘）> 随机。
- QR / URL（`?key=`）逻辑、`token_valid()`、403 语义**不变**。尝试过但未匹配的 `/live.*` 照样 403。

### A2. 新增 LIVE 取景模式（保持预览运行）
- 引用实现：新增 `Overlay::LiveView`（或等价状态）。
- 进入条件：不在录像/延时。进入后 **不暂停相机预览**（和 Gallery / WifiShare 不同）。
- 进入时：启动 `WifiShareServer`（同端口，保留全部现有路由），本机 320×170 屏照常显示预览（可叠个小角标 `LIVE <ip>:8765  N viewers`）。
- 键位（实现者定，但建议）：主界面 `KEY_W` 的 WiFi Share 界面里加一个 `L` 键切到 LIVE；或主界面新键直接进。退出键沿用 `ESC`/同键。**必须更新 `H` 帮助页与 README**。
- LIVE 模式下 `6`/`ENTER`/`SPACE` 仍走现有拍照流程（拍照期间相机暂停 → 流里保持最后一帧，拍完恢复——复用现有 pause/resume，不要新造一套）。
- ⚠️ 主循环要改的地方（以实际搜索为准）：
  - ≈L2187 的“paused-camera overlays”分支（`Gallery`/`WifiShare`）**不能**吞掉 `LiveView`；
  - ≈L804 的 `draw_current_frame()` overlay 分支加 LiveView；
  - ≈L1641 的按键处理分支加 LiveView（退出 + 快门）。
- 退出时：`wifi_server->stop()`、`reset_preview_clocks()`、`fb::reclaim_heap()`（照 `close_wifi_share()` 的写法）。

### A3. 帧快照共享（零空闲开销）
建议放在 `fb_wifi_share.hpp` 或新 `fb_live.hpp`：

```cpp
struct LiveFrame {
    std::mutex m;
    std::condition_variable cv;
    uint64_t seq = 0;
    uint32_t w = 0, h = 0;
    std::vector<uint8_t> rgb;      // RGB888 320×170 = 163,200 B（常驻）
    std::atomic<int> viewers{0};   // >0 才拷贝
};
```

- 主循环在得到“最终显示的 320×170 画面”（`graded_preview`，或未套 LUT 时的 `frame.pixels`，注意 BGR→RGB）之后：若 `viewers > 0`，拷贝进 `LiveFrame`（`++seq`、`notify_all`）；`viewers == 0` 时**不拷贝**（零开销）。
- 给 StickS3 的是**干净预览**，不带 320×170 的相机 UI 叠字（LUT / colour fix / wb shift 要生效）。

### A4. HTTP 端点与服务端实现要点（⚠️ 有个坑）
- 端点：
  - `GET /live.jpg?key=<token>` → 最新帧，`image/jpeg`（单张快照，方便 curl / 浏览器调试）。无人开 LIVE 时返回 503。
  - `GET /live.mjpg?key=<token>&fps=15&q=72` → MJPEG 流：
    `HTTP/1.1 200 OK`、`Content-Type: multipart/x-mixed-replace; boundary=frame`、`Cache-Control: no-store`、`Connection: close`；
    每帧：`--frame\r\nContent-Type: image/jpeg\r\nContent-Length: N\r\n\r\n<jpeg>\r\n`。
  - `fps` 1–25（默认 15）；`q` 30–90（默认 72）。鉴权沿用 `token_valid()`。
- ⚠️ **现有 `WifiShareServer::serve_loop()` 是单线程串行的**（`accept4()` 后直接 `handle_client(cfd)`）：**一个长连接会把相册/文件请求全部堵死**。
  - `/live.mjpg` 必须丢给**独立线程**处理（每客户端 1 线程、并发上限 2，超出 503）；
  - `stop()` 时要能立刻让流线程退出并 join（`running_=false` + 唤醒 `cv` + `shutdown(fd, SHUT_RDWR)`）；
  - 非流请求（`/`、`/api/files`、`/file/*`、`/thumb/*`、LUT 上传等）**不能被堵**（验收里专门测并发）。
- 编码：复用 `fb_jpeg.cpp` 的 libturbojpeg 能力（`tjCompress2` / 现有内存编码入口），在流线程里按 fps 节流（等 `LiveFrame.cv` 的 `seq` 变化，超时 100 ms 醒来检查 running/断开）。
- `send_all` + `MSG_NOSIGNAL`；对端断开（EPIPE/ECONNRESET）→ 立刻退线程、`viewers--`。
- 日志 `[LIVE]`（用 `log_event`）：进入/退出、viewer 数、每 5 秒平均 `enc_ms`/`fps`。**不要打 token 明文**。
- 内存红线：单帧 RGB 163 KB + JPEG ~15 KB 就够；不要开大缓冲。若新增 `.cpp`，同步 `native/CMakeLists.txt` 与 `native/build_cross.py` 的 `COMPILE_UNITS`。

### A5. 验收（任务 A）
```bash
# 单帧
curl -s -o /tmp/live.jpg "http://192.168.1.6:8765/live.jpg?key=<TOKEN>" && file /tmp/live.jpg   # JPEG 320x170
# 连续流：150 帧应约 10 秒（fps=15）
time ffmpeg -v error -i "http://192.168.1.6:8765/live.mjpg?key=<TOKEN>&fps=15" -frames:v 150 -f null -
# 并发：一边 pull 流，一边 /api/files 必须立即返回（不能堵）
```
- PC/手机浏览器直接打开 URL 可见流畅预览。
- LIVE 模式下本机屏仍 ≈25 fps 取景；`viewers=0` 时主循环无额外耗时；`enc_ms ≤ 10 ms/帧`。
- 现有全部路由回归通过（`/`、`/api/files`、`/file/*`、`/thumb/*`、`/upload-lut`、`/delete-lut`）。
- 进出 LIVE 模式 10 次无 fd/线程泄漏（`ls /proc/$(pgrep -f '/usr/bin/filmbox')/fd | wc -l`）。
- 部署流程（不要用 `docs/DEBUG-ON-DEVICE.md` 里那套旧的 Python filmbox.py 流程）：
  - 交叉编译：`python native\build_cross.py --zig "D:\VibeCoding\2026\2026-12\pukey goddess shot trick cpz\out\cross-zig\ziglang\zig.exe" --sysroot "C:\Users\wangy\minis-probe\filmbox-sysroot" --portable-tests`（路径今天核实存在）；
  - 传设备（经 VPS 跳板 / `ssh cpz`；设备密码在仓库 `.device_pass`）：拷 `/tmp/filmbox-native` → `pkill -TERM -f "^/usr/bin/filmbox ui$"` → 先 `sudo cp /usr/bin/filmbox /usr/bin/filmbox.bak-$(date +%Y%m%d-%H%M%S)` → `sudo cp` 新二进制到 `/usr/bin/filmbox` → `/tmp/fb_start.sh` 拉起 → 核对 sha256。
  - ⚠️ 设备上 `sudo` 需要密码；`pkill -TERM`，不要 `-KILL`。

---

## 3. 任务 B — Sidekick 固件端（M5StickS3 整合）

### B1. 范围与结构
- 只改 `D:\VibeCoding\2026\2026-06\Sidekick\sticks3`；新代码放新文件（如 `src/vf_stream.h/.cpp`），`main.cpp` 只加少量挂钩（`#include`、配置项、模式切换、loop 的 `if (vfActive)` 旁路）。
- 编译环境：PlatformIO（`platform = espressif32@6.12.0`，Arduino 框架，`board = esp32-s3-devkitc-1`，`qio_opi`，`-mfix-esp32-psram-cache-issue`，`WEBSOCKETS_TCP_TIMEOUT=1500`）；`lib_deps` 已有 M5Unified / lvgl 8.3.11 / WebSockets / ArduinoJson。
- **别动** `ota_app.csv`（app0/app1 各 3 MB 的双 OTA 分区 + 自动回滚）。

### B2. 配置（NVS `net_cfg`，复用 `loadConfig()` 的 Preferences 写法）
| key | 默认 | 说明 |
|---|---|---|
| `fb_host` | `192.168.1.6` | Cardputer Zero 的 IP（DHCP 会变！在 NVS 里可改；可选兜底：mDNS `hibiki.local`） |
| `fb_port` | `8765` | FilmBox LIVE 端口（和 PC 的 8765 同号但不同主机，不冲突） |
| `fb_key` | `""`（空 → 进 viewfinder 显示 `PAIR` 提示） | FilmBox 固定分享 token（任务 A1） |
| `fb_fps` | `15` | 1–25 |

- 首次运行写默认值（照 `loadConfig()` 现有写法）；**不要求改 PC 后端**——配置写进 NVS 一次即可（串口命令/临时 sketch/一行 `preferences.putString` 都行，交付说明里写清怎么改）。
- 可选：现有 WS config 消息（`main.cpp` ≈L532-541）扩展下发 `fb_host`/`fb_key`。

### B3. 进入 / 退出 viewfinder 模式
- **进入**：摇杆按下 **长按 ≥ 600 ms**（**仅在空闲 idle 状态**：摇杆按下此时无功能；⚠️ 语音文本编辑（`asrTextReady`）时摇杆按下是**删除光标前一字**（按住连删）→ 进入条件必须排除 `asrTextReady`，连同现有的非录音、非审批一起判断；长按 600 ms 也是防误触）。进入时 `markActivity()`。
- **退出**：viewfinder 模式下 **KEY1 短按**（GPIO11，`digitalRead` 即可，不需要 I2C 摇杆）。
- 进入时要做：
  1. 备份并调高背光（建议 60–80；原值 51），退出恢复；
  2. `webSocket.disconnect(); funasrSocket.disconnect();` 并**暂停 WS 重连看门狗**（否则退避重连会持续占用 loop）；
  3. 置 `vfActive = true`：`loop()` 里 `if (vfActive)` 走最小分支（`M5.update()` + 退出键检测 + 每秒 `markActivity()`），**跳过 `lv_timer_handler()` 和所有 LVGL 更新**；
  4. 启动 viewfinder 任务（独立 FreeRTOS 任务，`xTaskCreatePinnedToCore`，栈 ≥ 8–12 KB；钉哪个核按实测记录）。
- 退出时要做：停任务并 join（带超时）→ `WebSocketClient` 释放 → 恢复背光 → `setupWebSocket(); setupFunASR();`（参考 `wakeFromSleep()` 的做法）→ `lv_obj_invalidate(lv_scr_act()); lv_refr_now(NULL);` 强制重画 → `markActivity()`。
- viewfinder 期间**禁止 10 分钟浅睡与 8 小时自动关机**（`SLEEP_IDLE_MS` / `AUTO_SHUTDOWN_MS` 判断加 `&& !vfActive`）。
- `vfActive` 期间忽略 KEY2 录音（避免双负载/麦克风冲突）。
- 注意 LVGL 与直接写屏互斥：LVGL flush 在 `my_disp_flush()` 里 `startWrite()/pushImageDMA/endWrite()`（≈L237-273）。vfActive 期间 loop 不跑 LVGL，没问题；退出时务必先 join 任务再恢复 LVGL。

### B4. 流接收任务（核心）
- 最小 HTTP GET：`http://<fb_host>:<fb_port>/live.mjpg?key=<fb_key>&fps=<fb_fps>`，`WiFiClient`，`setTimeout` 有限、`setNoDelay(true)`；**连接超时 1–2 s，读超时 ~1 s**，绝不无限阻塞。重试间隔 1–2 s。
- 解析 multipart：优先按 `Content-Length` 读整帧 JPEG；兼容无 Content-Length 时按边界扫描。
- 解码：优先 **`esp_new_jpeg`**（ESP-IDF 的 esp_jpeg，S3 向量指令加速；用 PlatformIO 的 `lib_deps` 或 IDF component 引入）；备选 `bitbank2/JPEGDEC`。目标：320×170 解码 ≥ 25 fps 能力（实测写进报告）。
- 显示：解码 → RGB565；**旋转 90°**（常量 `VF_ROTATE`，上机后按实际朝向调 0/90/180/270）+ **fit 127×240 居中**（左右各 ~4px 黑边）→ `M5.Display.pushImage(x, y, w, h, buf)` 或 `startWrite/pushImageDMA/endWrite`。
  - ⚠️ **不要复用 LVGL 的 `buf1/buf2`**（static 内部 RAM，135×24）。另开 PSRAM 双缓冲（2 × 135×240×2 = 64.8 KB，`heap_caps_malloc(..., MALLOC_CAP_SPIRAM)`）。
- 无信号 / 连接中：画个极简占位（黑底 + `CONNECTING...` / `NO SIGNAL`），别用 LVGL。
- 可选 OSD：小字 fps / 延迟 / 电量（不要铺满）。
- WiFi 省电：连上时现有代码设了 `WiFi.setSleep(WIFI_PS_MIN_MODEM)`；viewfinder 期间临时 `WiFi.setSleep(false)` 降延迟，退出恢复为 `WIFI_PS_MIN_MODEM`。
- 简化备选（仅当 S3 解码+缩放吃紧时再做，Phase 2）：FilmBox 加 `?fit=135x240&rot=90`，CPZ 上 libturbojpeg 直接缩到屏幕尺寸再编码，S3 只解 135×240（快 ~3×）。

### B5. 资源 / 功耗预算（必须实测并写进报告）
- 固件大小：现在 ≈1.855 MB，app 分区 3 MB ⇒ 余量 ≈1.2 MB；加完目标 < 2.3 MB，留足 OTA 余量（编译结束会打印占用）。
- RAM：内部 RAM 余量每 10 s 打一行 `ESP.getFreeHeap()`；PSRAM 余量 > 4 MB；viewfinder 运行 10 分钟 free heap 不持续下跌。
- 功耗：250 mAh；WiFi 常亮 + 解码 + 背光 70% 估 ~100–150 mA ⇒ **约 1.5–2 小时**。省电手段：`fb_fps=12–15`、背光 60、无信号时自动暂停重试间隔拉长。说明里写清“长时间用建议 USB-C 供电”。

### B6. 构建 / 烧录 / 回滚
```powershell
cd D:\VibeCoding\2026\2026-06\Sidekick\sticks3
pio run -e usb                       # 编译，看 RAM/Flash 用量
pio run -e usb -t upload             # 首次：USB-C（原生 USB-Serial/JTAG）
pio run -e ota -t upload --upload-port <StickS3 实际 IP>   # 之后：OTA（platformio.ini 里写的是 192.168.1.221，先核实）
```
- 烧前：备份当前可用固件（如 `firmware_ota.bin` / `.pio\build\usb\firmware.bin`）一份，文件名带日期。
- 烧坏：OTA 双分区自动回滚；USB 重刷恢复。
- 测试步骤：
  1. CPZ 开 LIVE 模式 → PC 浏览器 / ffmpeg 验证 `/live.mjpg`；
  2. StickS3 烧新固件 → 长按摇杆进 viewfinder → 记录 fps、解码 ms、延迟（手机慢动作同框数帧，或串口打时间戳）；
  3. 退出 → 确认 Sidekick 界面回来、WS/FunASR 重连、**原有链路回归**：长按 KEY2 录音 → 识别出字 → KEY2 提交 → PC 收到 command；KEY1 approve/shift_tab；文本编辑（摇杆方向移光标、**摇杆按下=删除**）；10 分钟浅睡；OTA 再推一次；
  4. 断 WiFi / 关 CPZ → 显示 NO SIGNAL 不死机，恢复后 2–3 s 内自动出画面。

### B7. 验收（任务 B）
- [ ] viewfinder：`≥ 12 fps`（目标 15），端到端延迟 `≤ 300 ms`（预期 100–200 ms，实测记数），画面旋转/比例正确，无闪烁。
- [ ] 退出后 3 秒内 Sidekick WS/FunASR 恢复；语音全链路回归通过。
- [ ] 10 分钟挂机无 crash、free heap 稳定、PSRAM 余量正常；WiFi 断开/恢复自动重连。
- [ ] 固件 < 2.3 MB、OTA 可用、浅睡/8 小时关机逻辑未被破坏。
- [ ] 报告写清：实测数字、引脚/键位改动清单、怎么改 NVS 的 `fb_host/fb_key`。

---

## 4. 可选（Phase 2，别在 P0 做）
- **远程快门**：StickS3 上 KEY2 短按 = 拍照 → FilmBox 加 `POST /shoot?key=...`（置 atomic flag，主循环调 `do_capture_photo()`）；注意拍照 ~3 s 暂停取景期间的提示。
- **CPZ 预缩放流**：`/live.mjpg?fit=135x240&rot=90`（S3 解码/缩放吃紧时上）。
- **mDNS 发现**：`hibiki.local` 兜底 `fb_host`；或简单扫描。
- IMU 自动旋转方向、电量 OSD、取景器超时自动退出等。

---

## 5. 交付物清单
1. **FilmBox**：`native/src/` 改动（A1–A4）+ 真机部署 + 新增 `docs/HANDOFF-*-sticks3-viewfinder.md`（做了什么 / 实测数字 / 未完成项）；一个主题一个 commit；`AGENTS.md §5` 的自检通过。
2. **StickS3**：`sticks3/` 改动（分支 `feat/sticks3-viewfinder`）+ 编译体积/RAM 报告 + 真机测试记录（fps / 延迟 / 电量 / Sidekick 回归清单勾选）。
3. 给用户的简短中文汇报（含怎么配 IP/token、怎么进出取景器、实测数字）。
