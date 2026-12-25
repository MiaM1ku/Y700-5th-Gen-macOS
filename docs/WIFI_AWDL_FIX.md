# 解决 Y700 五代刷 macOS 后 Wi-Fi 速度极慢 / 断流（由 `awdl0` 100% 占空比死循环导致）

> 上游社区排查与修复脚本来源：[`fxxx23333/y700-gen5-macos-bugfixes`](https://github.com/fxxx23333/y700-gen5-macos-bugfixes)

适用设备：**联想拯救者 Y700 五代（`TB-323FU` / `baldur`，高通 SM8850 + WCN7860）**，原生运行 macOS 27.3（`v0.2.7` / `v0.2.8` 及同内核版本）。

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

由于高通 WCN7860 的正常上网接口 `en0` 与虚拟点对点接口 `awdl0` 共享同一套射频信道与时间片：
1. **`awdl0` 100% 占空比空转**：几乎吃光了全部无线射频空口时间，导致 `en0` 的 TCP/TLS 数据包大量被饿死或严重超时；
2. **默认开启 Wi-Fi 省电（`machdep.sm8750_wifi_ps=1`）**：空口本就紧张时，省电休眠会进一步放大延迟与丢包。

并且即使手动执行一次 `sudo ifconfig awdl0 down`，只要打开访达、睡眠唤醒或重连 Wi-Fi，macOS 的 `sharingd` / `airportd` 又会自动把 `awdl0` 重新拉起，导致问题复发。

---

## 二、修复方案与实测效果

本仓库中的 [`tools/baldur-wifi-awdl-fix.sh`](../tools/baldur-wifi-awdl-fix.sh) 会在 macOS 中安装一个极轻量的系统级常驻守护进程（`LaunchDaemon`）：
- 安装路径：
  - 脚本：`/usr/local/sbin/baldur-wifi-fix.sh`
  - 服务：`/Library/LaunchDaemons/local.baldur.wifi-fix.plist`
- 运行逻辑（每 3 秒轻量检查一次，几乎 0% CPU 占用）：
  1. 自动保持 `machdep.sm8750_wifi_ps=0`（持久化关闭 Wi-Fi 省电模式）；
  2. 若检测到 `awdl0` 被系统重新拉起为 `UP`（且不存在 `/tmp/allow_awdl` 临时放行标记），立即执行 `ifconfig awdl0 down`，彻底避免射频被 100% 占空比抢占。

### 实机修复前后对比（同一 iPhone 个人热点下实测）

| 测速项目 | 修复前（`awdl0` 100% 占空比） | 修复后（`awdl0` 关闭 + `wifi_ps=0`） |
| --- | --- | --- |
| 阿里云镜像（19.3 MB 文件） | `0 B/s`（超时失败） | **7.83 – 9.37 MB/s**（约 63–75 Mbps，2.1 秒下完） |
| Cloudflare（10 MB 文件） | `0 B/s`（超时失败） | **4.30 MB/s**（约 34.4 Mbps，2.3 秒下完） |
| IPv6 HTTPS 建连 | 5 秒超时 | **68 ms 正常响应** |

---

## 三、修复后的影响（副作用与注意事项）

1. **会停用苹果原生隔空投送（AirDrop）与依赖 AWDL 的点对点功能**：
   - 因为 `awdl0` 被持续保持关闭，原生 AirDrop 不会工作。
   - 日常跨设备传文件与同步剪贴板建议使用 **LocalSend**（局域网直传，不依赖 AWDL 也不需退出 Apple ID）。
2. **Wi-Fi 待机功耗略微增加**：
   - 持久化关闭 `machdep.sm8750_wifi_ps=0` 后，亮屏状态下 Wi-Fi 不再频繁在信标间隙休眠，换来稳定的低延迟与高吞吐；整体续航影响很小。
3. **不影响的功能**：
   - 不影响正常 Wi-Fi 上网（`en0`）、2.4G/5G 切换、IPv4/IPv6；
   - 不影响普通蓝牙键鼠/耳机配对与使用；
   - 不影响开机自动回连 Wi-Fi（注：开机或手动开关 Wi-Fi 后约 15–20 秒才连上是 WCN7860 冷启动加载固件与双频被动扫描的固有耗时，与本脚本无关）。

---

## 四、使用方法

在平板的 macOS **终端（Terminal）** 中执行：

### 1. 一键安装并立即生效（无需重启，重启后自动生效）
```bash
chmod +x tools/baldur-wifi-awdl-fix.sh
sudo ./tools/baldur-wifi-awdl-fix.sh install
```
（输入平板 macOS 登录密码，默认镜像密码为 `baldur`。）

### 2. 查看当前运行状态
```bash
sudo ./tools/baldur-wifi-awdl-fix.sh status
```
正常输出应显示：`local.baldur.wifi-fix` 为 `running`、`machdep.sm8750_wifi_ps: 0`，且 `awdl0` 不含 `<UP,` 标志。

### 3. 如需临时启用隔空投送（不卸载脚本）
```bash
touch /tmp/allow_awdl && sudo ifconfig awdl0 up
```
用完后恢复满速网络（或重启后自动恢复）：
```bash
rm -f /tmp/allow_awdl
```

### 4. 一键彻底卸载并恢复系统默认状态
```bash
sudo ./tools/baldur-wifi-awdl-fix.sh uninstall
```
卸载后会停止并删除守护进程与脚本，重新拉起 `awdl0` 并恢复 `machdep.sm8750_wifi_ps=1`。
