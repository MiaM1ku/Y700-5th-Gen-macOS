# 轻量菜单栏硬件监控（SwiftBar + BaldurStatus 免编译方案）

> 在联想拯救者 Y700 五代（`TB323FU` / `baldur`，12GB / 16GB 通用）原生 macOS 环境下，使用开源 **SwiftBar** + 纯 Shell 插件实现极低占用、免 Xcode Command Line Tools、免 GUI 密码弹窗的菜单栏真实功耗/温控/GPU 监控与快捷切换方案。配套脚本位于 [`tools/baldur-status/`](../tools/baldur-status/)。

---

## 一、背景与痛点

1. **常规监控工具易致高发热与蓝牙鼠标卡顿**：例如 `Stats.app` 默认每秒拉起 `/usr/bin/top` 采样，实测在 Y700 五代上容易吃掉接近单核满载（~92% CPU），叠加 `WindowServer` 毛玻璃渲染会将 SoC 推至 100°C+ 触发温控限频，并伴随蓝牙 BLE 鼠标间歇掉帧卡顿。
2. **无物理 Apple SEP（`acm_fastsim=1`）弹窗重启坑**：依赖系统设置 GUI 管理员弹窗授予辅助功能或登录项的监控/控制工具，在点击确认时极易触发瞬间硬重启回安卓。
3. **免装 Xcode Command Line Tools（省空间）**：部分用户为节省 APFS 空间未安装数 GB 的 Command Line Tools（无 `clang`），因此顺带提供基于 macOS 内置 `osascript`（JXA）直接调用 `CoreGraphics` 的免编译版 `baldur-set-hz`。

---

## 二、核心特性

- **极低占用（零 `top` 调用）**：每 5 秒刷新一次，CPU 占用采用轻量 `ps -A -o %cpu` 汇总，刷新率查询带 30 秒缓存，几乎不增加待机功耗。
- **完整 Y700 五代硬件遥测**：
  - **真实整机功耗与充放电**（`AppleSmartBattery`）：解析 `SystemLoad`、`SystemPowerIn`、`BatteryPower`、`InstantAmperage`（处理 64 位无符号补码转有符号 `int64`）、电芯电压/温度与续航估算。
  - **CPU / 壳温 / 限频状态**（`Sm8750Thermal`）：2P/6E 实时频率、核心峰值温度、机身壳温 `skin-mC`、`cpu-speed-limit` 与 `thermal-throttle-state`（如 `skin-gear`）。
  - **GPU 遥测**（`AGXAccelerator`）：Adreno 840v2 实时频率、占用率与温度。
  - **内存 / 网络 / 存储**：按实际 `hw.memsize` 动态适配 **12GB / 16GB** 机型，展示活跃/固定/压缩/交换内存、`en0` 实时上下行网速与运行时长。
- **无 GUI 密码弹窗的菜单栏快捷控制**：
  - 通过最小权限 `/etc/sudoers.d/baldur-status` 白名单放行 `/usr/local/sbin/baldur-status-ctl`，仅允许三类动作：
    1. 切换温控档位（`自动联动` / `性能` / `均衡` / `静音`，兼容 `tools/baldur-power-policy/` 的 `/tmp/baldur_power_manual` 标记）；
    2. 切换内置屏刷新率（`165 / 120 / 90 / 60 Hz` / `恢复自动联动`）；
    3. 一键重启回安卓（Slot A）。
  - 通过用户级 `LaunchAgent`（`~/Library/LaunchAgents/local.baldur.swiftbar.plist`）开机自启，无需碰「系统设置 → 登录项」。
- **规避 SwiftBar v2.1.x 二级菜单变灰 Bug**：
  - 实测 SwiftBar `v2.1.x` 在 5 秒增量刷新时，如果二级菜单父项标题包含动态变化文字（如实时档位或刷新率），增量 Diff 会导致子菜单变灰不可点。
  - 本插件将动态状态单独拆行展示，二级菜单父项固定为静态标题（`切换温控模式`、`切换内置屏刷新率`）并使用 `shell=` 语法，彻底避免子菜单灰化。

---

## 三、文件清单（`tools/baldur-status/`）

| 文件 | 安装路径 | 说明 |
| :--- | :--- | :--- |
| `baldur-status.5s.sh` | `~/SwiftBarPlugins/baldur-status.5s.sh` | SwiftBar 5 秒刷新主插件 |
| `baldur-status-ctl` | `/usr/local/sbin/baldur-status-ctl` | 受限白名单 root 辅助脚本（切温控 / 刷新率锁 / 重启） |
| `baldur-hz-click.sh` | `/usr/local/bin/baldur-hz-click.sh` | 菜单栏刷新率点击包装脚本 |
| `baldur-set-hz` | `/usr/local/bin/baldur-set-hz` | 免编译 JXA `CoreGraphics` 内置屏刷新率切换工具（已有 C 版时默认保留） |
| `install_baldur_status.sh` | 一键安装脚本 | 部署上述文件、`sudoers.d`（经 `visudo -cf` 校验）及 SwiftBar 自启 |
| `uninstall_baldur_status.sh` | 一键卸载脚本 | 完整清理插件、白名单与自启项 |

---

## 四、安装与使用

### 1. 安装 SwiftBar（免费开源）

从官方 Releases 下载并拖入 `/Applications/SwiftBar.app`：
- https://github.com/swiftbar/SwiftBar/releases

### 2. 一键部署 BaldurStatus

进入 `tools/baldur-status/` 目录并在终端运行：

```bash
cd tools/baldur-status
chmod +x install_baldur_status.sh uninstall_baldur_status.sh
sudo ./install_baldur_status.sh
```

> 如需强制使用免编译 JXA 版 `baldur-set-hz` 覆盖已有版本，可追加参数：`sudo ./install_baldur_status.sh --force-jxa`。

安装完成后，顶部菜单栏右上角会直接显示实时功耗、温度与内存占用（插电 `🔌 xx.xW · xx°C · xx%` / 电池 `⚡ xx.xW · xx°C · xx%`），点击即可展开完整硬件面板与快捷控制菜单。

### 3. 升级 `macos_esp` 兼容性

所有文件均位于 `macos` APFS 数据分区，日常在安卓端覆盖更新 `macos_esp` 镜像**不会删除**本方案。

### 4. 一键卸载

```bash
sudo ./uninstall_baldur_status.sh
```
