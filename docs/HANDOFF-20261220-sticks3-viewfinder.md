# HANDOFF：StickS3 腰平取景器（Filmbox LIVE + Sidekick 固件）— 2026-12-20

## 实机校正（2026-12-20，优先于下方历史记录）

FilmBox 已部署 `99c99b7`，StickS3 已刷入 `c10dcc1`。通过同一 Wi-Fi 局域网，S3 直接向相机的 HTTP 服务请求 MJPEG 和发送快门指令。现场确认 S3 端约 15 FPS。

屏幕朝上、摇杆在左时，按 [StickS3 官方三轴图](https://docs.m5stack.com/en/core/StickS3) 与实机动作验证，相机的右、上、朝向拍摄者分别对应校正后的 `+x,+z,-y`。旧记录里的 `-y,+z,-x` 会交换横滚和俯仰。已在当前设备使用 `VF LEVEL AXES +x,+z,-y` 热修，`VF STATUS` 应显示 `axes=map0,2,1/+1,+1,-1`。抬高右侧时横滚为负，镜头朝上时俯仰为正。

新源码仅在用户明确设置时写入 `fb_axes3`，启动时优先使用该值。旧 `fb_axes2` 中的出厂映射会替换为新默认值，其他有效自定义映射继续生效。

## 第五轮更新（2026-12-20，FilmBox 端取景流畅度，尚未部署）

沿用第四轮的连接方式和 StickS3 固件。默认仍为 15 FPS、JPEG 质量 48、135×240。相机等候新预览时取消 LIVE 的 50 ms 重绘，避免对同一帧再次调色和发布。若到发送时间仍是上一帧，最多等 12 ms 接收新预览。保存期间沿用缓存画面发送状态。发送耗时超过一帧时，立即取最新画面，跳过积压的时隙。

每 5 秒的 LIVE 日志新增 `max_gap_ms`（两次发送完成之间的最大间隔）和 `repeats`（沿用缓存 JPEG 的次数）。拍照暂停预览时出现重复帧属于预期行为。排查卡顿时请看正常取景期间的数据。

Windows 和 Cardputer Zero 各通过 8 组测试。独立合成流验证了暂停供帧、保存状态和重连。相机本地回环对照中，正常供帧时两版均为 15 FPS，90° 和 270° 的 JPEG 分别与原版逐字节一致。另用 15 FPS 变化画面，每 5 帧将其中 1 帧推迟 8 ms，100 帧中重复帧从 20 降至 0。这组数据不包含路由器、StickS3 解码和刷屏，仍需双机实测。

## 第四轮更新（2026-12-20，代码和构建已完成，尚未部署）

本节优先于下方历史记录。两端要一起更新。当前出厂操作无需 `VF SET`。拍照模式下按 `W` → `L`，StickS3 空闲时长按摇杆 600 ms，先开哪台都可以。正面键拍照，侧键开关水平仪，再长按摇杆返回 Sidekick。

- **发现与重连**。相机每 2 秒检查局域网地址，地址变化时重新加入组播。StickS3 先向上次成功的地址查询 `_filmbox._tcp.local`，180 ms 后转向组播。查询可以取消，最长约 840 ms，失败后等待约 360 ms 再试。首次发现或 IP 变化需要局域网允许 mDNS，不支持隔离客户端的访客网络。仅在收到并解码首帧后才更新 `fb_last_ip`。
- **权限**。仅接受 `vf=2`、`live=1` 的服务。每次新会话使用独立 24 字符凭证，限 `/live.jpg`、`/live.mjpg`、`/shoot`，无相册或 LUT 权限。相册凭证不会通过 mDNS 发送。局域网内其他设备仍可发现并使用当前取景和快门，仅在可信网络开启。旧版曾广播的相册凭证不会由本次更新自动作废，部署时建议轮换旧凭证，旧二维码会随之失效。
- **兼容性**。自动发现不会存储临时密钥，也不会把旧 NVS 里的分享密钥发送到可能已经换设备的地址。串口 `VF DISCOVER` 是异步诊断。仅显式重新执行 `VF SET` 才会启用指定 IP 和密钥的手动回退。
- **稳定性**。本机和网络快门争用同一个原子状态，忙时远程返回 409。每帧 `X-FilmBox-State: saving/ready` 驱动保存动画。发送阻塞有时限，断流后会回收槽位。快门任务使用连接快照，摇杆失联时过期的按下状态会清除。重复校准水平仪不会累加旧偏移。
- **验证**。Windows 和 Cardputer Zero 各通过 7 组测试。相机上运行独立的 `live_fixture`，使用合成像素、临时相册和随机端口，未接管生产相机。两次会话验证凭证轮换、权限隔离、本地和远程互斥、相同画面上状态切换、两个阻塞连接回收。将 S3 的发现代码编译成 Linux 客户端，验证组播、直接查询、错误旧地址回退和取消。PC 先等待、服务 0.55 秒后进入 LIVE，约 0.82 秒发现，135×240 局域网流测得 14.96 fps。该数字不含 S3 解码与屏幕刷新。
- **待上机**。两端新版本均未刷入。待 S3 开机后验证两种启动顺序、断网恢复、实际屏幕颜色与方向、按键、10 分钟内存稳定性、退出后语音和 OTA。USB 构建占用 Flash 1,902,065 B，OTA 1,901,873 B，两者静态 RAM 71,220 B。

在装有开发依赖的 Linux 上可单独构建并运行协议测试，不会启动相机。应在同网段没有其他 LIVE 服务时运行测试，防止连到其他设备。

```sh
cmake -S native -B native/build/linux
cmake --build native/build/linux --target live_fixture
python3 native/tests/live_protocol.py native/build/linux/live_fixture
```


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

## 第二轮（2026-12-20 00:30–01:00）：快门 / 水平仪 / 电量 / 回看

### 新增功能

- **FilmBox：`POST /shoot?key=<token>`**（`fb_wifi_share.cpp`）
  - `live_` 未开启 → 503；相机正忙（`ui.busy`）→ 409 `{"ok":false,"error":"camera busy"}`；成功 → 200 `{"ok":true}`，置原子 `shoot_requested_`。
  - 主循环每轮把 `shutter_ready = overlay==LiveView && !ui.busy && !video_rec.active() && !timelapse.active()` 同步给服务端；消费到请求后先清 `shutter_ready` 再调原本的 `do_capture_photo()`（8MP + LUT + HDR + 胶片过片动画照常）。
- **FilmBox：快速回看复用**（不新增设置开关，跟随现有 `quick_review` / `quick_review_ms`）
  - `draw_current_frame()` 在 `quick_review_active` 分支把 `review_rgb`（`239x180`）也 `publish` 给 LIVE viewer；
  - `send_live` 的 `fit=135x240&rot=…` 条件放宽到任意尺寸（原来只认 226×170/320×170），并对 `fit_portrait` 边界采样做了夹取，避免 4:3 回看帧越界；
  - 回看期间 LIVE 日志出现 `source 239x180`，约 `quick_review_ms` 后回到 `source 226x170`；拍照的 ~2.2 s 内仍续发缓存帧。
- **S3：取景器内按键**
  - 摇杆长按 ≥600 ms：进入取景器（空闲时）/ 返回 Sidekick（取景器内，需先松开再重新长按，避免进入时长按被误判为退出）；
  - **KEY1（正面键，GPIO11）短按 = 快门**：立即黑屏 280 ms（纯黑帧，黑完自动恢复实时/回看画面），同时后台任务 `POST /shoot`；成功日志 `[VF] shoot ok`，忙时显示 `BUSY`（琥珀色 1.2 s），失败显示 `SHOT ERR`（红色 1.5 s）。忙由 `shotInFlight` + 服务端 409 双重保护。
  - **KEY2（侧键，GPIO12）短按 = 水平仪开/关**（持久化 NVS `fb_level`，默认**关**）。
- **S3：FilmBox 水平仪移植**（`vf_stream.cpp`）
  - 移植 `native/src/fb_imu.hpp` 的 3D 重力/陀螺互补滤波（含 3 轴加速度 EMA 回退、陀螺零偏慢跟踪、overhead 70°/65° 滞回、锁定 1.2°/1.8°（roll）、1.5°/2.2°（pitch）滞回、flat_x/flat_y 限幅 ±45°）。
  - 画面叠加与 FilmBox 同款：Scheme E 开中心宽分划地平线 + 两侧 `+` 参考括号 + 右下角 `R±n P±n` 角度胶囊；|pitch|>70° 自动切 Scheme C 同心圆/十字准星（`X±n Y±n`）；锁定时绿色 `LVL 0.0`。
  - 屏幕坐标系（S3 自身姿态），居中于 135×240；3×5 微字库放大 2 倍显示。
  - IMU 轴映射/零偏可串口调：`VF LEVEL AXES +x,+y,+z`（默认，M5Unified 板级坐标：+X 右 / +Y 上 / +Z 出屏）、`VF LEVEL OFFSET <roll> <pitch>`、`VF LEVEL CAL`（以当前姿态为 0，偏移限幅 ±30°），均写 NVS（`fb_axes` / `fb_roll_off` / `fb_pitch_off`）；`VF IMU` 打印原始 accel/gyro 与解算结果便于核对方向。
- **S3：电量 OSD**：左上角电池图标 + 百分比（2 倍字），>50% 绿 / >20% 琥珀 / 其余红；插 USB 充电时百分比后带 `+`；数据来自 `M5.Power.getBatteryLevel()`，异常时回退到电压线性估算；1 Hz 更新。
- **M5Unified IMU 单位**：`getAccel` 为 g（实测静止 Z≈0.99），`getGyro` 按 deg/s 转 rad/s。

### 本轮实测

- 串口初始化：`VF STATUS` → `active=0 paired=1 host=192.168.1.6:8765 fps=15 … axes=+x,+y,+z level=0`；进入后 `bat=99%(4096mV+)`（USB 充电中），离电后正常读电压。
- 串口 `VF SHOT` 触发：S3 `[VF] shoot ok`；CPZ 日志 `[LIVE] shoot requested` → `[CAPTURE] … cyber_….jpg`（8MP HDR，2.2 s 写完）→ `[LIVE] source 239x180`（1.0 s 回看）→ `[LIVE] source 226x170`；LIVE 全程 14.98–15.19 fps，无断线。
- 连按两次 `VF SHOT`（间隔 0.9 s）：第 1 次 200，第 2 次 409 `camera busy`（S3 显示 BUSY）；不会重入第二张。
- 取景器任务：`fps=14.84–15.00`，`decode_ms≈23.7–27`，`display_ms≈12.9–14.2`，`heap≈191.7 KB`，`psram≈8.07 MB`，任务栈高水位 ≈11 KB。
- 固件：1,897,733 B（**60.3% / 3 MB**），RAM 21.7%。
- 生产 FilmBox：`/usr/bin/filmbox` 已更新，sha256 `3f283cca17005b158829219868c8f81f33e71bd33aa5a2a3dd1e93650dbdd08b`；旧版备份 `/usr/bin/filmbox.bak-20261220-0058`。启动后为 25 fps（当前镜头对着暗处，自动曝光把帧率降到 12.5 fps 属相机 AE 行为，不是 LIVE 代码路径）。

### 使用说明（更新）

1. CPZ：FilmBox 主界面按 `W` 进 Wi-Fi Share，再按 `L` 进 LIVE。
2. S3：空闲长按摇杆 0.6 s 进取景器；**KEY1 短按拍照（黑一下 + 拍完显示约 1 s 回看，跟随 FilmBox `quick_review` 设置）**；**KEY2 短按开关水平仪**；**长按摇杆 0.6 s 退回 Sidekick**。
3. 水平仪方向不对时（S3 拿法/贴装方向不同）：串口发 `VF LEVEL AXES <映射>`（如 `-y,+x,+z`），或 `VF LEVEL OFFSET <roll> <pitch>` 调零；`VF IMU` 可看当前读数。进入 vf 前先在空闲状态发 `VF LEVEL ON/OFF` 只调开关。
4. 默认：水平仪关、电量显示常开、fps=15、共享 token 沿用 `~/.config/filmbox/share_token`。

## 第三轮（2026-12-20 01:15–01:45）：腰平视角水平仪 / mDNS / SAVING 动画 / 解码优化

### FilmBox 端（已编译并部署到生产 `/usr/bin/filmbox`，sha256 `094accd1…`，旧版备份 `filmbox.bak-20261220-0145`）

- **mDNS 自动发现**（`fb_wifi_share.cpp`，纯 socket 的最小 mDNS responder，无外部依赖）：
  - 服务名 `_filmbox._tcp.local`，实例 `filmbox._filmbox._tcp.local`，目标主机 `filmbox.local`，端口 = 绑定端口（8765）；
  - TXT：`path=/live.mjpg`、`fit=135x240`、`live=1|0`；**仅当 LIVE 模式激活时**才在 TXT 里附 `key=<token>`（WifiShare 模式下不泄露 token）；
  - 响应 PTR/SRV/TXT/A 查询（包含一个 4 记录应答），并在启动、`live_` 状态变化、每 5 秒发一次组播公告；TTL=5s 让 token 变化尽快生效；
  - 5353 端口 bind/join 失败时只记 `[MDNS]` 日志，不影响 Web 服务。
  - 已用 CPZ 本机原始 mDNS 查询验证：返回 256 B 响应，含 PTR/SRV/TXT(`live=1`+`key=…`)/A(192.168.1.6)。
  - 生产实例默认在 `W`→`L` 进入 LIVE 后才启动 WifiShareServer → mDNS 也随之开始广播。
- 该轮其它修改：上一轮的 `POST /shoot`、`quick_review` 帧推流保持；`send_live` 增加 `source WxH` 日志（live 226×170 ↔ review 239×180）。

### StickS3 端（**代码已完成并编译，因 S3 进入浅睡/COM3 暂不可用，尚未烧录，待明天上机验证**）

- **SAVING 动画（替换“完全定住的画面”）**：快门按下后先黑屏 280 ms；随后把最后一帧整体压暗（RGB565 5/16），在画面中央绘制绿色描边的 `SAVING` + 循环省略号（按 250 ms 节拍），跟随服务端缓存帧持续刷新；当帧内容从冻结变为新帧（回看帧或实时帧恢复）时自动退出，6 s 超时兜底；POST 失败/409 立即取消并显示 `BUSY`/`SHOT ERR`。
- **JPEG 解码换用 ESP32-S3 ROM `esp_rom_tjpgd_prepare/decomp`**（`<esp_rom_tjpgd.h>`，替代 M5GFX 的 lgfx_tjpgd 软件解码），预期降低 decode_ms；若实测无改善可回退到上一版解码。
- **推屏优化**：`receive()` 内 `startWrite()` 持有整个流会话，解码下一帧（PSRAM 双缓冲）与上一帧 `pushImageDMA` 的 SPI 传输重叠；每帧推屏前 `waitDMA()`，退出循环后 `waitDMA()+endWrite()`。实测数据待上机（`[VF] decode_ms/display_ms`）。
- **腰平 90° 水平仪轴映射（默认 `-y,+z,-x`）**：
  - 用户确认：S3 屏幕朝上水平放置、摇杆端在人的左手侧；S3 板级坐标（M5Unified：X 右 / Y 上（摇杆端）/ Z 出屏）映射到 CPZ 相机体坐标（Right, Up, Out）：`Right_cam = -Y_s3`、`Up_cam = +Z_s3`、`Out_cam = -X_s3` → `VF LEVEL AXES -y,+z,-x`；
  - 叠加绘制改到 240×135 的“用户视角/相机画面”坐标系，再按与画面相同的 90° 旋转映射进 135×240 物理缓冲：S3 平放、摇杆在左时，水平线在用户眼里是横的，文字（电量、角度胶囊、SAVING、BUSY）方向也是正的；
  - **NVS 键改为新的 `fb_axes2`**，默认 `-y,+z,-x`；旧固件写过的 `fb_axes=+x,+y,+z` 会被忽略，烧录新固件后无需手动设置。若实际方向反了/转了 90°，仍可用串口 `VF LEVEL AXES <映射>` 或 `VF LEVEL OFFSET/CAL` 热调（`VF IMU` 可看原始 accel/gyro 与 roll/pitch/flat）。
- **mDNS 发现**：取景器连接流程先按 NVS 的 host 直连；host/key 为空或直连失败时调用 `MDNS.queryService("filmbox","tcp")`，取第一个服务的 IP、端口与 TXT `key`（若存在），更新并持久化 `fb_host/fb_port/fb_key` 后重连；返回 403 时也会尝试用 mDNS 刷新 key。新增串口命令 `VF DISCOVER`（空闲时可手动触发并打印结果）。
  - 这样“两边打开功能即可无感连接”：CPZ 按 `W`→`L` 进入 LIVE 广播 `_filmbox._tcp`；S3 长按摇杆进入取景器，直连不上或没配对就自动发现并拿到 key。
- **电量图标**：>20% 绿色、≤20% 电池图标与百分比变红；不再用琥珀色，也不做自动降亮/降帧。充电时仍显示 `%+`。
- 构建结果（本地 `.pio/build/usb/firmware.bin`，2026-12-20 01:42，**1,897,424 B / 60.3% of 3 MB**，RAM 21.7%）。

### 待明天上机验证清单

1. 插 USB 后 `cd D:\VibeCoding\2026\2026-06\Sidekick\sticks3 && pio run -e usb -t upload --upload-port COM3`（或 `pio run -e ota -t upload --upload-port 192.168.1.221`，需 S3 空闲且未浅睡）。
2. 串口：`VF STATUS` → 应显示 `axes=map1,2,0/-1,+1,-1`；`VF LEVEL ON`；进 LIVE 后看水平线是否水平、抬头/低头/左右倾斜方向是否正确；若反了用 `VF LEVEL AXES` 调整并回报。
3. 按快门：应看到黑一下 → 压暗的 `SAVING…` 动画 → 回看约 1 s → 回到实时；连续按第二次应显示 `BUSY`。
4. `[VF]` 日志对比 `decode_ms / display_ms / fps`，确认 ROM 解码与 DMA 重叠的收益（上一版：decode≈24–27 ms、display≈13–14 ms、15 fps）。
5. `VF DISCOVER` 与断网/改 IP 场景测试 mDNS 无感重连；从 CPZ `vf.log` 看 `[MDNS] advertising …` 和 S3 串口 `[VF] mdns -> 192.168.1.6:8765 key=yes`。
6. 电量降到 20% 以下时电池图标/百分比变红。

## 未完成 / 建议下一步

- Phase 2 剩余：mDNS 发现、vf 期间 OTA（当前 vf 下 OTA 端口不监听，升级需先长按摇杆退出）、IMU 自动旋转（用 IMU 自动切换画面方向——当前不做，用水平仪替代）。
- 可选优化：
  - 解码与 SPI 推屏重叠（`pushImageDMA` + 双缓冲）可把单帧 CPU 占用从 ~37 ms 再降，或换 `esp_jpeg` 提速；
  - 电量低于阈值时自动降亮度/降 fps 或提示充电；
  - 拍照期间在 S3 角落显示 `SAVING…` 倒计时（现在只是黑一下然后最后一帧定格约 2 s，再出现回看）；
  - 水平仪用 S3 6 轴融合在快速转动时仍略有延迟，可按需调 beta/偏置参数。
- Sidekick 仓库中 `funasr/test_external_isolation.py`、`funasr/test_hotword_context.py` 为既有未提交改动，本次未触碰、未提交。
