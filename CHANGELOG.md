# 更新日志 (Changelog)

## [v0.2.9] - 2026-12-26

> 整合社区实机验证工具链（PR #2），并修复活动监视器系统 CPU 统计恒为 `0.0%`、在 `baldurMode` 下启用标准 UCSI 观测与 `qcom_battmgr` 充电上限/旁路直供（Issue #3）。内核与 `BaldurPower` 改动已通过宿主测试与镜像打包校验，**尚待实机验证**；启动异常时重启即自动回退 Android。

### 修复与增强（Issue #3）
- **恢复活动监视器 / `top` 系统 CPU 统计 (`XNU MACH_DEV`)**：从 `config-strip-DEVELOPMENT-sanitizer-and-debug-tracking-overhe.patch` 的 `MACH_DEV` 中移除 `config_skip_precise_user_kernel_time`，恢复精确用户态/内核态计时，`top` 与活动监视器不再恒显示 `0.0% sys`。
- **`baldurMode` 标准 `qcom_battmgr` 充电上限 / 旁路直供 (`BaldurPower` / `BaldurStandardCharge`)**：在 `no_vendor = 1` 的联想 SM8850 `PMIC_RTR_SOCCP_APPS` 路径下新增纯标准充电控制状态机，仅使用标准 Qualcomm 属性（`PbmPropChargeControlLimit` `0x31/10` 与 `PbmPropUsbInputLimit` `0x33/5`，零 Oplus 私有写操作）：
  - 支持 `baldur-charge-limit`（55–100%，5% 迟滞，到达上限后将电池充电电流设为 0 uA 实现插电旁路直供，并同步更新 `AppleSmartBattery` 充电状态）；
  - 支持 root 权限 `baldur-input-suspend`；
  - 拔电、驱动卸载或关机时自动恢复默认充电电流上限。
- **`baldurMode` 启用标准 UCSI PPM 观测 (`BaldurPower`)**：允许 `SM8750_CONTRACT_OWNER` (`0x800b`) 在 `baldurMode` 下初始化并刷新 UCSI 连接器状态、`SourcePDOs`、`ActiveRDO` 与合约电压/电流（默认开启，可用 `baldur-ucsi=0` 关闭或 `baldur-ucsi-connector=1|2` 指定端口）。如部分 PD 充电器在 UCSI 初始化后仍停留在 5V/3A，可通过新暴露的 `SourcePDOs` / `ActiveRDO` 遥测继续排查。

### 社区工具与文档（PR #2）
- **Wi-Fi AWDL 修复升级至 v1.1 (`tools/baldur-wifi-awdl-fix.sh`, `tools/baldur-wifi-awdl-smart.sh`)**：保持 `awdl0 down` 时默认开启 `machdep.sm8750_wifi_ps=1` 兼顾满速与待机省电，并新增动态共存守护脚本。
- **UEFI 图形双系统启动菜单 & 脱离电脑冷启动 USB-C OTG 修复 (`tools/baldur-boot-gui/`)**：新增 `BaldurBootGui.efi`（已改为通用 Android 文案）与 KernelSU `tries=1` 自动预置模块。
- **三档电源/刷新率联动与压测套件 (`tools/baldur-power-policy/`)**：插电 165 Hz / 离电 120 Hz / 低电量锁频联动及 CPU/GPU 压测工具。
- **TCC 授权避坑与 Status Trio 硬件功耗遥测补丁 (`tools/baldur-tcc-statustrio/`)**：提供无密码弹窗 TCC 授权脚本（已加固 SQL 转义）及 Status Trio 功耗遥测补丁。

### 刷机说明（12 GB / 16 GB 双内存版本）
- 只需更新 `macos_esp`（`boot_b` UEFI 与 v0.2.5 相同，附件仅供首次安装）：16 GB 机型刷入 `baldur-macos-esp-16gb.img.gz`，12 GB 机型刷入 `baldur-macos-esp-12gb.img.gz`，严禁混刷。

## [v0.2.8] - 2026-12-25

> 修复 v0.2.7 的 USB OTG 失效。已在 16 GB 机型上确认可正常开机、OTG 可用；12 GB 镜像使用相同的内核与组件，尚未实机启动。microSD 读卡仍待实机验证。

### 修复
- **USB OTG 失效 (`pack-baldur-esp.py`)**：默认不再启用手电 (`Sm8750Torch`) 与摄像头 (`Sm8750Camera`) 驱动，关闭后 OTG 恢复正常。具体是哪一个驱动、因何影响 USB 尚未查明。

