# Android + macOS 双系统方案（`android-macos` 布局，兼容锁 BL + `efisp`）

## 1. 引导链设计（无需反复刷写 `boot_a`）

已从 `TB-323FU_9008_ZUI_18.0.12.104(GLOBAL)` 的原厂 `boot.img` 实测确认：
- 原厂 `boot.img` 为 **Android Boot Header v4**，分区总容量 **96.00 MiB**；
- 内部原厂 Android GKI 内核仅占 **38.10 MiB**（`39,954,944` 字节），`ramdisk_size = 0`；
- 剩余 **~57.9 MiB** 空间，完全足以与 `xnu-kit` 一样，通过 Stage 0（`~20 KiB`）+ SM8850 UEFI FD（`3 MiB`）与原厂 Android 内核**同装进 `boot_a`**（合计仅 ~41.2 MiB）。

配合 LTBox 写入 `efisp` 的 `gbl_root_baldur`，日常双系统切换流程如下：

```text
开机 → XBL → ABL (锁 BL / 绿标, efisp 内存放行 boot_a)
       └─ boot_a (Stage 0)
            ├─ 关机充电 / Recovery 参数 ──→ 直接跳转内嵌的原厂 Android 内核
            ├─ PMIC SDAM 一次性 Android 请求 ─→ 直接跳转内嵌的原厂 Android 内核
            └─ 默认 / 音量键 ────────────→ SM8850 UEFI (baldurPkg) → UniXNU.efi 启动菜单
                 ├─ macOS   → 从 macos_esp 读取 EFI/DARWIN/BOOT.BIN → DarwinBoot → XNU EL1
                 └─ Android → 写 PMIC SDAM 一次性请求并重启 → Stage 0 直进原厂 Android
```

此外建议将原厂 `boot_a` 额外备份一份到 `boot_b`（作为紧急回退备份；日常切换不改写 `boot_a` 和 `boot_b`）。

## 2. 内置 UFS（LUN 0）分区规划

保持 `userdata_first_lba = 5921576` 之前的 **15 个原厂保护分区（含 `oemowninfo`、`persist`、`super`、`vbmeta_system_*` 等）一字节不动**，仅切分原 `userdata` 空间（首次缩小 `userdata` 需要 Android 恢复出厂设置一次，之后日常升级 macOS 均无损）：

| 分区名 | 类型 | 推荐大小（512 GB 机型） | 推荐大小（256 GB 机型） | 用途 |
| --- | --- | --- | --- | --- |
| `userdata` | Android F2FS/ext4 | 按需（如 180–256 GiB） | 按需（如 96–128 GiB） | 原生 Android（ZUI）用户数据 |
| `macos_esp` | EFI System (FAT32) | 1 GiB | 1 GiB | `UniXNU.efi`、`unixnu.toml`、`EFI/DARWIN/BOOT.BIN`、固件与校准文件 |
| `macos_nvram` | 固定自定义 GUID | 8 MiB | 8 MiB | macOS NVRAM 预留分区 |
| `macos` | Apple APFS | 剩余全部（≥ 64 GiB，建议 ≥ 128 GiB） | 剩余全部（≥ 64 GiB） | macOS 系统盘（ISC + 主容器 System/Data/Preboot/VM） |

> 为什么不把 macOS 装在 microSD 卡上？
> TB-323FU 内置 UFS 4.1 读写速度极高，且可直接复用 `UfsEspDxe` + `drivers/soc/ufs/` 驱动；而 microSD 默认仅 ~47 MB/s（校准后 ~90 MB/s），且目前 XNU 侧尚无现成 SDHCI 驱动。microSD 卡非常适合用来作为 **Android 与 macOS 共享的 exFAT 大容量数据盘**，或在调试期存放备份镜像。

## 3. 安全回退保障

- **启动守卫**：macOS 若在 180 秒内未能拉起 `WindowServer`，Stage 0 自动计数并在下次启动回退到 `UniXNU.efi` 菜单（可一键进 Android）。
- **紧急恢复 Android**：随时可在 `UniXNU.efi` 菜单选择 Android，或在极端异常下通过 LTBox 9008 刷回 `boot_a` 原厂备份。
