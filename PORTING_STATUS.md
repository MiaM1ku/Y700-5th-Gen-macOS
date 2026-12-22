# Lenovo Legion Tab Y700 5th Gen (`TB-323FU` / `baldur`) 移植状态与硬件架构

本文档记录 **TB-323FU（`baldur`，Qualcomm SM8850 `kaanapali` / 骁龙 8 Elite Gen 5）** 移植原生 **macOS 27.3（`26C5035r` / `Mac17,11`）** 的阶段进度、实机验证结果与各子系统硬件映射。

---

## 1. 阶段进度总览

| 阶段 | 内容 | 状态 | 说明 |
| --- | --- | :---: | --- |
| Phase 0 | 9008 原厂固件解包、实时 FDT 提取、16GB DDR 内存图测绘 | ✅ 完成 | `boards/baldur/`、`firmware/baldur/vendor/SecParti.cfg` |
| Phase 1 | SM8850 Mu-Silicium UEFI (`baldurPkg`) + UniXNU 引导链 + 锁 BL `efisp` 双槽方案 | ✅ 完成 | `boot_a` = Android，`boot_b` = macOS UEFI，`baldur-set-tries1` 自动回退 |
| Phase 2 | XNU 27.3 SM8850 补丁适配、UFS 4.1 持久化 APFS 根盘、进入 macOS 桌面 | ✅ 完成 | 8 核 Oryon SMP 全开，Cinebench 2026 单核 229 / 多核 1055 |
| Phase 3 | 165Hz 显示 + HiDPI、NT36536 触控、`baldur-osk` 虚拟键盘、6 轴 IMU 自动旋屏、WCN7860 Wi-Fi（含自动回连）& 蓝牙、USB-C OTG 键鼠/Hub、PMIC-GLINK 电池、实体按键、AW99706A 背光 | ✅ 完成 | 均已在真机验证通过 |
| Phase 4 | USB-C DP / HDMI 外接视频输出、Adreno 840v2 Metal 深化、AW882xx 音频、Iris VPU 4.0 | 🔄 进行中 | 下一阶段优先适配 USB-C DP / HDMI 与音频 |

---

## 2. `baldur`（TB-323FU / SM8850）子系统硬件映射表

| 子系统 | 硬件规格 / 物理地址 / 总线 | 驱动模块 | 当前状态 |
| --- | --- | --- | :---: |
| **UEFI 底座** | Mu-Silicium `baldurPkg`（载荷基址 `0xA7100000`，SimpleFB `0xFC800000`） | `firmware/baldur/` | ✅ 正常 |
| **GICv3 / Timer** | GICD `0x17000000` / GICR `0x17080000` / 19.2 MHz ArchTimer `0x17810000` | `xnu-kit/kernel/patches/` | ✅ 正常 |
| **SPMI Arbiter v8** | Core `0x0c400000`（Bus0=2048, Max=8192）、Map `0x0c403000`、Bus1 Owner `0x0c43b000`、Obsv `0x0c4c0000`、Chnls `0x0c900000` | `BaldurButtons` / `Sm8750Bluetooth` / `Sm8750UsbHost` | ✅ 正常 |
| **UFS 4.1 存储** | UFSHC `0x1d84000`，SMMU SID `0x60`，LUN0 `userdata` 起于 LBA `5921576` | `NativeUfs` | ✅ 正常 |
| **显示 (DPU / GOP)** | 1904×3040 @ 165Hz（stride `7616`），支持 100%–250% HiDPI | `NativeGopDisplay` | ✅ 正常 |
| **硬件背光** | Awinic AW99706A @ `0x76`（QUP2 SE4 / TLMM GPIO 208 SDA + GPIO 209 SCL；`0x04/0x05` 12-bit 亮度，`0x0D` 开关） | `BaldurBacklight` | ✅ 已接入 |
| **GPU** | Adreno 840v2（`chipid 0x44050a01`，固件 `gen80200_*`） | `BaldurGpu` + `NativeAdrenoMetal` | ⚠️ 持续完善 |
| **触控屏** | Novatek NT36536（SPI19 `0x1a80000`，INT GPIO158，RST GPIO66） | `BaldurTouch` | ✅ 正常 |
| **虚拟键盘 & 控制中心** | 虚拟 HID `0x1af4:0x4b42` + macOS Liquid Glass 悬浮/停靠面板 | `tools/baldur-osk` | ✅ 正常 |
| **传感器 & 自动旋屏** | ADSP FastRPC (`lsm6dsv` 6 轴 IMU + `stk3acx` 光感)，四向旋屏 + `CGDisplayFade` | `Sm8750Sensors` + `sm8750-rotated` | ✅ 正常 |
| **Wi-Fi** | WCN7860（PCIe0，WLAN_EN GPIO16，PERST GPIO102，共享 PMU 供电轨） | `Sm8750Wifi` + `Sm8750AirLink` + `sm8750-wifi-join` | ✅ 正常 |
| **蓝牙** | WCN7860（QUP3 SE5 UART18 `0x1994000`，BT_EN SPMI1 `0x98c`，FAT12 `bluetooth_a`） | `Sm8750Bluetooth` + `BaldurBtHciShim` | ✅ 正常 |
| **USB-C OTG (双口)** | DWC3 `0xa600000`（SMMU 恒等映射 + 3 中断源 + Park Mode 关闭 + HIDRM 放行）+ `pmih0108` / `PTN3222` + 端口切换 `GPIO30` | `Sm8750UsbHost` + `Sm8750XhciHost` | ✅ 正常 |
| **USB-C DP / HDMI** | QMP Combo PHY v8 + UCSI Alt-Mode | 尚未移植 | ❌ 暂不支持 |
| **电池与电源** | PMIC-GLINK (`PMIC_RTR_SOCCP_APPS`) + `AppleSmartBattery` | `BaldurAdsp` + `BaldurPower` | ✅ 正常 |
| **实体按键** | PMK8850 PON (`PPID 0x013`, Power / Vol-) + TLMM GPIO101 (Vol+) | `BaldurButtons` | ✅ 正常 |
| **音频** | 2 × AW882xx (`i2c4 0x34/0x37`) + WCD9395 + ADSP | 尚未移植 | ❌ 暂不支持 |
| **视频硬解** | Iris VPU 4.0 (`vpu40_2v.mbn`) | 尚未移植 | ❌ 暂不支持 |
| **诊断回传** | `baldur-diag-flush.sh` 定时落盘至 LUN0 `macos_nvram` (`sda16`) | `tools/build-baldur-project.py` | ✅ 正常 |
