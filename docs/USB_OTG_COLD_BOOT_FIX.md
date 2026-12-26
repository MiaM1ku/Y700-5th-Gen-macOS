# 解决 Y700 五代刷 macOS 后 USB-C OTG 外接键鼠 / 扩展坞无响应（UEFI 冷启动未开启 USB30 电源域）

> 社区排查、脚本与补丁来源：[`fxxx23333/y700-gen5-macos-bugfixes`](https://github.com/fxxx23333/y700-gen5-macos-bugfixes)

适用设备：**联想拯救者 Y700 五代（`TB323FU` / `baldur`，高通 SM8850 / kaanapali）**，原生运行 macOS 27.3（`MiaM1ku/Y700-5th-Gen-macOS` `v0.2.8` 及同内核版本）。

> 位于 [`tools/baldur-boot-gui/BaldurBootGui.efi`](../tools/baldur-boot-gui/BaldurBootGui.efi) 的一键修复二进制（v1.2，SHA-256 `fffd6c77d4eafab719139ed514775146a7f3cf6f217e352796a92c97acdac568`）同时内置了图形双系统启动菜单，完整源码与构建工具链见 [双系统图形启动菜单](./DUALBOOT_BOOT_GUI.md)。

---

## 一、前因后果（问题现象与实机根因）

### 1. 问题现象
- 脱离电脑线刷、直接从安卓（ColorOS / ZUXOS）重启进入 macOS 27.3 后，将 USB-C 键鼠、无线接收器或扩展坞插入平板长边 / 短边 USB-C 口，系统完全无反应；
- macOS 中看不到外接 USB 设备，但此时如果平板从连接电脑的 fastboot / ADB 状态启动进 macOS，有时却能识别。

### 2. 底层根因（实机 `ioreg` 与源码定位）
在平板 macOS 终端抓取 `ioreg -l -r -c Sm8750UsbHost -d 1`，定位到直接原因：

```text
"sm8750-usbhost-pm"   = "state=stuck (boot-failed) ... devs=0"
"sm8750-usbhost-host" = "baldur boot start FAILED (the core is not powered/clocked: nothing written)"
"baldur-usbhost-diag" = "... | GDSC=0222f801"
```

对照 SM8850 (`kaanapali`) 时钟/电源域寄存器及上游 `Sm8750UsbHost.cpp` 源码：
1. **`GCC_USB30_PRIM_GDSC` (`0x00139004`) 处于折叠断电状态**：
   - `0x0222f801` 中 `bit 0 (SW_COLLAPSE) = 1`、`bit 31 (PWR_ON) = 0`；
   - 未插电脑线重启时，高通 XBL / ABL 固件不会主动给 DWC3 USB30 控制器上电；
2. **`Sm8750UsbHost` 启动门控直接放弃初始化**：
   - `Sm8750UsbHost.cpp` 中的 `glueClocked()` 检查 `gdscOn(load(0x00139004))` 失败后直接返回 `the core is not powered/clocked: nothing written`，不会自行解除 GDSC 折叠，从而导致整个 xHCI 宿主栈永远停留在 `state=stuck (boot-failed)`。
3. **在 UEFI 中直接读写 `0x00139000` 会触发异常的坑**：
   - `boot_b` 固件的 `MemoryMapLib.c` 在 GCC 区域只映射了 `UFS_GCC` (`0x00177000`, 4 KiB)，**没有映射 USB30 GCC (`0x00139000`)**；
   - 如果 UEFI 驱动未经映射直接访问 `0x00139004`，会立刻触发 `ArmCpuDxe Synchronous Exception` 卡死在启动阶段。

---

## 二、修复原理与实机对比

`BaldurBootGui.efi` v1.2 在交权给 `UniXNU` 启动 macOS 内核之前，执行以下安全的 SM8850 USB30 冷启动流程（`baldur_power_on_usb30()`）：

1. **动态页表映射 + 硬件安全探测（零崩溃保障）**：
   - 先通过 `EFI_DXE_SERVICES`（`AddMemorySpace(EfiGcdMemoryTypeMemoryMappedIo, 0x00139000, 0x1000, EFI_MEMORY_UC)` + `SetMemorySpaceAttributes`）及兜底 `EFI_CPU_ARCH_PROTOCOL->SetMemoryAttributes` 将 `0x00139000` 映射到 UEFI EL1 页表；
   - 在任何寄存器读写前，执行 ARM64 硬件地址翻译探测指令 `AT S1E1R` + `MRS PAR_EL1`（检查 `PAR_EL1.F == 0`），**确认物理页已真正映射才允许访问**，彻底杜绝异常崩溃；
   - 全部 MMIO 访问使用单条 `ldr`/`str + dsb sy`（完全兼容高通 Gunyah EL2 Hypervisor）。
2. **SM8850 (`kaanapali`) 精确寄存器上电序列**：
   - 校验固件放行寄存器 `TCSR dyn_en_dis`（`0x01FC6000 == 0xF`）；
   - 清除 `GCC_USB30_PRIM_GDSC`（`0x00139004`）的 `SW_COLLAPSE`（bit 0），轮询 `PWR_ON`（bit 31）就绪；
   - 对 `GCC_USB30_PRIM_BCR`（`0x00139000`）执行 20 µs 复位脉冲；
   - 开启 SM8850 全部 5 路 USB30 分支时钟（注意偏移与 SM8750 不同）：`ClkCfgNoc (0x90)`、`ClkAggre (0x94)`、`ClkMaster (0x18)`、`ClkSleep (0x28)`、`ClkUtmi (0x2C)`；
   - 配置 `RcgMaster`（`0x34/0x38` → 200 MHz `0x105`）与 `RcgUtmi`（`0x4C/0x50` → 19.2 MHz TCXO `0x0`）；
   - 使能 `TCSR_USB2_CLKREF_EN`（`0x01FD505C` bit 0）。
3. **启动提示可视化**：
   - 选中 macOS 后底部状态栏会显示 `Starting macOS 27.3 (USB30 ON)...`（或已开启时显示 `USB30 READY`）。

### 实机修复前后 `ioreg -l -r -c Sm8750UsbHost -d 1` 对比

| 检查项 | 修复前（脱离电脑冷启动） | 修复后（`BaldurBootGui.efi` v1.2） |
| --- | --- | --- |
| `GCC_USB30_PRIM_GDSC` | `0222f801`（`SW_COLLAPSE=1, PWR_ON=0`） | **`fa22f800`**（`SW_COLLAPSE=0, PWR_ON=1`） |
| `sm8750-usbhost-pm` | `state=stuck (boot-failed)` | **`state=running (live)`** |
| `baldur-usbhost-state` | 无（未初始化） | **`id=33313130/3230302a ... ok=1`** |
| `sm8750-usbhost-host` | `baldur boot start FAILED (the core is not powered/clocked)` | **`host live \| Sm8750XhciHost attached \| PORTSC 0e000e03`** |
| 外接 USB 设备 | `devs=0`（键鼠/扩展坞无反应） | **`devs=3 (2717:50d2)`**（480 Mbps 高速枚举，键鼠正常使用） |

---

## 三、修复后的影响与注意事项

1. **进入 macOS 后等待约 15 秒**：上游 `unixnu` 默认配置了 `sm8750-usbhost-delay=15`，进入桌面约 15 秒后 xHCI 控制器上线并开始识别外设，属正常行为。
2. **双 USB-C 口行为**：长边口（底口，`gpio30=0`）为默认优先接口；若插在短边口（侧口，`gpio30=1`），`Sm8750UsbHost` 空载轮询会自动切换检测，建议优先插**长边口**或带供电的 USB-C 扩展坞。
3. **VBUS 5V 供电说明**：部分高功耗外设（如机械键盘开满 RGB、移动硬盘）建议使用带 PD 供电的 USB-C Hub，普通鼠标/无线接收器/低功耗键盘直连即可工作。
4. **安全回退机制完全保留**：本补丁仅修改 `macos_esp` 分区内的 `EFI/UniXNU/Drivers/BaldurBootGui.efi` 与 `unixnu.toml`，**不碰 `boot_a` / `efisp` / 任何安卓分区**；如遇异常，长按 **电源键 + 音量减 15 秒** 即可通过 `tries=1` 自动回到安卓。

---

## 四、使用方法

在**安卓系统（已 Root，Slot A）**下，用数据线连接平板**长边 USB-C 口**到电脑，在电脑终端在仓库根目录执行：

### 1. 一键安装到 `macos_esp`
```bash
chmod +x tools/baldur-boot-gui/deploy_otg_fix.sh
./tools/baldur-boot-gui/deploy_otg_fix.sh install
```
脚本会自动：
- 校验当前处于安卓 Slot A 且具备 Root 权限；
- 备份原有 `unixnu.toml`（`unixnu.toml.pre_otg_gui.bak`）和原有 `BaldurBootGui.efi`（如有）；
- 将 `BaldurBootGui.efi` v1.2 写入 `macos_esp/EFI/UniXNU/Drivers/BaldurBootGui.efi` 并做 SHA-256 校验；
- 在 `unixnu.toml` 的 `BaldurButtonsDxe.efi` 之后注册 `Drivers/BaldurBootGui.efi` 并将 `timeout` 设为 `0`。

### 2. 重启进入 macOS 验证
重启进入 macOS（若未安装自动菜单触发模块，可在安卓端运行 `/data/adb/boot-macos.sh`；若希望每次重启都能图形化选系统，请配合安装 [双系统图形启动菜单](./DUALBOOT_BOOT_GUI.md) 中的 KernelSU 模块）。

进入 macOS 约 15 秒后，可在平板终端执行以下命令确认已生效：
```bash
ioreg -l -r -c Sm8750UsbHost -d 1 | grep -E "sm8750-usbhost-pm|baldur-usbhost-diag|sm8750-usbhost-host"
```
看到 `GDSC=fa22f800` 及 `state=running (live)` 即表示成功。

### 3. 一键卸载 / 恢复原版 `unixnu.toml`
```bash
./tools/baldur-boot-gui/deploy_otg_fix.sh uninstall
```
