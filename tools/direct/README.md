# FilmBox 户外取景

已配对的设备无需重复配置。CPZ 在拍照模式按 `W`、`L`，StickS3 空闲时长按摇杆 0.6 秒，两边顺序不限。保持两端 Wi-Fi 开启。

- CPZ 优先使用已有 Wi-Fi。只有 LIVE 且相机没有网络地址、无线网卡持续处于未连接状态时，才启动专用热点。只打开相册分享或系统关闭无线电时不会开热点。
- S3 优先搜索局域网，找不到相机再尝试配对的热点。屏幕可能短暂显示 `NO SIGNAL`。直连时 CPZ 为 `10.77.53.1`，S3 为 `10.77.53.2`。直连使用 2.4 GHz 信道 6、WPA2 和静态地址，不需要 DHCP 或互联网。
- 在 CPZ 上按 `L` 或 `W` 结束 LIVE，热点随之关闭。S3 长按摇杆退出取景，恢复 Sidekick 保存的网络。为避免中途断流，回家后正在使用的直连会保持到退出 LIVE。
- 如果 CPZ 已连到访客 Wi-Fi 但设备间通信被隔离，系统仍会保留该网络。先断开该网络并保持 Wi-Fi 开启。直连只在 CPZ 离线时接管。

## 首次安装或更换设备

先更新两端程序。以下步骤适用于使用 NetworkManager、systemd、`wlan0` 和用户 `pi` 的 Cardputer Zero。热点支持是可选组件，单独安装 FilmBox 主程序不会自动更改系统网络配置。

1. 将本目录复制到 CPZ，在设备端目录内运行 `sudo python3 -I install.py`。它安装一个默认不自动激活的热点配置和一个仅本机 `pi` 用户可连接的 systemd 套接字。重装保留原配对信息。
2. 将 S3 用 USB 连到电脑，退出取景器。电脑需有 Python、pyserial 和已配置公钥登录的 SSH 别名。运行 `python tools/direct/pair.py COM3 cpz`，按提示输入相机 sudo 密码。可用 `--address` 覆盖别名的主机地址。脚本通过 SSH 读取本机专用密钥并经 USB 写入 S3，密钥不会显示在终端。
3. 115200 波特率下发送 `VF STATUS`。配对后显示 `configured=1`，连接热点时显示 `direct=1`，成功接收首帧后显示 `paired=1`。如需解除热点配对，在 S3 空闲时发送 `VF DIRECT OFF`。

CPZ 端可用 `journalctl -u 'filmbox-direct@*'` 检查热点启动和恢复记录。要禁用直连，先退出 LIVE，再运行 `sudo systemctl disable --now filmbox-direct.socket`。原来的局域网取景仍可用。

## 验证

`python tools/direct/test_direct.py` 使用模拟网络状态，不改变主机网络。相机空闲时可在 CPZ 运行 `python3 native/tests/live_device.py /usr/bin/filmbox --controls-only`，用临时设置验证 EV 连按、白平衡、变焦和连续 MJPEG，不拍照。
