# 使用 `efisp` 在 BL 锁定 / 绿标状态下引导 macOS 与 Android

## 结论

**在拯救者 Y700 5代（`TB-323FU` / `baldur`）上，通过 [LTBox](https://github.com/miner7222/LTBox) 管理的 `efisp` 保持 BL 锁定（`ro.boot.flash.locked=1`，Verified Boot `green`）是目前最安全、且已真机验证可行的双系统方案。**

在真机实测（ZUI 18.0.12.104 与 ColorOS 17）中，传统解锁 BL 会清空数据且回锁困难，原厂 fastboot 也不支持直接刷写；使用 `efisp` 方案可以做到：

1. **全程保持 BL 锁定 / 绿标**：不触发解锁清数据，保留 Widevine L1 与 Play Integrity。
2. **配合 A/B 双槽隔离 Android 与 macOS**：`boot_a` 保持原厂 Android 不动，`boot_b` 存放重打包的 SM8850 UEFI（`baldurPkg` + `UniXNU.efi`），再由 `baldur-set-tries1` 保证任意重启自动回退 Android。
3. **随时可无损退回原厂**：在 Android Root 下还原 `boot_b`（或保留不动）、卸载 KernelSU 并按 LTBox 流程清空 `efisp` 即可恢复原厂状态。

---

## 工作原理

```text
XBL → ABL（BL 锁定 / Verified Boot green）
       │
       ├─ 读取 efisp 分区中 LTBox 写入的 gbl_root_baldur (generic_superfastboot_*.efi)
       │    └─ 在内存中对 ABL 打补丁：放行 boot_a / boot_b / init_boot_a 的 AVB 校验，
       │       同时对外仍报告 locked=1 / green
       │
       ├─ 槽位 A（boot_a，默认）────→ 原厂 Android（ZUI / ColorOS + KernelSU Root）
       │
       └─ 槽位 B（boot_b，tries=1）─→ SM8850 UEFI (baldurPkg) → UniXNU.efi
            └─ 从 macos_esp 读取 kernel.macho / ADT / TrustCache / Project 叠加盘 → XNU EL1
               （下次任意重启均自动回退槽位 A Android）
```

---

## 必须遵守的 5 条红线（防变砖 / 防掉 Key）

> **注意**：违反以下任意一条都可能导致设备无法开机或永久丢失 Google 远程密钥（Play Integrity / Widevine L1）。

1. **严禁手动刷写来历不明的 `efisp`（尤其是上游 `superturtlee/gbl_root_canoe`）**：
   - `tb323fu-linux` 与 LTBox 文档均明确警告：在锁 BL 状态下直接手动刷上游 `gbl_root_canoe` 会导致 Google 停止向该设备下发远程密钥（Play Integrity 永久失效、Widevine 永久降级 L3，且卸载 Root 后仍无法恢复）。
   - **必须由 [LTBox](https://github.com/miner7222/LTBox) 自动识别设备区域（ROW / PRC）并校验后写入对应的 `gbl_root_baldur` EFI。**
2. **锁 BL 状态下严禁修改受保护的 AVB / 系统分区**：
   - 禁止写入或擦除 `recovery`、`dtbo`、`vbmeta`、`vbmeta_system`、`vendor_boot`、`super`，也禁止改动 `persist`、`devinfo`、`oemowninfo`。
   - 改动受保护分区会直接触发红屏 `Your device is corrupt` 并将槽位标为不可启动，只能进入 9008 模式恢复原厂备份。
3. **重打包 UEFI `boot` 镜像必须以目标机当前系统的原厂 `boot` 备份为底座**：
   - 锁 BL 的 ABL 仍会检查 `boot` 镜像尾部的 vbmeta 结构以及与当前槽位 `vbmeta` 的防回滚索引（rollback index）。跨区（ROW 与 CN）或跨系统大版本（例如用旧版 9008 底包的 `boot.img` 给新版 ZUI 或 ColorOS 17 打包）会导致 ABL 拒载并退回 fastboot。
   - 因此必须先从目标机现场备份当前 `boot_a`，再用本机备份重打包 UEFI 载荷并写入 `boot_b`。
4. **不要把 `UniXNU.efi` 直接塞进 `efisp` 替代 GBL**：
   - `efisp` 仅有 3 MiB，替换 `gbl_root_baldur` 会失去内存补丁与原厂 Android Root 兼容性，并引入 RKP / 密钥风险。正确做法是 **`efisp` 留给 LTBox 管理的 `gbl_root_baldur`，SM8850 UEFI（96 MiB）写入 `boot_b`**。
5. **第一时间做好 9008 全量备份并禁用系统 OTA**：
   - 操作前务必使用 **紫罗兰工具箱（Violet Toolbox）** 或 **LTBox** 在 9008 模式下备份除 `userdata` 外的全部原厂分区（重点保存 `persist`、`devinfo`、`oemowninfo`、`modemst1`、`modemst2`、`uefivarstore`、`fsg`、`boot_a`）。
   - 划分 macOS 分区时请在已 Root 的 Android 下使用本仓库的 `tools/baldur-partition.sh`（底层自动调用 Android 自带 `/system/bin/sgdisk`，切勿手动计算 LBA，也不要改动 `userdata` 之前的任何保护分区）。
   - 获取 Root 后立即禁用系统 OTA 更新，防止官方更新封堵 `efisp` 或覆盖 `init_boot_a` / `boot_b`。
