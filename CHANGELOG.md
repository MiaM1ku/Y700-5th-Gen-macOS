# 更新日志 (Changelog)

## v0.2.3 (2026-12-23)

- **WCN7860 蓝牙修复与实机验证 (`BaldurBtHciShim` + `Sm8750Bluetooth`)**：
  - 定位 `bluetoothd` 每 25.7 秒重启且扫描为 0 的根因：Broadcom 子操作码 VSC `0xfce2(0x42)` 返回 7 字节无负载响应触发 `Invalid data size 0 (status=65535)`、`0xfe6e(0x00)` 触发 `SubOpcode Incorrect`，导致 `bluetoothd` HCI 命令队列死锁 15 秒并被看门狗重启；
  - 在 `BaldurBtHciShim.h` 为 `0xfce2` 与 `0xfe6e` 返回 16 字节 `status=0x00` 响应并回显子操作码 `params[0]`，同时在 `Sm8750Bluetooth.cpp` 新增 `sm8750-bt-trace` / `sm8750-bt-shim-state` 内核追踪属性；
  - 实机验证 BLE 扫描（`LE-reports=274`）、经典蓝牙扫描与外设连接可用，`bluetoothd` 稳定运行无重启。
- **USB-C OTG 外接键鼠与 Hub 稳定性修复与实机验证 (`Sm8750UsbHost` + `XhciHost`)**：
  - 移除 `XhciHost.h` 对 `GFLADJ` 的 `30MHz_SDBND_SEL` 覆写，保留 SM8850 UEFI 原生 `REFCLK_LPM_SEL=1`（240 MHz）SOF 时序，解决外接 USB 2.1 Hub 高速失锁掉线问题；
  - 升级 `Sm8750UsbHostNub` 支持 3 个 xHCI 中断源（源 0 走 GIC SPI 133 电平中断并在主 ISR 内联分发次级源；源 1/2 走边沿中断 + 4 ms / 20 ms 自适应 `thread_call` 轮询 `IMAN1`/`IMAN2` 并带 `IMAN0` 漏中断兜底），解决此前鼠标仅首次单击生效随后 5 秒超时（`0x1b000000`）的问题；
  - 实机验证 USB 2.1 Hub（480 Mbps `PORTSC=0e000e03`）下同时挂载无线鼠标与无线键盘稳定工作（零 `ownership mismatch` 报错，次级中断交付 20,360 次）。
- **Wi-Fi 自动回连实机确认**：连续重启实机验证 `last-joined` 凭据缓存回连 WPA3-SAE 成功（`saved-wake-cached-associated`）。

## v0.2.2 (2026-12-23)

- **Wi-Fi 开机自动回连根因修复 (`sm8750-wifi-supplicant` + `sm8750-wifi-join`)**：
  - 通过 `v0.2.1` 实机日志定位 `cw=-25293 sec=-25293 cli=36`（`errSecAuthFailed`）：`System.keychain` ACL 拒绝非 Apple 签名守护进程读取 Wi-Fi 密码；
  - `sm8750-wifi-supplicant` 在握手认证成功（`AUTHORIZED`）后将已验证凭据原子写入 root-only 0600 凭据文件 `/private/var/db/sm8750-wifi/last-joined`；
  - `sm8750-wifi-join` 优先读取该已验证凭据直接关联，彻底绕开钥匙串 ACL 限制；首次尚无缓存时通过 Apple 官方签名的 `networksetup -setairportpower` 唤醒 `airportd` 原生 Auto-Join。
- **USB-C OTG 与外接键鼠修复 (`Sm8750UsbHost` + `Sm8750UsbHostStackA2`)**：
  - 定位外接键鼠此前枚举后无法操作的两处根因：① `IOUSBHostHIDDevice` 在 Apple Silicon `Mac17,11` 配件安全策略下默认为 `HIDRMDeviceState="Unknown"`，导致 `IOHIDFamily` 静默丢弃全部输入事件；② `v0.2.1` 向 `pmih0108@0x7fd` 写入 `0xe8/0xed=0x40` 覆盖时钟导致 USB 2.0 端口无法检测连接；
  - 在 `Sm8750UsbHostStackA2.json` 全部 `IOUSBHostHIDDevice` 匹配项中声明 `"Built-In": true` 与 `"HIDRMDeviceState": "Allowed"`，保留 `pmih0108` 原厂默认状态（仅在关闭时使能 `EN_CTL1`），并将 `GPIO30` 双口轮询间隔延长至 15 秒以保障 Hub 完整枚举。
