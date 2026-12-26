# 解决 Y700 五代刷 macOS 后 Wi-Fi 速度极慢 / 断流（由 `awdl0` 100% 占空比死循环导致）

> 社区排查、脚本与补丁来源：[`fxxx23333/y700-gen5-macos-bugfixes`](https://github.com/fxxx23333/y700-gen5-macos-bugfixes)

适用设备：**联想拯救者 Y700 五代（`TB323FU` / `baldur`，高通 SM8850 + WCN7860）**，原生运行 macOS 27.3（`MiaM1ku/Y700-5th-Gen-macOS` `v0.2.7` / `v0.2.8` 及同内核版本）。

> **2026-12-26 v1.1 功耗实测更新**：进一步实测证实，造成断流的主因完全在于 `awdl0` 100% 占空比死循环；只要保持 `awdl0 down`，**重新开启 `machdep.sm8750_wifi_ps=1`（Wi-Fi 省电）仍可维持 9.00–9.38 MB/s 满速，且待机整机功耗可立省约 1.71 W**。因此本脚本默认改为 `wifi_ps=1 + awdl0 down`（并保留 `--ps0` 可选参数）。

---

## 一、前因后果（问题现象与实机根因）

### 1. 问题现象
- 平板已正常连上 Wi-Fi，路由器/热点网关 `ping` 延迟正常（约 5 ms，0% 丢包），DNS 解析也正常（约 3 ms）；
- 但打开网页、访问 HTTPS 或下载文件时速度极慢甚至直接超时卡死（实测 `0 B/s`）；
- 即使单独执行 `sudo sysctl -w machdep.sm8750_wifi_ps=0` 关闭 Wi-Fi 省电，网速依然没有任何好转。

### 2. 底层根因（实机 `dmesg` 定位）
在平板 macOS 终端抓取内核 `dmesg` 日志后，发现隔空投送虚拟接口 `awdl0`（`Sm8750AirLink`）在被访达或系统服务唤醒后，会卡死在 **100% 占空比死循环** 中且长期无任何收发包：

```text
com.apple.wifi.awdl0: LQM-WiFi:AWDL State #16 Data(5)  DutyCycle 100  StateDuration 99.236s
com.apple.wifi.awdl0: LQM-WiFi:AWDL Active Time 6000ms(100%) 6.000s
com.apple.p2p.awdl0: AWDLStateDump AWDL on for more than 30 seconds with no TX or RX
```

由于高通 WCN7860 的正常上网接口 `en0` 与虚拟点对点接口 `awdl0` 共享同一套射频信道与时间片，`awdl0` 100% 占空比空转会吃光全部无线空口时间，导致 `en0` 的 TCP/TLS 数据包被严重饿死。即使手动执行 `sudo ifconfig awdl0 down`，打开访达、休眠唤醒或重连 Wi-Fi 后 `sharingd` / `airportd` 又会自动将其重新拉起。

---

## 二、修复方案与实测对比

本目录下的 [[`tools/baldur-wifi-awdl-fix.sh`](../tools/baldur-wifi-awdl-fix.sh)](tools/baldur-wifi-awdl-fix.sh) 会在 macOS 中安装一个极轻量的系统级守护进程（`LaunchDaemon`）：
- 安装路径：
  - 脚本：`/usr/local/sbin/baldur-wifi-fix.sh`
  - 服务：`/Library/LaunchDaemons/local.baldur.wifi-fix.plist`
- 运行逻辑（每 5 秒检查一次，几乎 0% CPU 占用）：
  1. 默认保持 `machdep.sm8750_wifi_ps=1`（开启 Wi-Fi 省电，兼顾待机续航）；
  2. 若检测到 `awdl0` 被系统拉起为 `UP`（且不存在 `/tmp/allow_awdl` 临时放行标记），立即执行 `ifconfig awdl0 down`。

### 实机修复前后与省电对照实测

| 状态配置 | 阿里云镜像测速（41.1 MB / 19.3 MB） | 165 Hz 亮屏待机均耗对比 |
| :--- | :---: | :---: |
| 修复前（`awdl0` 100% 占空比） | `0 B/s`（超时失败） | — |
| 旧方案（`awdl0 down` + `wifi_ps=0`） | 7.83 – 9.37 MB/s | 14.15 W（多消耗 ~1.71 W） |
| **v1.1 默认方案（`awdl0 down` + `wifi_ps=1`）** | **9.00 – 9.38 MB/s**（72–75 Mbps，无掉速） | **12.44 W（单 Wi-Fi 项立省 1.71 W）** |

---

## 三、修复后的影响（副作用与注意事项）

1. **会停用苹果原生隔空投送（AirDrop）与依赖 AWDL 的点对点功能**：
   - 实际上，上游移植版 macOS 的原生 AirDrop 本身也要求退出 Apple ID 且仅支持「所有人 + 6 位验证码」；日常跨设备传文件推荐使用 **LocalSend**。
2. **不影响的功能**：
   - 不影响正常 Wi-Fi 上网（`en0`）、2.4G/5G 切换、IPv4/IPv6；
   - 不影响普通蓝牙键鼠/耳机配对与使用；
   - 不影响开机自动回连 Wi-Fi。

---

## 四、使用方法

在平板的 macOS **终端（Terminal）** 中进入本文件夹执行：

### 1. 一键安装（默认节能满速模式 `wifi_ps=1` + `awdl0 down`）
```bash
chmod +x tools/baldur-wifi-awdl-fix.sh
sudo tools/baldur-wifi-awdl-fix.sh install
```
如需沿用旧版强制关闭 Wi-Fi 省电（`wifi_ps=0`）：
```bash
sudo tools/baldur-wifi-awdl-fix.sh install --ps0
```

### 2. 查看当前运行状态
```bash
sudo tools/baldur-wifi-awdl-fix.sh status
```

### 3. 如需临时启用隔空投送（不卸载脚本）
```bash
touch /tmp/allow_awdl && sudo ifconfig awdl0 up
```
用完后恢复满速网络：
```bash
rm -f /tmp/allow_awdl
```

### 4. 一键彻底卸载并恢复系统默认状态
```bash
sudo tools/baldur-wifi-awdl-fix.sh uninstall
```
