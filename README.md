# Lenovo Legion Tab Y700 5th Gen (`TB-323FU` / `baldur`) · 原生 macOS 27.3

<div align="center">

**在高通骁龙 8 Elite Gen 5（SM8850 / `kaanapali`）上裸金属运行原生 ARM64e macOS 27.3（`26C5035r` / `Mac17,11`）**

8.8 英寸 · 3040×1904 @ **165Hz** · **Adreno 840v2** · **UFS 4.1 持久化 APFS** · **免解 BL (`efisp`) 无损 Android ↔ macOS 双系统**

[实机展示](#实机展示) · [硬件兼容矩阵](#硬件与功能兼容性矩阵) · [刷机与双系统指南](docs/FLASHING_AND_DUALBOOT.md) · [Windows AI 一键装机提示词](docs/AI_WINDOWS_INSTALL_PROMPT.md) · [从源码编译](docs/BUILD_FROM_SOURCE.md) · [免解 BL (`efisp`) 原理](docs/EFISP-LOCKED-BL.md) · [移植进度](PORTING_STATUS.md) · [更新日志](CHANGELOG.md) · [交流群](#交流群) · [赞助支持](#赞助支持) · [AI 安全规范](AGENTS.md)

</div>

---

> **不是远程桌面、VNC 或模拟器。**
> 本项目直接在高通 **SM8850（骁龙 8 Elite Gen 5 · 8 核 Oryon）+ UFS 4.1** 上原生启动苹果 **macOS 27.3（`26C5035r` / `Mac17,11`）XNU 内核（EL1）**，完整复用本机 165Hz 显示屏、Novatek NT36536 多点直触、AW99706A 硬件背光、2× AW88461 双扬声器与 WCD9395 麦克风、Iris VPU 4.0 4K 视频硬解、ADSP 6 轴 IMU 四向自动旋屏、WCN7860 Wi-Fi 7 与蓝牙、PMIC-GLINK 真实电池遥测与 iPadOS 风格 Liquid Glass 悬浮/停靠双形态虚拟键盘（`baldur-osk`），并保留原厂 Android（ZUI / ColorOS）通过 A/B 槽位安全一键回退。

---

## 实机展示

以下均为 **Lenovo Legion Tab Y700 5th Gen (`TB-323FU`)** 运行原生 macOS 27.3 的实拍照片：

<table align="center">
  <tr>
    <td align="center" width="50%">
      <img src="assets/screenshots/dual-display-dp.jpg" alt="USB-C DP 外接 3440×1440 扩展屏" width="100%" /><br />
      <sub><b>USB-C DP 外接扩展屏</b> · 3440×1440 双屏显示与关于本机</sub>
    </td>
    <td align="center" width="50%">
      <img src="assets/screenshots/testufo-165hz.jpg" alt="内屏高刷 TestUFO 实测" width="100%" /><br />
      <sub><b>内屏高刷实测</b> · TestUFO 帧率测试</sub>
    </td>
  </tr>
  <tr>
    <td align="center" width="50%">
      <img src="assets/screenshots/coreldraw-adreno840.jpg" alt="CorelDRAW 2026 启用 Adreno 840 硬件加速" width="100%" /><br />
      <sub><b>CorelDRAW 2026</b> · 已启用 Adreno 840 硬件加速</sub>
    </td>
    <td align="center" width="50%">
      <img src="assets/screenshots/photoshop-2027.jpg" alt="Adobe Photoshop 2027 实机运行" width="100%" /><br />
      <sub><b>Adobe Photoshop 2027</b> · 实机画布与调色面板</sub>
    </td>
  </tr>
  <tr>
    <td align="center" width="50%">
      <img src="assets/screenshots/wps-office.jpg" alt="WPS Office 表格办公" width="100%" /><br />
      <sub><b>WPS Office</b> · 外接显示器表格办公</sub>
    </td>
    <td align="center" width="50%">
      <img src="assets/screenshots/daily-apps.jpg" alt="微信、Shadowrocket 与系统设置" width="100%" /><br />
      <sub><b>日常多任务</b> · 微信、Shadowrocket 与系统设置</sub>
    </td>
  </tr>
  <tr>
    <td align="center" width="50%">
      <img src="assets/screenshots/iqiyi-video.jpg" alt="Safari 爱奇艺视频播放" width="100%" /><br />
      <sub><b>视频播放</b> · Safari 播放爱奇艺流媒体</sub>
    </td>
    <td align="center" width="50%">
      <img src="assets/screenshots/maps-location.jpg" alt="Apple 地图与定位服务" width="100%" /><br />
      <sub><b>地图与定位</b> · 原生 Apple 地图与定位服务</sub>
    </td>
  </tr>
</table>

---

## 硬件与功能兼容性矩阵

以下状态均基于 **Lenovo Legion Tab Y700 5th Gen (`TB-323FU`, 16+512GB, 代号 `baldur`, SM8850P)** 真机实测（macOS 27.3 `26C5035r`）：

| 子系统 / 功能 | 硬件芯片 / 总线 | 当前状态 | 实机表现与说明 |
| --- | --- | :---: | --- |
| **CPU / SMP 多核与调频温控** | Qualcomm SM8850 (8 核 Oryon) | ✅ 可用 | 8 核全频运行（6×Perf 最高 3.63 GHz + 2×Prime 最高 4.61 GHz，PDP SCMI 动态调频 + 55 路 TSENS 温控）；**7-Zip (`7zz b`) 全频实测单核 7,492 MIPS（@ 4.39 GHz）/ 多核 42,452 MIPS（@ 3.68 GHz）**（Apple M2–M3 级别） |
| **内存 (RAM)** | 12 GiB / 16 GiB LPDDR5X | ✅ 可用 | 16GB 版实机已验证 **12.5 GB 可用**（XNU 窗口 `12.75 GiB` = `0x330000000`，位于高地址干净 13 GiB DDR 区域 `0x8C0000000..0xC00000000`）；另提供 **12GB 专用 UEFI + ESP 适配包**（XNU 窗口 `8.75 GiB` = `0x230000000`）；低 3 GiB 为高通 TZ/ADSP/Modem/帧缓冲保留区，**12GB / 16GB 机型必须严格按内存版本对应刷写 `boot_b` 与 `macos_esp`** |
| **内置存储 (UFS 4.1)** | Qualcomm UFSHC (`0x1d84000`, SMMU SID `0x60`) | ✅ 可用 | 原生 `NativeUfs` 读写 LUN0 `macos` APFS 持久化系统盘与 `macos_nvram` 诊断分区 |
| **显示输出 & 刷新率** | 8.8" 1904×3040 LCD (DPU v13 / GOP) | ✅ 可用 | **60 / 90 / 120 / 165Hz 原生刷新率切换**（默认 165Hz）工作正常，支持 **100%–250% 全局 HiDPI 缩放**（推荐 200% = 952×1520） |
| **硬件背光控制** | Awinic AW99706A (`I2C12 / GPIO 208-209 @ 0x76`) | ✅ 可用 | `BaldurBacklight` 实机已验证接入 macOS 控制中心亮度滑块，息屏物理关断背光（`CFGD=0x00`） |
| **GPU 图形加速 & OpenGL 3D** | Adreno 840v2 (`chipid 0x44050a31`) | ✅ 可用 | `BaldurGpu` + `NativeAdrenoMetal` + `BaldurMetalGL` 实机已验证硬件 Metal、**1200 MHz（18 OPP）动态 DCVS + TSENS5 温控**、硬件 IO 一致性，以及 **OpenGL-over-Metal 3D 硬件加速**（已实测 CorelDRAW 2026 3D 视口正常渲染、零崩溃；桌面 165Hz 流畅） |
| **多点触控屏** | Novatek NT36536 (`SPI19 @ 0x1a80000`) | ✅ 可用 | 原生 10 点直触响应正常，四向旋屏坐标自动对齐；息屏自动屏蔽误触 |
| **虚拟键盘 & 控制中心 (`baldur-osk`)** | 零 TCC 虚拟 HID (`0x1af4:0x4b42`) | ✅ 可用 | Liquid Glass 控制中心与悬浮/停靠双形态虚拟键盘，支持旋转 HUD、动态音量键、外接 USB/蓝牙键盘自动隐藏 OSK 与 0% 空闲 CPU 占用 |
| **重力感应自动旋屏** | ADSP 6 轴 IMU (`lsm6dsv` + `stk3acx`) | ✅ 可用 | 0°/90°/180°/270° 四向自动旋转（含方向锁定开关、手动旋转菜单与 `CGDisplayFade` 硬件无半屏平滑过渡） |
| **Wi-Fi 无线网络** | Qualcomm WCN7860 (`PCIe0`, 802.11ax/be) | ✅ 可用 | 2.4/5 GHz 扫描与联网正常，支持原生系统设置切换；实机已验证开机自动回连（`/private/var/db/sm8750-wifi/last-joined` 绕过 `System.keychain` ACL）；如遇 `awdl0` 100% 占空比导致网速极慢/断流，参见 [Wi-Fi AWDL 修复指南](docs/WIFI_AWDL_FIX.md) |
| **蓝牙 (Bluetooth)** | Qualcomm WCN7860 (`QUP3 SE5 UART18`, SPMI v8 `0x98c`) | ✅ 可用 | 实机已验证 WCN7860 固件加载（`step 412`）、BLE + 经典蓝牙扫描与外设连接正常（修复 Broadcom VSC `0xfce2`/`0xfe6e` 死锁，零重启循环） |
| **USB-C OTG / 外设** | DWC3 xHCI (`0xa600000`) + `pmih0108` / `PTN3222` + 双口复用 `GPIO30` | ✅ 可用 | 实机已验证 USB 2.1 Hub（480 Mbps）及无线/有线键鼠稳定工作（3 中断源 + 4 ms/20 ms 自适应次级轮询 + Park Mode 关闭 + `HIDRMDeviceState=Allowed`）；如遇脱离电脑冷启动进 macOS 时 OTG 无响应（`GDSC=0222f801`），参见 [USB-C OTG 冷启动修复指南](docs/USB_OTG_COLD_BOOT_FIX.md) |
| **USB-C DP / HDMI 外接显示** | QMP Combo PHY v8 + DP0 + DPU13 + FSA4480 | ✅ 可用 | 实机已验证 **3440×1440 / 1920×1080@120Hz 完整无撕裂外接输出**（零欠载 `ur=0`）及 **拔出 → 重插热插拔自动恢复** |
| **电池与电源遥测** | PMIC-GLINK (`PMIC_RTR_SOCCP_APPS`) | ✅ 可用 | 实时电量、电压、温度、循环次数、充放电电流与剩余续航估算接入原生 `AppleSmartBattery`；Status Trio 实时功耗遥测补丁及系统设置权限弹窗避坑参见 [TCC 授权避坑与 Status Trio 功耗适配](docs/TCC_REBOOT_AND_STATUSTRIO_FIX.md)；免编译开源轻量菜单栏监控参见 [SwiftBar + BaldurStatus 指南](docs/BALDUR_STATUS_SWIFTBAR.md) |
| **硬件时钟 (RTC)** | PMK8850 RTC (`PPID 0x061`) + SDAM2 (`0xbc`) | ✅ 可用 | 实机已验证离线开机硬件时钟（`boot_set=1`），开机瞬间恢复准确系统时间，无需等待 Wi-Fi / NTP 同步 |
| **实体按键** | PMK8850 PON (Power / Vol-) + TLMM GPIO101 (Vol+) | ✅ 可用 | 音量加减使用 macOS 原生指示并支持随旋屏动态换向；**短按电源键**开关屏幕；**长按电源键 (≥1.2s)** 呼出 macOS 原生关机/重启弹窗 |
| **双系统无缝切换** | A/B 槽位 (`boot_a`=Android, `boot_b`=macOS UEFI) | ✅ 可用 | 支持锁 BL (`efisp`)；通过 `baldur-set-tries1` 单次启动槽位 B，任意重启自动回退 Android，零变砖风险；可选装 [UEFI 图形双系统启动菜单 (`BaldurBootGui.efi`)](docs/DUALBOOT_BOOT_GUI.md) 实现每次开机图形化选系统 |
| **扬声器 / 麦克风** | 2 × AW88461 (`i2c4 0x34/0x37`) + WCD9395 SoundWire + ADSP SPF | ✅ 可用 | 硬件实测可用（`baldur-audio=3`）：内置双扬声器（2× AW88461 功放，加载 Music ACF）与内置麦克风（WCD9395 SoundWire）均已接入 macOS 默认内置音频设备；功放配置文件需用户从原厂安卓 `/vendor/firmware/aw882xx_acf.bin` 自行提取至 `build/baldur-fw/audio/aw882xx_acf.bin`（已加入 `.gitignore`，本仓不含任何闭源固件） |
| **视频硬解 (VPU)** | Iris VPU 4.0 (`vpu40_2v.mbn`) | ✅ 可用 | 实机已验证 TrustZone PAS 9 固件加载（`vfw-4.0`）、4 路 SMMU `CB77` 零故障与 **4K 10-bit HEVC (`3840×2160`) VideoToolbox 硬件解码**（固件需用户从原厂安卓 `/vendor/firmware/vpu40_2v.mbn` 自行提取，本仓不含任何闭源固件） |
| **摄像头 / 闪光灯** | CAMSS（后摄 S5KJNS / 前摄 GC08A8）+ PMH0101 手电 | ⏸️ 默认关闭 | 两者同时启用时 USB OTG 失效，原因待查；后摄固定焦点，暂不支持闪光拍照 |
| **microSD 读卡器** | SDHC2（SDCC5）+ BH201 | 🔄 待实机验证 | 只读，SDR104 时序 / 100 MHz；写入将在实机验证只读后开放 |
| **休眠 (S2idle) & 空闲省电** | PSCI `CPU_SUSPEND` / PDC / RPMh | ✅ 可用 | 短按电源键熄屏，熄屏 5 分钟后自动进入 S2idle 休眠、按电源键唤醒，休眠与唤醒已实机验证（默认开启）；8 核 PSCI `ret` 运行期 cpuidle 已实机验证；亮屏待机功耗仍在优化，可选 [三档电源/刷新率自动联动与实测报告](docs/POWER_POLICY_AND_BENCHMARK.md) |

---

## 快速上手：获取刷机包与双系统安装

> **下载刷机包（必看）**：本仓库不包含任何苹果 macOS 系统镜像或闭源固件。请前往 **[QQ 交流群【Y700 5代 MacOS】](#交流群)** 群文件下载完整刷机包，下载后**务必按本机内存版本严格对应刷入，严禁 12GB / 16GB 混刷**：
>
> | 机型内存版本 | `boot_b`（SM8850 UEFI，**须用本机 `boot_a_backup.img` 重打包后刷入**） | `macos_esp`（1 GiB 启动引导盘） | `macos`（系统主盘，通用） |
> | --- | --- | --- | --- |
> | **12GB RAM（12+256）** | `boot-baldur-uefi-v4-12gb.zip`（内含 `boot-baldur-uefi-v4-12gb.img`） | `baldur-macos-esp-12gb.img.gz` | `baldur-macos-disk.img.gz` |
> | **16GB RAM（16+512）** | `boot-baldur-uefi-v4-16gb.zip`（内含 `boot-baldur-uefi-v4-16gb.img`） | `baldur-macos-esp-16gb.img.gz` | `baldur-macos-disk.img.gz` |
>
> **注意**：12GB 机型切勿刷入 16GB 版 `boot_b` 或 ESP（16GB UEFI 会访问超出 12GB 物理内存的地址导致无法开机）；16GB 机型请同步刷入最新 16GB 版 `boot_b` 与 16GB 版 ESP。

> **必做：所有用户请务必使用本机原厂 `boot_a_backup.img` 重打包 `boot_b`（避免防回滚值 `rollback_index` 不匹配导致黑屏）**
>
> 在锁 BL + `efisp` 状态下，高通 ABL 虽然放行 `boot_b` 内核哈希校验，但仍严格校验尾部的原厂签名 `vbmeta` 块与**防回滚索引（`rollback_index`）**。若直接刷入预编译 `boot-baldur-uefi-v4-*.img`，系统版本较新（例如 Android 17 / ZUXOS `2.5.10.055`，`rollback_index=1772668800` > 预编译 `1749081600`）或区版不同会直接黑屏拒载。
>
> **操作步骤（Windows CMD / PowerShell，仅需 Python 3，无需 WSL/Docker）**：将本机备份的未修补原厂 `boot_a_backup.img`（96 MiB，未打过 Magisk/KSU 补丁）、解压后的 `boot-baldur-uefi-v4-{12gb|16gb}.img` 以及 [`boot-repack-kernel.py`](https://github.com/joonhoekim/tb323fu-linux/blob/main/tools/boot-repack-kernel.py)（群文件内亦已附带）放在同一目录执行：
>
> ```bat
> :: 16GB 机型（12GB 机型请将文件名中的 16gb 全部替换为 12gb）
> python -c "import struct; b=open('boot-baldur-uefi-v4-16gb.img','rb').read(); n=struct.unpack_from('<I',b,8)[0]; open('baldur-uefi-kernel.img','wb').write(b[4096:4096+n]); print('OK', n)"
> python boot-repack-kernel.py --self-test boot_a_backup.img
> python boot-repack-kernel.py boot_a_backup.img baldur-uefi-kernel.img boot-baldur-uefi-v4-16gb-custom.img
> ```
>
> 校验输出 `self-test: repacked image is byte-for-byte the stock image` 后，将生成的 **`boot-baldur-uefi-v4-{12gb|16gb}-custom.img`** 刷入 **`boot_b`**（保留 `boot_a` 不动）。

### 1. 首次装机（0 → 1）

详见完整步骤：[docs/FLASHING_AND_DUALBOOT.md](docs/FLASHING_AND_DUALBOOT.md)；仅使用 Windows 电脑的用户可直接复制 [docs/AI_WINDOWS_INSTALL_PROMPT.md](docs/AI_WINDOWS_INSTALL_PROMPT.md) 中的提示词交给 AI 助手按安全门控分步执行。核心步骤：

1. **前往 QQ 群下载文件**：加入下方 [QQ 交流群](#交流群) 获取对应内存版本（**12GB 刷 12GB 版，16GB 刷 16GB 版**）的 `boot-baldur-uefi-v4-{12gb|16gb}.zip`、`baldur-macos-esp-{12gb|16gb}.img.gz`、通用 `baldur-macos-disk.img.gz`、`baldur-set-tries1`、`baldur-partition.sh` 与 `boot-repack-kernel.py`。
2. **确认免解 `efisp` 与 Root**：确认平板已使用免解 BL 的 `efisp`，且 Android 已获取 Root；随后关闭系统 OTA 自动更新。
3. **备份**：备份个人 Android 数据（分区后需格式化一次 `userdata`），并在 Android Root 下备份原厂 `boot_a`（重打包 `boot_b` 要用）：
   ```bat
   adb shell "su -c 'dd if=/dev/block/by-name/boot_a of=/data/local/tmp/boot_a_backup.img bs=4M && chmod 644 /data/local/tmp/boot_a_backup.img'" && adb pull /data/local/tmp/boot_a_backup.img boot_a_backup.img
   ```
4. **在已 Root 的 Android 下自动划分 UFS LUN0 分区**：推送并运行本仓库 [tools/baldur-partition.sh](tools/baldur-partition.sh)（自动调用 Android 系统自带 `sgdisk`，**无需手算 LBA**，自动兼容原厂 ZUI 15 保护分区与 ColorOS 17 13 保护分区及 256G/512G 机型），不动 `userdata` 之前的任何原厂分区，从 `userdata` 尾部切出 `macos_esp`（1 GiB）、`macos_nvram`（8 MiB）、`macos`（默认 **129 GiB**，容纳 128 GiB APFS 系统盘与 4 MiB `SHNGDATA` 头），随后进 Recovery 格式化一次 `userdata`。
5. **按本机内存版本修补并写入镜像**：**先按上方「必做」步骤用本机原厂 `boot_a_backup.img` + `boot-repack-kernel.py` 生成 `boot-baldur-uefi-v4-{12gb|16gb}-custom.img`** 并写入 `boot_b`，再将 **未解压的** `baldur-macos-disk.img.gz`（约 **15 GiB**，**不要在电脑上解压成 128 GiB！**）推送到平板端流式解压写入 `macos` 分区（请确认已使用含 `SHNGDATA` 头的最新系统盘镜像）：

```bat
:: 只推送 15 GiB 的 .img.gz，切勿在 Windows 解压出 128 GiB .img！
adb push baldur-macos-disk.img.gz /data/local/tmp/baldur-macos-disk.img.gz
adb shell "su -c 'gzip -dc /data/local/tmp/baldur-macos-disk.img.gz | dd of=/dev/block/by-name/macos bs=4M conv=fsync && rm -f /data/local/tmp/baldur-macos-disk.img.gz'"
```

> 推送 15 GiB `.img.gz` 约 1–2 分钟，平板本地解压写入 UFS 4.1（128 GiB）约 3–5 分钟，写完会自动删除临时包。最后再刷入对应版本的 `baldur-macos-esp-12gb.img.gz` 或 `baldur-macos-esp-16gb.img.gz`。

### 2. 日常无损更新 `macos_esp` 并单次启动 macOS（Windows CMD）

在已 Root 的 Android 系统中连接 USB（无需解锁 BL；**16GB 机型用 `baldur-macos-esp-16gb.img.gz`，12GB 机型请替换为 `baldur-macos-esp-12gb.img.gz`**）：

```bat
:: 16GB 机型示例（12GB 机型请将文件名替换为 baldur-macos-esp-12gb.img.gz）
adb push baldur-macos-esp-16gb.img.gz /data/local/tmp/baldur-macos-esp.img.gz && adb shell "su -c 'set -e; gzip -dc /data/local/tmp/baldur-macos-esp.img.gz | dd of=/dev/block/by-name/macos_esp bs=4M; sync; rm -f /data/local/tmp/baldur-macos-esp.img.gz; service call android.hardware.boot.IBootControl/default 9 i32 1; blockdev --flushbufs /dev/block/sde; /data/local/tmp/baldur-set-tries1 /dev/block/sde && reboot'"
```

- 设备会自动重启进入 **槽位 B → UniXNU → macOS 27.3**；
- 在 macOS 中菜单栏点击 **「重启到安卓」** 或长按电源键重启，即可因 `tries=1` 消耗完毕而**自动无损回退至槽位 A（Android）**。

### 3. 提取 macOS 诊断日志（回退 Android 后执行）

```bat
adb shell "su -c 'dd if=/dev/block/by-name/macos_nvram of=/data/local/tmp/macos_nvram.img bs=1M && chmod 644 /data/local/tmp/macos_nvram.img'" && adb pull /data/local/tmp/macos_nvram.img macos_nvram.img
```

---

## 从源码编译

完整环境搭建、Apple 输入文件准备与逐组件构建流程请见 **[docs/BUILD_FROM_SOURCE.md](docs/BUILD_FROM_SOURCE.md)**。核心构建命令一览：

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
├── boards/baldur/            # TB-323FU (baldur) 板级契约、ADT DTS、16GB 内存表、GOP 配置
├── firmware/baldur/          # SM8850 Mu-Silicium UEFI (baldurPkg) 与内存映射校验器
├── xnu-kit/                  # XNU 12377.121.6 补丁集、SM8850/Baldur 全部内核驱动与用户态服务
│   ├── drivers/board/baldur/ # BaldurBacklight (AW99706A)、BaldurButtons、BaldurTouch (NT36536)
│   ├── drivers/soc/          # BaldurGpu (Adreno 840)、BaldurAudio (AW88461+WCD9395)、Sm8750Thermal/Dp/Video/Wifi/BT/UsbHost/Sensors/Power/Ufs
│   ├── kernel/patches/       # XNU SM8850 + baldur 补丁序列（含 PMK8850 RTC / PSCI cpuidle）
│   └── userland/             # sm8750-wifi-join / supplicant / NativeAdrenoMetal
├── tools/                    # baldur-osk、baldur-set-tries1、打包/分区/构建脚本，以及社区实用工具（baldur-boot-gui / baldur-power-policy / baldur-status / baldur-tcc-statustrio / baldur-wifi-awdl-fix）
├── docs/                     # 刷机、双系统、免解 BL、Windows AI 装机提示词、源码编译，以及社区修复与调优文档
├── PORTING_STATUS.md         # 逐子系统技术架构与移植状态
├── CHANGELOG.md              # 版本变更记录
└── AGENTS.md                 # AI 助手操作红线规范
```

---

## 交流群

欢迎加入 QQ 交流群下载最新预编译刷机包（**请按本机内存对应刷入：12GB 机型刷 12GB 版，16GB 机型刷 16GB 版**），并反馈问题、交流刷机与驱动开发进度：

- **QQ 群【Y700 5代 MacOS】**：[点击链接加入群聊](https://qun.qq.com/universal-share/share?ac=1&authKey=KLJ%2BRPDWsynvcsmwb%2Focnj%2Ff7jcvLZRdJqVMnLwQdbTz%2FbF2cp4UDgC0xhL3jG27&busi_data=eyJncm91cENvZGUiOiIxMTI3MzcyMTIxIiwidG9rZW4iOiJnRUNObGxsdExKcFRaQ2UwQXhuS1hWQ2JJNnRSd3NzRHB5ajFaZ2x5MWc5T3JkY1FiNXhTOXN3SHdLcjVjdmdSIiwidWluIjoiMjk5MDQxNzA4MSJ9&data=JL_3AqoEYx0IWht3Rkl_dP07Sc4NEUabQbdiUzmL04TcvEDT7nqxtZErb-F9kgcAB8FPnAtoTSiJH0FOM2ZOuA&svctype=4&tempid=h5_group_info)

---

## 赞助支持

如果这个项目对你有帮助，欢迎请作者喝杯咖啡，支持后续持续完善 Adreno 840v2 GPU、USB-C DP/HDMI 输出与待机功耗等驱动适配！

<div align="center">
  <img src="assets/sponsor-wechat.jpg" alt="MiaM1ku 的赞赏码" width="260" />
  <br />
  <sub>微信赞赏码 · MiaM1ku</sub>
</div>

---

## 致谢与许可证

- 感谢上游开源社区项目：[onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos)、[tb323fu-linux](https://github.com/joonhoekim/tb323fu-linux)、[OPPO-Pad-Mini-macOS-Release](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release)、[UniXNU](https://github.com/lenzhang/UniXNU-xiaomipad8pro) 以及 [LTBox](https://github.com/miner7222/LTBox)。
- 本仓库代码遵循 **BSD-2-Clause-Patent** 等对应开源许可证（详见 `xnu-kit/LICENSES/` 与 `xnu-kit/NOTICE`）。本仓库**不包含任何苹果专有 macOS 系统镜像、SDK 或厂商闭源固件二进制**，用户须自行合法获取并从本机提取。
- **免责声明**：刷机与双系统分区存在数据丢失或变砖风险，操作前请务必备份重要数据，一切风险由操作者自行承担。
