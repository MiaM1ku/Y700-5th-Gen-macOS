<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 设计提案：`baldur` microSD 读卡器（SDHC2 + BH201）

状态：已确认。只读版（步骤 1–3 与休眠恢复）已实现并链接通过，待实机验证；写入（步骤 4）未实现。

引用来源：

- **live FDT**：`boards/baldur/live-fdt.dtb`（反编译行号取自 `build/baldur-live-fdt.dts`）
- **tb323fu-linux**：同机型 Linux 移植，提交 `6556eb0`
- **Linux v7.0**：`sdhci-msm.c`、`gcc-kaanapali.c`、`pinctrl-kaanapali.c`、`kaanapali.dtsi`

## 1. 问题与价值

macOS 下插入 microSD 没有任何反应：`xnu-kit` 中没有 SDHCI 驱动（`README.md:95` 标为“暂不支持”）。
用户因此不能用卡扩容，也不能经卡与 Android 交换文件。

硬件可用：tb323fu-linux 的 `baldur-storage.dtsi` 启用了同一插槽，补丁 `0225` 说明其默认以 100 MHz 运行。

端到端前置条件中有一项**未核实**：内核集合保留清单 `desktop-kc-keep.txt` 里没有 exFAT/FAT 条目。
驱动能提供 `/dev/diskN`，但 macOS 27 能否挂载 exFAT/FAT（经 FSKit 或 kext）要在真机上确认。APFS 卡不受此影响。

## 2. 参照与起点

起点是缺少驱动，没有需要修正的错误行为。需要的硬件事实如下。

| 项目 | 值 | 来源 |
| --- | --- | --- |
| 控制器 | `0x08804000`，长 `0x1000`，`sdhci-msm-v5` | live FDT:17520 |
| 中断 | SPI 207（hc）、SPI 223（pwr），高电平 | live FDT:17525 |
| SMMU | SID `0x540`，`dma-coherent` | live FDT:17534 |
| AHB / APPS 时钟门 | GCC `+0x14014` / `+0x14004`，bit 0 | `gcc-kaanapali.c:2788,2801` |
| APPS RCG | GCC `+0x1401c`；400 kHz = XO/12 × 1/4；25/50/100 MHz = GPLL0_EVEN/12、/6、/3 | `gcc-kaanapali.c`，`ftbl_gcc_sdcc2_apps_clk_src` |
| 复位 | GCC `+0x14000`，assert 与 deassert 后各等 200 µs | `gcc-kaanapali.c:3418`，`sdhci_msm_gcc_reset` |
| 卡电源 VDD | `pmh0101` LDO9，2.96–3.008 V | live FDT:8142 |
| IO 电源 VDD-IO | `pmh0101` LDO8，1.8–3.008 V | live FDT:8124 |
| 焊盘 | TLMM `+0xdd000`：CLK 拉 14 / 驱动 6，CMD 11 / 3，DATA 9 / 0；6 mA | `pinctrl-kaanapali.c:1734`，live FDT:5895 |
| 卡检测 | GPIO55，高有效；Linux 移植取消了上拉 | live FDT:17552，`baldur-storage.dtsi` |
| CX | 100 MHz 需要 NOM 档 | `kaanapali.dtsi:942` |
| 上电延时 | 100 ms | `baldur-storage.dtsi` |

三个影响实现的行为：

1. **不用 SDHCI 内部分频器**，频率由 GCC 决定（`sdhci_msm_set_clock`）。
2. **供电与电平切换要应答 pwr 中断**：读 `0x240`，清 `0x248`，电源就绪后写 `0x24c`（`sdhci_msm_handle_pwr_irq`）。不应答则总线不上电。
3. **BH201 retimer 默认不配置**。补丁 `0225`：100 MHz 下 SDR104 不需校准；202 MHz 时控制器自身调谐会通过，但部分卡读取仍有 CRC 错误。

## 3. 最小机制

新模块 `Sm8750Sdhc`（`drivers/soc/sdhc/`）。板级参数进 `boards/baldur/board.toml`。

复用：

- `BlockIOQueue`：异步 I/O 与刷新屏障
- `Sm8750AppsSmmuGuard` + `SmmuIdentity.h`：SMMU 上下文
- `Sm8750TlmmIrq.h`：GPIO55 插拔中断
- `CmdDb.h` 与 DRV-2 锁：RPMh 投票

