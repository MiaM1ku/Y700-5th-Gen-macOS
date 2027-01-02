# 更新日志 (Changelog)

## [v0.3.9] - 2027-01-02

> `v0.3.9` 合入 **11 项经审查与验证的 PR（`#100` / `#101` / `#102` / `#105` / `#106` / `#107` / `#108` / `#110` / `#115` / `#116` / `#117`）**，覆盖 **SM8850 `s2idle` 深度休眠全套硬件修复（PCIe0 复位/状态管理器、UFS SM8850 参考时钟、唤醒重投 `cx.lvl` NOM、LLCC `ISLAND1` 修正与移除 SoCCP 休眠总线投票）、GPU `AppleARMIODevice`/`sgx` 契约修复（UE4 游戏兼容）、电源键唤醒死锁修复、以及 Adreno 840 NativeMetal Wave 1–3 性能与容量优化（`0024`–`0036`）**；同时同步合并上游 **`liouly/TouchKeys v1.10.0`** 并彻底修复 **TouchKeys 在原生锁屏与 LoginWindow 下无法显示、触控点不动/错位及连击吞键等解锁问题**。全量宿主机检查、ASan/UBSan 单元测试与 `xnu-kit` 新增内核/驱动单测已通过，已重编并签名 `kernelcollection.bin`、`NMAdrenoMetal.bundle`（`tag=e59c2d13c91e`，0 个残余 `x30` PAC 分支）与 `baldur-osk`，刷新 `baldur.trustcache`（13 Mach-Os）与 Project APFS，重新打包 12 / 16 / 24 GB 三版本 ESP 镜像。日常更新仅需通过 `baldur-arm-once.sh` 更新 `macos_esp`（启动异常重启即自动回退 Android）。

### TouchKeys 升级至 v1.10.0 与锁屏解锁彻底修复
- **同步上游 `liouly/TouchKeys v1.10.0`（`edec9c3`，`tools/baldur-osk/touchkeys/`）**：
  - 合入 **单键语音模式（`VoiceOnly.h`）**、**数字行（`numberRow`）**、**可选语音 AI 纠错与本地个人词库（`ModelClient.h` / `ModelSettings.h` / `VoiceMemory.h`）**、**跟随系统输入法模式（`SystemKeys.h`）** 与拼音自学习落盘，同时完整保留 Baldur 按需下载语音模型检测、长按菜单设置入口、`BaldurHaptics` 震动反馈与零 TCC 硬件 HID 注入；同步更新 `.github/workflows/build-baldur.yml` 与 `docs/BUILD_FROM_SOURCE.md` 链接参数（`-framework Security -lcurl`）。
- **彻底修复 TouchKeys 无法正常用于解锁原生锁屏与 LoginWindow（`BaldurKeys.m`、`BaldurGlassCommon.h`、`BaldurOskCore.h`、`BaldurOskAXFocus.h`、`baldur-osk.m`、`baldur_osk_core_test.c`）**：
  - **LoginWindow（`uid=0`）可见性修复**：为 `KeysPanel` 补齐 `canBecomeVisibleWithoutLogin = YES`、`floatingPanel = YES`、`becomesKeyOnlyIfNeeded = YES`，并在 `makePanel()` 刷新 `gSecret = gSystem.secret()`，修复重启后登录界面键盘完全不可见的问题。
  - **原生 10 指直触（`NSTouchTypeMaskDirect`）与坐标修复**：在 `KeysView` 实现 AppKit 原生 10 指直触追踪（零额外 TCC 依赖、支持快速轻触合并事件补发与 `[CATransaction flush]`），并移除 `mouse:` 中的 50 ms `dispatch_after`、`NSEvent.pressedMouseButtons` 门控与陈旧的 `NSEvent.mouseLocation`（改用 `convertPointToScreen:event.locationInWindow` 并屏蔽 250 ms 内直触合成的伪鼠标事件），彻底修复锁屏下点不动、坐标错位、50 ms 内连击吞字及长按/拖动失效问题。
  - **锁屏空间与生命周期修复**：锁屏切出触发 `NSWorkspaceSessionDidResignActiveNotification` 时不再隐藏 TouchKeys；修正 `baldurShowAboveLockScreen()` 的 64-bit `SLSSpaceID` ABI 并在每次锁屏循环重新置顶 `SLSSpaceSetAbsoluteLevel(400)` 与 `SLSShowSpaces`，在 `raisePanelsAboveLockScreen` 同步提升 `gPanel`；`baldurLocked()` 实时回退检查 `baldurIsSystemScreenLocked()` 消除通知延迟窗口。
  - **零 TCC 硬件 HID 连续输入加固**：将 `BaldurHidKbd` 改为串行主队列 FIFO 队列（14 ms 按下 + 6 ms 释放间隔 + `kIOReturnNotOpen` 自动重开重试），修复密码中连续相同字符（如 `aa`、`11`）被 `IOHIDKeyboard` 吞键及多线程竞态问题。
  - **锁屏守卫与手动收起协调**：在 `BaldurOskGuards` / `BaldurOskFocusPolicy` 新增 `nativeLockManualOnly` 与 `nativeLockDismissed`，修复 PR `#96` 手动召唤模式被 `pollTextFocus` 强行弹开以及锁屏上无法手动收起键盘的问题，并补齐 `baldur_osk_core_test.c` 回归单测。

### SM8850 深度休眠（s2idle）硬件修复系列（PR `#100` / `#101` / `#105` / `#106` / `#107` / `#115`）
- **Wi-Fi PCIe0 休眠下电复位与状态管理器覆写（PR `#100` / `#101`，`Sm8750Wifi`）**：
  - 在 `pciePowerDown` 停掉 `pipe` / `phy_aux` 时钟后执行 2 ms `GCC_PCIE_0_BCR` 复位（释放 `gcc_ddrss_pcie_sf_qtb_clk` 内存侧请求）并置位 `PARF_PHY_CTRL.PHY_TEST_PWR_DOWN`；初始化阶段在确认 RSCC 时钟就绪后覆写 SM8850 PCIe State Manager（`0x01d08040` / `0x01d08048`），解除阻塞整片进入 `aosd` 的挂起条件。
- **UFS 参考时钟与唤醒 `cx.lvl` NOM 恢复（PR `#105` / `#106`，`NativeUfs` / XNU RPMh）**：
  - 将 UFS TCSR 参考时钟开关地址由旧 SM8750 地址 `0x0f205008` 修正为 SM8850 地址 `0x01fd5054`；每次深度休眠唤醒后重新在 RPMh 为存储投票 `cx.lvl` NOM（`256`）并修正 SoCCP proxy 释放目标。
- **LLCC `ISLAND1` SM8850 参数修正与移除 SoCCP 休眠总线投票（PR `#107` / `#115`，XNU `s2idle` / `Sm8750Adsp`）**：
  - 将 `baldur-sm8850-s2idle.patch` 中误用的 `eliza_data` 参数修正为 SM8850（`kaanapali`）真实 `LLCC_ISLAND1` 配置（`res_ways=0`、`bonus_ways=0x7fffffff`、`max_cap=7936 KiB`、`MRU0`/`ALLOC3`）；移除 SM8850 上永远无法打开的 SoCCP 休眠总线门控投票，释放休眠期内存总线投票。

### GPU、NativeMetal Wave 1–3 与电源键修复（PR `#102` / `#108` / `#110` / `#116` / `#117`）
- **GPU `AppleARMIODevice` + `sgx` 设备类型发布（PR `#102`，`BaldurAgxAccelerator.cpp`、`Sm8750Gpu.json`）**：
  - 让 `NativeAdrenoGpuPublished` 继承自 `ARMPlatformStandIn` 的 `AppleARMIODevice` 并设置 `device_type = "sgx\0"`，修复 UE4（如鸣潮等）通过 `IOServiceMatching("AppleARMIODevice")` 枚举 GPU 失败崩溃的问题。
- **电源键唤醒死锁修复与背光重试（PR `#110`，`BaldurButtons`、`ScreenKey.h`）**：
  - 修复 WindowServer 灭屏（`display_ == 0`）后按电源键置位 `lit_` 却未唤醒显示宿主导致的唤醒死锁，新增 `1200 ms` 唤醒确认自愈超时、时间戳下溢保护、`IOPMrootDomain::requestUserActive()` 唤醒请求及 `BaldurBacklightDisplay(1)` 瞬态重试。
- **Adreno 840 NativeMetal Wave 1–3 优化（PR `#108` / `#116` / `#117`，`patches/nativemetal/0024`–`0036`）**：
  - **Wave 1（`0024`–`0027`）**：结构化 AIR DAG/switch CFG 发射、只读 SSBO preamble 提升、动态扩容 OQ scratch BO（1 MiB 默认 / 4 MiB 上限 + O(1) 槽位查找 + GMEM 溢出回退 SYSMEM，同步规范化 `0026` 的 GNU `patch` hunk 行号头）、多层渲染通道 SYSMEM 回退与全层清除。
  - **Wave 2（`0028`–`0031`）**：Adreno 840 计算着色器 `THREAD128` 双 wave 调度、计算 UAV-disjoint 只读 SSBO preamble 提升与 A8XX 未绑定 UBO 槽 SMMU 零地址修复、零绘制持久化 pass 直走 SYSMEM 与非 WindowServer 纹理池扩容（192 MiB / 256 / 10s）、OQ 结束屏障模式支持。
  - **Wave 3（`0032`–`0036`）**：A840 FS W64 占用率无 spill 重试、CS→CS 轻量屏障与 UAV/UBWC 脏追踪、LRZ stencil-tag 与精确 MRT 掩码评估、高 MRT（≥ 5）持久化 pass 直走 SYSMEM、8 槽异步 profiler 环与 OQ mode 2 默认启用（保留各环境变量即时回退开关）。

### 镜像与验证
- 重编并签名 `kernelcollection.bin`（`sha256=c67774c4...`）、`NMAdrenoMetal.bundle`（`sha256=148177b1...`，`tag=e59c2d13c91e`）与 `baldur-osk`（`sha256=a0d48766...`），刷新 `baldur.trustcache`（13 Mach-Os）与 Project APFS，重新打包 `12 / 16 / 24 GB` 三版本 `baldur-macos-esp-*.img.gz` 并更新 `SHA256SUMS.txt`。

## [v0.3.8] - 2027-01-02

> `v0.3.8` 修复 **外接 DisplayPort `stage 3`（`mode 0 format 1 failed at stage 3`, `stm=6 s6=0x20 q=1`）无画面与 quarantine 问题**，对齐 SM8850（DPU 13.0）原厂 `msm_drm.ko` 的 `MDP_DP_PHY_INTF_SEL`、`CTL_PERIPH_FLUSH` 与 `VBIF_XIN_HALT_CTRL1` 硬件寄存器契约，并补全 `activeScanoutValid()` 细分诊断位。全量宿主机 ASan/UBSan 单元测试与 `check-repo.sh` 已通过，已重编 `kernelcollection.bin` 并重打 12 / 16 / 24 GB 三版本 ESP 镜像。日常更新仅需通过 `baldur-arm-once.sh` 更新 `macos_esp`（启动异常重启即自动回退 Android）。

### 外接 DisplayPort Stage 3 硬件契约修复（#80 后续）
- **修复 SM8850 DPU 13.0 实机 `routeAvailable()` / `disableDpu13Scanout()` 误判导致 `stm=6 s6=0x20 q=1`（`DpHw.h`、`BaldurDpScanout.h`、`BaldurDpEngine.h`、`Sm8750Dp.cpp`、`baldur_dp_host.cpp`）**：
  - **允许 `MDP_DP_PHY_INTF_SEL`（`+0x460`）为 `0`**：SM8850（DPU 13.0 / Kaanapali）固定由 INTF0 连接 DP0，原厂 `msm_drm.ko` 未使用 `+0x460`（实机 `BaldurDpSurvey` 恒为 `dp_sel=0x0`）；`routeAvailable()` 此前在 `owned != nullptr` 时强制要求回读 `0x41`，导致 stage 3 `activeScanoutValid()` 与回滚 `disableDpu13Scanout()` 同步失败并留下 `BaldurDpDpuActive=Yes` 与 `q=1`，现仅拒绝非零冲突路由。
  - **移除未启用 SDE Peripheral Flush 时的 `CTL_PERIPH_FLUSH` / `CTL_FLUSH` bit 30**：`DP_MAINLINK_CTRL` 明确清零 `kMainlinkFlushSdePeriph`（`dp=ml:2000001`），与原厂 `sde_encoder_phys_vid_enable` 及 Linux `msm_dp_needs_periph_flush()` 对齐，在 `enableDpu13Scanout()` 与 `disableDpu13Scanout()` 中不再置位 `kCtlPeriphFlush` / `CTL_FLUSH` bit 30，避免 bit 30 滞留阻塞 `CTL1_FLUSH` 清零检查。
  - **修正 `VBIF_XIN_HALT_CTRL1`（`+0x204`）Halt ACK 位偏移为 `[31:16]`**：对齐原厂 `sde_hw_get_xin_halt_status`（`>> 16`）与 Linux `dpu_hw_vbif.c`，定义 `kVbifXinHaltAckShift = 16u`，修复 `routeAvailable()` 误将低 16 位状态当 Halt ACK 以及 RGB10 `releaseExperimentalXins()` / `haltAndRelease()` 必然超时触发 quarantine 的问题。
  - **细分诊断与回归测试**：在 `BaldurDpDetail` 与 `setMode rejected` 日志新增 `asv=0x%x/r:0x%x/l:0x%x` 子位掩码；在 `baldur_dp_host.cpp` 新增 `testSm8850Dpu13Stage3HardwareQuirks()` 回归测试，覆盖上述三项 SM8850 硬件特征下的 RGB10 提交、RGB10 → RGB8 切换与干净拔线。

