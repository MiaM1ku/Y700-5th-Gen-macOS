# 联想拯救者 Y700 五代（Lenovo Legion Tab Y700 5th Gen / `TB-323FU`）原生 macOS 27.3

<div align="center">

**在高通骁龙 8 Elite Gen 5（SM8850 / `kaanapali`）上裸金属运行原生 ARM64e macOS 27.3（`26C5035r` / `Mac17,11`）**

`TB-323FU` / `TB323FU` (`baldur`) · 8.8 英寸 3040×1904 @ **165Hz** · **Adreno 840v2 Metal / OpenGL 3D** · **UFS 4.1 持久化 APFS** · **免解 BL (`efisp`) Android / macOS 双系统**

[支持机型与规格](#支持机型与核心规格) · [实机运行展示](#实机运行展示) · [硬件与功能兼容性矩阵](#硬件与功能兼容性矩阵) · [刷机包下载与双系统安装](#刷机包下载与双系统安装) · [文档与故障排查索引](#文档与故障排查索引) · [从源码编译](#从源码编译) · [常见问题](#常见问题) · [交流群](#交流群) · [赞助支持](#赞助支持)

</div>

---

本项目将原生 **ARM64e macOS 27.3（`26C5035r` / `Mac17,11`）XNU 内核（EL1）** 移植到 **联想拯救者平板 Y700 五代（Lenovo Legion Tab Y700 5th Gen，型号 `TB-323FU` / `TB323FU`，代号 `baldur`）**。系统直接在 **高通骁龙 8 Elite Gen 5（SM8850 / `kaanapali`，8 核 Oryon）** 与 **UFS 4.1** 闪存上裸金属运行，不是远程桌面、VNC 或模拟器。

当前实机已适配本机 165Hz 显示屏、Adreno 840v2 硬件 Metal 与 OpenGL-over-Metal 3D 加速、USB-C DP/HDMI 外接显示器、Novatek NT36536 十点直触、AW99706A 硬件背光、双 AW88461 扬声器与 WCD9395 麦克风、Iris VPU 4.0 4K 视频硬解、ADSP 6 轴 IMU 四向自动旋屏、WCN7860 Wi-Fi 7 与蓝牙、PMIC-GLINK 真实电池遥测、S2idle 休眠唤醒以及 `baldur-osk` 虚拟键盘与控制中心。双系统方案采用免解锁 Bootloader（BL）的 `efisp` 与 A/B 双槽机制，保留原厂 Android（ZUI / ZUXOS / ColorOS）并支持异常启动自动回退。

> **English Summary:** Bare-metal native **ARM64e macOS 27.3 (`26C5035r` / `Mac17,11`, XNU EL1)** port for the **Lenovo Legion Tab Y700 5th Gen (`TB-323FU` / `TB323FU`, codename `baldur`)** powered by **Qualcomm Snapdragon 8 Elite Gen 5 (SM8850 / `kaanapali`, 8-core Oryon)** and **UFS 4.1** persistent APFS storage. Supports 12 GB, 16 GB, and 24 GB RAM SKUs with hardware-accelerated **Adreno 840v2** (Metal & OpenGL-over-Metal), 60–165 Hz display, USB-C DP/HDMI external monitor output, Wi-Fi 7, Bluetooth, audio, 4K HEVC Iris VPU 4.0 decoding, S2idle sleep/wake, and locked-bootloader (`efisp`) Android / macOS A/B dual boot.

---

## 支持机型与核心规格

| 项目 | 规格与支持范围 |
| --- | --- |
| **适用设备** | 联想拯救者平板 Y700 五代 / Lenovo Legion Tab Y700 5th Gen |
| **型号与板级代号** | `TB-323FU`、`TB323FU`、代号 `baldur` |
| **处理器平台** | Qualcomm SM8850 / SM8850P（骁龙 8 Elite Gen 5 / `kaanapali`，6×Perf + 2×Prime 8 核 Oryon） |
| **支持内存版本** | 12 GB（12+256）、16 GB（16+512）、24 GB（24+1024）LPDDR5X（须按本机内存版本刷入对应 `boot_b` 与 `macos_esp`） |
| **macOS 目标版本** | 原生 ARM64e macOS 27.3（`26C5035r` / `Mac17,11`） |
| **内置存储方案** | UFS 4.1 LUN0 持久化 APFS 分区（支持 `SHNGDATA v2` 零拷贝大分区扩容与开机 APFS 在线自动扩容） |
| **双系统引导方式** | 免解 BL（`efisp`）+ A/B 双槽单次启动回退，保留槽位 A 原厂 Android（ZUI / ZUXOS / ColorOS） |
| **核心文档入口** | [刷机与双系统指南](docs/FLASHING_AND_DUALBOOT.md) · [Windows AI 辅助安装提示词](docs/AI_WINDOWS_INSTALL_PROMPT.md) · [移植进度](PORTING_STATUS.md) · [更新日志](CHANGELOG.md) · [AI 安全规范](AGENTS.md) |

---

## 实机运行展示

以下照片均拍摄于 **联想拯救者 Y700 五代（`TB-323FU`）** 原生运行 macOS 27.3 实机环境：

<table align="center">
  <tr>
    <td align="center" width="50%">
      <img src="assets/screenshots/dual-display-dp.jpg" alt="联想拯救者 Y700 五代运行原生 macOS 27.3 通过 USB-C DP 外接 3440×1440 扩展屏与关于本机界面" width="100%" /><br />
      <sub><b>USB-C DP 外接扩展屏</b> · 3440×1440 双屏显示与关于本机</sub>
    </td>
    <td align="center" width="50%">
      <img src="assets/screenshots/testufo-165hz.jpg" alt="联想拯救者 Y700 五代原生 macOS 27.3 内屏 165Hz 刷新率 TestUFO 实测照片" width="100%" /><br />
      <sub><b>内屏高刷实测</b> · TestUFO 165Hz 帧率测试</sub>
    </td>
  </tr>
  <tr>
    <td align="center" width="50%">
      <img src="assets/screenshots/coreldraw-adreno840.jpg" alt="联想拯救者 Y700 五代 macOS 27.3 运行 CorelDRAW 2026 启用 Adreno 840 硬件加速实拍" width="100%" /><br />
      <sub><b>CorelDRAW 2026</b> · 已启用 Adreno 840 硬件加速</sub>
    </td>
    <td align="center" width="50%">
      <img src="assets/screenshots/photoshop-2027.jpg" alt="联想拯救者 Y700 五代 macOS 27.3 实机运行 Adobe Photoshop 2027 画布与调色面板" width="100%" /><br />
      <sub><b>Adobe Photoshop 2027</b> · 实机画布与调色面板</sub>
    </td>
  </tr>
  <tr>
    <td align="center" width="50%">
      <img src="assets/screenshots/wps-office.jpg" alt="联想拯救者 Y700 五代 macOS 27.3 外接显示器运行 WPS Office 电子表格办公" width="100%" /><br />
      <sub><b>WPS Office</b> · 外接显示器表格办公</sub>
    </td>
    <td align="center" width="50%">
      <img src="assets/screenshots/daily-apps.jpg" alt="联想拯救者 Y700 五代 macOS 27.3 多任务运行微信、Shadowrocket 与系统设置" width="100%" /><br />
      <sub><b>日常多任务</b> · 微信、Shadowrocket 与系统设置</sub>
    </td>
  </tr>
  <tr>
    <td align="center" width="50%">
      <img src="assets/screenshots/iqiyi-video.jpg" alt="联想拯救者 Y700 五代 macOS 27.3 使用 Safari 播放爱奇艺流媒体视频" width="100%" /><br />
      <sub><b>视频播放</b> · Safari 播放爱奇艺流媒体</sub>
    </td>
    <td align="center" width="50%">
      <img src="assets/screenshots/maps-location.jpg" alt="联想拯救者 Y700 五代 macOS 27.3 运行原生 Apple 地图与定位服务" width="100%" /><br />
      <sub><b>地图与定位</b> · 原生 Apple 地图与定位服务</sub>
    </td>
  </tr>
</table>

---

## 硬件与功能兼容性矩阵

以下状态基于 **联想拯救者 Y700 五代（`TB-323FU`，16+512GB，代号 `baldur`，SM8850P）** 真机实测（macOS 27.3 `26C5035r`）。详细寄存器地址与驱动架构见 [PORTING_STATUS.md](PORTING_STATUS.md)。

| 子系统 / 功能 | 硬件芯片 / 总线 | 当前状态 | 实机表现与说明 |
| --- | --- | :---: | --- |
| **CPU / SMP 多核与调频温控** | Qualcomm SM8850（8 核 Oryon） | ✅ 可用 | 8 核全频运行（6×Perf 最高 3.63 GHz + 2×Prime 最高 4.61 GHz，PDP SCMI 动态调频 + 55 路 TSENS 温控）；**7-Zip（`7zz b`）全频实测单核 7,492 MIPS（@ 4.39 GHz）/ 多核 42,452 MIPS（@ 3.68 GHz）**（Apple M2–M3 级别） |
| **内存 (RAM)** | 12 GiB / 16 GiB / 24 GiB LPDDR5X | ✅ 可用 | 16GB 版实机已验证 **~13.56 GiB 可用**（主窗口 `12.94 GiB` = `0x33C000000` + 低 2G 接管 `634 MiB`）；12GB 版提供专用 UEFI + ESP 适配包（主窗口 `8.94 GiB` = `0x23C000000` + `634 MiB`）；**24GB 版（24+1024）**提供专用 UEFI + ESP 适配包（高地址 21 GiB 连续 DDR `0x8C0000000..0xE00000000`，主窗口 `20.94 GiB` = `0x53C000000` + 低 2G 接管 `622 MiB` ≈ **21.54 GiB 可用**，自动避开 `0xC3DD0000` Gunyah 扩展堆）；**12GB / 16GB / 24GB 机型必须严格按内存版本对应刷写 `boot_b` 与 `macos_esp`** |
| **内置存储 (UFS 4.1)** | Qualcomm UFSHC（`0x1d84000`，SMMU SID `0x60`） | ✅ 可用 | 原生 `NativeUfs` 读写 LUN0 `macos` APFS 持久化系统盘与 `macos_nvram` 诊断分区；支持 Stage-1 硬件一致性 DMA（带运行时探测与回退）及 `SHNGDATA v2` 大分区自动扩容 |
| **显示输出与刷新率** | 8.8" 1904×3040 LCD（DPU v13 / GOP） | ✅ 可用 | **60 / 90 / 120 / 165Hz 原生刷新率切换**（默认 165Hz）工作正常，支持 **100%–250% 全局 HiDPI 缩放**（推荐 200% = 952×1520） |
| **硬件背光控制** | Awinic AW99706A（`I2C12 / GPIO 208-209 @ 0x76`） | ✅ 可用 | `BaldurBacklight` 实机已验证接入 macOS 控制中心亮度滑块，息屏物理关断背光（`CFGD=0x00`） |
| **GPU 图形加速与 OpenGL 3D** | Adreno 840v2（`chipid 0x44050a31`） | ✅ 可用 | `BaldurGpu` + `NativeAdrenoMetal` + `BaldurMetalGL` 实机已验证硬件 Metal、**1200 MHz（18 OPP）动态 DCVS + TSENS5 温控**、硬件 IO 一致性，以及 **OpenGL-over-Metal 3D 硬件加速**（已实测 CorelDRAW 2026 3D 视口正常渲染、零崩溃；桌面 165Hz 输出正常） |
| **多点触控屏** | Novatek NT36536（`SPI19 @ 0x1a80000`） | ✅ 可用 | 原生 10 点直触响应正常，四向旋屏坐标自动对齐；息屏自动屏蔽误触 |
| **虚拟键盘与控制中心（`baldur-osk`）** | 零 TCC 虚拟 HID（`0x1af4:0x4b42`） | ✅ 可用 | Liquid Glass 控制中心与悬浮/停靠双形态虚拟键盘，支持旋转 HUD、动态音量键、外接 USB/蓝牙键盘自动隐藏 OSK 与 0% 空闲 CPU 占用 |
| **重力感应自动旋屏** | ADSP 6 轴 IMU（`lsm6dsv` + `stk3acx`） | ✅ 可用 | 0°/90°/180°/270° 四向自动旋转（含方向锁定开关、手动旋转菜单与 `CGDisplayFade` 过渡） |
| **Wi-Fi 无线网络** | Qualcomm WCN7860（`PCIe0`，802.11ax/be） | ✅ 可用 | 2.4/5 GHz 扫描与联网正常，支持原生系统设置切换；实机已验证开机自动回连（`/private/var/db/sm8750-wifi/last-joined` 绕过 `System.keychain` ACL）；如果遇到 `awdl0` 100% 占空比导致网速极慢或断流，参见 [Wi-Fi AWDL 修复指南](docs/WIFI_AWDL_FIX.md) |
| **蓝牙 (Bluetooth)** | Qualcomm WCN7860（`QUP3 SE5 UART18`，SPMI v8 `0x98c`） | ✅ 可用 | 实机已验证 WCN7860 固件加载（`step 412`）、BLE + 经典蓝牙扫描与外设连接正常（修复 Broadcom VSC `0xfce2`/`0xfe6e` 死锁，零重启循环） |
| **USB-C OTG / 外设** | DWC3 xHCI（`0xa600000`）+ `pmih0108` / `PTN3222` + 双口复用 `GPIO30` | ✅ 可用 | 实机已验证 USB 2.1 Hub（480 Mbps）及无线/有线键鼠稳定工作（3 中断源 + 4 ms/20 ms 自适应次级轮询 + Park Mode 关闭 + `HIDRMDeviceState=Allowed`）；如果脱离电脑冷启动进 macOS 时 OTG 无响应（`GDSC=0222f801`），参见 [USB-C OTG 冷启动修复指南](docs/USB_OTG_COLD_BOOT_FIX.md) |
| **USB-C DP / HDMI 外接显示** | QMP Combo PHY v8 + DP0 + DPU13 + FSA4480 | ✅ 可用 | 实机已验证 **3440×1440 / 1920×1080@120Hz 完整无撕裂外接输出**（零欠载 `ur=0`）及 **拔出 → 重插热插拔自动恢复**；如果从 MacBook 通过 AirPlay 扩展/镜像到 Y700 黑屏，参见 [AirPlay 扩展屏黑屏修复](docs/AIRPLAY_EXTEND_DISPLAY_FIX.md) |
| **电池与电源遥测** | PMIC-GLINK（`PMIC_RTR_SOCCP_APPS`） | ✅ 可用 | 实时电量、电压、温度、循环次数、充放电电流与剩余续航估算接入原生 `AppleSmartBattery`；Status Trio 功耗适配与系统设置权限弹窗避坑参见 [TCC 授权避坑与 Status Trio 功耗适配](docs/TCC_REBOOT_AND_STATUSTRIO_FIX.md)；免编译菜单栏监控参见 [SwiftBar + BaldurStatus 指南](docs/BALDUR_STATUS_SWIFTBAR.md) |
| **硬件时钟 (RTC)** | PMK8850 RTC（`PPID 0x061`）+ SDAM2（`0xbc`） | ✅ 可用 | 实机已验证离线开机硬件时钟（`boot_set=1`），开机即恢复准确系统时间，无需等待 Wi-Fi / NTP 同步 |
| **实体按键** | PMK8850 PON（Power / Vol-）+ TLMM GPIO101（Vol+） | ✅ 可用 | 音量加减使用 macOS 原生指示并随旋屏动态换向；**短按电源键**开关屏幕（物理关/开背光并静音/恢复触控，按用户设置显示触控锁。详见 [电源键息屏/亮屏说明](docs/POWER_KEY_SCREEN_TOGGLE.md)）；**长按电源键 (≥1.2s)** 呼出 macOS 原生关机/重启弹窗 |
| **Android / macOS 双系统切换** | A/B 槽位（`boot_a`=Android，`boot_b`=macOS UEFI） | ✅ 可用 | 支持锁 BL（`efisp`）。完整 ESP 内置[中英双语启动菜单](docs/DUALBOOT_BOOT_GUI.md)，进入 B 槽时可选择系统。macOS 正常重启可回到菜单；Android 自动预置需安装 KernelSU 模块 |
| **扬声器 / 麦克风** | 2 × AW88461（`i2c4 0x34/0x37`）+ WCD9395 SoundWire + ADSP SPF | ✅ 可用 | 硬件实测可用（`baldur-audio=3`）：内置双扬声器（2× AW88461 功放，加载 Music ACF）与内置麦克风（WCD9395 SoundWire）已接入 macOS 默认内置音频设备；功放配置文件须由用户从原厂 Android `/vendor/firmware/aw882xx_acf.bin` 自行提取至 `build/baldur-fw/audio/aw882xx_acf.bin`（已加入 `.gitignore`，本仓不含闭源固件） |
| **视频硬解 (VPU)** | Iris VPU 4.0（`vpu40_2v.mbn`） | ✅ 可用 | 实机已验证 TrustZone PAS 9 固件加载（`vfw-4.0`）、4 路 SMMU `CB77` 零故障与 **4K 10-bit HEVC（`3840×2160`）VideoToolbox 硬件解码**（固件须由用户从原厂 Android `/vendor/firmware/vpu40_2v.mbn` 自行提取，本仓不含闭源固件） |
| **摄像头 / 闪光灯** | CAMSS（后摄 S5KJNS / 前摄 GC08A8）+ PMH0101 手电 | ⏸️ 默认关闭 | 两者同时启用时 USB OTG 失效，原因待查；后摄固定焦点，暂不支持闪光拍照 |
| **microSD 读卡器** | SDHC2（SDCC5）+ BH201 | 🔄 待实机验证 | 只读，SDR104 时序 / 100 MHz；写入将在实机验证只读后开放 |
| **休眠 (S2idle) 与空闲省电** | PSCI `CPU_SUSPEND` / PDC / RPMh | ✅ 可用 | 短按电源键熄屏，熄屏 5 分钟后自动进入 S2idle 休眠，按电源键唤醒，休眠与唤醒已实机验证（默认开启）；8 核 PSCI `ret` 运行期 cpuidle 已实机验证；亮屏待机功耗仍在优化，可选 [三档电源/刷新率自动联动与实测报告](docs/POWER_POLICY_AND_BENCHMARK.md) |

---

## 刷机包下载与双系统安装

### 1. 按内存版本核对刷机包

> **注意**：本仓库不包含任何苹果 macOS 系统镜像或闭源固件。请前往 **[QQ 交流群【Y700 5代 MacOS】](#交流群)** 群文件下载完整刷机包。
>
> **警告**：下载后必须按本机内存版本严格对应刷入，严禁混刷 12GB、16GB 与 24GB 版本。12GB / 16GB 机型刷入更大内存版本的 `boot_b` 或 `macos_esp` 会访问超出物理内存的地址，导致无法开机；24GB 机型必须同时刷入 24GB 专用 `boot_b`（含 21 GiB 高地址 DDR 与扩展 `DarwinWindowSizeValid` 上限）和 24GB 版 `macos_esp`。

| 机型内存版本 | `boot_b`（SM8850 UEFI，**须用本机 `boot_a_backup.img` 重打包后刷入**） | `macos_esp`（1 GiB 启动引导盘） | `macos`（系统主盘，通用） |
| --- | --- | --- | --- |
| **12GB RAM（12+256）** | `boot-baldur-uefi-v4-12gb.zip`（内含 `boot-baldur-uefi-v4-12gb.img`） | `baldur-macos-esp-12gb.img.gz` | `baldur-macos-disk.img.gz` |
| **16GB RAM（16+512）** | `boot-baldur-uefi-v4-16gb.zip`（内含 `boot-baldur-uefi-v4-16gb.img`） | `baldur-macos-esp-16gb.img.gz` | `baldur-macos-disk.img.gz` |
| **24GB RAM（24+1024）** | `boot-baldur-uefi-v4-24gb.zip`（内含 `boot-baldur-uefi-v4-24gb.img`） | `baldur-macos-esp-24gb.img.gz` | `baldur-macos-disk.img.gz` |

### 2. 必做：使用本机 `boot_a_backup.img` 重打包 `boot_b`

在锁 BL 与 `efisp` 状态下，高通 ABL 虽然放行 `boot_b` 的内核哈希校验，但仍会严格校验尾部的原厂签名 `vbmeta` 块和防回滚索引（`rollback_index`）。如果直接刷入预编译 `boot-baldur-uefi-v4-*.img`，当本机系统版本较新（例如 Android 17 / ZUXOS `2.5.10.055`，`rollback_index=1772668800` > 预编译 `1749081600`）或区版不同时，设备会黑屏拒载。

在 Windows CMD 或 PowerShell 中仅需安装 Python 3，无需 WSL 或 Docker。将以下三个文件放在同一目录：

- 本机备份的未修补原厂 `boot_a_backup.img`（96 MiB，未打过 Magisk 或 KernelSU 补丁）
- 解压后的对应内存版本 `boot-baldur-uefi-v4-{12gb|16gb|24gb}.img`
- [`boot-repack-kernel.py`](https://github.com/joonhoekim/tb323fu-linux/blob/main/tools/boot-repack-kernel.py)（群文件内亦已附带）

执行以下命令重打包：

```bat
:: 16GB 机型示例（12GB / 24GB 机型请将文件名中的 16gb 全部替换为 12gb 或 24gb）
python -c "import struct; b=open('boot-baldur-uefi-v4-16gb.img','rb').read(); n=struct.unpack_from('<I',b,8)[0]; open('baldur-uefi-kernel.img','wb').write(b[4096:4096+n]); print('OK', n)"
python boot-repack-kernel.py --self-test boot_a_backup.img
python boot-repack-kernel.py boot_a_backup.img baldur-uefi-kernel.img boot-baldur-uefi-v4-16gb-custom.img
```

确认输出 `self-test: repacked image is byte-for-byte the stock image` 后，将生成的 **`boot-baldur-uefi-v4-{12gb|16gb|24gb}-custom.img`** 刷入 **`boot_b`**，并保持 **`boot_a`** 不动。

### 3. 首次装机流程（0 → 1）

> **不想手动敲命令？（推荐新手）**：使用本地 AI 助手（Cursor、Claude Code、Codex、Windsurf、Antigravity 等）自动完成检查、分区与刷机，只需按中文提示回复「确认」→ **[Windows 零基础 AI 辅助刷机指南](docs/AI_WINDOWS_INSTALL_PROMPT.md)**。

手动安装完整教程见 [docs/FLASHING_AND_DUALBOOT.md](docs/FLASHING_AND_DUALBOOT.md)。核心步骤如下：

1. **下载所需文件**：加入 [QQ 交流群](#交流群)，按本机内存版本下载 `boot-baldur-uefi-v4-{12gb|16gb|24gb}.zip`、`baldur-macos-esp-{12gb|16gb|24gb}.img.gz`、通用 `baldur-macos-disk.img.gz`、`baldur-set-tries1`、`baldur-arm-once.sh`、`baldur-partition.sh` 与 `boot-repack-kernel.py`。
2. **确认前置条件**：确认平板已配置免解 BL 的 `efisp` 且 Android 已获取 Root，随后关闭系统 OTA 自动更新。
3. **备份数据与原厂 `boot_a`**：先备份 Android 个人数据（分区后需要格式化一次 `userdata`），再在 Android Root 下导出未修补的原厂 `boot_a`：
   ```bat
   adb shell "su -c 'dd if=/dev/block/by-name/boot_a of=/data/local/tmp/boot_a_backup.img bs=4M && chmod 644 /data/local/tmp/boot_a_backup.img'" && adb pull /data/local/tmp/boot_a_backup.img boot_a_backup.img
   ```
4. **划分 UFS LUN0 分区**：推送并运行 [tools/baldur-partition.sh](tools/baldur-partition.sh)。脚本调用 Android 自带 `sgdisk` 自动计算分区边界，兼容原厂 ZUI（15 保护分区）、ColorOS 17（13 保护分区）及 256G / 512G / 1TB 存储版本，不修改 `userdata` 之前的任何原厂分区。脚本会从 `userdata` 尾部切出 `macos_esp`（1 GiB）、`macos_nvram`（8 MiB）与 `macos`（默认 **129 GiB**，容纳 128 GiB APFS 系统盘与 4 MiB `SHNGDATA` 头）。完成后进入 Recovery 格式化一次 `userdata`。
5. **写入 `boot_b`、`macos` 系统盘与 `macos_esp`**：
   - 先按第 2 节步骤生成 `boot-baldur-uefi-v4-{12gb|16gb|24gb}-custom.img` 并刷入 `boot_b`。
   - 将 **未解压的** `baldur-macos-disk.img.gz`（约 **15 GiB**，不要在电脑上解压为 128 GiB，且确认使用含 `SHNGDATA` 头的最新系统盘镜像）推送到平板端并流式解压写入 `macos` 分区：
   ```bat
   :: 只推送 15 GiB 的 .img.gz，切勿在 Windows 解压出 128 GiB .img！
   adb push baldur-macos-disk.img.gz /data/local/tmp/baldur-macos-disk.img.gz
   adb shell "su -c 'gzip -dc /data/local/tmp/baldur-macos-disk.img.gz | dd of=/dev/block/by-name/macos bs=4M conv=fsync && rm -f /data/local/tmp/baldur-macos-disk.img.gz'"
   ```
   > 推送 15 GiB `.img.gz` 约需 1–2 分钟，平板本地解压写入 UFS 4.1（128 GiB）约需 3–5 分钟，写完后自动删除临时压缩包。
   - 最后刷入对应内存版本的 `baldur-macos-esp-{12gb|16gb|24gb}.img.gz`。

### 4. 日常无损更新 `macos_esp` 并单次启动 macOS（Windows CMD）

先按 [刷机指南第 6 步](docs/FLASHING_AND_DUALBOOT.md) 在 Android 端部署同一版本的 `baldur-set-tries1` 与 `baldur-arm-once.sh`。如果已安装旧版 KernelSU 菜单，请先更新或停用。

> **注意**：更新期间保持供电和 USB 连接，并按本机内存选用对应的 `baldur-macos-esp-{12gb|16gb|24gb}.img.gz`。脚本在写入前会核实当前槽位和下一次启动槽位均为 A；若已预置 B 槽，则先切回 A 并验证。

在已 Root 的 Android 系统中连接 USB 并执行（无需解锁 BL）：

```bat
:: 16GB 机型示例（12GB / 24GB 机型请将文件名替换为 baldur-macos-esp-12gb.img.gz 或 baldur-macos-esp-24gb.img.gz）
adb shell -T "su -c 'sh /data/local/tmp/baldur-arm-once.sh --update-esp-stdin'" < baldur-macos-esp-16gb.img.gz
```

> **警告**：仅当命令退出码为 `0` 且末尾输出 `ARMED_OK` 时，才单独执行 `adb reboot` 进入 macOS。如果命令报错、断开连接或未输出 `ARMED_OK`，**不要重启**，请按 [回退说明](docs/FLASHING_AND_DUALBOOT.md#切槽失败时的处理) 核对下一次启动槽位。

进入 macOS 后，从菜单栏选择 **「重启到安卓」** 即可返回槽位 A（Android）。

### 5. 提取 macOS 诊断日志（回退 Android 后执行）

```bat
adb shell "su -c 'dd if=/dev/block/by-name/macos_nvram of=/data/local/tmp/macos_nvram.img bs=1M && chmod 644 /data/local/tmp/macos_nvram.img'" && adb pull /data/local/tmp/macos_nvram.img macos_nvram.img
```

### 6. 修复 Apple 账户头像错误 16632（可选）

在 Y700 五代的 macOS 27.3 中，打开「系统设置 → Apple 账户 → 个人信息」编辑头像时可能报错 `16632`。如果遇到此问题，按 ⌘Q 退出「系统设置」，然后在平板的 macOS 终端中从仓库根目录运行以下命令：

```bash
sudo bash tools/baldur-avatar-fix.sh install
bash tools/baldur-avatar-fix.sh status
```

脚本先核对 `/Library/User Pictures` 与本机系统模板。两者一致时，脚本调用系统自带 `sips` 将内置 HEIC 头像转换为 PNG（实测共 6 类 43 张），校验通过后原子交换目录。重新打开「系统设置」点击头像即可验证。

原始头像与两套 SHA-256 清单保存在 `/Library/.Y700-AvatarFix`。如果目录包含自定义图片或校验失败，脚本会立即停止。要恢复原始 HEIC 头像，先退出「系统设置」，再运行 `sudo bash tools/baldur-avatar-fix.sh restore`。再次运行 `install` 可复用已校验的 PNG。

---

## 文档与故障排查索引

| 分类 | 文档 | 说明 |
| --- | --- | --- |
| **安装与双系统** | [刷机、分区与双系统使用指南](docs/FLASHING_AND_DUALBOOT.md) | 首次 0 → 1 安装、UFS 分区、日常 ESP 更新与切槽失败回退流程 |
| **安装与双系统** | [Windows AI 辅助一键安装提示词](docs/AI_WINDOWS_INSTALL_PROMPT.md) | 面向 Windows 用户的 AI 助手安全门控装机与更新提示词 |
| **安装与双系统** | [免解 BL (`efisp`) 引导原理](docs/EFISP-LOCKED-BL.md) | 锁 BL / Verified Boot 绿标状态下引导 macOS 与 Android 的技术说明 |
| **安装与双系统** | [Android + macOS 双系统架构](docs/DUALBOOT-ANDROID-MACOS.md) | A/B 双槽单次启动回退设计与槽位安全边界 |
| **安装与双系统** | [双系统图形启动菜单 (`BaldurBootGui.efi`)](docs/DUALBOOT_BOOT_GUI.md) | 中英双语 UEFI 启动菜单与 KernelSU 自动预置模块说明 |
| **故障修复与适配** | [Wi-Fi 极慢 / 断流修复（`awdl0`）](docs/WIFI_AWDL_FIX.md) | 修复 `awdl0` 100% 占空比死循环导致的 Wi-Fi 掉速与断流 |
| **故障修复与适配** | [USB-C OTG 冷启动无响应修复](docs/USB_OTG_COLD_BOOT_FIX.md) | 修复脱离电脑冷启动进 macOS 时 USB30 电源域未开启的问题 |
| **故障修复与适配** | [AirPlay 扩展 / 镜像屏幕黑屏修复](docs/AIRPLAY_EXTEND_DISPLAY_FIX.md) | 修复 MacBook 无线扩展/镜像到 Y700 五代（HEVC 4:4:4）黑屏问题 |
| **故障修复与适配** | [TCC 权限弹窗避坑与 Status Trio 功耗适配](docs/TCC_REBOOT_AND_STATUSTRIO_FIX.md) | 规避系统权限弹窗重启并适配 Status Trio 实时功耗读取 |
| **故障修复与适配** | [网易 UU 远程开机闪退修复](docs/UUREMOTE_CRASH_FIX.md) | 网易 UU 远程纯主控模式与防止闪退回安卓的适配方案 |
| **性能、功耗与外设** | [三档电源 / 刷新率联动与实测报告](docs/POWER_POLICY_AND_BENCHMARK.md) | 待机功耗优化与 CPU / GPU 性能释放实测数据 |
| **性能、功耗与外设** | [电源键短按息屏 / 亮屏逻辑](docs/POWER_KEY_SCREEN_TOGGLE.md) | `BaldurButtons` 物理关屏、触控锁唤醒及 boot-arg 验证说明 |
| **性能、功耗与外设** | [SwiftBar + BaldurStatus 菜单栏监控](docs/BALDUR_STATUS_SWIFTBAR.md) | 免编译开源轻量菜单栏功耗、温控与 GPU 监控方案 |
| **性能、功耗与外设** | [Deskflow 跨设备触控板手势桥接](docs/DESKFLOW_GESTURE_BRIDGE.md) | Mac 与 Y700 五代共享键鼠时的三指/四指触控板手势桥接 |
| **开发与工程规范** | [从源码完整编译指南](docs/BUILD_FROM_SOURCE.md) | Linux + Docker 环境下编译 XNU、原生驱动、Project 叠加盘与 ESP 镜像 |
| **开发与工程规范** | [硬件移植状态与寄存器映射](PORTING_STATUS.md) | 阶段进度总览与全子系统硬件映射表 |
| **开发与工程规范** | [版本更新日志](CHANGELOG.md) | 各版本功能变更、内核补丁与问题修复记录 |
| **开发与工程规范** | [AI 助手安全操作规范](AGENTS.md) | 分区保护、锁 BL 红线、SPMI v8 门控与命名约束 |

---

## 从源码编译

完整构建环境搭建、Apple 输入文件准备与逐组件编译流程见 **[docs/BUILD_FROM_SOURCE.md](docs/BUILD_FROM_SOURCE.md)**。核心构建命令如下：

```bash
# 1. 编译 SM8850 XNU 内核集合 + 原生驱动 + Wi-Fi / 旋屏用户态守护进程
./xnu-kit/tools/build collection --persistent-data --output build/xnu-sm8850 --inputs ../inputs
./xnu-kit/tools/build wifi       --persistent-data --output build/xnu-sm8850 --inputs ../inputs
./xnu-kit/tools/build rotate     --persistent-data --output build/xnu-sm8850 --inputs ../inputs

# 2. 编译虚拟键盘 baldur-osk 与 TrustCache，生成 Project APFS 叠加镜像与 1 GiB ESP
python3 tools/check-board-contract.py
python3 tools/build-baldur-project.py
python3 tools/pack-baldur-esp.py
gzip -c -1 build/esp/baldur-macos-esp.img > build/release/baldur-macos-esp.img.gz
```

---

## 仓库目录结构

```text
.
├── .github/workflows/        # CI 校验、KDK 25F84 头文件验证、自托管构建与自动 Release
├── boards/baldur/            # TB-323FU (baldur) 板级契约、ADT DTS、12GB/16GB/24GB 内存表、GOP 配置
├── firmware/baldur/          # SM8850 Mu-Silicium UEFI (baldurPkg) 与内存映射校验器
├── xnu-kit/                  # XNU 12377.121.6 补丁集、SM8850/Baldur 全部内核驱动与用户态服务
│   ├── drivers/board/baldur/ # BaldurBacklight (AW99706A)、BaldurButtons、BaldurTouch (NT36536)
│   ├── drivers/soc/          # BaldurGpu (Adreno 840)、BaldurAudio (AW88461+WCD9395)、Sm8750Thermal/Dp/Video/Wifi/BT/UsbHost/Sensors/Power/Ufs
│   ├── kernel/patches/       # XNU SM8850 + baldur 补丁序列（含 PMK8850 RTC / PSCI cpuidle / S2idle）
│   └── userland/             # sm8750-wifi-join / supplicant / NativeAdrenoMetal
├── tools/                    # baldur-osk、baldur-set-tries1、打包/分区/构建脚本，以及社区实用工具（baldur-boot-gui / baldur-power-policy / baldur-status / baldur-tcc-statustrio / baldur-uuremote / baldur-deskflow-bridge / baldur-wifi-awdl-fix）
├── docs/                     # 刷机、双系统、免解 BL、Windows AI 装机提示词、源码编译与故障修复文档
├── PORTING_STATUS.md         # 逐子系统技术架构与移植状态
├── CHANGELOG.md              # 版本变更记录
└── AGENTS.md                 # AI 助手操作红线规范
```

---

## 常见问题

### Y700 五代运行的是原生 macOS，还是远程桌面或模拟器？
运行的是原生 ARM64e **macOS 27.3（XNU EL1 内核）**。系统通过 Mu-Silicium UEFI 与 UniXNU 引导链直接启动在高通 SM8850（骁龙 8 Elite Gen 5）硬件和 UFS 4.1 持久化 APFS 分区上，不依赖宿主机或虚拟机。

### 安装 macOS 需要解锁 Bootloader 吗？会影响原厂 Android 吗？
不需要解锁 Bootloader。本项目采用免解 BL 的 `efisp` 方案，保持 Verified Boot 绿标锁定状态。槽位 A（`boot_a`）保留原厂 Android（ZUI / ZUXOS / ColorOS），槽位 B（`boot_b`）存放 macOS UEFI；通过单次启动切槽机制，macOS 启动异常重启后会自动回退到 Android。

### 支持哪些内存版本？12GB / 16GB / 24GB 可以混刷吗？
支持 **12GB（12+256）**、**16GB（16+512）** 与 **24GB（24+1024）** 三种内存版本，但**严禁混刷**。每个内存版本对应独立的 `boot_b`（UEFI）与 `macos_esp` 镜像；通用文件只有 `baldur-macos-disk.img.gz`。

### 为什么必须用本机原厂 `boot_a_backup.img` 重打包 `boot_b`？
在锁 BL + `efisp` 状态下，高通 ABL 仍校验 `boot_b` 尾部的原厂签名 `vbmeta` 与防回滚索引（`rollback_index`）。如果预编译镜像的 `rollback_index` 低于本机当前系统版本（例如 Android 17 / ZUXOS `2.5.10.055`），ABL 会直接黑屏拒载。使用本机未修补的 `boot_a_backup.img` 重打包可匹配本机防回滚值。

### 划分大于 129 GiB 的 `macos` 分区后，如何用满磁盘容量？
自 `v0.3.2` 起，驱动与叠加盘已内置 `SHNGDATA v2` 零拷贝尾部扩容与 `com.baldur.auto-expand` 开机自动扩容服务（支持最高 1 TiB 的 `macos` 分区）。系统开机检测到尾部空闲空间达到或超过 `512 MiB` 时，会自动执行 `diskutil apfs resizeContainer` 在线扩展根 APFS 容器（如需禁用，可传 `baldur-auto-grow=0`）。

### 为什么本仓库不直接提供 macOS 镜像或音频/视频固件？
本仓库仅包含开源代码、补丁、构建脚本与文档，不包含任何苹果专有 macOS 系统镜像、SDK、KDK 或高通/厂商闭源固件二进制（例如 `aw882xx_acf.bin`、`vpu40_2v.mbn`）。用户须自行合法获取系统文件并从本机原厂分区提取所需固件。

---

## 交流群

欢迎加入 QQ 交流群下载最新预编译刷机包（**请按本机内存对应刷入：12GB 机型刷 12GB 版，16GB 机型刷 16GB 版，24GB 机型刷 24GB 版**），并反馈问题、交流刷机与驱动开发进度：

- **QQ 群【Y700 5代 MacOS】**：[点击链接加入群聊](https://qun.qq.com/universal-share/share?ac=1&authKey=KLJ%2BRPDWsynvcsmwb%2Focnj%2Ff7jcvLZRdJqVMnLwQdbTz%2FbF2cp4UDgC0xhL3jG27&busi_data=eyJncm91cENvZGUiOiIxMTI3MzcyMTIxIiwidG9rZW4iOiJnRUNObGxsdExKcFRaQ2UwQXhuS1hWQ2JJNnRSd3NzRHB5ajFaZ2x5MWc5T3JkY1FiNXhTOXN3SHdLcjVjdmdSIiwidWluIjoiMjk5MDQxNzA4MSJ9&data=JL_3AqoEYx0IWht3Rkl_dP07Sc4NEUabQbdiUzmL04TcvEDT7nqxtZErb-F9kgcAB8FPnAtoTSiJH0FOM2ZOuA&svctype=4&tempid=h5_group_info)

---

## 赞助支持

如果这个项目对你有帮助，欢迎请作者喝杯咖啡，支持后续持续完善 Adreno 840v2 GPU、USB-C DP/HDMI 输出与待机功耗等驱动适配：

<div align="center">
  <img src="assets/sponsor-wechat.jpg" alt="MiaM1ku 的微信赞赏码" width="260" />
  <br />
  <sub>微信赞赏码 · MiaM1ku</sub>
</div>

---

## 致谢与许可证

- 感谢上游开源社区项目：[onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos)、[tb323fu-linux](https://github.com/joonhoekim/tb323fu-linux)、[OPPO-Pad-Mini-macOS-Release](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release)、[UniXNU](https://github.com/lenzhang/UniXNU-xiaomipad8pro) 以及 [LTBox](https://github.com/miner7222/LTBox)。
- 本仓库代码遵循 **BSD-2-Clause-Patent** 等对应开源许可证（详见 `xnu-kit/LICENSES/` 与 `xnu-kit/NOTICE`）。本仓库**不包含任何苹果专有 macOS 系统镜像、SDK 或厂商闭源固件二进制**，用户须自行合法获取并从本机提取。
- **免责声明**：刷机与双系统分区存在数据丢失或变砖风险，操作前请务必备份重要数据，一切风险由操作者自行承担。