### 变更
- **手电与摄像头默认关闭**：驱动与命令行工具仍随镜像提供，但不会启动，两项功能均不可用。自行打包时可用 `--with torch` / `--with camera` 开启（可能再次导致 OTG 失效）。
- `--without` 现在只接受 `sdhc`。
- microSD（只读）保持默认开启。内核、GPU 组件与 TrustCache 与 v0.2.7 完全相同。

### 已知问题
- **SketchUp 2026 部分画面发黑**：使用新图形引擎 (Metal) 时有着色器转换失败，正在排查。

### 刷机说明（12 GB / 16 GB 双内存版本）
- 只需更新 `macos_esp`（`boot_b` UEFI 与 v0.2.5 相同，附件仅供首次安装）：16 GB 机型刷入 `baldur-macos-esp-16gb.img.gz`，12 GB 机型刷入 `baldur-macos-esp-12gb.img.gz`，严禁混刷。
- 正在使用 v0.2.7 safe 镜像的用户可直接升级；与 safe 版相比，本版多启用了 microSD。

## [v0.2.7] - 2026-12-25

> **已知问题：本版标准镜像会导致 USB OTG 失效，请使用 v0.2.8。**
>
> 修复 v0.2.6 无法启动的问题。已在 16 GB 机型上确认可正常开机；12 GB 镜像使用相同的内核与组件，尚未实机启动。手电、摄像头与 microSD 的实际功能仍待实机验证。

### 修复
- **v0.2.6 启动约 0.6 秒后内核崩溃 (`Sm8750Torch`)**：手电驱动在关中断的 SPMI 事务中首次映射寄存器页，触发内存分配断言。现在进入事务前先完成映射，并新增可重现该问题的宿主测试。
- **打开摄像头时的同类崩溃 (`Sm8750Camera`)**：与手电共用同一段 SPMI 代码，一并修复。
- **摄像头与 microSD 找不到电源 (`board.toml`)**：RPMh 电源名误用旧平台的 `ldob9` 格式，现改为本机的 `L9B_E0` 格式。
- **microSD 中断 (`Sm8750Sdhc`)**：改为在控制器时钟开启后才接入，避免时钟关闭时访问寄存器。

### 工具
- `pack-baldur-esp.py` 新增 `--without torch|camera|sdhc`（可重复），用于打包关闭指定驱动的镜像。