- **文档与仓库**：更新 12.5 GB RAM、AW99706A 背光与 WCN7860 蓝牙实机状态，并在 `README.md` 挂载赞赏码。

## v0.2.1 (2026-12-23)

- **解锁大内存窗口（8 GiB → 12.75 GiB）**：
  - 将 `DarwinBoot` (`WindowSize.h`) 与 `devicetree.py` 内存窗口上限由 `0x200000000` (8 GiB) 放宽至 `0x400000000` (16 GiB)；
  - 将 UEFI `MemoryMapLib.c` 高地址 DDR 合并为单段连续 13 GiB (`0x8C0000000 + 0x340000000`) 常规内存，并将 `pack-baldur-esp.py` 默认 `owned_memory_size` 提升至 `0x330000000`（**12.75 GiB**，为 UEFI DXE 留出 256 MiB 余量，需同步更新 `boot_b` 与 `macos_esp`）。

## v0.2.0 (2026-12-23)

### 硬件驱动与用户体验修复
- **Wi-Fi 开机自动回连 (`sm8750-wifi-join`)**：修复系统钥匙串密码检索失败（`has_pw=0 / err=-3900`），改为原生 `CWKeychainFindWiFiPassword` + `SecKeychainFindGenericPassword(service="AirPort")` + `-s AirPort` 回退并提升扫描重试次数。
- **零卡顿平滑旋屏与低 CPU 占用 (`sm8750-rotated` + `baldur-osk`)**：
  - 移除 `baldur-osk` 中导致 96% CPU 占用与半屏卡顿的全屏 `NSVisualEffectView` 高斯模糊遮罩；
  - 在 `sm8750-rotated` 中引入 WindowServer 原生硬件 `CGDisplayFade` 过渡，并在黑场期间原子完成方向切换与用户 HiDPI 缩放模式应用，彻底消除半屏闪烁；
  - 将 `baldur-osk` 的 `AXUIElement` 焦点检测迁移至后台串行队列并设置 150ms 超时，CPU 占用降至 < 0.5%。
- **Awinic AW99706A 硬件背光与电源键短按物理息屏 (`BaldurBacklight` + `BaldurButtons` + `BaldurTouch`)**：
  - 新增 AW99706A（TLMM GPIO 208/209 @ `0x76`）软件 I2C 背光驱动，原生支持控制中心亮度滑块；
  - 短按电源键直接物理关断/开启 AW99706A 背光并静音/恢复触控，不再误触发 macOS 锁屏；长按 (≥ 1.2s) 保留 macOS 原生关机/重启弹窗；LoginWindow 界面默认显示虚拟键盘。
- **SPMI v8 8192 APID 映射修复（蓝牙 + USB OTG）**：
  - 修复 `Sm8750Bluetooth`（`BT_EN` `0x98c`）与 `Sm8750UsbHost`（`pmih0108` eUSB2 Repeater `0x7fd`）中误拒 `bus0Cnt == 2048` 的阈值错误（升级至 `PMIC_ARB_MAX_PERIPHS_V8 = 8192` 并优先选择 EE 0 APID）；
  - 将 USB-C 双口（底口/侧口 `GPIO30`）空载轮询周期由 3s 调整为 6s，提升外设枚举稳定性。
- **电池电流符号修正 (`BaldurPower` / `PowerSource`)**：恢复放电电流负值符号，使 macOS 正常显示放电电流与剩余可用时间估算。

## v0.1.0 (2026-12-22)

- 首次在 Lenovo Legion Tab Y700 5th Gen (`TB-323FU` / `baldur` / SM8850) 真机裸金属点亮原生 macOS 27.3 (`26C5035r`) 桌面。
- 实现 165Hz 显示 + 全局 HiDPI 缩放、NT36536 多点直触、WCN7860 Wi-Fi、ADSP 6 轴 IMU 四向自动旋屏、PMIC-GLINK 电池遥测、Liquid Glass 虚拟键盘 `baldur-osk`、锁 BL (`efisp`) 双槽无损切换与 `macos_nvram` 诊断回传。
