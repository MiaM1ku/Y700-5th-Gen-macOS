# Lenovo Legion Tab Y700 5th Gen (`TB-323FU` / `baldur`) 移植状态与硬件架构

本文档记录 **TB-323FU（`baldur`，Qualcomm SM8850 `kaanapali` / 骁龙 8 Elite Gen 5）** 移植原生 **macOS 27.3（`26C5035r` / `Mac17,11`）** 的阶段进度、实机验证结果与各子系统硬件映射。

---

## 1. 阶段进度总览

| 阶段 | 内容 | 状态 | 说明 |
| --- | --- | :---: | --- |
| Phase 0 | 9008 原厂固件解包、实时 FDT 提取、16GB DDR 内存图测绘 | ✅ 完成 | `boards/baldur/`、`firmware/baldur/vendor/SecParti.cfg` |
| Phase 1 | SM8850 Mu-Silicium UEFI (`baldurPkg`) + UniXNU 引导链 + 锁 BL `efisp` 双槽方案 | ✅ 完成 | `boot_a` = Android，`boot_b` = macOS UEFI，`baldur-set-tries1` 自动回退 |
| Phase 2 | XNU 27.3 SM8850 补丁适配、UFS 4.1 持久化 APFS 根盘、进入 macOS 桌面 | ✅ 完成 | 8 核 Oryon 全频运行（PDP SCMI 动态调频 + 55 路 TSENS 温控）；7-Zip (`7zz b`) 单核 **7,492 MIPS @ 4.39 GHz** / 多核 **42,452 MIPS @ 3.68 GHz** |
| Phase 3 | 多档刷新率（60–165Hz）+ HiDPI、Adreno 840v2 1200 MHz DCVS/Metal + OpenGL-over-Metal 3D（CorelDRAW 2026 3D 实测通过）、USB-C DP/HDMI 外接显示与热插拔（3440×1440 / 1080p@120Hz）、隐私与安全「仍要打开」ACM 授权、2× AW88461 双扬声器 + WCD9395 SoundWire 麦克风（`baldur-audio=3`）、Iris VPU 4.0 4K HEVC 硬解、PMK8850 离线硬件 RTC、PSCI `ret` cpuidle、NT36536 触控、`baldur-osk` Liquid Glass 控制中心与虚拟键盘、6 轴 IMU 自动旋屏、WCN7860 Wi-Fi（含自动回连）& 蓝牙、USB-C OTG 键鼠/Hub、PMIC-GLINK 电池、实体按键、AW99706A 背光 | ✅ 完成 | 均已在真机验证通过 |
| Phase 4 | S2idle 休眠与唤醒、GPU IFPC/ACD 省电优化 | 🔄 进行中 | 8 核 PSCI `ret` cpuidle 与 S2idle 休眠/唤醒已实机验证；GPU IFPC 与亮屏待机功耗优化中 |

---

## 2. `baldur`（TB-323FU / SM8850）子系统硬件映射表