## [v0.3.7] - 2027-01-02

> `v0.3.7` 修复 **息屏与过夜充电停滞、充电限制写入 `0 uA` 导致充电芯片锁死及 `s2idle` 唤醒状态漏刷新** 问题，为 `baldur-osk` **嵌入 `Info.plist`、预授用户级麦克风 TCC 权限并新增 TouchKeys 虚拟键盘设置面板**，同时合入 **7 项 PR（`#88` / `#89` / `#90` / `#96` / `#97` / `#98` / `#99`）**，覆盖 **UFS Auto-Hibern8 异常恢复、OSK 文本焦点事件追踪与锁屏唤醒修复、横竖屏保留 HiDPI 缩放与刷新率、睡眠关闭无线模块并在唤醒后自动重连、以及 Adreno 840 Mesa IR3 计算占用率优化**。全量 53 项宿主机 ASan/UBSan 单元测试、`baldur_standard_charge`、`ufs-reset` 与 `check-repo.sh` 已通过，并已重编更新内核、`sm8750-rotated`、`baldur-osk`、`NMAdrenoMetal.bundle` 及 12 / 16 / 24 GB 三版本 ESP 镜像。日常更新仅需通过 `baldur-arm-once.sh` 更新 `macos_esp`（启动异常重启即自动回退 Android）。

### 息屏充电与休眠唤醒修复
- **`BaldurPower` 与 `BaldurStandardCharge`（`xnu-kit/drivers/soc/power/BaldurPower.cpp`、`BaldurStandardCharge.h`、`tests/baldur_standard_charge.cpp`）**：
  - 充电限制保持阶段将 `BATT_CHG_CTRL_LIM` 目标值由 `0 uA` 调整为 `100 mA`（`kHoldFccUA = 100000`），避免 Lenovo TB-323FU（Kaanapali SoCCP）在 `0 uA` 下掉回 5 V 或锁死在「未充电」状态；若固件先前停留在 `FCC = 0 uA`，驱动自动恢复最大充电电流。
  - 接入外接电源且处于充电状态时，驱动持有 CPU 电源唤醒断言（IORegistry 属性 `ChargingKeepAwake`），阻止 `s2idle` 中断过夜充电；电池充满、达到充电上限、开启输入挂起或拔出电源后立即释放。
  - 在 `shutdownCallback` 中监听 `kIOMessageSystemHasPoweredOn`，每次 `s2idle` 唤醒均主动刷新 battmgr / UCSI 状态并解除被隔离的合约，避免因 `sm8750_pm` 回拨 `mach_absolute_time` 而漏检唤醒。
- **`baldur-osk` 息屏休眠与唤醒修复（`tools/baldur-osk/BaldurOskCore.h`、`baldur-osk.m`、`tests/baldur_osk_core_test.c`，含 PR `#97`）**：
  - 新增 `baldur_screen_off_sleep_action` 仲裁逻辑与 `baldurIsExternalPowerConnected` 检测；接入外接电源时不再强制调用 `IOPMSleepSystem` 进入 `s2idle`，息屏期间拔出电源后重置完整空闲等待时间再尝试休眠。
  - 合入 PR `#97`：用单调运行时间与代次计数管理息屏自动休眠截止时间（`BaldurScreenOffSleep`），进入系统休眠前取消未触发的 `displaysleepnow` 与过期休眠定时，修复长时间息屏后按电源键唤醒又立即黑屏的问题。
- **`baldur-power-policy` 息屏温控恢复（`tools/baldur-power-policy/src/power_policy.h`、`baldur_power_daemon.m`、`tests/test_power_policy.cpp`）**：
  - 息屏轮询循环新增 `baldurPowerShouldReleaseHotInputSuspendOnSleep` 检查；机身温度回落至恢复阈值、拔出外接电源或关闭高温停充阈值时及时解除 `baldur-input-suspend`，避免息屏后充电长期停留在挂起状态。
- **睡眠关闭无线模块并在唤醒后自动重连（PR `#98`，`tools/pack-baldur-esp.py`、`docs/POWER_POLICY_AND_BENCHMARK.md`）**：
  - 完整 ESP 镜像默认启用 `sm8750-wifi-sleepoff=2`（系统睡眠时关闭无线模块，唤醒后自动重连，打包时可用 `--without wifi-sleepoff` 关闭）。

### 虚拟键盘设置面板、焦点追踪与触控锁屏修复（含 PR `#89` / `#96`）
- **TouchKeys 设置面板与内置 `Info.plist` / 麦克风 TCC 预授权（`tools/baldur-osk/BaldurOskSettings.h`、`BaldurControlCenter.h`、`Info.plist`、`baldur-voice-model.sh`、`tools/build-baldur-project.py`）**：
  - 新增按需加载的 Liquid Glass 虚拟键盘与离线语音设置面板（关闭即销毁），可从下拉控制中心虚拟键盘行右侧按钮或键盘长按菜单打开，支持配置布局（26 键 / 九宫格 / English）、悬浮或底部停靠、缩放比例、自动弹出、外接键盘自动隐藏、语音开关、SenseVoice 模型状态及麦克风权限授权。
  - 编译 `baldur-osk` 时将 `Info.plist`（`CFBundleIdentifier = org.baldur.osk`、`NSMicrophoneUsageDescription`）嵌入 `__TEXT,__info_plist` 并绑定签名；`firstboot.sh`、`power-helper.sh` 与 `baldur-voice-model grant-mic` 同步预授 `kTCCServiceAccessibility`、`kTCCServicePostEvent` 及 macOS 27.3 `ProtectedSystem` 用户级 `kTCCServiceMicrophone` 权限。
- **事件驱动文本焦点追踪与手动关闭记忆（PR `#89`，`BaldurOskAXFocus.h`、`BaldurOskCore.h`、`baldur-osk.m`）**：
  - 改用事件驱动 AX 焦点监听替代高频轮询，记住用户对当前输入框的手动收起状态，并补齐唤醒 `_screenOff` 同步、悬浮面板焦点回退与终端快速路径。
- **修复 PIN / 手势触控锁屏唤醒时虚拟键盘短暂弹出（PR `#96`，`BaldurOskCore.h`、`baldur-osk.m`）**：
  - 新增 `baldur_native_keyboard_mode` 抑制无密码唤醒过渡期间的原生锁屏自动弹键，若系统密码界面持续存在满 1 秒再显示手动呼出按钮。

### 存储、旋屏与 GPU 渲染优化（PR `#88` / `#90` / `#99`）
- **UFS Auto-Hibern8 异常恢复加固（PR `#90`，`xnu-kit/drivers/soc/ufs/`）**：
  - 将意外 Auto-Hibern8 事件路由至统一恢复链路，加固瞬态错误、IRQ 锁唤醒与休眠恢复处理，补充完整故障注入与重置宿主机单测。
- **横竖屏切换保留当前 HiDPI 缩放与刷新率（PR `#99`，`sm8750-rotated.m`）**：
  - 旋转前记录当前显示模式的逻辑分辨率、像素尺寸与刷新率，旋转后优先匹配对应转置模式，保留用户在系统设置或其他工具中设定的缩放与刷新率。
- **Adreno 840 Mesa IR3 计算着色器寄存器占用优化（PR `#88`，`patches/nativemetal/mesa/0028-a840-compute-occupancy.patch`、`tools/baldur-power-policy/bench/baldur_gpu_bench.m`）**：
  - 引入不受限 A8xx 计算着色器双倍 wave 寄存器目标启发式，已重编并 4 KiB 签名 `NMAdrenoMetal.bundle`（`sha256=3210bae2...`，构建标记 `d66d8bd5d885`，0 个残余 `x30` PAC 分支）。

### 镜像与验证
- 重编并签名 `kernelcollection.bin`、`sm8750-rotated`、`baldur-osk` 与 `NMAdrenoMetal.bundle`，刷新 `baldur.trustcache`（13 Mach-Os）与 Project APFS，重新打包 `12 / 16 / 24 GB` 三版本 `baldur-macos-esp-*.img.gz` 并更新 `SHA256SUMS.txt`。

## [v0.3.6] - 2027-01-01

> `v0.3.6` 内置 **手写笔完整桥接服务（`baldur-pen-bridge` + `baldur-pen` CLI）**，开箱支持 **开机/唤醒自动开启 NT36536 主动笔扫描、4096 级压感与双轴倾角、四向旋屏差值对齐（不破坏 `BaldurAudio` 左右声道自动切换）、外接 DP 多屏内置屏锁定及 Lenovo Tab Pen Plus 蓝牙侧键三手势**，无需手动安装或弹窗授权。日常更新仅需通过 `baldur-arm-once.sh` 更新 `macos_esp`（启动异常重启即自动回退 Android）。

### 手写笔压感、倾角、旋屏与蓝牙侧键支持
- **新增 `baldur-pen-bridge` 守护服务（`tools/baldur-pen/`）**：
  - 通过 `IOHIDDeviceOpen(Seize)` 读取 `BaldurStylusHID` 原始 10 字节报告，以原生 `CGEvent` `kCGEventTabletProximity` / `kCGEventMouseSubtypeTabletPoint` 注入 **4096 级压感与双轴倾角**（无边记、Photoshop、Krita、Preview 均生效）；
  - **四向旋屏差值映射与多屏安全**：在落笔时读取内核 `baldur-touch-rotation` 并仅补齐与 `CGDisplayRotation` 的差值角度（`delta = (display - kernel) mod 360`），彻底避免双重旋转同时保留 `sm8750-rotated` 与 `BaldurAudio` 扬声器自动声道互换；通过 `CGDisplayIsBuiltin()` 锁定平板内置屏坐标，外接 DP 主屏时笔尖仍精准落在平板上；
  - **Lenovo Tab Pen Plus（`0x17ef:0x617f`）蓝牙侧键三手势**：支持单击右键（`right_click`）、双击撤销（`cmd_z`）、长按重做（`cmd_shift_z`，可改为 `eraser_toggle` / `middle_click` / `none`），断线与休眠后自动重连；默认配置位于 `/etc/baldur-pen.conf`（支持热加载及 `auto_enable_pen = 1/0` 开关）。
- **打包、TCC 预授权与单测（`tools/build-baldur-project.py`、`tools/run-baldur-host-tests.sh`、`.github/workflows/build-baldur.yml`、`docs/BUILD_FROM_SOURCE.md`）**：
  - 内置 `/opt/baldur/libexec/baldur-pen-bridge`、`/opt/baldur/bin/baldur-pen`（软链 `/usr/local/bin/baldur-pen`）、`/System/Library/LaunchDaemons/org.baldur.pen-bridge.plist` 与默认 `/etc/baldur-pen.conf`（不覆盖已有用户配置）；`firstboot.sh` 自动为 `baldur-pen-bridge` 预授 `kTCCServicePostEvent`、`kTCCServiceListenEvent`、`kTCCServiceAccessibility` 并拉起服务；
  - 补充 `pen_bridge_host.c` ASan/UBSan 宿主机单元测试，更新 `baldur.trustcache`（13 Mach-Os）并重打 12 / 16 / 24 GB 三版本 ESP 镜像。

## [v0.3.5] - 2027-01-01

> `v0.3.5` 将 `baldur-osk` 内置虚拟键盘引擎全面升级为 **`liouly/TouchKeys`（指间键盘）**，开箱支持 **九宫格拼音、26 键悬浮/停靠全键盘、English 布局、`libmecabra` 原生拼音候选、`BaldurHaptics` 震动反馈与内置 `sherpa-onnx` 离线语音引擎**（语音模型按需通过 `/opt/baldur/bin/baldur-voice-model install` 下载，ESP 仅增约 6 MB 保持 48 MB 轻量），同时完整保留 **PIN / 手势触控锁屏、下拉控制中心、悬浮触控板、重启回安卓及零 TCC 锁屏 HID 输入**。日常更新仅需通过 `baldur-arm-once.sh` 更新 `macos_esp`（启动异常重启即自动回退 Android）。

### 虚拟键盘引擎升级（TouchKeys）
- **集成 `liouly/TouchKeys` 键盘引擎至 `baldur-osk`（`tools/baldur-osk/touchkeys/`、`baldur-osk.m`、`BaldurControlCenter.h`）**：
  - 替换旧版 Liquid Glass 键面为 TouchKeys 的 **九宫格拼音**、**悬浮/底部停靠 26 键拼音** 与 **English** 布局，支持长按「中/英」切换布局与自动弹出、长按空格滑动光标、拖角缩放及 `BaldurHaptics` 触觉反馈；
  - 完整保留 `baldur-osk` 既有的 **PIN / 手势触控锁屏**、**下拉控制中心**（停靠/悬浮、自动弹出与外接键盘自动隐藏双向同步）、**悬浮触控板** 与 **重启到安卓** 能力；
  - LoginWindow（`uid=0`）、原生锁屏、安全密码框及无 `PostEvent` 权限时的 ASCII/功能键自动经 `BaldurHidKbd`（`0x1af4:0x4b42` 零 TCC 虚拟 HID 键盘）注入，原生锁屏解锁后自动调用 `baldurKeysRecreatePanel()` 重建桌面空间面板，防止滞留 SkyLight 锁屏空间。
