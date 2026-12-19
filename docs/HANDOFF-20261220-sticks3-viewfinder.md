# HANDOFF：StickS3 腰平取景器（Filmbox LIVE + Sidekick 固件）— 2026-12-20

对应任务：`docs/TASK-20261219-sticks3-viewfinder.md`（A1–A4 + B1–B4 已完成并上机验证）

## 做了什么

### FilmBox 原生端（Cardputer Zero，`native/`）

- **A1 固定分享 token**：`~/.config/filmbox/share_token`（缺失时生成并 `0600` 落盘；`FILMBOX_SHARE_TOKEN` 可覆盖），`?key=` / cookie / 403 语义不变。
- **A2 LIVE 取景模式**：`W`（Wi-Fi Share 界面）→ `L` 进入 `Overlay::LiveView`；`ESC`/`W`/`L`/`Q` 退出；`6`/`ENTER`/`SPACE` 仍走拍照；不再暂停相机预览，退出时不误调用 `resume_preview()`。本机屏叠加 `LIVE <ip>:<port> <viewers>` 角标；`H` 帮助页同步更新。
- **A3/A4 帧快照 + MJPEG**：
  - `GET /live.jpg?key=…`（单帧快照）、`GET /live.mjpg?key=…&fps=15&q=72`（`multipart/x-mixed-replace`）；
  - `fit=135x240&rot=90|270` 时服务端先做双线性缩放 + 旋转 + 居中黑边，直接输出 135×240 JPEG（q 默认 72，S3 请求 q=48），S3 无需二次缩放；
  - 每客户端独立线程（最多 2 路 stream + 1 路 snapshot），`serve_loop` 不再被长连接堵住；
  - **慢客户端不踢线**：`send_all` 在 `EAGAIN/EWOULDBLOCK` 时用 `poll(POLLOUT|POLLRDHUP)` 等待对端消费，服务停止时立即退出；对端关闭/复位时及时回收线程与槽位（避免残留 viewer 占满槽位导致新连接 503）；
  - `[LIVE]` 写入 `log_event`（不打印 token）。
- 新增设备侧集成测试 `native/tests/live_device.py`。

### Sidekick 固件（M5StickS3，`D:\VibeCoding\2026\2026-06\Sidekick\sticks3`）

- 新增 `src/vf_stream.h/.cpp`，`src/main.cpp` 仅加挂钩：
  - 空闲状态**长按摇杆 ≥600 ms** 进入取景器；`KEY1` 短按退出；退出后恢复 WS/FunASR/LVGL/背光/Wi-Fi 省电；vf 期间禁止浅睡/自动关机；
  - 独立 FreeRTOS 任务（core 1，16 KB 栈）拉流、解码、旋转/缩放、推屏；
  - 解码使用 M5GFX 自带 `lgfx_jd_*`（RGB888 输出），双 PSRAM 缓冲；NVS `net_cfg` 新增 `fb_host`/`fb_port`/`fb_key`/`fb_fps`；
  - 串口诊断命令：`VF SET <ip> <port> <token> <fps>`、`VF START`、`VF STOP`、`VF STATUS`；
  - 无信号显示 `CONNECTING...` / `NO SIGNAL` / `PAIR`，断线每 ~1.2 s 自动重连。
- **配色 bug（本次核心修复）**：解码输出的是原生小端 RGB565，进入 vf 时却 `setSwapBytes(false)`。LovyanGFX 在 `swapBytes=false` 时把 `uint16_t*` 当成 `swap565_t`（大端存储，和 LVGL 的 `LV_COLOR_16_SWAP=1` 匹配），导致 ST7789 上每个像素字节序颠倒 → 全屏彩色雪花/霓虹色。改为进入 vf 时 `setSwapBytes(true)`、退出恢复原值（`vf_stream.cpp` 有注释说明）。
- **稳定性**：vf 期间 `Serial.setTxTimeoutMs(0)`（退出恢复 100），USB CDC 日志不会卡住推流；`Reader::part` 失败时打印具体原因（边界/长度/读超时），`lgfx_jd_*` 失败打印结果码，方便后续排查。

## 实测数字

### FilmBox（CPZ）— `python3 live_device.py ./filmbox-native`（2026-12-19 23:59–00:00）

