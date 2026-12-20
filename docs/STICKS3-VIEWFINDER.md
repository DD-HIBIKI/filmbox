# FilmBox StickS3 独立无线腰平取景器固件文档

专为 **M5StickS3（SKU: K150）** 打造的独立、开源、纯直连无线腰平取景器固件（源码位于 [`sticks3-viewfinder/`](../sticks3-viewfinder/)）。与早期集成在 Sidekick 中的版本不同，本固件面向公开发布重新设计：**无需外接摇杆 HAT、无需家庭 Wi-Fi / 路由器、无需电脑配置、不含任何固定热点密码**——两台设备面对面按几下按键完成加密无线配对后，开机即可直连 Cardputer Zero FilmBox 取景拍照。

---

## 目录

1. [定位与核心特性](#1-定位与核心特性)
2. [硬件要求与安装朝向](#2-硬件要求与安装朝向)
3. [按键操作与屏幕界面](#3-按键操作与屏幕界面)
4. [多轴电子水平仪与省电机制](#4-多轴电子水平仪与省电机制)
5. [首次安装与零电脑双机无线配对](#5-首次安装与零电脑双机无线配对)
6. [日常使用与相机参数联动](#6-日常使用与相机参数联动)
7. [架构、通信协议与安全设计](#7-架构通信协议与安全设计)
8. [编译、烧录、OTA 与备份回滚](#8-编译烧录ota-与备份回滚)
9. [串口诊断命令与 NVS 存储说明](#9-串口诊断命令与-nvs-存储说明)
10. [真机实测基准数据](#10-真机实测基准数据)
11. [常见问题排查（FAQ）](#11-常见问题排查faq)

---

## 1. 定位与核心特性

| 维度 | 独立纯直连取景器固件（本固件） | 早期 Sidekick 集成版（历史方案） |
|---|---|---|
| **启动体验** | 上电直达取景器（未配对新机自动进配对） | 先启动 LVGL/语音主程序，再长按摇杆切换 |
| **外接配件** | **不需要摇杆 HAT**，仅用板载 KEY1 + KEY2 | 依赖外接 I2C 摇杆 HAT |
| **联网方式** | **纯直连相机加密热点**（零家庭 Wi-Fi 配置） | 依赖局域网 + 可选离线直连 |
| **首次配对** | **双机零电脑无线配对**（X25519 + 4 位确认码） | 需电脑连 USB + SSH 运行脚本 |
| **外设功耗** | 关闭扬声器、麦克风、RTC 与外部 HAT 供电 | 常驻音频、语音与 LVGL 任务 |
| **空间占用** | Flash `1.04 MB`（`34.5%`）、静态 RAM `53.9 KB`（`16.5%`） | Flash `1.81 MB`（`60%`）、静态 RAM `71.2 KB`（`21.6%`） |
| **公开发布安全性** | 每台相机随机生成独立 SSID 与 32 位 WPA2 密钥 | 需手工同步凭证，局域网同网段可发现 |

核心亮点：

- **15 fps 流畅取景**：Cardputer Zero 端预缩放旋转至 `135×240` JPEG，StickS3 端通过 ESP32-S3 ROM 硬件加速 `esp_rom_tjpgd` 解码 + PSRAM 双缓冲 + SPI DMA 异步推屏，实测稳定 `15 fps`。
- **零延迟远程快门**：正面大键按下沿即刻触发（25 ms 硬件消抖、无需等待松手），同步播放 280 ms 黑屏快门反馈、`SAVING...` 显影提示，并在成片后自动推流回看。
- **多轴电子水平仪**：板载 BMI270 6 轴互补滤波，完整支持**横拍水平、自动 `±90°` 竖拍切换、`>70°` 俯拍/仰拍二维靶心**。
- **不影响原照片分享**：Cardputer Zero 单独按 `W` 打开二维码相册或上传 `.cube` LUT 时始终留在原家庭 Wi-Fi；仅按 `L`（LIVE）或 `P`（配对）时临时切热点，退出后自动恢复家庭 Wi-Fi。

---

## 2. 硬件要求与安装朝向

### 硬件清单

- **取景器端**：M5Stack **M5StickS3（SKU: K150）**
  - MCU：ESP32-S3-PICO-1-N8R8（240 MHz 双核，8 MB QIO Flash，8 MB OPI PSRAM）
  - 屏幕：1.14 英寸 `135×240` ST7789 LCD
  - 传感器：板载 BMI270 6 轴 IMU（加速度计 + 陀螺仪）
  - 电源与按键：内置 250 mAh 电池、正面键 **KEY1（GPIO11）**、侧面键 **KEY2（GPIO12）**、硬件 PMIC 电源键
- **相机端**：M5Stack **Cardputer Zero**，已部署支持无线配对的 **FilmBox Native** 与 [`tools/direct/`](../tools/direct/) 守护服务。

### 默认腰平安装朝向

本固件默认按**腰平横屏取景**安装（与相机固定在一起）：

```text
          镜头朝前（被摄物方向）
                   ▲
        ┌──────────┴──────────┐
  机身   │   240 × 135 横屏    │   USB-C 接口
  顶部   │     （屏幕朝上）     │   朝右
        └──────────┬──────────┘
                   ▼
             拍摄者（你）
```

- 物理屏为 `135×240` 竖屏，固件请求相机端顺时针旋转 `90°`（`VF_ROTATE = 90`），在用户视角呈现标准 `240×135` 横屏取景画面。
- 固件默认锁定 `M5Unified @ 0.3.1` 与腰平轴映射 `-y,+z,-x`（相机右 = `-y`、上 = `+z`、朝向拍摄者 = `-x`，右手系 `det = +1`）。如以其它朝向安装，可通过串口命令 [`VF LEVEL AXES`](#9-串口诊断命令与-nvs-存储说明) 自定义并持久化。

---

## 3. 按键操作与屏幕界面

### 板载按键映射

无需任何外接摇杆，仅靠机身自带按键即可完成全部操作：

| 按键 | 操作方式 | 触发时机 | 功能 |
|---|---|---|---|
| **KEY1**（正面大键，GPIO11） | **短按** | 按下沿立即触发（25 ms 消抖，0 释放延迟） | **正常取景**：触发远程快门拍照<br>**配对模式**：取消配对，返回已绑定的原相机<br>**串口待机（`STANDBY`）**：立即恢复进入取景器 |
| **KEY2**（侧面键，GPIO12） | **短按**（`35 ms .. <550 ms`） | 松手触发 | 开关**多轴电子水平仪**（状态持久化写入 NVS；若当前处于纯净模式且开启水平仪，会自动恢复 HUD 显示） |
| **KEY2**（侧面键，GPIO12） | **长按**（`≥ 550 ms`） | 按住满 0.55 秒立即触发 | 切换**纯净取景模式**（隐藏 / 恢复电池、参数提示、水平仪、`SAVING...` 等全部叠加层；快门 280 ms 黑屏反馈仍保留） |
| **KEY1 + KEY2** | **同时按住 `1.5 s`** | 持续双按满 1.5 秒 | 随时进入**无线配对模式**以绑定新相机（自动抑制单键 KEY2 动作；配对成功前**不会清除**原有配对） |
| **KEY2（开机按住）** | 按住 KEY2 同时开机 | 上电初始化检测 | 强制直接进入**无线配对模式**（适用于已配对机器更换相机） |
| **电源键** | 硬件 PMIC 长按 | 硬件控制 | 开关机 |

> **说明**：按键逻辑在上电后要求先检测到松手才会激活（`armed` 保护），避免按住 KEY2 开机进入配对时误触发水平仪或纯净视图。

### 取景画面 OSD 布局（`240×135`）

```text
┌────────────────────────────────────────────────────────┐
│ [▓▓▓░] 84%+                                  CPZ 18%   │  ← 左上: S3 电量 (+ 表示充电)
│                                                        │     右上: CPZ 电量 ≤20% 时红字告警
│                        ┌───┐                           │
│           ──   ──      │   │      ──   ──              │  ← 中央: 电子水平仪 (按需开启)
│                        └───┘                           │     或 SAVING... 显影遮罩
│                     [ BUSY ]                           │  ← 快门忙/失败临时提示框
│ │ EV +0.5                                   R+0 P-1    │  ← 左下: CPZ 参数联动提示 (2s 消失)
└────────────────────────────────────────────────────────┘     右下: 水平仪角度胶囊 (锁定时绿字 LVL 0.0)
```

- **快门反馈**：按下 KEY1 后立刻黑屏 `280 ms` 模拟反光板/快门帘动作；相机进入拍照与 8MP/Ultra HDR 渲染期间，取景器画面自动压暗并在中央显示动态 `SAVING.` / `SAVING..` / `SAVING...`；若相机正忙返回 `409` 则弹出琥珀色 `BUSY`（1.2 s），网络失败弹出红色 `SHOT ERR`（1.5 s）。
- **底部防遮挡**：当左下角相机参数提示条较宽、会与右下角水平仪角度胶囊重叠时，固件自动临时让位隐藏角度胶囊，优先展示参数变化。

### 常见状态页说明

| 屏幕主标题 | 副标题 / 提示 | 含义与处理 |
|---|---|---|
| `PAIRING...` | `ON CAMERA: W -> P` | 正在信道 6 扫描附近的 `FilmBox-PAIR-xxxx` 配对热点 |
| `CONFIRM ON CAMERA` + 绿色 **4 位大号数字** | `FilmBox-PAIR-xxxx` / `PRESS ENTER ON CPZ` | 已完成 X25519 密钥协商，核对两端 4 位码一致后在 CPZ 按 `ENTER` |
| `PAIRED!` | `FilmBox-xxxxxxxx` / `CONNECTING TO LIVE...` | 新相机凭证已加密接收并写入 NVS，正在自动切入直连取景 |
| `CONNECTING...` | `FilmBox-xxxxxxxx` | 正在连接已绑定的相机专属热点 |
| `NO SIGNAL` | `FilmBox-xxxxxxxx` | 相机未开启 LIVE 或超出信号范围，每 4.5 秒自动重试 |
| `STANDBY` | `USB CONFIG READY` | 通过串口执行 `VF STOP` 后的待机态，短按 KEY1 或发 `VF START` 恢复 |
| `OTA UPDATE` | `FLASHING FIRMWARE` + 进度条 | 正在通过直连热点进行无线固件升级，切勿断电 |
| `POWER OFF` | `NO SIGNAL TIMEOUT` | 离电无信号满 10 分钟，自动关机保护电池 |

---

## 4. 多轴电子水平仪与省电机制

### 三形态自适应多轴水平仪

水平仪在 Core 0 以 **50 Hz**（每 20 ms）读取 BMI270 加速度计与陀螺仪数据，通过无奇点 3D 单位上向量互补滤波融合姿态，并自动在静止期低通学习陀螺仪零偏（无陀螺仪时自动退化为自适应 EMA 滤波）：

| 姿态模式 | 自动切换阈值（带防抖滞回） | 视觉样式 | 绿色锁定条件（`LVL 0.0`） |
|---|---|---|---|
| **横拍模式**（`LAND`） | 正常姿态 | 中央开放式左右分裂水平线 + 两侧固定参考标；倾角反映横滚，上下偏移反映俯仰（`±20 px`） | 进入：`|roll| ≤ 1.2°` 且 `|pitch| ≤ 1.5°`<br>退出：`|roll| > 1.8°` 或 `|pitch| > 2.2°` |
| **竖拍模式**（`PORT_CW` / `PORT_CCW`） | 进入：`|rawRoll| ∈ [60°, 120°]`<br>退出：`< 50°` 或 `> 130°` | 自动旋转 `±90°` 切换为上下分裂垂直线 + 顶底参考标；水平偏置反映俯仰 | 同上（自动以 `±90°` 为零点计算相对横滚） |
| **俯拍/仰拍模式**（`OVERHEAD`） | 进入：`|pitch| > 70°`<br>退出：`|pitch| < 65°` | 中央 `r=16` 圆形外环 + 可移动二维十字靶心（右下显示 `X±° Y±°`） | 进入：`√(X² + Y²) ≤ 1.5°`<br>退出：`> 2.2°` |

> 可将相机与 StickS3 整体放在水平桌面上，通过串口执行 `VF LEVEL CAL` 一键归零（写入 `fb_roll_off` / `fb_pitch_off`，限幅 `±30°`，重复校准不会累加历史偏移）。

### 离电自动省电保护

由于 M5StickS3 内置电池为 250 mAh，固件内建两级自动省电策略（基于 `min(距上一帧时长, 距上次按键/串口操作时长)` 计算空闲时间）：

1. **2 分钟自动调暗背光**：连续 `120 s` 无图传帧且无按键/串口操作时，自动将背光降至 `24`（默认用户亮度为 `76`）；一旦收到新画面或任意按键/串口输入立即恢复用户设定亮度。
2. **10 分钟离电自动关机**：连续 `600 s` 无信号且检测到**未在充电**（`isCharging() != 1`）时，屏幕提示 `POWER OFF / NO SIGNAL TIMEOUT`，断开 Wi-Fi，调用 `M5.Power.powerOff()` 并进入 `esp_deep_sleep_start()` 彻底断电。插着 USB 充电或连接电脑调试时不会触发自动关机。

---

## 5. 首次安装与零电脑双机无线配对

### 第一步：在 Cardputer Zero 上安装直连热点守护服务（仅需一次）

确保 Cardputer Zero 上已安装包含无线配对功能的 FilmBox Native 二进制，然后以 `root` 身份在 CPZ 上执行：

```bash
cd /path/to/filmbox/tools/direct
sudo python3 -I install.py
```

该脚本会自动完成以下配置（**不修改任何已保存的家庭 Wi-Fi**）：

- 生成本机唯一的正式直连热点配置 `/etc/NetworkManager/system-connections/filmbox-direct.nmconnection`（权限 `0600`，SSID 为随机 `FilmBox-<8位十六进制>`，密码为随机 32 字符 WPA2-CCMP 密钥；重复执行 `install.py` 会保留原有凭证，不会令已配对的 StickS3 失效）。
- 生成配对热点配置 `/etc/NetworkManager/system-connections/filmbox-pair.nmconnection`（SSID 为 `FilmBox-PAIR-<后4位>`，IP `10.77.54.1/24`，信道 6，`autoconnect=false`）。
- 安装并启用 `filmbox-direct.socket`（`/run/filmbox-direct.sock`，仅 `pi` 用户 `0600` 可访问）与 `filmbox-direct@.service`。

### 第二步：将独立取景器固件刷入 M5StickS3

详见 [第 8 节：编译、烧录、OTA 与备份回滚](#8-编译烧录ota-与备份回滚)。全新烧录（未写入 `fb_direct`）的 StickS3 首次开机将自动进入配对界面。

### 第三步：面对面 5 步完成零电脑无线配对

1. **StickS3 进入配对**：
   - 全新未配对的 StickS3：**直接开机**，屏幕显示 `PAIRING... / ON CAMERA: W -> P`。
   - 已经配对过其它相机的 StickS3：**按住侧键 KEY2 开机**，或在运行中**同时按住 KEY1 + KEY2 1.5 秒**。
2. **Cardputer Zero 开启配对**：在 FilmBox 拍照取景界面先按 **`W`**，再按 **`P`**。
   - CPZ 弹出 `PAIR STICKS3` 界面，开启 60 秒限时配对热点 `FilmBox-PAIR-xxxx`。
3. **自动握手出码（约 1 秒）**：
   - StickS3 自动扫描信道 6 信号最强的 `FilmBox-PAIR-xxxx` 热点并建立 X25519 加密会话。
   - **两台设备屏幕上同时显示同一个 4 位数字确认码**（例如 `4821`）。
4. **人工核对并确认**：
   - 确认两块屏幕上的 4 位数字完全一致后，在 Cardputer Zero 上按 **`ENTER`**（若发现异常按 `ESC` 拒绝）。
   - CPZ 将加密后的专属直连 SSID 与 32 位密码单次下发给 StickS3 并立即擦除内存中的临时密钥。
5. **自动无缝进入直连取景（约 3–4 秒）**：
   - StickS3 显示 `PAIRED!` 并将凭证持久化写入 NVS；
   - CPZ 自动在原热点租约内无缝升级到正式直连热点 `FilmBox-xxxxxxxx` 并开启 **LIVE**，StickS3 立即自动连入开始 **15 fps** 取景。

> **为什么不影响原 `W` 扫码相册分享？**
> - 在拍照界面仅按 **`W`** 时，FilmBox 始终保持在原有家庭 Wi-Fi，照常显示相册二维码供手机扫码传图和上传 `.cube` LUT，不会触发任何热点切换。
> - 仅当再按下 **`L`**（直连 LIVE）或 **`P`**（无线配对）时才临时拉起相机热点；按 **`L` / `W` / `ESC` / `Q`** 退出后，守护进程立即关闭热点并自动扫描回连之前保存的家庭 Wi-Fi。
> - 所有 `/pair/*` HTTP 接口均强制校验来源 IP 必须位于 `10.77.54.0/24` 配对专网，在家庭局域网侧访问直接返回 `403 Forbidden`。

### 备选：USB 有线脚本配对（供开发或批量配置）

若仍希望通过电脑 USB + SSH 写入直连凭证，可继续使用 [`tools/direct/pair.py`](../tools/direct/pair.py)：

```bash
# 1. 先通过串口向 StickS3 发送 VF STOP，确保其处于 STANDBY (active=0)
# 2. 在电脑上运行（COM3 替换为实际串口，cpz 替换为 SSH 主机别名）
python tools/direct/pair.py COM3 cpz
```

---

## 6. 日常使用与相机参数联动

配对完成后，日常外出拍照完全脱离手机、路由器与电脑：

1. **开启取景**：Cardputer Zero 打开 FilmBox 后按 **`W` → `L`**，M5StickS3 开机（**两者先后顺序不限**）。通常 `2–4 s` 内自动出图。
2. **相机参数实时联动**：在普通视图下，操作 Cardputer Zero 以下快捷键时，StickS3 左下角会立即弹出对应提示条并保持 2 秒：
   - `O` / `P`（或 `-` / `=`）：曝光补偿 EV（支持长按连调）
   - `B`：硬件白平衡预设
   - `Z`：数码变焦倍率
   - `A` / `D`：切换胶片模拟 LUT
   - `N`：恢复 `NORMAL` 原片
3. **远程快门与回看**：在 StickS3 上按正面 **KEY1** 触发拍照；相机完成 8MP（及可选 Ultra HDR）拍摄与渲染后，自动推送成片至取景器快速回看，随即恢复实时取景。
4. **电量监控**：StickS3 左上角常驻显示自身电量百分比（`≤20%` 变红，充电显示 `+`）；当 Cardputer Zero 电量降至 `≤20%` 时，取景器右上角自动出现红字 `CPZ xx%` 低电告警。
5. **结束拍摄**：在 Cardputer Zero 按 `L` / `W` / `ESC` / `Q` 结束 LIVE（自动恢复家庭 Wi-Fi）；StickS3 可直接关机，或任其闲置 10 分钟后自动离电关机。

---

## 7. 架构、通信协议与安全设计

### 固件模块与双核架构

```text
M5StickS3 (ESP32-S3 双核 240 MHz · 8MB Flash · 8MB PSRAM)
├── Core 0 (Arduino loop + 辅助任务)
│   ├── loop() — 5 ms 节拍
│   │   ├── 按键状态机 (KEY1 瞬发快门 / KEY2 短长按 / KEY1+KEY2 1.5s 组合配对)
│   │   ├── 50 Hz BMI270 读取 + 3D 互补滤波 (vf_level.h + vf_axes.h)
│   │   ├── 1 Hz 电池电压/电量/充电态轮询
│   │   ├── 115200 串口诊断命令解析 (VF *)
│   │   ├── 2 min 降亮 / 10 min 离电关机看门狗
│   │   └── ArduinoOTA (仅非配对态、10.77.53.2:3232)
│   └── vf_shutter 任务 (栈 6 KB, 优先级 1)
│       └── 异步 POST /shoot?key=<24char> (900 ms 连接 / 1500 ms 响应超时)
│
└── Core 1 (实时视频流与配对任务)
    └── viewfinder 任务 (栈 16 KB, 优先级 2)
        ├── [配对态] ch 6 扫描 FilmBox-PAIR-???? → 10.77.54.2 → X25519 + SAS → 写 NVS
        ├── [直连态] 加入已保存 FilmBox-xxxxxxxx (ch 6, 静态 10.77.53.2)
        ├── 单播 mDNS 直查 10.77.53.1:5353 (_filmbox._tcp.local, 临时源端口)
        ├── 拉取 GET /live.mjpg?key=...&fps=15&q=48&fit=135x240&rot=90
        ├── ESP32-S3 ROM TJpgDec 解码 (64 KB PSRAM JPEG 缓冲 + 8 KB 工作池)
        └── 叠加 OSD / 多轴水平仪 / SAVING → PSRAM 双缓冲 SPI DMA 异步推屏
```

### 核心源码结构（[`sticks3-viewfinder/`](../sticks3-viewfinder/)）

| 文件 | 职责 |
|---|---|
| `src/main.cpp` | 精简启动入口（关闭扬声器/麦克风/RTC/外部 HAT 供电）、开机 KEY2 配对检测、Wi-Fi 事件与 ArduinoOTA |
| `src/vf_stream.h/.cpp` | Core 1 取景/配对状态机、ROM TJpgDec 解码器、RGB565 Canvas 与 3×5 微字体、水平仪绘制、Core 0 快门任务、串口 CLI、省电关机 |
| `src/vf_pair_crypto.h` | 零外部依赖可移植加密库：常时间 RFC 7748 X25519 + FIPS 180-4 SHA-256 + 4 位 SAS + 认证流加密（与 CPZ 端 `native/src/fb_pair_crypto.hpp` 逐字节一致） |
| `src/vf_level.h` | 6 轴 3D 互补滤波、静态陀螺仪零偏学习、横拍/`±90°` 竖拍/俯拍滞回状态机 |
| `src/vf_axes.h` | IMU 轴映射解析器与已验证的 `M5Unified 0.3.1` 腰平默认映射 `-y,+z,-x` |
| `src/vf_hud.h` | `X-FilmBox-Notice` / `X-FilmBox-Battery` 头解析与纯状态机按键消抖器（`ShutterButton` / `SideButton` / `ComboHold`） |
| `src/vf_direct.h` | 直连 AP 地址常量（`10.77.53.1`, ch 6）与 `FilmBox-<8hex> <32char-psk>` 格式校验 |
| `src/vf_protocol.h` | 临时源端口 mDNS 查询构造与响应解析（强校验 `vf=2`、`live=1` 与 24 字符临时会话密钥） |
| `ota_app.csv` | 8 MB 双 OTA 分区表（`nvs @ 0x9000` 兼容 Sidekick） |
| `tests/*.cpp` | 5 套独立主机侧 C++ 单元测试（无硬件依赖） |

### 无线配对安全时序（方案 A）

```text
  M5StickS3 (10.77.54.2)                        Cardputer Zero (10.77.54.1:8765)
  ──────────────────────                        ────────────────────────────────
  [进入 PAIRING]                                [按 W → P]
   扫描 ch 6: FilmBox-PAIR-????                 经 /run/filmbox-direct.sock 发 "pair"
                                                direct.py 拉起 filmbox-pair (60s 窗口)
   连接 AP (WPA2 引导密钥)  ──────────────────▶  10.77.54.1 就绪
   硬件 TRNG 生成 priv_s3, pub_s3
   POST /pair/start?pub=<64hex> ──────────────▶ 校验来源 IP ∈ 10.77.54.0/24
                                                生成 priv_cpz, pub_cpz, nonce, sid
                                                计算 shared = X25519(priv_cpz, pub_s3)
                              ◀── 200 id,pub,nonce
   计算 shared = X25519(priv_s3, pub_cpz)
   立刻清零 priv_s3                              立刻清零 priv_cpz
   SAS = SHA256("FB-PAIR-SAS-v1"||shared||pub_s3||pub_cpz) % 10000
   [屏幕大字显示 4 位 SAS]                       [屏幕大字显示 4 位 SAS]
   轮询 GET /pair/poll?id=<sid> ──────────────▶ 返回 202 Accepted (等待确认)
                                                ◀── 用户核对一致，按 ENTER
   轮询 GET /pair/poll?id=<sid> ──────────────▶ 用 shared+nonce 加密 "FilmBox-xxxxxxxx <psk>"
                                                计算 SHA256 MAC，并立即擦除内存中密钥
                              ◀── 200 ct,mac    (后续重放同一 id 返回 410 Gone)
   校验 MAC → 解密 → 写入 NVS fb_direct
   立刻清零明文与 shared                         经同一 socket 发 "direct" 就地升级热点
   断开配对热点，切至 10.77.53.2                 filmbox-pair → filmbox-direct (10.77.53.1)
   加入 FilmBox-xxxxxxxx → mDNS → LIVE 出图 ◀── 启动 LIVE 服务，退出时关闭 socket 恢复原 Wi-Fi
```

### 安全边界总结

- **无静态万能密码**：`FilmBox-Pair-Bootstrap` 仅用于 60 秒临时配对热点的接入引导，**不能**访问相机取景、快门或相册；真正的正式热点密码每机随机 32 字符且仅存于 CPZ `0600` keyfile 与已配对 StickS3 的 NVS。
- **防中间人与防误配**：X25519 密钥协商结合双方公钥绑定的 4 位 SAS 视觉确认码，且必须由操作者在相机物理键盘上按 `ENTER` 才会放行下发。
- **单次消费与内存擦除**：密文一经 `GET /pair/poll` 成功下发，CPZ 立即执行 `wipe_pair_secrets_locked()` 擦除共享密钥、明文密码与会话 ID，重放请求直接返回 `410 Gone`。
- **权限严格分层**：
  - `/pair/start`、`/pair/poll`：仅允许 `10.77.54.0/24` 配对子网；
  - `/live.mjpg`、`/live.jpg`、`/shoot`：每次开启 LIVE 随机生成 24 字符临时 `key`，退出 LIVE 即刻作废，**不具备相册下载、删除或 LUT 管理权限**；
  - 相册与 LUT 上传（`/`、`/api/files`、`/file/*`、`/upload-lut` 等）：仍由独立持久化的 `share_token` 保护。

### 相机直连流媒体接口约定

- **mDNS 发现**：StickS3 从临时 UDP 端口向 `10.77.53.1:5353` 单播查询 `_filmbox._tcp.local` PTR（未命中时回退组播 `224.0.0.251:5353`），仅解析同时具备 `vf=2`、`live=1` 与合法 24 字符 `key=` 的 TXT 记录，且以真实响应来源 IP 校验必须等于 `10.77.53.1`。
- **MJPEG 视频流**：`GET /live.mjpg?key=<24char>&fps=<1..25>&q=48&fit=135x240&rot=90`
  - 边界分隔符：`--frame`
  - 可选逐帧自定义头：
    - `X-FilmBox-State: saving` — 驱动 `SAVING...` 压暗遮罩
    - `X-FilmBox-Notice: <ASCII 大写/数字/+-., 最多 26 字符>` — 左下角 2 秒参数提示条
    - `X-FilmBox-Battery: <0..20>` — 右上角相机低电告警
- **远程快门**：`POST /shoot?key=<24char>`，返回 `200 OK`（已触发）、`409 Conflict`（相机忙，弹出 `BUSY`）或错误（弹出 `SHOT ERR`）。

---

## 8. 编译、烧录、OTA 与备份回滚

### 依赖锁定说明（重要）

[`sticks3-viewfinder/platformio.ini`](../sticks3-viewfinder/platformio.ini) 中明确锁定：

```ini
platform = espressif32@6.12.0
lib_deps =
    m5stack/M5Unified @ 0.3.1
```

> **为什么必须锁定 `M5Unified @ 0.3.1`？**
> `M5Unified 0.3.1` 合并了官方对 M5StickS3 BMI270 芯片 90° 安装角度的底层坐标修正（`X=+Y_raw, Y=-X_raw, Z=+Z_raw`），与早期 `0.2.17` 的原始三轴输出不同。本固件已按 `0.3.1` 校准默认腰平轴映射为 `-y,+z,-x`，并独立存放在 NVS 键 `vf_axes` 中，避免读取到旧版 Sidekick 留下的 `fb_axes2`。升级 `M5Unified` 前请务必在真机上用 `VF IMU` 验证轴向。

### 8 MB 分区表（`ota_app.csv`）

| 分区名 | 类型 | 起始偏移 | 大小 | 说明 |
|---|---|---|---|---|
| `nvs` | `data/nvs` | `0x9000` | `20 KB`（`0x5000`） | 保存配对凭证、水平仪校准、亮度、帧率；与 Sidekick 分区偏移一致，刷机升级不丢失配置 |
| `otadata` | `data/ota` | `0xe000` | `8 KB`（`0x2000`） | 双槽 OTA 切换标记 |
| `app0` | `app/ota_0` | `0x10000` | `3 MB`（`0x300000`） | 固件主槽（当前仅占 `34.5%`） |
| `app1` | `app/ota_1` | `0x310000` | `3 MB`（`0x300000`） | OTA 备份升级槽 |
| `spiffs` | `data/spiffs` | `0x610000` | `1.94 MB`（`0x1F0000`） | 保留空间 |

### 刷机前：备份整片 8 MB Flash（强烈建议）

若你的 M5StickS3 上当前装有出厂固件或 Sidekick 固件，刷机前建议用 `esptool` 整片备份：

```powershell
# 备份整片 8 MB Flash（将 COM3 替换为实际端口）
python -m esptool --chip esp32s3 --port COM3 --baud 921600 read_flash 0x0 0x800000 sticks3-backup-8mb.bin

# 如需原样回滚整片备份：
python -m esptool --chip esp32s3 --port COM3 --baud 921600 write_flash 0x0 sticks3-backup-8mb.bin
```

### USB 编译与烧录

```powershell
cd sticks3-viewfinder

# 仅编译
pio run -e usb

# 编译并通过 USB-C 烧录（自动探测串口，或加 --upload-port COM3）
pio run -e usb -t upload

# 打开 115200 串口监控
pio device monitor -b 115200
```

> 若在部分受限 Windows 环境下编译时报 `%TEMP%` 拒绝访问，可临时将 `TEMP` 和 `TMP` 指向工作目录（例如 `sticks3-viewfinder\.pio\build_tmp`）再运行 `pio run`。

### 无线 OTA 升级（可选）

当 StickS3 处于**非配对态**且已连入直连热点（`10.77.53.2`）时，固件会在 `10.77.53.2:3232` 开启 ArduinoOTA（认证密码 `filmbox_ota`，主机名 `filmbox-vf`，禁用 ESPmDNS 以免与取景器发现冲突）。在已连入同一直连网段的调试主机上执行：

```powershell
cd sticks3-viewfinder
pio run -e ota -t upload
```

OTA 启动时会自动安全停止取景器和快门任务、等待 SPI DMA 完全空闲，并在屏幕上显示 `OTA UPDATE` 进度条，升级完成自动重启。

### 运行离线主机单元测试

无需连接硬件即可验证全部核心协议、按键、水平仪与加密逻辑：

```powershell
# 1. StickS3 固件 5 套主机单测（以 MSVC 为例，Linux/macOS 可用 g++ -std=c++17）
cl /std:c++17 /W4 /WX /I sticks3-viewfinder/src sticks3-viewfinder/tests/vf_axes_test.cpp && vf_axes_test.exe
cl /std:c++17 /W4 /WX /I sticks3-viewfinder/src sticks3-viewfinder/tests/vf_direct_test.cpp && vf_direct_test.exe
cl /std:c++17 /W4 /WX /I sticks3-viewfinder/src sticks3-viewfinder/tests/vf_hud_test.cpp && vf_hud_test.exe
cl /std:c++17 /W4 /WX /I sticks3-viewfinder/src sticks3-viewfinder/tests/vf_level_test.cpp && vf_level_test.exe
cl /std:c++17 /W4 /WX /I sticks3-viewfinder/src sticks3-viewfinder/tests/vf_protocol_test.cpp && vf_protocol_test.exe

# 2. CPZ 直连/配对热点守护单测（8 项）
python tools/direct/test_direct.py

# 3. FilmBox 端 X25519/SHA-256 配对加密单测（含 RFC 7748 与 FIPS 180-4 测试向量）
# 见 native/tests/pair_tests.cpp
```

---

## 9. 串口诊断命令与 NVS 存储说明

通过 USB-C 连接电脑（波特率 **`115200`**，换行符 `\n` 或 `\r\n`），随时可用以下命令诊断或调整参数：

### 全部串口命令一览

| 命令 | 持久化 | 说明 |
|---|---|---|
| `VF HELP` | — | 打印全部可用命令列表 |
| `VF STATUS` | — | 输出当前运行态、是否已连 LIVE、已配对 SSID、IP、帧率、水平仪状态、电量、轴映射、零点偏移、纯净视图与配对态 |
| `VF IMU` | — | 输出原始加速度（`g`）、陀螺仪（`deg/s`）、融合后横滚/俯仰角、朝向（`LAND`/`PORT_CW`/`PORT_CCW`）、俯拍倾角与锁定标志 |
| `VF PAIR` | — | 立即进入无线配对模式（保留原配对直到新配对成功） |
| `VF UNPAIR` | 是 | 删除 NVS 中的 `fb_direct` 并立即进入无线配对模式 |
| `VF STOP` | — | 安全停止取景/快门任务，屏幕进入 `STANDBY / USB CONFIG READY` |
| `VF START` | — | 从 `STANDBY` 恢复启动取景器 |
| `VF SHOT` | — | 通过串口触发一次远程快门（仅取景运行中有效） |
| `VF DIRECT <ssid> <psk>` | 是 | 手动写入直连凭证（`FilmBox-<8hex> <32char>`），兼容 `tools/direct/pair.py` |
| `VF DIRECT OFF` | 是 | 清除已保存的直连凭证并进入配对模式 |
| `VF LEVEL ON` / `OFF` | 是 | 开启 / 关闭电子水平仪（开水平仪时若在纯净视图会自动退出纯净视图） |
| `VF LEVEL CAL` | 是 | 将当前姿态设为水平仪零点（`roll` / `pitch` 偏移各限幅 `±30°`）并自动开启水平仪 |
| `VF LEVEL AXES <spec>` | 是 | 自定义三轴映射（如 `-y,+z,-x`），写入 NVS `vf_axes` 并重置滤波器 |
| `VF LEVEL OFFSET <r> <p>` | 是 | 手动指定横滚与俯仰零偏角度（单位：度，范围 `-30..+30`） |
| `VF CLEAN ON` / `OFF` | 否 | 切换纯净取景视图（仅本次会话生效，重启自动恢复正常 HUD） |
| `VF BRIGHT <15..255>` | 是 | 设置屏幕工作亮度（默认 `76`） |
| `VF FPS <1..25>` | 是 | 设置向相机请求的目标帧率（默认 `15`） |

#### 示例输出

```text
> VF STATUS
[VF] active=1 paired=1 host=10.77.53.1:8765 fps=15 ip=10.77.53.2 level=1 bat=88%(4120mV) axes=map1,2,0/-1,+1,-1 off=0.0,0.0 direct=1 configured=1 ssid=FilmBox-xxxxxxxx clean=0 pairing=0

> VF IMU
[VF] imu accel=0.012,-0.008,0.998 gyro=0.1,-0.2,0.0 roll=0.5 pitch=-0.7 orient=LAND flat=0.5,0.7 valid=1 locked=1 overhead=0
```

运行期间，固件每 `10 s` 还会自动向串口输出一行周期统计日志：

```text
[VF] fps=15.00 decode_ms=26.40 display_ms=1.12 heap=238412 psram=8172544 stack=9740 rssi=-41 bat=88%(4120mV) lvl=1 clean=0 pair=0
```

### NVS 配置键清单（命名空间：`net_cfg`）

| 键名 | 类型 | 默认值 | 说明 |
|---|---|---|---|
| `fb_direct` | `String` | 空 | 已配对相机直连凭证，格式 `FilmBox-<8hex> <32位PSK>` |
| `vf_axes` | `String` | `""`（使用内置 `-y,+z,-x`） | 自定义 IMU 三轴映射，与旧版 Sidekick `fb_axes2` 隔离 |
| `fb_level` | `bool` | `false` | 电子水平仪开关状态 |
| `fb_roll_off` | `float` | `0.0` | 水平仪横滚零偏校正（`-30.0 .. +30.0`） |
| `fb_pitch_off` | `float` | `0.0` | 水平仪俯仰零偏校正（`-30.0 .. +30.0`） |
| `fb_bright` | `uint8` | `76` | 屏幕默认亮度（`15 .. 255`） |
| `fb_fps` | `uint8` | `15` | 请求相机推送的目标帧率（`1 .. 25`） |

---

## 10. 真机实测基准数据

以下数据来自 M5StickS3（ESP32-S3）与 Cardputer Zero（CM0 / IMX219）实机双机无线端到端测试（commit `4cdfeb9`）：

| 指标 | 实测结果 |
|---|---|
| **固件 Flash 占用** | `1,085,777 B`（占 3 MB `app0` 分区的 `34.5%`） |
| **固件静态 RAM 占用** | `53,916 B`（占 320 KB DRAM 的 `16.5%`） |
| **运行态空闲内存** | Free Heap `~238 KB` · Free PSRAM `~8.17 MB` · Worker 任务栈余量 `~9.7 KB / 16 KB` |
| **无线配对发现与出码耗时** | 配对热点就绪 → StickS3 扫描加入并计算显示 4 位 SAS 码：**`0.75 s`** |
| **确认下发凭证耗时** | CPZ 按 `ENTER` → StickS3 接收解密并写入 NVS：**`0.33 s`** |
| **配对完成到直连出图总耗时** | CPZ 按 `ENTER` → 自动升级正式热点 → StickS3 收到首帧并稳定流播放：**`3.6 s`** |
| **直连视频流帧率与编码耗时** | 实测 **`15.0 – 15.19 fps`**（CPZ JPEG 编码耗时 `~2.6 – 3.8 ms`） |
| **远程 8MP Ultra HDR 拍照** | 按 KEY1 触发 → 8MP 拍照完成（`~1.53 s`）→ 自动推流 `239×180` 成片回看 → 恢复实时取景 |
| **退出 LIVE 网络恢复** | 退出 LIVE 后自动卸载热点并回连原家庭 Wi-Fi，原 `W` 扫码相册与 LUT 上传零回归 |
| **自动化测试覆盖** | 22 项离线单测全通过（FilmBox 9 项 + `tools/direct` 8 项 + StickS3 5 项）+ CPZ `live_device.py` 回归全通过 |

---

## 11. 常见问题排查（FAQ）

### Q1：水平仪方向反了，或者放在水平桌面上显示偏差几度？
1. 确认安装朝向符合默认腰平放置（屏幕朝上、USB-C 在右、机身顶部在左），且编译时依赖锁定为 `m5stack/M5Unified @ 0.3.1`。
2. 串口发送 `VF STATUS`，确认 `axes=map1,2,0/-1,+1,-1`（对应 `-y,+z,-x`）。若被旧操作改写过，发送 `VF LEVEL AXES -y,+z,-x` 恢复默认。
3. 若仅存在少量机械安装误差，将相机与取景器平放在水平面上后发送 `VF LEVEL CAL` 一键归零。

### Q2：配对时一直停在 `PAIRING...`，或者 CPZ 提示 `PAIRING FAILED / CHECK FILMBOX-DIRECT`？
1. 确认 Cardputer Zero 已以 `root` 运行过最新版 `sudo python3 -I tools/direct/install.py`，且服务处于激活态：
   ```bash
   systemctl status filmbox-direct.socket
   journalctl -u 'filmbox-direct@*' -n 50 --no-pager
   ```
2. 检查 `/etc/NetworkManager/system-connections/` 下同时存在 `filmbox-direct.nmconnection` 与 `filmbox-pair.nmconnection`。
3. 检查 CPZ 无线电未被软开关关闭（`nmcli radio wifi` 应为 `enabled`）。
4. 配对窗口为 60 秒；超时后重新在 CPZ 按 `W` → `P` 即可。

### Q3：如何给 StickS3 换绑另一台相机，或清除配对恢复出厂状态？
- **直接换绑（无需电脑）**：按住侧键 **KEY2** 开机，或在运行中同时按住 **KEY1 + KEY2 1.5 秒**进入配对，再在新相机上按 `W` → `P` 配对。成功前若按 KEY1 取消，仍会安全回到原来的相机。
- **彻底清除配对**：连接串口发送 `VF UNPAIR`（或 `VF DIRECT OFF`），固件会删除 NVS 中的 `fb_direct` 并立即进入待配对态。

### Q4：退出 LIVE 后，Cardputer Zero 没有自动连回家里 Wi-Fi？
- `direct.py stop` 会卸载临时热点、恢复 `wlan0` 的 `autoconnect`，并在 3 秒内按优先级重新激活已保存且可见的 `infrastructure` Wi-Fi。
- 若当时家庭路由器信号弱或扫描未完成，可等待 NetworkManager 下一轮自动连接，或查看日志确认：
  ```bash
  journalctl -u 'filmbox-direct@*' -n 30 --no-pager
  nmcli device status
  ```

### Q5：关闭电脑上的串口工具（如 COM3）时，StickS3 为什么重启了？
- 这是 ESP32-S3 原生 USB-Serial/JTAG 控制器的硬件特性：部分串口终端关闭端口时拉动 DTR/RTS 信号会触发芯片复位。重启后会直接自动重新进入取景器，不影响正常使用。若编写自动化串口脚本，建议在打开串口前将 `dtr = rts = False`（参考 [`tools/direct/pair.py`](../tools/direct/pair.py)）。

### Q6：如何从本独立固件切回之前的 Sidekick 固件？
- 若刷机前已备份整片 8 MB Flash，直接使用 `esptool write_flash 0x0 <备份文件.bin>` 即可完整还原；或者在 Sidekick 工程目录重新执行 `pio run -t upload`（两者共用 `ota_app.csv` 分区布局，`0x9000` 处的 NVS 不会冲突）。