单一路径：

- 识别 400 kHz → 1.8 V 切换 → 4 位 SDR104 时序，**固定上限 100 MHz**（约 50 MB/s 理论值）。这是 Linux 移植的默认工作点。不支持 1.8 V 的卡走 SD 规范的 High Speed 50 MHz。
- 不写 BH201。它的配置命令是 CMD24、地址 0，只有卡处于 standby 时才会被忽略；时机出错就会覆盖卡的 0 号扇区。
- 64 位 ADMA2。设备内存在 4 GiB 以上，32 位描述符不够用。
- 所有传输经驱动自有的 512 KiB 缓冲区，再复制给调用方。调用方的内存从不交给硬件，也就不需要扣住缓冲区。
- 发布为可移除、可弹出的 `IOBlockStorageDevice`，接口标为 `Secure Digital`。
- 拔卡时在途请求立即结束，复位数据线、关闭供电后撤下介质。
- 睡眠前排空并刷新、关卡电；唤醒后重新识别并核对 CID，不同则按换卡处理。

两处与现有代码相关的问题：

- **`SmmuIdentity.h:44` 写死了 USB 的 SID `0x40`**。冲突检查对 `0x540` 无效；USB 在用时，SDHC 的上下文还必定被拒绝。已改为使用 `planSmmuIdentity` 传入的 stream，并补测试。USB 行为不变。
- **CX 不投票**。DRV-2 每个资源只有一票，后写覆盖先写。本机 GPU 的 CX 由 GMU 投票，apps 侧只有引导链留下的一票；UFS 403 MHz 与 SDHC2 100 MHz 要求同为 NOM，UFS 已在此条件下运行。SDHC 自行投票只可能把它降低。
- **SN3 投票**。SDHC2 到内存走 aggre2（SN3）。真机日志列出 SN3 “no vote yet”，因此插卡时投票、拔卡时撤回，不与其他驱动冲突。

拆分（非测试行数为估算）：

| 步骤 | 内容 | 行数 |
| --- | --- | --- |
| 1 | `SmmuIdentity.h` 改用传入的 stream | ~10 |
| 2 | CX 投票聚合（已证实不需要） | 0 |
| 3 | 控制器上电、卡识别、只读块设备 | ~800 |
| 4 | 写入、刷新、弹出 | ~200 |
| 5 | 睡眠与唤醒 | ~120 |

不在范围内：202 MHz 与 retimer 校准、从 microSD 启动、CQHCI、SDIO/eMMC、UHS-II。

## 4. 验证

宿主机测试（ASan/UBSan）须能抓到以下错误：

- SMMU：另一 stream group 已占用 `0x540` 时必须拒绝；现有代码会漏过。
- CSD v1/v2/v3 容量换算；SDSC 按字节寻址，SDHC/SDXC 按块寻址。
- ADMA2：4 GiB 以上地址、单描述符长度上限、未对齐分段。
- 卡状态机：CMD8 无响应、ACMD41 超时、CMD11 失败、写途中拔卡。

真机验收，按顺序：

1. 未插卡启动：桌面、UFS、USB、Wi-Fi、GPU 与现状一致。
2. 只读：`dd` 读取 1 GiB，SHA-256 与 Android 下读取同一区段一致。
3. 读写：专用测试卡写入 4 GiB 后重新插拔，校验一致。
4. 插拔 20 次、休眠唤醒 10 次，无 panic、无 SMMU fault。
5. 挂载 exFAT、FAT32、APFS 各一张。

未测试的部分在发布说明中写明。

## 5. 影响范围与安全边界

- **受保护分区**：不涉及。驱动只访问 SDHC2，不接触 UFS。
- **SMMU**：为 SID `0x540` 新增一个 stage-1 上下文，只映射驱动自有的缓冲区与描述符页。
- **PMIC**：只经 RPMh 投票 LDO8/LDO9，不写 SPMI 寄存器。
- **写盘**：第 4 步起可写用户的卡。卡上可能有 Android 数据，macOS 对无法识别的卡会提示“初始化”，误点会清空，需在用户文档中说明。

## 已确认的取舍

1. 整体超过 300 行，按上表拆分实现。
2. 先交付只读版，真机通过后再开放写入。
3. 速度上限 100 MHz，202 MHz 以后另提。
