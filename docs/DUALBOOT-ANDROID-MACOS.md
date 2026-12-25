# Android + macOS 双系统方案（`TB-323FU` / `baldur`，兼容锁 BL + `efisp`）

## 1. 当前实机验证的引导链设计（A/B 双槽单次启动方案）

在 **拯救者 Y700 5代（`TB-323FU`，代号 `baldur`）** 上，项目当前采用 **锁 BL（免解 `efisp`）+ A/B 双槽单次安全回退** 架构：

- **槽位 A（`boot_a`）**：完整保留原厂 Android（ZUI / ColorOS + KernelSU Root），日常升级 macOS 时完全不修改 `boot_a`。
- **槽位 B（`boot_b`）**：存放基于本机原厂 `boot` 备份重打包的 96 MiB SM8850 UEFI 镜像（`boot-baldur-uefi-v4.img`，内置 `baldurPkg` + `UniXNU.efi`）。
- **单次启动保护**：在 Android Root 下写入 `macos_esp` 后，通过 `IBootControl` 编号 `9` 切至槽位 B，并运行 `/data/local/tmp/baldur-set-tries1 /dev/block/sde` 将 `boot_b` 的剩余尝试次数设为 `1`（`tries=1, successful=0`），同时保证 `boot_a` 保持 `successful=1`。

```text
开机 → XBL → ABL（锁 BL / 绿标，efisp 内存放行 boot_a / boot_b）
       ├─ 默认（槽位 A，boot_a）──────→ 原厂 Android（ZUI / ColorOS + KernelSU）
       └─ 单次切换（槽位 B，tries=1）─→ SM8850 UEFI (baldurPkg) → UniXNU.efi
            ├─ macOS 27.3 ──→ 读取 macos_esp（kernel.macho / ADT / TrustCache / Project 叠加盘）→ XNU EL1
            └─ 任意重启 / 异常 ──→ tries=1 耗尽，下次开机自动回退槽位 A（Android）
```

> **说明（单槽 Stage 0 备选架构）**：实测 `TB-323FU_9008_ZUI_18.0.12.104(GLOBAL)` 原厂 `boot.img`（Android Boot Header v4，96.00 MiB）内含 38.10 MiB GKI 内核且 `ramdisk_size = 0`，剩余约 57.9 MiB 空间理论上支持将 Stage 0 与 UEFI 同装进 `boot_a`。但实机日常使用中，**A/B 双槽隔离方案**不会改动原厂 `boot_a`，回退链路更简单可靠，因此作为当前标准方案（详细操作见 [docs/FLASHING_AND_DUALBOOT.md](FLASHING_AND_DUALBOOT.md)）。

---

## 2. 内置 UFS（LUN 0）分区规划

> **注意**：不要手动计算或输入 LBA 偏移量。请直接在已 Root 的 Android 系统中运行本仓库的 [tools/baldur-partition.sh](../tools/baldur-partition.sh)（底层调用 Android 自带 `/system/bin/sgdisk` 长参数），脚本会自动识别当前底包并保持 `userdata` 之前的所有原厂保护分区（原厂 ZUI 为 15 个，ColorOS 17 为 13 个，含 `oemowninfo`、`persist`、`super`、`vbmeta_system_*` 等）一字节不动，仅缩小 `userdata` 并在其后方新建三个 macOS 分区。

首次缩小 `userdata` 需要在 Recovery 格式化一次 `userdata`（清空一次 Android 用户数据）；完成后，后续更新 `macos_esp` 均 100% 无损。

| 分区名 | 文件系统 | GPT Type GUID | 推荐大小（512 GB 机型） | 推荐大小（256 GB 机型） | 用途 |
| --- | --- | --- | --- | --- | --- |
| `userdata` | Android F2FS | `1B81E7E6-F50D-419B-A739-2AEEF8DA3335` | 剩余空间（约 321 GiB） | 剩余空间（约 83 GiB） | 原厂 Android 用户数据 |
| `macos_esp` | EFI System（FAT32，4096B 扇区） | `C12A7328-F81F-11D2-BA4B-00A0C93EC93B` | **1 GiB**（1024 MiB） | **1 GiB**（1024 MiB） | `UniXNU` 配置、XNU 内核、ADT、TrustCache、Project 叠加盘 |
| `macos_nvram` | Raw（固定自定义 GUID） | `7E0056A9-C6BC-4A77-BDBA-D5535F1C827B` | **8 MiB**（兼容 4–8 MiB） | **8 MiB**（兼容 4–8 MiB） | macOS NVRAM 与诊断日志回传分区 |
| `macos` | Apple APFS | `7C3457EF-0000-11AA-AA11-00306543ECAC` | **129 GiB**（≥ 129 GiB） | **129 GiB**（≥ 129 GiB） | macOS 27.3 主容器（128 GiB APFS + 4 MiB `SHNGDATA` 头） |

> **说明（为什么不把 macOS 安装在 microSD 卡上）**：`TB-323FU` 内置 UFS 4.1 带宽远高于 microSD，且 XNU 侧已具备原生 `NativeUfs` 驱动；macOS 侧的 microSD 驱动目前只读且待实机验证，microSD 更适合作为 Android 侧备份盘或 exFAT 大容量存储。

---

## 3. 安全回退保障

1. **自动单次切槽回退**：通过 `IBootControl` 切槽 B 并运行 `baldur-set-tries1 /dev/block/sde` 后，只要设备重启（无论从 macOS 菜单栏点击「重启到安卓」、在 `UniXNU` 菜单选择 `Restart to Android`，还是长按电源键强制重启），高通 ABL 都会因 `boot_b` 的 `tries=1` 耗尽而自动切回槽位 A（Android）。
2. **分区表备份**：`baldur-partition.sh` 写入前会自动备份原始 GPT（`sda-gpt-backup.bin`），请拉回电脑保存；还原单系统见 [docs/FLASHING_AND_DUALBOOT.md](FLASHING_AND_DUALBOOT.md)。
