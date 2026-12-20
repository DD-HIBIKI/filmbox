# FilmBox StickS3 独立无线腰平取景器固件（纯直连版）

专为 **M5StickS3 (SKU: K150)** 打造的开源公开发布版取景器固件，无需外接摇杆 HAT、无需家庭 Wi-Fi、无需电脑配置：**双机一键无线配对后，开机即直连 Cardputer Zero FilmBox**（15 fps、ROM 硬件加速 TJpgDec + SPI DMA 双缓冲）。

> 完整架构、安全协议、水平仪标定、OTA 与排查手册见：[`docs/STICKS3-VIEWFINDER.md`](../docs/STICKS3-VIEWFINDER.md)

## 按键说明（仅用板载两颗按键）

| 按键 | 操作 | 功能 |
|---|---|---|
| **KEY1**（正面大键，GPIO11） | **短按**（按下即触发，0 延迟） | 远程快门拍照（280 ms 黑屏反馈 + `SAVING...` + 自动回看）；配对中短按取消返回原相机 |
| **KEY2**（侧面键，GPIO12） | **短按**（`< 0.55 s`） | 开关多轴电子水平仪（横拍 / `±90°` 竖拍自动切换 / `>70°` 俯拍靶心，状态写入 NVS） |
| **KEY2**（侧面键，GPIO12） | **长按**（`≥ 0.55 s`） | 隐藏 / 恢复全部叠加信息（纯净取景模式；纯净模式下短按 KEY2 开启水平仪会自动恢复显示） |
| **KEY2**（开机按住）或 **KEY1+KEY2**（同按 `1.5 s`） | 进入配对 | 无线配对新相机（未配对新机开机自动进入配对；配对完成前不会清除原有配对） |
| **电源键** | 长按（硬件 PMIC） | 开关机 |

> 离电且连续 2 分钟 `NO SIGNAL` 自动调暗背光省电；连续 10 分钟无信号且未插 USB 充电时自动关机。

## 首次双机无线配对（无需电脑、无需手机）

1. **Cardputer Zero**：先安装好 `tools/direct/install.py`（每台相机自动生成专属随机 `FilmBox-xxxxxxxx` + 32 位 WPA2 密码）。
2. **StickS3 开机**：全新未配对设备开机自动显示 **`PAIRING... / ON CAMERA: W -> P`**（已配对设备按住 **KEY2** 开机，或运行中同时按住 **KEY1+KEY2 1.5 秒** 进入配对）。
3. **Cardputer Zero 按 `W` → `P`**：相机开启 60 秒临时配对热点 `FilmBox-PAIR-xxxx`，StickS3 自动扫描连接并通过 X25519 密钥协商生成 4 位确认码。
4. **核对 4 位码并按 `ENTER`**：双方屏幕显示相同 4 位数字，在 Cardputer Zero 上按 **`ENTER`** 确认 → 相机加密下发专属直连凭证并**自动切入直连 LIVE**，StickS3 保存到 NVS 并立即出画面。
5. **此后日常使用**：StickS3 开机 + CPZ 按 **`W` → `L`**（顺序不限），2–3 秒自动直连取景；CPZ 退出 LIVE 后自动恢复原先的家庭 Wi-Fi，**不影响原有 `W` 扫码相册分享与 LUT 上传**。

## 构建与烧录

```powershell
cd sticks3-viewfinder

# 编译（锁定 M5Unified @ 0.3.1，固定腰平 IMU 轴映射 -y,+z,-x）
pio run -e usb

# USB-C 烧录
pio run -e usb -t upload
```

### 串口诊断命令（115200 波特率，输入 `VF HELP` 查看全部）

- `VF STATUS` / `VF IMU` — 查看连接状态、已配对相机 SSID、电量与水平仪姿态
- `VF PAIR` / `VF UNPAIR` — 串口触发配对或清除当前配对
- `VF LEVEL ON|OFF|CAL` / `VF LEVEL AXES -y,+z,-x` — 水平仪开关、一键归零与自定义轴映射
- `VF BRIGHT <15..255>` / `VF FPS <1..25>` / `VF CLEAN ON|OFF` — 亮度、帧率与纯净视图
- `VF DIRECT <ssid> <psk>` — 仍保留串口手动写入兼容 [`tools/direct/pair.py`](../tools/direct/pair.py)

> 独立固件仓库（M5Burner manifest 所在）：<https://github.com/DD-HIBIKI/filmbox-sticks3-viewfinder> · 3D 打印底座：[`hardware/S3-stand.stl`](../hardware/S3-stand.stl)

## 预编译固件 / Prebuilt firmware

成品烧录镜像见 GitHub Release **[sticks3-viewfinder-v1.0.0](https://github.com/DD-HIBIKI/filmbox/releases/tag/sticks3-viewfinder-v1.0.0)**：

- `filmbox-sticks3-viewfinder-1.0.0_merged_8MB.bin` — 8 MB 整片镜像，esptool 烧 0x0（推荐）
- `filmbox-sticks3-viewfinder-1.0.0_app_0x10000.bin` — 仅应用分区，烧 0x10000 / OTA

```bash
esptool.py --chip esp32s3 --port <PORT> write_flash 0x0 filmbox-sticks3-viewfinder-1.0.0_merged_8MB.bin
```