- **内置 `sherpa-onnx` 离线语音引擎与按需模型管理（`tools/baldur-osk/baldur-voice-model.sh`）**：
  - 静态链接 `sherpa-onnx` v1.12.23（不打入 228 MB 模型以控制 ESP 体积在 ~48 MB），自动扫描 `~/Library/Application Support/org.baldur.osk/voice`、`/Library/Application Support/org.baldur.osk/voice` 及 `/Applications/TouchKeys.app/Contents/Resources`；
  - 未安装模型时自动隐藏底部语音区并在长按菜单提供引导入口；新增 `/opt/baldur/bin/baldur-voice-model`（`install` / `status` / `uninstall`，SHA-256 校验 SenseVoice int8 模型），下载后重新打开键盘即自动激活「按住说 → 预览划选修改 → 一键填入」离线语音输入。
- **TCC 预授权与构建链同步（`tools/build-baldur-project.py`、`.github/workflows/build-baldur.yml`、`docs/BUILD_FROM_SOURCE.md`、`baldur_osk_core_test.c`）**：
  - `firstboot.sh` 为 `/opt/baldur/libexec/baldur-osk` 同步预授 `kTCCServiceAccessibility` 与 `kTCCServicePostEvent`，开箱即支持中文拼音与跨应用输入；
  - 补充 TouchKeys 布局/语音区高度/旋转坐标 ASan+UBSan 单测，重编并签名 `baldur-osk`，同步刷新 `baldur.trustcache`（11 Mach-Os）与 12 / 16 / 24 GB 三版本 ESP 镜像。

## [v0.3.4] - 2027-01-01

> `v0.3.4` 彻底修复 **外接 DisplayPort `kPrepare` `why=smmu-walk-cfg` 无画面问题（#80）**，合入 **12 项社区与核心 PR**，涵盖 **NativeMetal 渲染修复（#77 / #81，重编签名 `NMAdrenoMetal.bundle`）**、**触控 PIN/手势锁屏息屏唤醒防失效（#92，重编 `baldur-osk`）**、**BaldurStatus HiDPI 刷新率切换修复（#93）**、**完整 ESP 沙盒视频解码插件与 TrustCache 打包修复（#79）**、**VideoVT / Wi-Fi 驱动稳定性修复（#84 / #85）**、**16 GB 默认 UEFI 防误重打包保护（#78）** 及 **诊断 / 基准 / 回归测试增强（#82 / #83 / #86 / #87）**。全量 52 项 ASan/UBSan 宿主机单元测试与 `check-repo.sh` 已通过；日常更新仅需通过 `baldur-arm-once.sh` 更新 `macos_esp`（启动异常重启即自动回退 Android）。

### 外接 DisplayPort 修复（#80）
- **修复 SM8850 apps-SMMU `CB_TCR2.PASize` 硬编码 40-bit 导致 `why=smmu-walk-cfg`（`BaldurDpSmmu.h`、`Sm8750Dp.cpp`、`dp_direct_smmu_host.cpp`）**：
  - SM8850 `apps-smmu@0x15000000` 的 `IDR2.OAS = 1`（36-bit），`BaldurDpSmmu` 原先硬编码写入 `PASize = 2`（40-bit），导致 `BaldurDpMapping::readWalk()` 因 `output (2) > maximumOutput (1)` 拒绝 `kPrepare`；
  - `BaldurDpSmmu::look()` 现读取并校验 `IDR2`（要求 S1TS、4 KiB 颗粒与 `OAS >= 1`），按 `IDR2.OAS` 动态生成并校验 `CB_TCR2`（SM8850 为 `0x38001`）与页表/表面物理地址上限，在 `BaldurDpDirect` 与拒绝日志中补充 `pa` / `idr2` / `tcr2` 诊断字段，并更新 `dp_direct_smmu_host.cpp` 实机 `IDR2 = 0x5211` 回归用例。

### NativeMetal 渲染修复（#77 / #81）
- **修复小型 slab 线性纹理遗漏记录实际硬件采样数（PR #77，`0022-record-slab-hardware-sample-count.patch`）**：移植 `UniXNU/NativeMetal#73`，解决 Adreno 840 降采样 MSAA 下 64 KiB 以内纹理与模板附件组合被误拒及原版 QQ 头像/列表异常。
- **修复 BC1/BC3/BC7 末级 mip 整块 4×4 复制越界误判（PR #81，`0023-fix-bc-tail-mip-copy.patch`）**：对 2D 压缩纹理 `mip > 0` 单块（1×1/2×2 等）完整 4×4 块复制按逻辑尺寸校验，避免命令缓冲区失败引起背景与图像缺失。
- 已使用两项补丁重编并 4 KiB 签名 `NMAdrenoMetal.bundle`（`sha256=00a37692...`，构建标记 `5f8612638cf6`，0 个残余 `x30` PAC 分支），同步更新 `baldur.trustcache`。

### 触控锁屏与状态栏修复（#92 / #93）
- **修复息屏唤醒时系统通知导致 PIN / 手势触控锁屏失效（PR #92，`tools/baldur-osk/`）**：系统发送 `screenIsLocked`/`screenIsUnlocked` 时不再误毁尚未通过验证的触控锁屏，唤醒后自动恢复原锁屏与焦点，再次息屏清零未完成输入并取消过期异步密码验证；已重编 `baldur-osk` 并更新 `baldur.trustcache`。
- **修复 `BaldurStatus` HiDPI 下刷新率切换失效及菜单读数错误（PR #93，`tools/baldur-status/`）**：改用 `ObjC.castRefToObject($.kCGDisplayShowDuplicateLowResolutionModes)` 与 CoreGraphics getter 枚举模式，新增 `--check`、切换后回读校验与失败通知，移除假定 120 Hz 占位读数。

### 驱动、打包与工具修复（#78 / #79 / #82 / #83 / #84 / #85 / #86 / #87）
- **完整 ESP 沙盒视频解码插件与 TrustCache 打包修复（PR #79）**：构建完整 ESP 时自动编译 `utilities` 并将 `BaldurVideoService.bundle` 的 CDHash 写入 `baldur.trustcache`，修复 `xnu-kit/tools/build-support/darwin-ld` 可执行权限，`--xnu-output` 严格绑定本次构建产物。
- **VideoVT 与 Wi-Fi 驱动修复（PR #84 / #85）**：
  - `Sm8750VideoVTHost` 保证 copy fallback `Dbuf` 请求严格归属原帧并修复 `dfrm` 序号为 0 时的完成认领（#84）；
  - `Sm8750Wifi` 仅在 WMI 提交成功后更新站点省电（PS）模式状态并正确重置 VDEV 省电状态（#85）。
- **UEFI 重打包防混刷保护（PR #78）**：`tools/repack-baldur-boot.py` 拦截将默认 16 GB 文件名产物（`baldur-uefi-kernel.img` / `boot-baldur-uefi-v4.img`）误用于 `--ram-gb 12` 或 `24` 的重打包请求。
- **诊断、基准与回归测试增强（PR #82 / #83 / #86 / #87）**：`baldur-doctor` 仅导出经类型校验的脱敏健康字段（#82）；`baldur-bench` 修正 Darwin 电池温度 10× 换算错误与 GPU 遥测采样校验（#83）；补充 VideoToolbox 真帧回调测试（#86）与 Thermal SCMI 突发降频相位扫描回归套件（#87）。

## [v0.3.3] - 2027-01-01

> `v0.3.3` 修复 **外接 DisplayPort `kPrepare` stage 1 失败（#80）**，补齐 **DP / USB-C Host / UCSI 重启与关机清理链路（关联 #91）**，同步 **PR #41 AirPlay 4:2:0 接收端默认设置**，默认开启除摄像头外全部已验证硬件与功耗特性（UFS 自动休眠、面板真休眠、DP 10-bit RGB / 音频、GPU MINBW、自动亮度、microSD 读写、音频空闲静默、双马达触觉与后置 RGB 灯环），并新增可选 **NT36536 双击亮屏（`--with touch-dt2w`）**。全量 52 项 ASan/UBSan 宿主机单元测试与 `check-repo.sh` 已通过；日常更新仅需通过 `baldur-arm-once.sh` 更新 `macos_esp`（启动异常重启即自动回退 Android）。

### 外接 DisplayPort 与 USB-C 重启稳定性修复（#80 / #91）
- **修复外接 DP `mode 0 format 0 failed at stage 1 (0xe00002d8, outcome 1)`（#80，`Sm8750Dp.cpp`、`BaldurDpEngine.h`、`BaldurDpMapping.h`、`dp_direct_smmu_host.cpp`）**：
  - `BaldurKernelHal::readSmmuPte()` 对本驱动零拷贝 `directTable` 范围直接通过内核 VA 读取页表项（附 `dsb ld`），外部地址改用 `ml_phys_read_word_64()`，彻底解决 `IODeviceMemory::withRange()->map()` 在 XNU arm64 上映射托管 DRAM 页失败导致 Stage-1 SMMU 校验恒拒的问题；
  - `prepareCandidate()` 尊重运行期 `machdep.baldur_dp_direct=0` 开关，并在 `setMode` 被拒时输出具体失败原因（`lastPrepareError()` / `proveDpMapping(..., &why)`），补充 `dp_direct_smmu_host.cpp` 回归测试。
- **补齐关机与热重启 USB-C / DP / UCSI 清理路径（关联 #91，`Sm8750Dp.cpp`、`Sm8750UsbHost.cpp`、`BaldurPower.cpp`）**：
  - `Sm8750Dp` 在 `kIOMessageSystemWillPowerOff` / `kIOMessageSystemWillRestart` 时执行 `forceDisconnect()`，关闭 DP/QMP PHY 并将底部口 FSA4480（`0x43`）SBU 开关恢复回 USB-only；
  - `Sm8750UsbHost` 在关机/重启时静默释放 xHCI 并在 `kHaltRestartAction` 将 TLMM GPIO 30 HS mux 复位回底部口低电平；
  - `BaldurPower` 新增关机/重启回调，停止轮询并下发 UCSI `SET_NOTIFICATION_ENABLE = 0`（`0x05`），对齐 Linux `ucsi_glink` shutdown 行为。

### 默认启用已合入特性与 PR 链路补全（#8 / #17 / #41）
- **同步 PR #41 AirPlay 4:2:0 默认配置（`tools/build-baldur-project.py`）**：在 `firstboot.sh` 幂等写入 `/Library/Preferences/com.apple.airplay receiverSupports444 = false`（不覆盖用户手动设置）。
- **默认开启除摄像头外全部已验证特性（`tools/pack-baldur-esp.py`）**：
  - 功耗与显示：`native-ufs-ahit=5`（#17 / PR #32，`--ufs-ahit 0` 可关）、`sm8750-dpu-panel=1`（#17 / PR #35，`--without panel-sleep` 可关）、`baldur-dp-rgb10=1`（#8 / PR #30，`--without dp-rgb10` 可关，自动回退 8-bit）、`baldur-dp-audio=1`（`--without dp-audio` 可关）、`gpu-minbw=1`（PR #37/#56，`--without gpu-minbw` 可关）；
  - 外设与交互：`baldur-backlight-auto=1`（PR #48）、`baldur-sdhc-rw=1`（PR #49）、`baldur-audio-idle-quiesce=1`（PR #59）、`baldur-haptics=2`、`baldur-ring=2`（均支持 `--without <feature>` 单独关闭）；`baldur-camera=1` 仍保持默认关闭（`--with camera` 可选开启）。

### 触控双击亮屏（可选）
- **新增 NT36536 双击亮屏（DT2W）支持（`BaldurTouchDt2w.h`、`BaldurTouchWake.h`、`Nt36536.cpp`、`BaldurButtons.cpp`、`baldur-s2idle-touch-dt2w.patch`）**：支持息屏软静音双击及 S2idle 下经 SM8850 PDC pin 104（GIC INTID 647）与主机命令 `0x13` 手势包校验唤醒，附 32 次/休眠 IRQ 风暴保护及宿主单测（`dt2w_host.cpp`、`s2idle_pdc_host.cpp`），当前通过 `--with touch-dt2w` 可选开启。

## [v0.3.2] - 2027-01-01

> `v0.3.2` 修复 **触控解锁（PIN / 手势）电源键息屏唤醒双重锁屏** 问题，并新增 **SHNGDATA v2 零拷贝尾部扩容与 APFS 在线自动扩容**（支持大分区 `macos` 卷开箱自动用满容量）。全量 49 项 ASan/UBSan 宿主机单元测试与仓库静态检查已通过；日常更新仅需通过 `baldur-arm-once.sh` 更新 `macos_esp`（启动异常重启即自动回退 Android）。

### 触控解锁与锁屏修复
- **修复启用 PIN / 手势触控解锁后电源键息屏唤醒出现双重锁屏（`BaldurOskCore.h`、`BaldurLockScreen.h`、`baldur-osk.m`、`tools/build-baldur-project.py`）**：
  - **自动联动关闭/恢复原生息屏锁屏**：当启用触控解锁且开启「亮屏 / 唤醒时自动锁屏」时，`baldur-osk` 检测 `sysadminctl -screenLock status` 并通过 `com.baldur.power-helper`（`baldur-osk --root-screenlock off`）经 PTY 喂给 `sysadminctl -screenLock off -password -`（不经 `argv` 暴露明文密码，校验 `/private/etc/kcpassword` 或默认凭据后立即清零缓冲区），彻底避免 `pmset displaysleepnow` / S2idle 触发 macOS 原生锁屏；关闭触控解锁时自动按原宽限期恢复（`screenlock-restore:<delay>`），并尊重用户原本手动设定的「从不」配置。
  - **全路径单重锁屏仲裁与同步销毁**：为 `BaldurLockScreenController` 新增无动画同步销毁接口 `-dismissImmediately`；在原生锁屏接管（`com.apple.screenIsLocked`）或解锁（`com.apple.screenIsUnlocked`）时立即消解底层触控锁屏，并在 `screenTurnedOff` / `onSleepEvent` / `onWakeEvent` 引入单重锁屏仲裁，确保手动触发原生锁屏（`Ctrl+Cmd+Q`）或自定义密码未关闭原生锁屏场景下同样不出现二次锁屏。
  - **自定义密码一键关闭入口**：若用户已修改系统密码且关闭自动登录，触控解锁设置面板会显示提示与「关闭系统锁屏」按钮，支持一次性验证系统密码直接关闭或跳转「系统设置 → 锁定屏幕」。
  - 重编签名 `baldur-osk`（更新 `baldur.trustcache`）并新增 `baldur_osk_core_test.c` 解析/解码/仲裁单元测试。

