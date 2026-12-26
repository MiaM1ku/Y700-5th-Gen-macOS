# 解决系统权限弹窗确认自动重启 & Status Trio 实时功耗读取适配

> 社区排查、脚本与补丁来源：[`fxxx23333/y700-gen5-macos-bugfixes`](https://github.com/fxxx23333/y700-gen5-macos-bugfixes)

适用设备：**联想拯救者 Y700 五代（`TB323FU` / `baldur`，高通 SM8850）**，原生运行 macOS 27.3（`MiaM1ku/Y700-5th-Gen-macOS` `v0.2.8` 及同内核版本）。

---

## 一、问题一：允许应用权限弹窗（输入管理员密码点确认）瞬间自动重启

### 1. 现象与根因定位
- 在「系统设置 → 隐私与安全性 → 辅助功能」或「系统设置 → 通用 → 登录项与扩展」打开某个应用的开关时，系统会弹出 GUI 管理员密码输入框；输入密码点确认的瞬间，平板直接硬重启（无正常关机日志，重启后权限开关仍为关闭）。
- 实机日志取证（`last reboot`、`LocalAuthenticationRemoteService_*.spin`、`System Settings_*.spin`、`TCC.db` 与 `sfltool dumpbtm`）：
  - Y700 移植版 macOS 运行在 `acm_fastsim=1` 环境下（无实体 Apple SEP 安全隔区）；
  - 系统设置的 GUI 管理员密码校验链路（`LocalAuthenticationRemoteService` → `coreauthd` → `AppleCredentialManager`）在部分授权场景下会卡死或触发硬重启，导致 `TCC.db` 与 `BackgroundTaskManagement` 均来不及落盘。

### 2. 通用无弹窗避坑修复方案
直接绕过会触发重启的 GUI 密码弹窗，在终端用 `sudo` 从底层授予权限：
1. **辅助功能 (`kTCCServiceAccessibility`)**：备份 `/Library/Application Support/com.apple.TCC/TCC.db` 后，通过 `sqlite3` 直接将目标 Bundle ID（或可执行文件路径）的 `auth_value` 置为 `2`（与 `baldur-osk` 屏幕键盘预置方式一致）。
2. **后台提权守护进程 (`SMAppService.daemon`)**：例如 Status Trio 的 `StatusTrioPowerHelper`，直接在 `/Library/LaunchDaemons/` 注册按需唤醒的 `MachServices` plist 并 `launchctl bootstrap system`（闲置自动退出，不常驻耗电）。

本仓库提供一键脚本（位于 `tools/baldur-tcc-statustrio/`） [`tools/baldur-tcc-statustrio/grant_tcc_no_reboot.sh`](../tools/baldur-tcc-statustrio/grant_tcc_no_reboot.sh)：
```bash
chmod +x tools/baldur-tcc-statustrio/grant_tcc_no_reboot.sh

# 1) 通用：给任意应用无弹窗授予辅助功能权限（支持 Bundle ID 或二进制路径）
sudo ./tools/baldur-tcc-statustrio/grant_tcc_no_reboot.sh grant-ax com.lingsmbp.StatusTrio

# 2) 一键修复 Status Trio 全部权限（辅助功能 + PowerHelper 后台守护进程）
sudo ./tools/baldur-tcc-statustrio/grant_tcc_no_reboot.sh fix-status-trio
```

---

## 二、问题二：Status Trio 在 Y700 上无法读取实时功耗（输入 / 电池 / 系统瓦数）

### 1. 根因定位
查看 Status Trio 源码（`Sources/StatusTrioCore/Monitoring/SystemPowerReader.swift`）确认：
- `SystemPowerReader.readSensors(...)` 仅尝试连接 `AppleSMC` 读取 `PSTR`（系统总功耗）/ `PDTR`（适配器输入）/ `B0AV` & `B0AC`（电池电压电流）/ `TB0T`（电池温度）；
- Y700 移植版 macOS 没有 `AppleSMC` IOKit 服务，因此 `SMCReadOnlyClient.withConnection` 直接返回 `nil`，导致菜单栏功耗、电池面板「输入 / 电池 / 系统」功率信息条及功率流图全部无数据；
- 而实际上，Y700 的 `AppleSmartBattery` 驱动（`baldur-battmgr`）已经完整暴露了真实硬件毫瓦级遥测 `PowerTelemetryData`：
  - `PowerTelemetryData.SystemLoad`（mW，整机总功耗）
  - `PowerTelemetryData.SystemPowerIn`（mW，USB-C 适配器输入功率）
  - `PowerTelemetryData.BatteryPower`（有符号 64 位 mW，正值充电 / 负值放电）
  - `Voltage`（mV）、有符号 64 位 `InstantAmperage`（mA）、`Temperature`（centi-°C）

### 2. 源码补丁与实机效果
标准补丁位于 [`tools/baldur-tcc-statustrio/patches/status-trio-y700-power-telemetry.patch`](../tools/baldur-tcc-statustrio/patches/status-trio-y700-power-telemetry.patch)，包含两处精准改动：
1. **`SystemPowerReader.swift`**：在 `AppleSMC` 不可用时自动回退至 `readSmartBatteryTelemetry(...)`，从 `AppleSmartBattery` 读取上述全部功耗与温度轨（使用 `Int64(bitPattern: num.uint64Value)` 精确解码 IOKit 64 位有符号补码负电流/负功率；离电时输入功率输出 `0.0 W`，与真 Mac SMC 语义一致）。
2. **本地重签兼容**（`PowerHelperProtocol.swift`、`ClientAuthorization.swift`、`PrivilegedHelperManager.swift`）：本地自编译为 Ad-hoc 签名后，不再硬性要求上游 Developer ID TeamID，同时在 `StatusTrioPowerHelper` 服务端加入 `proc_pidpath` 校验，仅允许位于 `/Applications/Status Trio.app/` 且标识为 `com.lingsmbp.StatusTrio` 的进程连接。

实机部署验证：
- 菜单栏实时瓦数、电池详情页、三栏功率信息条（`输入 / 电池 / 系统`）及功率流图均正常显示真实硬件功耗（例如插电桌面静置实测 `System=5.26 W | Input=4.07 W | Battery=-1.19 W | Temp=24.1°C`）；
- `StatusTrioPowerHelper` XPC 握手正常，可在 Status Trio 内直接切换低电量模式且与三档功耗联动策略协同工作。

---

## 三、如何应用补丁并重新编译安装 Status Trio

> **编译环境要求**：由于 Status Trio 使用了 SwiftUI 宏，编译 `StatusTrioCore` 需要**完整版 Xcode（含 `libSwiftUIMacros.dylib` 与 macOS 26+ SDK）**；如平板仅装了 Command Line Tools，可在另一台装有完整 Xcode 的 Mac 上按相同步骤编出 `libStatusTrioCore.dylib`、`StatusTrioPowerHelper` 和 `StatusTrio_StatusTrioCore.bundle` 后拷贝到平板部署。

在已安装完整 Xcode 的环境中进入 Status Trio 源码目录并执行 [`tools/baldur-tcc-statustrio/apply_and_install_status_trio.sh`](../tools/baldur-tcc-statustrio/apply_and_install_status_trio.sh)：
```bash
chmod +x tools/baldur-tcc-statustrio/apply_and_install_status_trio.sh
sudo ./tools/baldur-tcc-statustrio/apply_and_install_status_trio.sh /path/to/StatusTrio-repo
```
脚本会自动完成：
1. 备份原版 `/Applications/Status Trio.app`（首次运行自动备份至 `~/Backups/Status Trio.orig.app`）；
2. 应用 [`tools/baldur-tcc-statustrio/patches/status-trio-y700-power-telemetry.patch`](../tools/baldur-tcc-statustrio/patches/status-trio-y700-power-telemetry.patch) 并执行 `swift build -c release`；
3. 更新 `libStatusTrioCore.dylib`、启动器 `Contents/MacOS/StatusTrio`、资源包与 `StatusTrioPowerHelper` 并完成 Ad-hoc 重签校验；
4. 同步更新 `TCC.db` 辅助功能授权、开启 `showsBatteryPowerInfoBar` 功率信息条、重载 `StatusTrioPowerHelper` 并启动应用。