| 项 | 结果 |
|---|---|
| 非 wide（`226x170` / LUT classic chrome） | 快照 226×170；150 帧 **9.926 s（≈15.1 fps）**；`fit=135x240&rot=90/270` 输出 240×135 |
| 流并发 | 拉 `/live.mjpg` 同时 `/api/files` **2.4 ms** 返回 |
| 拍照期间流 | 120 帧中 71 个唯一帧，最后一帧 ≠ 第 45 帧（拍照停预览时续发缓存帧） |
| 路由回归 | `/`、`/api/files`、`/file/*`、`/thumb/*`、`/upload-lut`、`/delete-lut` 全部通过 |
| 泄漏 | 10 次进/出 LIVE：`fd/task` 始终 `(31, 8)`；日志无 token 明文 |
| wide 模式（`320x170` / NORMAL） | 快照 320×170；并发 manifest 2.04 ms；`fd/task` `(31, 8)` |

### 生产部署后（`/usr/bin/filmbox`，2026-12-20 00:03 日志）

- CPZ 本机预览 `cam_fps=25.0 display_fps=25.1`；LIVE 服务端 `fps=14.99–15.00`、`enc_ms≈3.8–5.0`；S3 连接 `started streaming`，用户确认**颜色正常、画面方向/比例正确**。

### StickS3（串口 `[VF]` 采样，白色 135×240 JPEG q=48）

| 项 | 结果 |
|---|---|
| 持续帧率 | **14.97 / 15.00 / 15.00 / 15.00 / 15.00 / 15.00 fps**（70 s 连续会话；另一次 30 s 13.06→14.75→15.00） |
| 解码 | `decode_ms≈27.0–27.1` |
| 显示 | `display_ms≈12.93`（阻塞 `pushImage`，135×240 RGB565） |
| 内存 | `heap≈196.4 KB` 稳定；`psram≈8.06 MB` 空闲；任务栈高水位 `≈10.9–11.4 KB`（16 KB 栈） |
| RSSI | −47 ~ −58 dBm |
| 固件大小 | **1,882,736 B（59.8% / 3 MB app 分区）**，RAM 21.6% |
| 断线恢复 | 关掉 CPZ 服务端后 S3 显示 `NO SIGNAL` 并持续 1.2 s 重试；服务端起回 1 s 内首帧；Wi-Fi 掉线时 `WiFi.status()` 保护生效 |

> 注：把 StickS3 的 USB 串口（COM3）关掉会让 ESP32-S3 原生 USB-Serial/JTAG 复位，设备回到 Sidekick 空闲界面（`VF active=0`），不是 vf 固件逻辑主动退出。

## 怎么用 / 怎么配

1. Cardputer Zero（192.168.1.6）：打开 FilmBox → 按 `W` 进入 Wi-Fi Share → 按 `L` 进入 LIVE（本机屏出现 `LIVE 192.168.1.6:8765  N`）。
2. StickS3：空闲界面下**长按摇杆 0.6 s** 进入取景器；`KEY1` 短按退出。
3. 首次配对写入 NVS（USB 串口 115200，`\r\n` 或 `\n` 结尾）：
   ```
   VF SET 192.168.1.6 8765 <~/.config/filmbox/share_token 的内容> 15
   VF STATUS
   ```
   （本次已写入：host=192.168.1.6, port=8765, fps=15, paired=1；S3 当前 IP 192.168.1.221）
4. 分享 token 已持久化在 CPZ 的 `~/.config/filmbox/share_token`（0600，16 字符），无需每次重启重新配对。

## 部署记录

- CPZ：`/usr/bin/filmbox`（961,752 B，sha256 `3b9b7e41f11b30209b4baeacbbfe0403578274a1fadc0021f1f9ff5a0828fc81`）；旧版备份 `/usr/bin/filmbox.bak-20261219-2359`（961,240 B）。生产实例通过 `/tmp/fb_start.sh` 启动，日志 `~/.local/state/filmbox/camera.log`。
- StickS3：`pio run -e usb -t upload --upload-port COM3`（PlatformIO 6.1.19 / esptool 4.9.0），`.pio/build/usb/firmware.bin` 1,882,736 B；OTA 在设备空闲且未睡眠时端口 3232 可用（本次 OTA 失败是设备处于浅睡/取景器模式）。

## 未完成 / 建议下一步

- Phase 2 项均未做：远程快门 `POST /shoot`、mDNS 发现、vF 期间 OTA `ArduinoOTA.handle()`（当前 vf 模式下 OTA 端口不监听，升级需 `KEY1` 退出取景器后 OTA 或 USB 重刷）、IMU 自动旋转、电量 OSD。
- 取景器期间 CPZ 进入拍照（`6`/`ENTER`/`SPACE`）时流会续发最后一帧，恢复约 1–3 s 后更新；若需要可加 OSD 提示。
- Sidekick 仓库中 `funasr/test_external_isolation.py`、`funasr/test_hotword_context.py` 为既有未提交改动，本次未触碰、未提交。