### 存储与自动扩容
- **SHNGDATA v2 零拷贝尾部扩容与 APFS 在线自动扩容（`PersistOverlay.h`、`InnerGptGrow.h`、`NativeRamBlock.cpp`、`DirectDisk.h`、`DirectConcurrent.h`、`DirectUnmap.h`、`tools/build-baldur-project.py`）**：
  - 新增 `SHNGDATA v2`（`SHNGEXT2`）分段位图布局，大容量的 `macos` 分区（如 200G / 512G / 700G，最高 1 TiB）可原地零拷贝自动扩容，同时默认 129 GiB 分区保持 v1 兼容；旧版 ESP 将安全拒绝 v2 防止误写。
  - 新增崩溃安全的 `v1 -> v2` 升级与内层备份 GPT 尾部迁移（保留全部现有分区表与 APFS 边界），并支持跨边界 I/O 与 UNMAP 自动拆分（可通过 `baldur-auto-grow=0` 关闭）。
  - 在 Project 叠加盘新增 `com.baldur.auto-expand` LaunchDaemon（`/opt/baldur/auto-expand.sh`），开机检测到 `>= 512 MiB` 尾部空闲空间时自动执行 `diskutil apfs resizeContainer` 在线扩容根 APFS 容器，并将诊断信息纳入 `baldur-diag.txt`。
  - 补充 `persist_tail_grow.cpp` ASan/UBSan 宿主机单元测试并接入 `tools/run-baldur-host-tests.sh`。

## [v0.3.1] - 2026-12-31

> `v0.3.1` 针对 `v0.3.0` 实机反馈与离线诊断集中修复 **NativeMetal / QQ 渲染与稳定性**、**`BaldurPower` `BaldurPonLog` 读取竞态**、**USB-C UCSI 5 秒轮询 `dmesg` 刷屏** 及 **UFS / DPU 离线诊断可见性**，并包含已合入主线的 **24 GB（`24+1024`）UEFI / ESP / ADT 与 CI 支持**。日常更新仅需通过 `baldur-arm-once.sh` 更新 `macos_esp`（启动异常重启即自动回退 Android）。

### NativeMetal / QQ 渲染与稳定性修复
- **驱动内默认关闭 `NM_A840_D24S8`（`patches/nativemetal/0021-default-disable-a840-d24s8.patch`）**：
  - 将 `NM_A840_D24S8` 改为默认关闭、仅显式设置 `NM_A840_D24S8=1` 时启用，对齐 Apple Silicon 行为，彻底避免 QQ / Electron / Chromium 沙盒 Helper 进程漏读 `launchctl setenv` 导致回退至不完整 D24S8 路径。
- **撤回未验证或不兼容的编译器补丁并刷新补丁集**：
  - 撤回未在 NativeMetal 实测验证的 TurnipMetal `ir3_spill.c` 溢出补丁（`patches/nativemetal/mesa/0026`）；
  - 撤回与 `iceland >= 0212`（`W7 G28`）不兼容的 `patches/nativemetal/0009-no-binning-variant.patch` 与 `patches/nativemetal/mesa/0023-ir3-option-no-binning-variant.patch`；
  - 刷新 `0006-windowserver-triple-buffering.patch` 与 `0015-wait-for-the-gpu-before-a-surface-is-read.patch` 确保全套补丁 `patch --fuzz=0` 零模糊应用，并更新 `patches/nativemetal/README.md`；
  - 重编并签名 `NMAdrenoMetal.bundle`（构建标记 `5f8612638cf6`，更新 `baldur.trustcache`）。

### 实机诊断 Bug 修复
- **修复 `BaldurPower` `BaldurPonLog` 缺失与 SPMI 观测读竞态（`BaldurPower.cpp`、`BaldurPower.json`、`PonLog.h`）**：
  - 修正只读 MMIO 映射 `RoWin::open()` 为 4 KiB 页对齐并加内存屏障；
  - 接入共享 `sm8750_spmi_words` 总线锁与有界重试机制（声明依赖 `org.baldur.driver.Sm8750Gpu`），全程保持只读、零 PMIC 写入；
  - 支持 1-bank / 2-bank PON 环形日志并补充各阶段失败诊断输出（`unavailable(...)` / `empty(...)`），补充 `pon_log.cpp` 单测覆盖。
- **修复 `BaldurPower` / `Sm8750UsbHost` 5 秒轮询 UCSI `fresh 0 <-> 1` 瞬时抖动刷屏（`UsbcObservation.h`、`BaldurPower.cpp`、`Sm8750UsbHost.cpp`）**：
  - 引入稳定观测接口 `sm8750_usbc_observe_settled()` / `sm8750_usbc_observe_other_settled()`，避免常规轮询 `notify_pending` 期间短暂清零快照触发无效唤醒；
  - 在 `Sm8750UsbHost` 抑制无实质状态变化的瞬时日志抖动（解决每 5 秒 24–48 行刷屏冲毁开机 `dmesg` 的问题），保留真实拔插/链路/角色/超时事件实时上报并补充 `host_session.cpp` 单测。

### UFS & 离线诊断可见性
- **`NativeUfs` 持久化 IOReg 一致性属性（`xnu-kit/drivers/soc/ufs/NativeUfs.cpp`）**：
  - 导出 `baldur-ufs-coherent`、`baldur-ufs-coherent-probe` 与 `baldur-ufs-smmu` 属性，并在 S2idle 唤醒恢复 SMMU 上下文后同步刷新，便于实机离线核查硬件一致性 DMA 状态。
- **`firstboot.sh` 离线诊断转储补全（`tools/build-baldur-project.py`）**：
  - 在 `dump_diag()` 新增 `NativeUfs` 与 `Sm8750Dpu` IOReg 转储，替换过时的 `BaldurMetalGL.bundle` 路径为 `NMAdrenoMetal.bundle` 并移除已废弃路径检查。

### 硬件 SKU 适配
- 包含主线新增的 **24 GB RAM（`24+1024`）TB-323FU** UEFI、ESP、ADT、1 TB 分区及 CI 校验支持。

## [v0.3.0] - 2026-12-31

> `v0.3.0` 为功能与架构全面跃迁版本：新增 **NativeMetal Linux 可复现构建与 4 项 Adreno 840 Mesa IR3 编译器优化**、**沙盒应用硬件视频解码（`baldur-video-plugin-view.patch` + `BaldurVideoService.bundle`）**、**UFS 4.1 Stage-1 硬件一致性 DMA（含 6 轮双向运行时探测与回退）**、**DisplayPort 零拷贝直扫 / 行计数 VBlank 节拍 / 可选 DP 音频**、**TB-323FU 特色外设驱动（可选 `BaldurRing` / `BaldurHaptics`、AW88461 7 段 EQ、只读 PMK8850 `PonLog`）**，并完成全栈驱动安全加固与 **46 项 ASan/UBSan 宿主机单元测试** + `arm64e` PAC/符号静态校验体系落地。日常更新仍仅需通过 `baldur-arm-once.sh` 更新 `macos_esp`（启动异常重启即自动回退 Android）。

### 图形与 NativeMetal 编译器优化
- **NativeMetal 可复现 Linux 构建与补丁整合（`tools/build-nativemetal-linux.py`、`.github/workflows/build-nativemetal.yml`）**：
  - 建立可在 Linux 容器中稳定复现的 NativeMetal / Turnip 编译流水线，整合社区 ReadWait、CoreImage、OpenGL、HDR 与 AIR 着色器兼容性补丁。
- **4 项 Adreno 840 Mesa IR3 编译器优化（`patches/nativemetal/mesa/0024`–`0027`）**：
  - `0024`: 跨 fetch 追踪纹理坐标使用，减少不必要寄存器拷贝；
  - `0025`: 优化 IR3 `(sy)` 同步屏障调度（对齐上游 MR #47680）；
  - `0026`: 延迟已溢出 live-in 值的重载并跟踪已溢出状态，降低寄存器压力；
  - `0027`: 为独立 shuffle 操作共享单一迭代掩码，缩减着色器指令数。

### 沙盒应用硬件视频解码与 Iris VPU 4.0 稳定化
- **沙盒应用 VideoToolbox 硬件解码（`baldur-video-plugin-view.patch` + `BaldurVideoService.bundle`）**：
  - 新增内核只读视图补丁 `xnu-kit/kernel/patches/xnu-12377.121.6/local/baldur-video-plugin-view.patch`（受 `baldur-video-plugin` boot-arg 控制，默认开启 `1`，置 `0` 可安全跳过），在 `project-image` 与传统 addon 路径下将 `/System/Library/Video/Plug-Ins` 暴露给 `VTDecoderXPCService`；
  - 新增原生 `arm64e` `BaldurVideoService.bundle`（`VTRating=300 < 400`，不阻断非沙盒进程直连内核 `Sm8750VideoVTParavirt`），将 `avc1`、`hvc1`、`vp09`、`av01` 路由至 `paravirtualized:org.baldur.sm8750video.decoder.{avc,hevc,vp9,av1}`，并接入 `utilities.py`、`desktop.py` 与 `tools/build-baldur-project.py`。
- **视频卡死隔离、VPU 4.0 编码器与并发修复**：
  - 保留并加固视频解码卡死隔离（`kErrStalled = -26`），对齐 SM8850 `AXI1->AXI0->MVS0C->MVS0` 400 us 复位与逆序释放；
  - 新增 `VideoLoad.h`（SM8850 负载预算与时钟 OPP），修复 16 位会话 ID 回绕（`serial % 0xffffu + 1u`）、VPU 4.0 `numPipes > 2` BIN 缓冲区计算及 RAW/BITSTREAM 端口顺序；
  - 加固 `Sm8750VideoVT*` 表面锁检查与 `kIOMapPrefault`，移除无锁全局诊断数组与 `secure()` 冗余休眠。

### UFS 4.1 Stage-1 硬件一致性 DMA
- **`NativeUfs` 硬件一致性 DMA 与双向运行时探测（`SmmuTakeover.h`、`RootCommands.h`、`RootPower.h`、`NativeUfs.cpp`）**：
  - 结合 SM8850 `ufshc@1d84000` `dma-coherent`（SID `0x60`）启用 Stage-1 一致性映射（私有非零 ASID 分配、`nG|AF|SH=IS|AP=RW|WB` PTE、`CBAR=0x1f300`）；
  - 启动时执行 6 轮零闪存写入的双向缓存一致性探测（3 轮验证 UFS 写穿透 CPU 脏缓存 + 3 轮验证 UFS 读命中 CPU 脏 UCD），全部通过且无 SMMU fault 后方免除每次 I/O 的软件缓存清理/失效并将 UTRL 升级为 Normal WB-IS；
  - 增加 S2idle 唤醒 SMMU 上下文校验与自动恢复；探测失败、CBAR 被拒或传入 `native-ufs-coherent=0` 时自动无损回退至非一致性路径。

### DisplayPort 零拷贝直扫、VBlank 节拍与可选 DP 音频
- **零拷贝直扫与 S2idle 恢复（`BaldurDpSmmu.h`、`BaldurDpDirect.h`、`BaldurDpScanout.h`、`Sm8750Dp.cpp`）**：
  - 为流 `0x800` 分配独立 SM8850 apps-SMMU bank（不动共享 bank 2，支持 4×64 MiB LRU 零拷贝窗口与黑色回退页），默认开启 `baldur-dp-direct=1`（`0` 回退 memcpy）；S2idle 唤醒及热插拔重连时自动重新校验/恢复 SMMU bank，故障即安全回退 memcpy。
- **行计数 VBlank 节拍（`BaldurDpClock.h`）**：
  - 基于硬件行计数器精确估算下一 VBlank 边界（`baldur-dp-clock=1`），消除外接显示器帧同步抖动。
- **可选 DisplayPort 音频与共享 I2C 总线锁（`BaldurDpSound.h`、`BaldurAudioDp.{h,cpp}`、`BaldurAudio.cpp`、`BaldurSe5Bus.h`）**：
  - 新增 CTA-861 EDID 音频能力解析、DP LINK 音频寄存器规划与独立 AudioReach 子图（Device `0x4010` / Stream `0x400B`、GPR 端口 `0x2003`、无 PRM 时钟争抢），默认关闭（`baldur-dp-audio=0`）确保零内存/零线程/零 DSP 开销，开启 `baldur-dp-audio=1` 后通过 `BaldurDpAudioOn/Off` 平台函数协同启停；
  - 新增 `BaldurSe5Bus.h` 原子互斥锁，协调 `Sm8750Dp`（FSA4480）与 `BaldurRing`（AW22127）共享 QUP1 SE5 GPIO 52/53。