### 刷机说明（12 GB / 16 GB 双内存版本）
- 只需更新 `macos_esp`（`boot_b` UEFI 与 v0.2.5 相同，附件仅供首次安装）：16 GB 机型刷入 `baldur-macos-esp-16gb.img.gz`，12 GB 机型刷入 `baldur-macos-esp-12gb.img.gz`，严禁混刷。
- 从 v0.2.5 升级的用户请同时查看 [v0.2.6 的更新内容](https://github.com/MiaM1ku/Y700-5th-Gen-macOS/blob/main/CHANGELOG.md)，这些改动首次随可启动的版本提供。

## [v0.2.6] - 2026-12-25

> **请勿刷入：本版启动时会内核崩溃，请使用 v0.2.7。**
>
> 本版改动通过了宿主测试与镜像打包校验，**尚未完成实机验证**。启动异常时重启即回退 Android，刷回 v0.2.5 的 ESP 即可恢复。

### 待实机验证
- **每台设备独立的 Wi-Fi / 蓝牙地址 (`BaldurUnitSeed.h`)**：此前所有设备共用镜像内置的 `02:50:49:41:4e:01/02`，同一局域网内会冲突。现由 `macos` 分区的随机 GUID 派生本地管理地址，重刷 ESP 与系统盘后保持不变，重新分区后才会改变。升级后路由器会把平板识别为新设备，蓝牙外设可能需要重新配对。
- **放宽 CPU 温控 (`Sm8750Thermal`)**：原默认表照搬安卓日常档，主板温度 43 °C 即限制到 2.0 / 2.9 GHz、45 °C 限制到 1.0 / 1.75 GHz，持续负载会很快降频。新默认档为结温 90 °C、主板 48 °C 起逐级降频；`kern.baldur_cpu.thermal_profile` 可切换 `1`（性能，95 °C / 52 °C）与 `2`（安静，即原默认表）。105 °C 降到最低频与 118 / 122 °C 关机保护不变，降频后的恢复速度由 500 ms 每档提高到 200 ms 每档。
- **画面撕裂修复 (`NativeGopDisplay` + `Sm8750Dp`)**：画面直接写入面板正在扫描的帧缓冲，更新与扫描交错时会撕裂。现读取 INTF 行计数，只写入扫描线已经过的行。`machdep.native_gop_display_beam=0` 可临时关闭对比。
- **待机功耗**：默认开启 Wi-Fi 省电（`sm8750-wifi-ps=1`，可用 `machdep.sm8750_wifi_ps` 切换）；未接 USB 设备时次级中断轮询由 20 ms 放宽到 100 ms。`pack-baldur-esp.py --gpu-ifpc` 可打包开启 GPU 帧间断电的测试镜像。
- **横屏开机卡在加载 (`sm8750-rotated`)**：登录未完成或屏幕休眠时若平板处于横屏，旋屏守护进程会每 1 ms 重试一次并持续请求 WindowServer（宿主复现：10 秒约 9400 次，竖屏为 1 次）。现改为 500 ms 重试；登录完成 3 秒后才开始自动旋转，且首次旋转不加黑场过渡。
- **系统盘大小与 ESP 不一致时卡进度条 (`NativeRamBlock`)**：ESP 固定记录 128 GiB，若 `macos` 分区内的系统盘按其他大小制作，内核会拒绝挂载。现改为以分区内 `SHNGDATA` 头记录的大小为准（校验头部 CRC、种子摘要与分区容量后采用），同一份 ESP 可用于不同大小的系统盘。分区小于系统盘所需空间时仍无法启动，`baldur-partition.sh` 现会直接拒绝小于 129 GiB 的设置。
- **移除附加音量条 (`baldur-osk`)**：原生音量指示显示正常，去掉重复的顶部音量条。同时移除其改写系统音量的逻辑：它从固定的 50% 起算，会覆盖原生调节的结果。动态音量键换向保留。
- **电源键只开关屏幕 (`BaldurButtons` + `baldur-osk`)**：此前短按直接整机休眠，且启动参数残留测试用的 `sm8750-sleep-max=15`，休眠 15 秒后会自行亮屏。现在按一下立即熄屏、再按一下立即亮屏，熄屏期间 macOS 继续运行；熄屏满 5 分钟且没有应用要求保持唤醒（播放、下载等）时才进入 S2idle。已移除 15 秒自动唤醒，并在休眠中每 500 ms 兜底读取一次电源键（按住即可唤醒）。
- **锁屏界面虚拟键盘丢失 (`baldur-osk`)**：系统锁屏会隐藏用户会话的所有窗口，仅提高窗口层级无效，现将键盘放入锁屏之上的 SkyLight 空间；同时修复触控锁屏与系统锁屏叠加时键盘被禁止弹出、息屏时淡入动画中断导致键盘透明的问题。
- **CPU 瞬时热点不再长时间压频 (`Sm8750Thermal`)**：实机日志中结温 56 °C 时大核上限仍只有 2438 MHz，原因是单个传感器的一次尖峰会让上限骤降十余档，再逐档缓慢恢复。现在低于 100 °C 时每 100 ms 最多降 2 档，并按温度余量每 200 ms 恢复 1 / 2 / 4 档；100 °C 以上立即降频、105 °C 降到最低频与关机保护不变。
- **闪光灯 / 手电 (`Sm8750Torch`)**：适配 PMH0101 闪光灯模块（SPMI Bus 0 `0x1ee`，通道 1+4，最大 500 mA）与 SPMI v8；写入前校验 `owner == 0` 并通过写通道只读比对 `TYPE/SUBTYPE`。`sudo /opt/baldur/bin/baldur-torch on [mA [秒]] | off | toggle | status`，启动参数 `baldur-torch=2`。
- **前后摄像头 (`Sm8750Camera`)**：新增 SM8850 CAMSS 实时取流：后摄 S5KJNS（CCI0 / CSIPHY3）与前摄 GC08A8（CCI2 / CSIPHY2），RAW10 经 CSID-lite + TFE-lite 写入受 SMMU 限定的双缓冲，内核 2×2 同色合并后输出 2040×1536 / 1632×1224 @ 30 fps，并注册为系统摄像头「Front Camera」「Back Camera」。启动参数 `baldur-camera=1`；诊断命令 `sudo /opt/baldur/bin/baldur-camera --probe`。后摄暂为固定焦点，两个摄像头不能同时使用，竖屏下画面方向不正确。
- **microSD 读卡器，只读 (`Sm8750Sdhc`)**：新增 SDHC2 驱动，支持 SDSC / SDHC / SDXC 卡的热插拔、弹出与休眠后恢复，1.8 V 信号下以 100 MHz 运行（理论约 50 MB/s）。本版本不会向卡写入任何数据；exFAT / FAT32 能否挂载待实机确认。去掉启动参数 `baldur-sdhc=1` 可关闭。
- **诊断**：新增 `skin-limited-ms` / `junction-limited-ms` / `quiet-max-mC`，用于区分温控降频与调速器未升频。

### 刷机说明（12 GB / 16 GB 双内存版本）
- 只需更新 `macos_esp`（`boot_b` UEFI 与 v0.2.5 相同，附件仅供首次安装）：16 GB 机型刷入 `baldur-macos-esp-16gb.img.gz`，12 GB 机型刷入 `baldur-macos-esp-12gb.img.gz`，严禁混刷。

## [v0.2.5] - 2026-12-24

### 已实机验证的新增功能与修复
- **OpenGL-over-Metal 3D 硬件加速 (`Sm8750Gpu` + `BaldurMetalGL.bundle`)**：
  - 在 `AGXAccelerator` 中实现苹果 `IOGPUSurfaceMTL`（`type=0x20`，selector `0..18`）与轻量级 GL Surface Broker（`type=0`，`Query`/`Attach`/`Present`/`Unreg` + `IOSurface` 锁定刷新 seed），打通 OpenGL 渲染缓冲与 `WindowServer` 的零拷贝共享，零 GPU SMMU 额外开销；
  - 在 `BaldurMetalGL.bundle` 中新增 5 阶段实时 `llvm::Module` AIR 元数据清洗器（对照 `NativeAdrenoMetal` 提取完整白名单：剥离 `!gld.plugin_info`、将 `!air.language_version` 规范化为 `Metal 2.4.0`、过滤 `!air.compile_options` 中的 `air.compile.native_double_disable` 与 `!llvm.module.flags` 未知项）并补齐 `NBRenderPipelineReflection` / `NBComputePipelineReflection` / `NBArgument` 的 `performanceStatistics` 等全部 `createMapping` 所需 SPI；
  - 实机验证 **CorelDRAW 2026 3D 视口在 Adreno 840v2 上正常硬件渲染、零崩溃**。
- **USB-C DP / HDMI 外接显示与热插拔 (`Sm8750Dp` + `NativeGopDisplay`)**：
  - 对照 SM8850 原厂 `msm_drm.ko` / `phy-qcom-qmp-combo.ko` / `dispcc-canoe.ko` 修复拔出重插链路的 5 处硬件状态机问题：带电 `LINK` 时钟下触发 `DP_AHB + kAhbSwReset`、按原厂顺序复位 `DP_COM_SW_RESET` 与 `POWER_DOWN`、关 CBCR 前先将 `LINK`/`PIXEL0` RCG 停泊回 TCXO、拔出与重训前归零 QMP `TXA`/`TXB` 驱动并配置 `DP_PHY + 0xc8`、补齐 `DPCD 0x600 = D0` 唤醒与 `TPS4 → TPS3 → TPS2` EQ 回退；
  - 修复 `NativeGopDisplay` 外接屏断开时排空残留 swap 队列与重连时即时恢复 VBL；
  - 实机验证 **3440×1440 / 1920×1080@120Hz 完整无撕裂输出** 以及 **拔出 → 重插一次锁相热插拔恢复**。
- **隐私与安全性「仍要打开」授权修复 (`KeyStoreStandIn` / `ARMPlatformStandIn`)**：
  - 修复 `acmAddPasscodeValidated2()` 未设置 `ACMCredential` 头部 `+12` 偏移 `SUID` 导致被 `AppleCredentialManager::_findValidCredential` 以 `SUID=0 != credSetSUID=501` 拒绝的问题，对齐苹果 `Util_AllocCredential` 设为 `kAcmSuidAny (0xffffffff)`；
  - 实机验证「隐私与安全性 → 仍要打开」输入一次登录密码即可直接放行。
- **Android 端无损自动分区脚本 (`tools/baldur-partition.sh`)**：
  - 新增纯 POSIX/Android `mksh` 自动分区脚本（直接调用系统自带 `sgdisk`，支持原厂 ZUI 与 ColorOS 17、256G/512G 双容量，默认干跑 + GPT 自动备份 + `--revert` 回滚），默认分配 129 GiB `macos` 分区。

### 刷机说明（12 GB / 16 GB 双内存版本）
- 本版仅更新 `macos_esp` 镜像（`boot_b` UEFI 沿用 `v0.2.4` 同版）：16 GB 机型刷入 `baldur-macos-esp-16gb.img.gz`，12 GB 机型刷入 `baldur-macos-esp-12gb.img.gz`，严禁混刷。

## [v0.2.4] - 2026-12-23

### 已实机验证的新增功能与修复
- **CPU 全频动态调频与温控 (`Sm8750Thermal`)**：
  - 适配 SM8850 PDP SCMI `0x13`（6×Perf 最高 3.63 GHz / 2×Prime 最高 4.61 GHz）、7 组 55 路 TSENS-v2 传感器与 PMK8850 ADC5-Gen4 温控护栏；
  - `7-Zip (7zz b)` 全频实测单核 **7,492 MIPS（@ 4.39 GHz）** / 多核 **42,452 MIPS（@ 3.68 GHz）**。
- **Adreno 840v2 硬件 Metal 与动态 DCVS (`BaldurGpu`)**：
  - 实机验证 QFPROM 速度档位（18 OPP，最高 1200 MHz）、20.83 GB/s DDR 带宽、硬件 IO 一致性、动态 DCVS 与 TSENS5 85 °C 温控保护，桌面 165Hz 零故障。
- **内置双扬声器与麦克风 (`BaldurAudio`，`baldur-audio=3`)**：
  - 实机验证 2× AW88461 功放（`i2c4 0x34/0x37`，运行期加载本机提取的 `aw882xx_acf.bin`）与 WCD9395 SoundWire 麦克风均已接入 macOS 默认内置音频设备。
- **Iris VPU 4.0 视频硬解 (`Sm8750Video`，`baldur-video=6 baldur-video-vt=1`)**：
  - 实机验证 TrustZone PAS 9 固件加载（需从本机提取 `vpu40_2v.mbn`）、4 路 SMMU `CB77` 零故障与 **4K 10-bit HEVC（3840×2160）** VideoToolbox 硬件解码。
- **离线开机硬件时钟 (`sm8750-rtc=1`) 与 PSCI `ret` 空闲省电 (`baldur-cpuidle=1`)**：
  - 实机验证 PMK8850 RTC + SDAM2 (`0xbc`) 离线开机自动恢复准确时间（`boot_set=1`），并在联网后通过 4 重 XPU 安全门控回写偏移；
  - 实机验证 8 核 PSCI `ret` 运行期 cpuidle（搭配 USB OTG 动态 WFI 保护，零拒绝）。
- **多档原生刷新率与 Liquid Glass 控制中心 (`NativeGopDisplay` + `baldur-osk`)**：
  - 系统设置支持 **60 / 90 / 120 / 165Hz** 刷新率切换（默认 165Hz）；
  - 升级 `baldur-osk` Liquid Glass 控制中心（新增触屏拖动与鼠标滚轮平滑滚动、紧凑布局）、旋转 HUD、内核级动态音量键、外接 USB/蓝牙键盘自动隐藏 OSK，以及直接重启并依赖 `tries=1` 回退 Android 的快捷按钮（空闲 CPU 占用 0%）。
- **12 GB / 16 GB 双内存版本 UEFI 与 ESP 支持**：
  - `tools/pack-baldur-esp.py` 新增 `--ram-gb {12,16}`，同步构建 16 GB（12.75 GiB 窗口）与 12 GB（8.75 GiB 窗口）两套匹配固件与 `macos_esp` 镜像（请按机型内存容量对应刷入，切勿混刷）。
- **文档与 CI 改进**：
  - 刷机与分区文档改为推荐 **紫罗兰工具箱（Violet Toolbox）** / **LTBox** 图形化 9008 分区（移除手动 LBA 计算），新增 Windows 一键 AI 辅助装机提示词（`docs/AI_WINDOWS_INSTALL_PROMPT.md`）；
  - 新增 Dortania KDK `25F84` 头文件校验工作流、自托管构建工作流，并修复 Release 工作流仅发布当前版本更新日志（且不再覆盖 UEFI/ESP `SHA256SUMS.txt`）。

### 实验性适配 / 持续实机验证中
- **OpenGL-over-Metal (`BaldurMetalGL.bundle`)**：修复 MTLB v2.7 容器偏移、`NS_RETURNS_RETAINED` 所有权与 `NativeAdrenoMetal` 运行期 SPI 桩函数，持续验证 CorelDRAW 等 OpenGL 3D 应用。
- **USB-C DP / HDMI 外接显示 (`Sm8750Dp` + `NativeGopDisplay`)**：已打通 FSA4480 SBU、DP0 AUX 与 256B EDID 读取；本版修复 DPU 13.0 `INTF_MUX`（`0x000f0002`）、`INTF_CONFIG2` 与 MDSS SMMU 32 MiB 边界探测/自愈，继续验证外接完整输出。
- **隐私与安全性授权 (`KeyStoreStandIn` ACM SecureToken)**：启用 `baldur` 账户 SecureToken 并在内核接入 `AppleCredentialManager` 密码校验，继续实机验证「仍要打开」授权流程。
- **S2idle 休眠**：默认开启（`baldur-s2idle=1 baldur-buttons-sleep=1`），短按电源键休眠/唤醒。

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
