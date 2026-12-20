# FilmBox 直连取景器与双机无线配对

已配对的设备无需路由器或手机热点。CPZ 在拍照模式按 **`W` → `L`** 启动专属加密热点（`10.77.53.1`），StickS3 开机直连（`10.77.53.2`），顺序不限。

- **不影响原照片分享**：仅按 **`W`** 打开二维码相册时仍保留在原有家庭 Wi-Fi，不切热点；按 **`L`** 进入 LIVE 才临时切换至专属热点 `FilmBox-xxxxxxxx`，退出 LIVE 后自动恢复原先保存的 Wi-Fi。
- **独立随机凭证**：每台 CPZ 在运行 `install.py` 时生成唯一的 `FilmBox-xxxxxxxx` 与 32 位 WPA2-CCMP 密码；固件不含任何固定密码。
- **双机无线一键配对（无需电脑）**：
  1. StickS3 全新开机自动进入 `PAIRING`（已配对设备按住 **KEY2** 开机，或运行中同时按住 **KEY1+KEY2 1.5 秒**）；
  2. CPZ 在拍照模式按 **`W` → `P`**，开启 60 秒临时配对热点 `FilmBox-PAIR-xxxx`；
  3. 双方通过 X25519 密钥协商在各自屏幕显示同一个 **4 位确认码**，在 CPZ 按 **`ENTER`** 确认 → 加密下发专属热点凭证并写入 StickS3 NVS → 自动切换至正式直连 LIVE。

## 首次安装（Cardputer Zero）

以下步骤适用于使用 NetworkManager、systemd、`wlan0` 和用户 `pi` 的 Cardputer Zero：

1. 在 CPZ 上运行 `sudo python3 -I install.py`（创建 `filmbox-direct` 与 `filmbox-pair` 两个 NM 配置并启用 `filmbox-direct.socket`；重装保留原有 `filmbox-direct` 凭证）。
2. 如需通过 USB 脚本手动配对（备选），仍可使用 `python tools/direct/pair.py COM3 cpz`（先在 StickS3 串口发送 `VF STOP` 使其处于 `active=0`）。

## 诊断与验证

- CPZ 查看热点日志：`journalctl -u 'filmbox-direct@*'`
- 停用直连守护：`sudo systemctl disable --now filmbox-direct.socket`
- 运行离线单测：`python tools/direct/test_direct.py`