### TB-323FU 特色外设与诊断增强
- **可选后置环形灯驱动 `BaldurRing`（`xnu-kit/drivers/board/baldur/ring/`）**：
  - 支持 Awinic AW22127（I2C `0x6a`），默认关闭，需 `baldur-ring=1..3` 显式启用；硬件电流上限严格钳制至 `<= 10 mA`，PMH0110 复位脚（PPID `0x392`）完整遵循 SPMI v8 `kMaxPeripherals=8192` 与 `owner==0` + 写通道 `TYPE/SUBTYPE` 只读回读校验门控。
- **可选双线性马达驱动 `BaldurHaptics`（`xnu-kit/drivers/board/baldur/haptics/`）**：
  - 支持双 AW86937（QUP1 SE6 `0x5a`/`0x5b`，复位 GPIO 216/215），默认关闭，需 `baldur-haptics=1..2` 显式启用；限定 `<= 8500 mV` 升压、`<= 0x80` 增益与 `<= 15 ms` 单次 RAM 波形，关机立即复位。
- **AW88461 7 段双二阶扬声器 EQ 与只读上电日志**：
  - 新增跨编译器 7 段双二阶滤波链（`SpeakerEffect.h`、`BaldurAudioFilter.h`）与零 GPL 依赖拟合脚本 `tools/fit-speaker-tuning.py`；
  - 新增只读 PMK8850 SDAM `0x7400`/`0x7500` 上电/复位环形日志解码器（`PonLog.h`、`BaldurPower.cpp`），仅映射 observer 通道、零 PMIC 写入，并发布 `BaldurPonLog` 诊断属性。

### 驱动与安全加固
- **蓝牙与 Wi-Fi 安全修复**：
  - `BaldurBtHciShim.h` 修复 MultiCore `04 39` `filter_dup` 参数位置、扫描出错时保持 `leScanActive` 状态、强制 `0x2001` 连接事件位并屏蔽 LE Connection Subrating（bit 37）；
  - `sm8750-wifi-supplicant.c` 完成 WPA2/WPA3 KRACK 防护加固（已安装密钥跟踪、暂存 `pending_*` 握手状态、MIC 校验通过后才推进重放计数、组密钥先装后回、坏 MIC 静默丢弃与 IDLE 清零）。
- **GPU / 显示 / 电源 / 策略 / 认证修复**：
  - `BaldurGpuProbe.cpp` 对遥测与状态查询的 GX MMIO 读取增加 `IOLockTryLock(gSubmitLock)` 防 IFPC 并发访问；
  - `DpuSlices.cpp` 恢复 5000 ms 默认冷投票超时并发布 `sm8750-dpu-power-down`；
  - `BaldurPower.cpp` / `PowerSource.{h,cpp}` 修复 `!ready` 时释放 `keepAwake(false)` 及休眠/过期时重置低电储备状态；
  - `Sm8750Policy.cpp` 在 `requestUserActive` 前先调用 `IOPMrootDomain::reportUserInput()`；
  - `BaldurBacklight` 修正 `EDRPotentialHeadroom = 1 << 16`；
  - `KeyStoreStandIn.cpp` 支持无密码解锁与 salt 缓存。

### 工程规范化与 CI / ABI 验证加固
- 新增 `Makefile` 与统一验证入口 `tools/check-repo.sh`（板级契约、UEFI 内存映射、Python AST 未使用导入检查、shell 语法/shellcheck、Markdown 相对链接、历史代号守卫、宿主 C 严格编译与全套单元测试）；
- 新增 `tools/check-pac.py`（检查 `arm64e` Mach-O 中未带类型多样性的 PAC 函数指针）与 `tools/check-undef.py`（检查未定义与重复强符号）；
- 修复 `baldur-status` 休眠跳过与 `eval` 风险并新增 `tools/tests/test_baldur_status.sh`，补齐 `.editorconfig`、`.gitattributes` 与 SPDX 头；
- `tools/run-baldur-host-tests.sh` 扩展至 **46 项** ASan + UBSan + `-Werror` 宿主机单元测试并全部纳入 CI。

## [v0.2.30] - 2026-12-31

> 合入社区 PR #62–#73、#75、#76，新增 **12 GB / 16 GB 完整 ESP 默认内置中英双语启动菜单（`BaldurBootGui.efi`）**、**QQ 软件 ANGLE（SwiftShader）兼容启动器**、**预览（Preview.app）CoreImage Metal 垫片**、**触屏点按菜单修复**、**AppleSMC 只读温度桥接**与**全栈驱动安全/性能加固**，并修复 **KernelSU 旧版 HIDL `bootctl` 导致 Android 16 纯 AIDL 机型切槽拒写**的问题。**无需重刷 `boot_b` UEFI，仅需更新 `macos_esp`**；启动异常重启即自动回退 Android。

### 重点更新
- **12 GB / 16 GB 完整 ESP 默认内置中英双语图形启动菜单（PR #73 / #75，感谢 `@q980516-cmd`、`@peiban666`）**：
  - 完整镜像默认内置 `BaldurButtonsDxe.efi` + `BaldurBootGui.efi`（支持 13-bit SPMI v8 PPID 与 Bus0 范围校验）+ `menu_assets.rgb` + `baldur_pref.cfg`（`TB323FU-SDAM2-v1`）与 `baldur-menu=1`，UniXNU 设为零等待单入口避免重复选择；首次进入菜单默认选中 Android，8 秒内按音量键选 macOS、短按电源键确认。
- **macOS 应用兼容性与触屏体验增强（`tools/baldur-compat-fix.sh` / `tools/baldur-qq-compat.sh`）**：
  - **QQ 渲染兼容启动器（`/opt/baldur/bin/baldur-qq`）**：以 Chromium/Electron 软件 ANGLE（SwiftShader）参数启动 `/Applications/QQ.app`，解决 QQ 聊天列表/文字/气泡花屏与局部残缺，不破坏 QQ 签名也不影响其余应用 Metal 加速；检测到已安装 QQ 时开机自动在 `~/Applications/` 生成 `QQ 兼容启动.app`（运行时复用本机 QQ 图标）。
  - **预览（Preview.app）CoreImage Metal 垫片**：容器目录存在时自动在 `~/Library/Containers/com.apple.Preview/Data/` 建立 `CIKernelMetalLib.h` 软链与 `CIKernelMetalLibPrivate.h` 保护头文件。
  - **触屏点按菜单修复**：默认配置 `NSMouseEmulationPostsMouseMoved = false`（并为连连控 `com.asklink.AskLink` 保留 `true`），改善手指点按弹出菜单响应；不覆盖用户已有自定义值，可通过 `/opt/baldur/bin/baldur-compat-fix --revert-touch` 一键回退。
  - **`NMAdrenoMetal.cache/air-v3` 分片子目录权限**：启动时对已有分片子目录一并应用 `1777`，避免 `_windowserver` 与用户态应用缓存权限冲突。
- **修复 KernelSU 旧版 `bootctl` 在 Android 16 纯 AIDL ROM 上拒写 ESP（PR #76，感谢 `@1997shp`）**：
  - `baldur-arm-once.sh` 在 `bootctl get-active-boot-slot` 返回非零（如 KernelSU 注入的旧版 HIDL v1.0 `/data/adb/ksu/bin/bootctl`）时自动回退至严格 AIDL `IBootControl` 查询；返回非法输出时仍严格拒写。

### 合入社区 PR（#62–#73、#75–#76）
- **PR #62** (`@q980516-cmd`): `BaldurGpu` IRQ GICD 预映射、`gStatLock` 与 Stage 4.4 UAF 修复、遥测 `WaiterScope` 与 DCVS 重同步。
- **PR #63** (`@q980516-cmd`): SPMI v8 13-bit PPID 与 `bus0+bus1<=8192` 边界、`PmicAdc` XPU 写通道回读校验、`sm8750-thermal-profile` 与 `BaldurButtons` 硬件参数补全。
- **PR #64** (`@q980516-cmd`): SDHC 唤醒死锁、蓝牙未开时钟 MMIO/停止 UAF、USBHost S2idle 卡死及 VideoVT/Audio/WiFi/Power 可靠性修复。
- **PR #65** (`@q980516-cmd`): Touch `vkbdCtrl` UAF/静音竞态/休眠应答、Keyboard `waitForever`、Backlight `BaldurBacklightStep`、DPU NightShift 与 Panel/DP 生命周期修复。
- **PR #66** (`@q980516-cmd`): 修复 `sm8750-wifi-supplicant` 与 `baldur-osk` 栈溢出、`clip-bridge` FD 竞态、移除 `dscl` 命令行密码暴露与 `sm8750-rotated` 熄屏唤醒（已重编全部用户态二进制并更新 `baldur.trustcache`）。
- **PR #67** (`@q980516-cmd`): 完善 `board.toml`、RPMh 补丁、doctor/identity/ICC/repack/set-hz 及 30 项宿主机单元测试。
- **PR #68 / #69** (`@eya46`): Status Trio 逐键回退 `AppleSmartBattery` 功耗读取，新增只读 `AppleSMC` 温度桥接接口（`BaldurSmcBridge`）。
- **PR #70 / #71 / #72** (`@q980516-cmd`): `GopCompose` RGB10/混合向量化、`WifiCe`/`WifiDp` 批处理、`BaldurMetalGL` 16 MiB GLIR 工作线程复用（已补充 `callMu` 并发锁加固）、`firstboot.sh` 改为事件驱动 `WatchPaths` 与 `baldur-airdrop-coexist.sh` 零空闲 fork 优化（已修正 `ioreg` 布尔值匹配）。
- **PR #73 / #75 / #76** (`@q980516-cmd` / `@peiban666` / `@1997shp`): 双语启动菜单 SPMI v8/initrd 加固、完整 ESP 默认内置双语菜单、KernelSU 旧版 `bootctl` 回退 AIDL。

### 刷机说明（12 GB / 16 GB 双内存版本）
- **仅需通过 Android Root 更新 `macos_esp`（`boot_b` UEFI 无需重刷）**，同时建议更新 Android 端 `baldur-arm-once.sh`：
  - 16 GB 机型：`baldur-macos-esp-16gb.img.gz`（SHA-256 `72329f66ca5ceefbee70c4967b57083616e4bb4a428965c23678a3cfc2994686`）
  - 12 GB 机型：`baldur-macos-esp-12gb.img.gz`（SHA-256 `b60b32605fe674cab07fce945304b5420a29a27ff09ece877a8ba8581868cfde`）

## [v0.2.29] - 2026-12-31

> **紧急热修复（取代 `v0.2.28`）**：修复 `v0.2.28` 进 macOS 后全黑屏、`NativeGopBeam` 缺失、刷新率跌回 60 Hz 与 `WindowServer` `mSubmitManifestFlex` `kIOReturnBusy` 回归。保留 `v0.2.28` 全部 PR #53–#61 及 Issue #27 修复；无需重刷 `boot_b` UEFI，启动异常重启即自动回退 Android。

### 关键修复
- **修复 `Sm8750Gpu` 注册后抢占 `NativeGopDisplay` 围栏查询导致的黑屏回归（`BaldurAgxAccelerator.cpp` / `NativeGopDisplay.cpp`）**：
  - `v0.2.28`（PR #56）为暴露 `sm8750-gpu-ceiling` 在 `Sm8750Gpu::start()` 新增了 `registerService()`，但 `Sm8750Gpu::callPlatformFunction()` 漏掉了 `native-adreno-fences` 与 `sm8750-gpu-fence-wait`；
  - `NativeGopDisplay::ensureGpu()` 优先匹配 `Sm8750Gpu`，导致每次 swap 查围栏均返回 `kIOReturnUnsupported`，每帧都被判为 `Verdict::Unfinished` 而从未执行 `compose()` / `planPace()`，引发全黑屏与 `NativeGopBeam` 缺失；
  - 现抽取共享分发 `baldur_gpu_platform_function()` 让 `Sm8750Gpu` 与 `AGXAccelerator` 统一支持 `sm8750-gpu-ceiling`、`native-adreno-fences` 与 `sm8750-gpu-fence-wait`；
  - 在 `NativeGopDisplay::ensureGpu()` 增加纵深防御：锁定候选 GPU 服务前先探测其是否支持围栏接口，否则自动回退至 `AGXAccelerator`；
  - 在 `tools/check-board-contract.py` 增加静态契约校验，并在 `baldur-diag-flush.sh` 补充 `frames-selected/shown/copied/flipped/unfinished` 诊断输出。

### 刷机说明（12 GB / 16 GB 双内存版本）
- 仅需通过 Android Root 更新 `macos_esp`（`boot_b` UEFI 无需重刷）：
  - 16 GB 机型：`baldur-macos-esp-16gb.img.gz`（SHA-256 `ca111cc9b9f20a91f0cec82ff55ea07bd172a79aa03833dd29d5a4699b00c61c`）
  - 12 GB 机型：`baldur-macos-esp-12gb.img.gz`（SHA-256 `9e38a077e48a4fcd30bde9db77f254e90e9ddf0d3c2db509de286111d01f9c19`）

## [v0.2.28] - 2026-12-31 (已由 v0.2.29 取代)

> 合入社区 PR #53–#61，并针对实机反馈集中修复 **Issue #27 GPU 挂起恢复 `-6` 毒化导致 `WindowServer` 卡死/崩溃**、**QQ/抖音/Chromium 渲染异常（`NM_A840_D24S8=0`）**、**外接 DP/USB-C 休眠唤醒后 250 Hz 死循环过热** 与 **Codex Computer Use 无弹窗 TCC 授权工具**。无需重刷 `boot_b` UEFI；启动异常时重启即自动回退 Android。