| 子系统 | 硬件规格 / 物理地址 / 总线 | 驱动模块 | 当前状态 |
| --- | --- | --- | :---: |
| **UEFI 底座** | Mu-Silicium `baldurPkg`（载荷基址 `0xA7100000`，SimpleFB `0xFC800000`） | `firmware/baldur/` | ✅ 正常 |
| **GICv3 / Timer** | GICD `0x17000000` / GICR `0x17080000` / 19.2 MHz ArchTimer `0x17810000` | `xnu-kit/kernel/patches/` | ✅ 正常 |
| **CPU 调频 & 温控** | PDP SCMI `0x13`（`0x81f08100` / `0x19980000` / `0x1a980000`）+ 7×TSENS-v2（55 路）+ PMK8850 ADC5-Gen4；6×Perf 3.63 GHz / 2×Prime 4.61 GHz | `Sm8750Thermal` | ✅ 正常 |
| **SPMI Arbiter v8** | Core `0x0c400000`（Bus0=2048, Max=8192）、Map `0x0c403000`、Bus0/Bus1 Owner、Obsv `0x0c4c0000`、Chnls `0x0c900000` | `BaldurButtons` / `Sm8750Bluetooth` / `Sm8750UsbHost` / `Sm8750Thermal` | ✅ 正常 |
| **硬件时钟 (RTC)** | PMK8850 RTC（`PPID 0x061`）+ SDAM2（`PPID 0x071` @ `0xbc`，离线 `boot_set=1` 已验证） | `xnu-kit/kernel/patches/`（`sm8750-rtc`） | ✅ 正常 |
| **UFS 4.1 存储** | UFSHC `0x1d84000`，SMMU SID `0x60`，LUN0 按分区名挂载 `macos` / `macos_esp` / `macos_nvram` | `NativeUfs` | ✅ 正常 |
| **显示 (DPU / GOP)** | 1904×3040 @ 60/90/120/165Hz（stride `7616`），支持 100%–250% HiDPI | `NativeGopDisplay` | ✅ 正常 |
| **硬件背光** | Awinic AW99706A @ `0x76`（QUP2 SE4 / TLMM GPIO 208 SDA + GPIO 209 SCL；`0x04/0x05` 12-bit 亮度，`0x0D` 开关） | `BaldurBacklight` | ✅ 正常 |
| **GPU & OpenGL 3D** | Adreno 840v2（`chipid 0x44050a31`，18 OPP 最高 1200 MHz，DCVS + TSENS5 温控 + 硬件 IO 一致性 + `IOGPUSurfaceMTL` `0x20` + AIR 元数据清洗） | `BaldurGpu` + `NativeAdrenoMetal` + `BaldurMetalGL` | ✅ 正常 |
| **触控屏** | Novatek NT36536（SPI19 `0x1a80000`，INT GPIO158，RST GPIO66） | `BaldurTouch` | ✅ 正常 |
| **虚拟键盘 & 控制中心** | 虚拟 HID `0x1af4:0x4b42` + Liquid Glass 控制中心、旋转 HUD、动态音量键与外接键盘自动隐藏 OSK | `tools/baldur-osk` | ✅ 正常 |
| **传感器 & 自动旋屏** | ADSP FastRPC (`lsm6dsv` 6 轴 IMU + `stk3acx` 光感)，四向旋屏 + `CGDisplayFade` | `Sm8750Sensors` + `sm8750-rotated` | ✅ 正常 |
| **Wi-Fi** | WCN7860（PCIe0，WLAN_EN GPIO16，PERST GPIO102，共享 PMU 供电轨） | `Sm8750Wifi` + `Sm8750AirLink` + `sm8750-wifi-join` | ✅ 正常 |
| **蓝牙** | WCN7860（QUP3 SE5 UART18 `0x1994000`，BT_EN SPMI1 `0x98c`，FAT12 `bluetooth_a`） | `Sm8750Bluetooth` + `BaldurBtHciShim` | ✅ 正常 |
| **USB-C OTG (双口)** | DWC3 `0xa600000`（SMMU 恒等映射 + 3 中断源 + Park Mode 关闭 + HIDRM 放行）+ `pmih0108` / `PTN3222` + 端口切换 `GPIO30` | `Sm8750UsbHost` + `Sm8750XhciHost` | ✅ 正常 |
| **USB-C DP / HDMI** | DP0 `0x09ad2000` + DISPCC `0x09ba2000` + QMPv8 `0x088e8000` + DPU13 `0x09800000` + FSA4480（I2C5 `0x43`），支持 3440×1440 / 1080p@120Hz 与热插拔恢复 | `Sm8750Dp` + `NativeGopDisplay` | ✅ 正常 |
| **电池与电源** | PMIC-GLINK (`PMIC_RTR_SOCCP_APPS`) + `AppleSmartBattery` | `BaldurAdsp` + `BaldurPower` | ✅ 正常 |
| **实体按键** | PMK8850 PON (`PPID 0x013`, Power / Vol-) + TLMM GPIO101 (Vol+)，支持内核级动态音量键换向 | `BaldurButtons` | ✅ 正常 |
| **空闲省电 / S2idle** | PSCI `CPU_SUSPEND`（8 核 `ret` cpuidle 与 S2idle 休眠/唤醒均已验证）+ PDC v3.2 + RPMh | `xnu-kit/kernel/patches/`（`baldur-sm8850-s2idle`） | ✅ 正常 |
| **音频（扬声器 / 麦克风）** | 2 × AW88461（PID `0x2308`，QUP1 SE4 `i2c4 0x34/0x37`，GPIO 36/37）+ WCD9395 SoundWire（TX `0x07630000` / RX `0x06ad0000`）+ ADSP SPF（`baldur-audio=3`，运行期加载 `/Library/Firmware/BaldurAudio/aw882xx_acf.bin`） | `BaldurAudio`（`audio` + `audio-input`） | ✅ 正常 |
| **视频硬解** | Iris VPU 4.0 2-pipe（`0x02000000` / `0x020f0000`，4 SMMU SID，PAS 9 `vpu40_2v.mbn`，实测 4K 10-bit HEVC 解码） | `Sm8750Video` | ✅ 正常 |
| **闪光灯 / 手电** | PMH0101 闪光灯模块（SPMI Bus 0 PPID `0x1ee`，通道 1+4，500 mA） | `Sm8750Torch` + `baldur-torch` | ⏸️ 默认关闭（与摄像头同时启用时 USB OTG 失效） |
| **摄像头** | 后摄 S5KJNS（CCI0 M0 `0x56`，CSIPHY3 `0x09529000`）/ 前摄 GC08A8（CCI2 M1 `0x31`，CSIPHY2 `0x09527000`），CAMCC `0x0956d000`，CSID-lite `0x092d3000`，TFE-lite `0x092dc000`，SMMU SID `0x1c00`；MCLK 为 RPMh `C11A_E0` 经 PMK8850 GPIO1/8 输出 | `Sm8750Camera` + `BaldurCameraExtension` | ⏸️ 默认关闭（与手电同时启用时 USB OTG 失效） |
| **诊断回传** | `firstboot.sh` 定时落盘至 LUN0 `macos_nvram` 分区 | `tools/build-baldur-project.py` | ✅ 正常 |