### 重点修复
- **GPU 无缝挂起恢复，根治 `WindowServer` 永久 `-6` 卡死与 `QuartzCore` 空指针崩溃（Issue #27，`BaldurRecoveryGuard.h` / `BaldurGpuProbe.cpp` / `BaldurAgxAccelerator.cpp`）**：
  - 恢复窗口期（~60 ms）内不再把共享状态页 `SharedStatLine` / `BaldurFencePage` 置为 `poisoned/lost` 或将 `global_retired` 清零；
  - `opd2515_gpu_wait()`、`mBoAlloc`/`gpuAgxMapAttr`、`mSubmit`、`opd2515_gpu_space_create`、`mGetTimestamp` 在瞬态恢复期间统一在 `gRecoveryDoneEvent` 上短暂排队等待重置完成（`opd2515_gpu_wait` 会先退出 `WaiterScope` 保证零死锁），恢复成功后直接返回成功，不再向 `NMAdrenoMetal` 吐出 `kIOReturnNotReady` (`-6`) 毒化整个图形上下文或令 `newBuffer` 返回 `nil`；同时区分超时（`-2`）与真正掉线（`-1`），并将单次开机挂起恢复上限提升至 32 次。
- **修复 QQ / 抖音 / Chromium / Electron 渲染异常与着色器缓存权限（`tools/build-baldur-project.py`）**：
  - 内置 Aqua `LaunchAgent` (`org.baldur.nativemetal-env.plist`) 自动设置 `NM_A840_D24S8=0`，使 `NMAdrenoMetal` 对齐 Apple Silicon 关闭未完整实现的 `Depth24Stencil8` 路径，统一走 `Depth32Float_Stencil8`；
  - 开机预建 `/private/var/tmp/NMAdrenoMetal.cache/air-v3`（`1777`），避免 `_windowserver` 与普通用户共享着色器缓存冲突。
- **修复 `Sm8750UsbHost` 休眠唤醒后 250 Hz 死循环刷屏与 96.5°C 过热（`Sm8750UsbHost.cpp`）**：
  - S2idle 休眠成功归还控制器后清除 `gLoan.latched` 锁定，并在 `gLoan.begin()` 拒绝时强制 `activeRs.defer(nowMs() + 2000)`，彻底消除插着 DP/USB-C 扩展坞唤醒后每 4 ms 刷屏 `usb-a2b domain fault` 拖垮 CPU 与外接 DP 的问题；同时为 `Sm8750Dp` 的 `BaldurDpDetail` 补全 `s6=0x%x q=%u` 细分诊断位。
- **增强无弹窗 TCC 授权脚本支持 Codex Computer Use（`tools/baldur-tcc-statustrio/grant_tcc_no_reboot.sh`）**：
  - 新增 `grant-computer-use` / `grant-screen` / `grant-service` 子命令，可绕过 `acm_fastsim=1` GUI 密码弹窗一次性直写 `kTCCServiceAccessibility`、`kTCCServiceScreenCapture`、`kTCCServiceListenEvent`、`kTCCServicePostEvent` 并刷新 `tccd`（例：`sudo ./grant_tcc_no_reboot.sh grant-computer-use com.openai.codex`）。

### 合入社区 PR（#53–#61）
- **PR #53** (`@eya46`): 修复 `WifiPhySeq.h` GCC `-Werror=sign-compare` 严格编译。
- **PR #54** (`@eya46`): 修复 `baldur-osk` 控制中心展开时随 HiDPI/屏幕参数变化自动重新定位并调整高度（已重编 `baldur-osk` 并更新 `baldur.trustcache`）。
- **PR #55** (`@eya46`): 切 B 槽前校验 B 槽早期固件、写 ESP 前确认回退 A 槽，并保护 KernelSU 菜单升级。
- **PR #56** (`@fxxx23333`): 修复 `BaldurGpu` 空闲 `MINBW` HFI 乒乓、打通热控/LPM `sm8750-gpu-ceiling`、收紧低负载 CPU/GPU 输入提频并优化 `baldur-power-policy` AC 负载感知策略。
- **PR #57** (`@fxxx23333`): `Sm8750Wifi` TX 池与输出队列翻倍（2048）、流量感知 `bgscan` 退避及 AWDL/PS 共存。
- **PR #58** (`@fxxx23333`): `DiagnosticDataReadOnly` 动态修正 `hw.memsize` 与物理 DRAM 一致（12GB / 16GB / 24GB 通用）。
- **PR #59** (`@fxxx23333`): `BaldurAudio` 可选空闲休眠（`baldur-audio-idle-quiesce=1`）与随屏幕旋转交换左右声道。
- **PR #60** (`@fxxx23333`): USB 断线低唤醒退避 + 双 USB-C 兄弟口 UCSI / 侧口 GPIO 30 mux 策略。
- **PR #61** (`@fxxx23333`): 可选 DPU SMMU 瞬态 fault 恢复、Panel 健康监测框架、方向/镜像规划器及 `shared-auth` 补丁。

### 刷机说明（12 GB / 16 GB 双内存版本）
- 仅需通过 Android Root 更新 `macos_esp`（`boot_b` UEFI 无需重刷）：16 GB 机型刷入 `baldur-macos-esp-16gb.img.gz`，12 GB 机型刷入 `baldur-macos-esp-12gb.img.gz`，严禁混刷。

## [v0.2.20] - 2026-12-29

> 合入社区 PR #18（发布标准 `PerformanceStatistics` 恢复 GPU 占用率显示）、PR #15（修复 SM8850 Iris4 视频硬解断电复位导致黑屏死锁）与 PR #16（修复多进程并发硬解串帧与数组越界竞态）。已完成 arm64e 内核集合链接校验，无需重刷 `boot_b` UEFI；启动异常时重启即自动回退 Android。

### 修复与增强
- **发布标准 GPU `PerformanceStatistics` 字典 (`BaldurAgxAccelerator.cpp`, PR #18，感谢 @fxxx23333)**：
  - 在 `AGXAccelerator` 的 `serializeProperties()` 与 `copyProperty("PerformanceStatistics")` 中发布基于实时硬件 `busyPct` 的 `Device Utilization %`、`Renderer Utilization %`、`Tiler Utilization %` 与 `GPU Activity(%)`，恢复 macOS 活动监视器与 Status Trio 等监控工具的 GPU 占用率读取。
- **修复 SM8850 视频硬解断电复位死锁 (`VideoHw.h`, `VideoPower.h`, PR #15，感谢 @simonpham)**：
  - 对齐高通 `msm_vidc_iris4.c`，在 SM8850 解码器断电时将 4 路复位（`AXI1`、`AXI0`、`MVS0C_FREERUN`、`MVS0_FREERUN`）同时拉高保持 400 us 后逆序释放，避免解码器断电重开后引发总线挂死与黑屏 panic。
- **修复多进程并发 VideoToolbox 硬解串帧与竞态 (`Sm8750VideoVTParavirt.cpp`, PR #16，感谢 @simonpham)**：
  - 将 `surfaces[]` 改为直接从当前调用的栈局部数组传给 `droidvm_vthost_message()`，并以原子操作递增全局日志序号 `droidvm_vtpv_messages`，彻底消除多进程并发硬解时从共享日志槽位回读 `surface_count` 导致的串帧与越界风险。

### 刷机说明（12 GB / 16 GB 双内存版本）
- 只需更新 `macos_esp`（`boot_b` UEFI 与 v0.2.5 相同，附件仅供首次安装）：16 GB 机型刷入 `baldur-macos-esp-16gb.img.gz`，12 GB 机型刷入 `baldur-macos-esp-12gb.img.gz`，严禁混刷。

## [v0.2.19] - 2026-12-28

> 修复 `v0.2.18` 实机上外接高分 DP（如 Tianma TL145MDMP01 `3072×1920@120Hz`）`NativeGopDisplay` 仍回退至 `splash_region` 20.875 MiB 剩余窗口导致无画面的问题（Issue #12）。无需重刷 `boot_b` UEFI，启动异常时重启即自动回退 Android。

### 修复
- **为外接 DP 划出专用 32 MiB 低 4 GiB 扫描缓冲区 (`tools/pack-baldur-esp.py`, Issue #12)**：
  - 根因：`v0.2.18` 实机已验证 `Sm8750Dp` 端 `edid=0` + `HBR3×4` + `dual_lm=1` + `streaming-dpu` 全部打通、且 `hw.memsize` 已成功扩容至 `13.59 GiB`，但 XNU 的 `IOBufferMemoryDescriptor::inTaskWithPhysicalMask(..., 0x00000000ffff0000)` 底层 `cpm_allocate` 仅从主线性页数组（`0x8C0000000+`）扫描连续页，无法从 `window-outside` radix-tree 分配低 4 GiB 连续页，导致 `NativeGopDisplay` 回退到 `0xfde20000`（`20.875 MiB < 22.5 MiB`）。
  - 修复：从低 2 GiB 干净空闲段顶部划出专用 32 MiB 物理窗口 `0xEE000000..0xF0000000`（64 KiB / 2 MiB 对齐，完全位于 DPU SMMU L1[3] identity 映射区间且与 XNU VM / UEFI / 固件零重叠），并通过 `native-gop-display-ext-fb=0xee000000 native-gop-display-ext-size=0x02000000` 直接映射给 `NativeGopDisplay`，100% 确定性提供 `33,554,432` B（32 MiB）外接扫描缓冲区，完整支持 `3072×1920@120Hz`（22.5 MiB）与 `3840×2160@60Hz`（31.6 MiB）。
  - 其余 634 MiB 低 2 GiB 空闲段继续通过 `darwinboot-memory-outside` 接管给 XNU VM，16 GB 机型总可用内存约 **~13.56 GiB**，12 GB 机型约 **~9.56 GiB**。

### 刷机说明（12 GB / 16 GB 双内存版本）
- 只需更新 `macos_esp`（`boot_b` UEFI 与 v0.2.5 相同，附件仅供首次安装）：16 GB 机型刷入 `baldur-macos-esp-16gb.img.gz`，12 GB 机型刷入 `baldur-macos-esp-12gb.img.gz`，严禁混刷。

## [v0.2.18] - 2026-12-28

> **可用内存扩容（+858 MiB，16 GB 机约 ~13.59 GiB / 12 GB 机约 ~9.59 GiB）+ 纯原生 Metal GPU 瘦身版**：无需重刷 `boot_b` UEFI，通过压缩顶部 DXE headroom 并接管低 2 GiB 经过实机 FDT 校验的干净空闲段进入 XNU VM（同时解锁 `< 4 GiB` 32-bit DMA 池，直接支持外接 DP 32 MiB 4K/3K 扫描缓冲区）；GPU 彻底移除旧 Turnip/Vulkan 与 `BaldurMetalGL` 回退包，仅保留纯 `NMAdrenoMetal` 原生驱动，大幅缩小 `Project` 卷体积并加快启动。启动异常时重启即自动回退 Android。

### 内存扩容（方案 B，无需重刷 `boot_b`）
- **高段连续内存扩展 (+192 MiB)**：顶部 UEFI DXE headroom 从 256 MiB 收紧至 64 MiB，主连续窗口由 `12.75 GiB` → **`12.9375 GiB`**（`0x33C000000`，16 GB 机）/ `8.75 GiB` → **`8.9375 GiB`**（`0x23C000000`，12 GB 机）。
- **低 2 GiB 干净空闲段接管 (+666 MiB，`/chosen/darwinboot-memory-outside`)**：
  - 写入经实机 `live-fdt.dtb` 严格校验、2 MiB 对齐且与所有固件/TZ/ADSP/TrustUI/OEM_VM/Display/Ramoops 及 UEFI 区域零重叠的 4 段低 4 GiB 常规 RAM（`0x9D000000+44M`、`0xA5A00000+22M`、`0xC2200000+342M`、`0xDFE00000+258M`），并配套提供多 bank `darwinboot-dram-banks` 与 `dram-base=0x80000000`；
  - 由 XNU `window-outside-memory-adoption` 直接接管为常规 VM 内存，同时为外接 DP 的 32 MiB `< 4 GiB` 连续扫描缓冲区分配提供充足托管物理页（如需排查可通过 `memory-outside=0` 临时关闭）。

### GPU 瘦身（纯原生 Metal）
- **移除 Turnip / Vulkan / `BaldurMetalGL` 回退包 (`tools/build-baldur-project.py`, `tools/pack-baldur-esp.py`, `.github/workflows/build-baldur.yml`)**：
  - `Project` APFS 卷与 `baldur.trustcache` 仅保留纯 `NMAdrenoMetal.bundle`（Adreno 840v2 `3a387b02da1a`），移除 `NativeAdrenoMetal.bundle`、`libvulkan_freedreno.dylib`、`BaldurMetalGL.bundle` 及旧 Turnip 启动参数（`tu-cb=0 ci-mps=0 m2v-msaa=1`）；
  - 启动参数切换为纯原生 Metal 配置 `agx-glbundle=2 agx-nmone=0 agx-nmfb=0 agx-nmv2=/`。

### 刷机说明（12 GB / 16 GB 双内存版本）
- 只需更新 `macos_esp`（`boot_b` UEFI 与 v0.2.5 相同，附件仅供首次安装）：16 GB 机型刷入 `baldur-macos-esp-16gb.img.gz`，12 GB 机型刷入 `baldur-macos-esp-12gb.img.gz`，严禁混刷。

## [v0.2.17] - 2026-12-28

> **正式迁移至原生 Metal GPU 驱动 `NMAdrenoMetal`（AIR → NIR → IR3 → PM4，Issue #7）**，同时保留 `NativeAdrenoMetal`（Turnip）同卷并存及 `agx-nmfb` 自动回退看门狗；合入社区 PR #14 无损加密跨设备剪贴板桥接工具 `baldur-clip-bridge`；并补全 Issue #13 中蓝牙 WCN7860 纯 BT 5.0 Extended LE 模式拦截（拦截 `0x2006..0x200a` 并在 `0x2003` 前即开启 `0x2001` bit 12）。相关改动均已通过 ASan/UBSan 宿主回归测试与 arm64e 内核集合链接校验；启动异常时重启即自动回退 Android。

### 新特性与迁移
- **默认迁移至原生 Metal GPU 驱动 `NMAdrenoMetal` (`tools/build-baldur-project.py`, `tools/pack-baldur-esp.py`, `.github/workflows/build-baldur.yml`, Issue #7)**：
  - 将基于 `NativeMetal`（Adreno 840v2 `3a387b02da1a`）的 `NMAdrenoMetal.bundle` 打入 `Project` APFS 卷并签名入 `baldur.trustcache`，彻底绕过 `metal2vulkan` + Vulkan/Turnip 中间层，直通 `AIR → NIR → IR3 → PM4`；
  - 默认启用 `agx-glbundle=2 agx-nmone=0 agx-nmv2=/`：全系统进程（含 `WindowServer` 与所有 App）默认运行在 `NMAdrenoMetal`，OpenGL 走原生 `AppleMetalOpenGLRenderer`；
  - **双驱动安全回退**：`Project` 卷同时保留 `NativeAdrenoMetal.bundle`（Turnip）并保持 `agx-nmfb` 自动回退看门狗激活（`agx-nmone=0`）——若 `WindowServer` 连续 2 次无画面退出，当次启动自动回退至 `NativeAdrenoMetal`，避免黑屏风险；打包脚本亦新增 `--gpu-backend {nativemetal,turnip}` 选项。
- **跨设备无损加密剪贴板桥接 (`tools/baldur-clip-bridge/`, PR #14，感谢 @fxxx23333)**：
  - 新增零依赖原生 Swift（`AppKit` + `CryptoKit`）双向无损剪贴板与访达文件直传工具（AES-256-GCM 加密、空闲 0 网络发包、~5.5 MB 内存占用），解决无 SEP 平台无法使用原生 Universal Clipboard 的痛点。

### 修复
- **补全 WCN7860 纯 BT 5.0 Extended LE 模式拦截 (`BaldurBtHciShim.h`, `hci_shim.cpp`, Issue #13)**：
  - 根因（`v0.2.16` 实机 `ioreg` 追踪）：① `bluetoothd` 启动时下发 `0x2007`（`LE_Read_Advertising_Physical_Channel_Tx_Power`）将 WCN7860 锁入 Legacy LE 模式，触发 `bcmAdvExtDisallowed`；② `0x2001`（`LE_Set_Event_Mask`）在 `0x2003` 完成前即到达，导致 bit 12（`LE_Extended_Advertising_Report`）未开启、`sm8750-bt-h4-le-reports = 0`。
  - 修复：在 `hasExtAdvFeature()` 下本地拦截 `0x2007`（返回 `status=0x00, tx_power=+4 dBm`）及 `0x2006/0x2008/0x2009/0x200a`（返回 `status=0x00`），确保零 Legacy LE 命令触碰 WCN7860；同时无论 `0x2001` 在 `0x2003` 之前还是之后到达，只要主机开启 bit 1 均自动置位 bit 12（`0x1000`），恢复 Extended Scan 上报与 AirDrop BLE Type 5 并发空口广播。

### 刷机说明（12 GB / 16 GB 双内存版本）
- 只需更新 `macos_esp`（`boot_b` UEFI 与 v0.2.5 相同，附件仅供首次安装）：16 GB 机型刷入 `baldur-macos-esp-16gb.img.gz`，12 GB 机型刷入 `baldur-macos-esp-12gb.img.gz`，严禁混刷。

## [v0.2.16] - 2026-12-28

> 修复 `v0.2.14`/`v0.2.15` 中 `bluetoothd` 下发 Legacy LE 扫描命令（`0x200b`/`0x200c`）将 WCN7860 锁定在 Legacy LE 模式，进而导致 `bcmAdvExtDisallowed` 静默丢弃所有 AirDrop BLE Type 5 唤醒广播的问题（Issue #13）。相关驱动改动已通过 ASan/UBSan 宿主回归测试，**完整镜像尚待实机验收**；启动异常时重启即自动回退 Android。

### 修复
- **保持 WCN7860 处于纯 BT 5.0 Extended LE 模式 (`BaldurBtHciShim.h`, Issue #13)**：
  - 当控制器在 `0x2003`（`LE_Read_Local_Supported_Features`）中声明支持 LE Extended Advertising（`leFeatures[1] & 0x10`）时，在 H4 TX 路径自动将标准 Legacy LE 命令翻译为 BT 5.0 Extended LE 版本后再发往 WCN7860，并将回包 opcode 映射回原命令：
    - `0x200b`（`LE_Set_Scan_Parameters`）→ `0x2041`（`LE_Set_Extended_Scan_Parameters`）；
    - `0x200c`（`LE_Set_Scan_Enable`）→ `0x2042`（`LE_Set_Extended_Scan_Enable`）；
    - `0x200d`（`LE_Create_Connection`）→ `0x2043`（`LE_Extended_Create_Connection`，保留原始 Command Status `0x0f` 状态码）。
  - 彻底避免 Legacy LE 命令进入 WCN7860 触发 `0x2035..0x203c` 返回 `0x0c`（`Command Disallowed`），恢复 AirDrop Type 5、AirPlay 与 NearbyInfo 的真实并发空口 BLE 广播，使隔空投送可正常唤醒附近休眠的 Mac 与 iPhone。
- **回归单测 (`hci_shim.cpp`)**：
  - 新增 `testLegacyLeToExtLeTranslation()`，覆盖 `0x200b/0x200c/0x200d` 翻译与回包映射及后续 `0xfd48..0xfd4d` -> `0x2036..0x2039` 并发广播路径，ASan/UBSan 全量通过。

### 刷机说明（12 GB / 16 GB 双内存版本）
- 只需更新 `macos_esp`（`boot_b` UEFI 与 v0.2.5 相同，附件仅供首次安装）：16 GB 机型刷入 `baldur-macos-esp-16gb.img.gz`，12 GB 机型刷入 `baldur-macos-esp-12gb.img.gz`，严禁混刷。

## [v0.2.15] - 2026-12-28

> 通用化外接 DisplayPort 的 DisplayID 1.x / 2.0 EDID 解析（彻底移除按机型硬编码的面板 quirk），并将外接 DP 帧缓冲预算从 `splash_region` 剩余窗口（16 GB 机型约 20.875 MiB）动态扩展至 32 MiB，修复 Tianma TL145MDMP01（`3072×1920@120Hz`）及同类高分外接显示器无信号问题（Issue #12）。相关驱动改动已通过 ASan/UBSan 宿主回归测试，**完整镜像尚待实机验收**；启动异常时重启即自动回退 Android。

### 修复与增强
- **通用化 DisplayID 1.x / 2.0 EDID 解析 (`DpEdid.h`, Issue #12)**：
  - 对齐 Linux `drm_displayid.c`，在 DisplayID 校验和通过后于任意数据块边界自动跳过全零尾部填充（常见于 `sectionLength=121` 的面板固件），同时仍严格拒绝非零残留字节或非尾部的 `tag=0, length=0` 损坏块。
  - 通用接受合法的 DisplayID 1.x / 2.x 独立扩展块（包括 `prodType == 0` 及多个独立 DisplayID 扩展块），移除此前按 `pnp/productCode` 写死的 ViewSonic `VX2758-2K-PRO` 与 Tianma `TL145MDMP01` 专属 quirk；多段续块（`extCount > 0`）一致性校验保持不变。
- **动态 32 MiB 外接 DP 扫描缓冲区 (`GopExtDisplay.h`, `NativeGopDisplay.cpp`, Issue #12)**：
  - 当未指定手动覆盖且 `splash_region` 剩余空间不足 32 MiB 时，自动申请 32 MiB 64 KiB 对齐的物理连续 DMA 缓冲区（`kIOMemoryMapperNone`），可容纳 `3072×1920×4`（22.5 MiB）与 `3840×2160×4`（31.6 MiB），申请失败时安全回退至 `splash_region`。
  - 通过 `gopext::isValidExtScanoutBuffer()` 严格验证物理地址落在 DPU SMMU L1[2..3] identity 映射区间 `[0x80000000, 0x100000000)` 且与主屏 FB 不重叠；映射为 `kIOMapWriteCombineCache` 前通过 cacheable 别名清零并 `dc civac` + `dsb sy` 到 PoC，避免旧 WB 脏缓存行驱逐污染 WC 扫描输出。
- **回归单测 (`dp_edid_aux_stress_host.cpp`, `gop_host.cpp`)**：
  - 新增 `TL145MDMP01` 实机 512B EDID 样本测试、任意厂商 ID 的 DisplayID 1.2/2.0 通用测试及非法尾部/版本负向测试；新增 `isValidExtScanoutBuffer` 与 32 MiB 高分模式准入单测，ASan/UBSan 全量通过。

### 刷机说明（12 GB / 16 GB 双内存版本）
- 只需更新 `macos_esp`（`boot_b` UEFI 与 v0.2.5 相同，附件仅供首次安装）：16 GB 机型刷入 `baldur-macos-esp-16gb.img.gz`，12 GB 机型刷入 `baldur-macos-esp-12gb.img.gz`，严禁混刷。

## [v0.2.14] - 2026-12-28

> 紧急修复 `v0.2.13` 中 WCN7860 固件崩溃循环导致 `en0` 断网（Issue #11），同时修复 `BaldurBtHciShim` 中 BLE MultiAdv 翻译触发 `status 712`（`0x12`）与 Legacy LE 模式下 `0x2036`/`0x2039=0x0c` 高频重试风暴（`bluetoothd` 占 14% CPU / 24 万次中断）。Wi-Fi 稳态恢复已在 16 GB 实机 `macos_nvram` 日志验证通过，蓝牙风暴修复已通过 ASan/UBSan 宿主回归测试与 arm64e 内核集合链接校验；启动异常时重启即自动回退 Android。

### 修复
- **修复 WCN7860 固件崩溃循环 (`Sm8750Wifi.cpp`, Issue #11)**：
  - 根因：`v0.2.13` 默认启用 `WMI_VDEV_TYPE_AP` + `TX_ENCAP_TYPE=RAW` 路径，在 WCN7860 `ath12k` 固件上触发 Q6 固件断言（`the firmware died`），导致 `en0` 关联后瞬间掉线并陷入重启循环。
  - 修复：将 `sm8750-wifi-awdl-tx` 默认改回 `0`（稳态 `WMI_VDEV_TYPE_STA` + `NativeWifi` 路径），保留 `v0.2.13` 合入的全部 8 项上游 `onepluspad-2pro-macos` Wi-Fi / `Sm8750AirLink` 修复与 `kAwdlInboxDataCap = 128` 邮箱扩容；实机日志确认 `en0` 正常 `active`、零崩溃、`Sm8750AirLinkState = awdl0-active`。
- **修复蓝牙 BLE MultiAdv `status 712` 与 `0x2036`/`0x2039=0x0c` 重试风暴 (`BaldurBtHciShim.h`, Issue #11)**：
  - 放宽 `0xfd4a`（`plen >= 8u`）与 `0xfd4d`（`plen >= 2u`）参数长度校验并对广播间隔钳位 `>= 0x0020`，修复 `StartAdvertising` 报 `status 712` (`0x12`)。
  - 实机 `macos_nvram` 日志显示 WCN7860 在进入 Legacy LE 模式后对 Extended Advertising（`0x2036`/`0x2039`）持续返回 `0x0c`（`Command Disallowed`），导致 `bluetoothd` 在 90 秒内高频重试 24.3 万次并占用 14% CPU；新增 `bcmAdvExtDisallowed` 锁存（在 `HCI_Reset` 时清除），首次收到 `0x0c` 后本地返回 `0x00` 彻底消除重试风暴。

### 刷机说明（12 GB / 16 GB 双内存版本）
- 只需更新 `macos_esp`（`boot_b` UEFI 与 v0.2.5 相同，附件仅供首次安装）：16 GB 机型刷入 `baldur-macos-esp-16gb.img.gz`，12 GB 机型刷入 `baldur-macos-esp-12gb.img.gz`，严禁混刷。

## [v0.2.13] - 2026-12-28

> 参考上游项目重写隔空投送（AirDrop / AWDL）驱动数据面，解决原驱动走控制面 `WMI_MGMT_TX_SEND`（6 Mbps 传统速率、每轮单帧、16 帧邮箱上限）导致的传输速率低下问题；同时同步上游 `onepluspad-2pro-macos` Wi-Fi 与 `Sm8750AirLink` 修复。全部驱动改动已通过 ASan/UBSan 宿主回归测试、ABI/PAC 门禁与 arm64e 内核集合链接校验，**完整镜像尚待实机验收**；启动异常时重启即自动回退 Android。

### 修复与增强
- **重写 AWDL / AirDrop 硬件数据面 (`WifiHw.h`, `WifiDp.h`, `WifiAwdlFrame.h`, `WifiAssoc.h`, `WifiAwdlBridge.h`, `Sm8750Wifi.cpp`)**：
  - **Beaconless `WMI_VDEV_TYPE_AP` + Per-Peer 硬件 AST**：参考 `OPPO-Pad-Mini-macOS-Release` 将 AWDL VDEV 1 从单 Peer `WMI_VDEV_TYPE_STA` 升级为无信标 RAW `WMI_VDEV_TYPE_AP`（`TX_ENCAP_TYPE=RAW` / `RX_DECAP_TYPE=RAW`），并新增最多 8 槽位非阻塞单播硬件 AST Peer 状态机（`WMI_PEER_CREATE` -> `HTT_PEER_MAP` -> `DefaultRouting` -> `REO QoS/NonQoS` -> `WMI_PEER_ASSOC(VHT80 2SS LDPC)` -> `AUTHORIZE=1`，支持 LRU 淘汰与干净退网）。
  - **TCL Bank 1 RAW 硬件批量发包**：新增 `kDpBankAwdlRaw`（`encap_type=RAW | addrx_en | addry_en | vdev_check`）与 `dpAwdlTxSetup()` / `dpStageAwdlTx()`，将单播 AWDL 数据帧封装为 26 字节 802.11 **QoS-Data (`0x88`, TID 0)** RAW 帧直通硬件 `TCL1_DATA` 环（每轮最多批量提交 64 帧 + 单次 doorbell，启用 HT/VHT80 MCS 速率控制与硬件 A-MPDU 聚合）；`en0` 断开时仍可独立发包，在线时保留 25% TX 缓冲防止饿死 `en0`；组播及对端建链前首包自动回退 WMI 发包不丢帧。
  - **邮箱扩容与零休眠突发调度**：`kAwdlInboxDataCap` 从 16 提升至 128；`waitForTx()` 在 `hasReadyTclTx()` 时零休眠续发；`sm8750-awdl` IORegistry 属性新增 `tcl=<sent>(ok=...,er=...,fw=...)` 遥测，并保留启动参数 `sm8750-wifi-awdl-tx=0` 可随时切回旧版 STA/WMI 路径。
- **同步上游 `onepluspad-2pro-macos` Wi-Fi & `Sm8750AirLink` 修复**：
  - **AWDL 隔离下 A-MSDU 与 RX 错误链修复 (`WifiDp.h`, `WifiAwdlFrame.h`, `WifiHtVht.h`, `WifiSta.h`)**：合入 `c9a186e1`、`a808791d`、`688ca69e`、`25c95c6e`、`e4b24e28`、`93fa3939`，修复 AWDL 接收过滤开启时多子帧 A-MSDU 丢失 `mpdu_start` 元数据、多缓冲 RX 错误链泄漏缓冲、延迟 `HTT_PEER_MAP` 记录及 VHT 80/160 MHz 信道解析问题。
  - **事件驱动 `Sm8750AirLink` 队列与 `wifip2pd` 重启修复 (`Sm8750AirLink/*`, `awdl-abi.py`)**：合入 `bf8b4fa0` 与 `67acb65c`，移除 100 ms/1 s `bsdPollTimer_` 轮询定时器改为 `enable`/`disable`（槽位 272/273）事件驱动，并让影子主接口继承 `en0` 名称（槽位 293 `getBSDInterface`）修复 `wifip2pd` 重启 30 秒超时。

### 刷机说明（12 GB / 16 GB 双内存版本）
- 只需更新 `macos_esp`（`boot_b` UEFI 与 v0.2.5 相同，附件仅供首次安装）：16 GB 机型刷入 `baldur-macos-esp-16gb.img.gz`，12 GB 机型刷入 `baldur-macos-esp-12gb.img.gz`，严禁混刷。

## [v0.2.12] - 2026-12-27

> 合并社区 PR #10 修复隔空投送（AirDrop / BLE MultiAdv / AWDL 共存 / KeyStore FirstUnlock），并修复 AW99706A 背光最低亮度过亮且滑到底黑屏、默认关闭动态音量键防实体加减反置、以及恢复原生息屏锁屏。相关驱动与逻辑已通过 ASan/UBSan 宿主回归测试，**完整镜像尚待实机验收**；启动异常时重启即自动回退 Android。

### 修复与增强
- **隔空投送（AirDrop）发现、BLE 广播与 `en0`/`awdl0` 共存（PR #10，感谢 @fxxx23333）**：
  - **BLE MultiAdv 翻译 (`BaldurBtHciShim.h`)**：新增 `BcmAdvTrans` 状态机，将 `bluetoothd` 回退发送的 Broadcom MultiAdv VSC（`0xfd48..0xfd4e`）翻译为 WCN7860 标准 BT 5.0 扩展广播命令（`0x2035..0x203c`），解决 `Server.LE.Advertise` 卡死在 `stack:OFF` 导致 AirDrop BLE Type 5 唤醒信标被丢弃的问题；同时补齐未知 VSC 参数回显与二次开关蓝牙 `0xfe29` 扫描翻译（保留 Y700 的 `0xfce2`/`0xfe6e` 处理）。
  - **Wi-Fi / AWDL 共存 (`WifiAwdlBridge.h`, `Sm8750Wifi.cpp`)**：仅在收到外部 AWDL 对端 Action 帧（`peerHeard`）后开启 HTT MD/MO 接收过滤，并在 AWDL 关闭时清理排队帧（`dropQueued()` / `bringupDue()`），避免 `awdl0` 空闲时把 `en0` 单播流量拉出 REO 重排单元。
  - **KeyStore `FirstUnlock` 与 `selector 43` (`KeyStoreStandIn.cpp`)**：移植 `FirstUnlock`、selectors `142`/`150`/`23` 与基于 `com.apple.kec.corecrypto` 的软件 EC/Kyber `selector 43`，修复 `sharingd`/`rapportd` 身份证书不可用报错。
  - **系统偏好与共存脚本 (`tools/build-baldur-project.py`, `xnu-kit/image/project-links.sh`, `tools/baldur-airdrop-coexist.sh`)**：开机默认写入 `PINPairingAirDrop = false`（允许同 Apple ID 设备在「所有人」模式下证书互认，不覆盖用户手动设置）、创建 `/private/etc/bluetool/SkipBluetoothAutomaticFirmwareUpdate` 并清理旧版 `ScanEnhancements` 覆盖；提供可选用户态共存脚本 `tools/baldur-airdrop-coexist.sh`。
- **背光亮度曲线与最低亮度防黑屏 (`BaldurBacklight` / `Backlight.cpp`, `BacklightLogic.h`)**：
  - 根因：此前 `baldurMode` 将一加平板 2 Pro 的 KTZ8868 指数调光表（最低档即 4.8% 电流，3% 亮度处高达 42.6%）直接乘 2 写给线性 DC 调光的 Awinic AW99706A，导致低亮度档位过亮；同时滑块拉到底（`0 nits`）直接关断 `0x0D`，出现最后一点断崖黑屏。
  - 修复：在 `baldurMode` 下改用 `baldurNitsToCode12()` 将 CoreBrightness 的 `nits` 线性映射到 AW99706A 12-bit 范围 `[16, 4095]`，并将滑块最底（`0 nits`）钳位在最低有效亮度 `16`（约 0.39% 电流，柔和暗光不黑屏），仅在 `BaldurBacklightDisplay(0)` 息屏/休眠时真正关闭背光。
- **默认关闭动态音量键 (`tools/baldur-osk/baldur-osk.m`)**：将 `baldur-osk` 动态音量键默认设为关闭（`BaldurDynamicVolumeKeysV2`），确保各旋转方向下实体 `+` 键始终为音量加、实体 `-` 键始终为音量减（需要随方向自动切换仍可在控制中心手动开启）。
- **恢复原生息屏锁屏 (`tools/build-baldur-project.py`)**：移除 `firstboot.sh` 每次开机强制写入 `DisableScreenLock = true` / `askForPassword = 0` / `sysadminctl -screenLock off` / `pmset displaysleep 0` 的旧逻辑，增加一次性迁移恢复原生息屏锁屏（`baldur-osk` 已支持在原生锁屏界面上方弹出虚拟键盘输入密码），此后完全尊重「系统设置 → 锁定屏幕」中的用户配置。

### 刷机说明（12 GB / 16 GB 双内存版本）
- 只需更新 `macos_esp`（`boot_b` UEFI 与 v0.2.5 相同，附件仅供首次安装）：16 GB 机型刷入 `baldur-macos-esp-16gb.img.gz`，12 GB 机型刷入 `baldur-macos-esp-12gb.img.gz`，严禁混刷。

## [v0.2.11] - 2026-12-27

> 修复 2560×1440 高刷新率（120/144/165/170/185 Hz，如优派 VX2758-2K-PRO）外接 DP 全屏红色（`INTF0` 持续欠载）问题。改动已通过 `baldur_dp_host` 新增高刷双 LM 回归测试与 EDID/AUX 压测，**尚待实机验收**；启动异常时重启即自动回退 Android。

### 修复
- **高刷 2K 外接 DP 全屏红色 / `INTF0` 持续欠载 (`Sm8750Dp` / `BaldurDpEngine.h`)**：
  - 根因：此前 `enableDpu13Scanout()` 仅按水平分辨率 `outW > 2560` 决定是否启用双 Layer Mixer（`dual_lm`），导致 `2560×1440 @ 185 Hz`（像素时钟 `734.26 MHz`，以及 `120–170 Hz` 的 `483–680 MHz`）仍以单 LM（`dual=0`）运行；而 SM8850 MDP 核心时钟为 `532 MHz`，单 LM 单拍最多输出 1 像素（`532 MHz < 734.26 MHz`），导致 `INTF0` 每帧必发欠载（`ur=1`）并刷出硬件欠载色 `kIntfUnderflowColor`（纯红 `0xff0000ff`）。
  - 修复：对照 Linux `dpu_encoder_get_topology`，当 `outW > 2560` **或** `modePixelKhz > mdpClkKhz * 9 / 10`（532 MHz 下约 `478.8 MHz`）时自动启用双 LM（`DMA0/DMA1 -> LM2/LM3 -> MERGE_3D_1 -> INTF0`，单拍 2 像素、吞吐翻倍至 ~1064 MHz）；60–100 Hz 常规模式继续使用单 LM。

### 刷机说明（12 GB / 16 GB 双内存版本）
- 只需更新 `macos_esp`（`boot_b` UEFI 与 v0.2.5 相同，附件仅供首次安装）：16 GB 机型刷入 `baldur-macos-esp-16gb.img.gz`，12 GB 机型刷入 `baldur-macos-esp-12gb.img.gz`，严禁混刷。

## [v0.2.10] - 2026-12-27

> 修复优派 VX2758-2K-PRO 外接 DP 无法出图，集成 `baldur-osk` 控制中心 Liquid Glass「旁路供电」卡片（PR #4），并整合 SwiftBar 轻量监控与免 CLT 刷新率切换（PR #5）及上游社区修复补丁。`Sm8750Dp` 改动已通过离线 EDID 样本正负向单测，`baldur-osk` 控制中心旁路供电卡片已在 `v0.2.9` 实机验证通过；本版完整镜像**尚待实机验收**，启动异常时重启即自动回退 Android。

### 修复
- **优派 VX2758-2K-PRO 外接 DP 无法出图 (`Sm8750Dp` / `DpEdid.h`)**：针对该显示器（`pnp=0x5a63`, `productCode=0x1f3f`）第 3 块 DisplayID 1.2 中 `product_type=0` 及 58 字节全零尾部放行，保留完整两层校验与时序/链路筛选；离线测试样本已恢复 14 组时序（首选 `2560×1440 @ 60 Hz`）。
- **双系统启动菜单动态启动 LUN (`tools/baldur-boot-gui/`)**：`dualboot_bootmenu/service.sh` 与 `deploy_dualboot_gui.sh` 不再硬编码 `/dev/block/sde`，改为通过 `readlink -f /dev/block/by-name/boot_a` 动态解析启动 LUN（兼容 `sdd` / `sde`），并校验 `SET_TRIES1_OK!` 与失败自动回退 Slot A。

### 新增与社区工具集成
- **控制中心「旁路供电」卡片 (`baldur-osk`，PR #4)**：在菜单栏 Liquid Glass 控制中心新增 5 档一键旁路供电切换（`关闭` / `60%` / `70%` / `80%` / `90%`），零 `sudo` 直写 `BaldurPower` 的 `baldur-charge-limit`，实时显示「直供中 / 充电中 / 未接电源」并持久化至 `NSUserDefaults`；本版已重编内置 `baldur-osk` 并更新 TrustCache。
- **SwiftBar 轻量硬件监控与免 CLT JXA 刷新率切换 (`tools/baldur-status/`，PR #5)**：零 `top` 轮询 5 秒刷新插件、最小权限 `sudoers.d` 白名单及无需 Xcode Command Line Tools 的 JXA 版 `baldur-set-hz`。
- **上游社区修复同步 (`fxxx23333/y700-gen5-macos-bugfixes`)**：
  - `tools/baldur-power-policy/install_power_policy.sh` 新增插电三档温控自适应（`<45°C Perf / 45–50°C Balanced / ≥50°C Quiet`，带回差防抖）；
  - 新增 `tools/baldur-uuremote/uu_pure_controller.sh`（UU 远程纯主控模式防开机闪退）；
  - 新增 `tools/baldur-deskflow-bridge/`（Mac/Y700 跨设备触控板手势桥接）；
  - 更新 `tools/baldur-tcc-statustrio/patches/status-trio-y700-power-telemetry.patch`（高压 PPS `IBUS=0` 盲区 `Sm8750Thermal` 实时负载估算回退，详见 #6）。

### 刷机说明（12 GB / 16 GB 双内存版本）
- 只需更新 `macos_esp`（`boot_b` UEFI 与 v0.2.5 相同，附件仅供首次安装）：16 GB 机型刷入 `baldur-macos-esp-16gb.img.gz`，12 GB 机型刷入 `baldur-macos-esp-12gb.img.gz`，严禁混刷。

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
