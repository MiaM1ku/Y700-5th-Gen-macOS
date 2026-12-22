# 使用 `efisp` 在 BL 锁定 / 绿标状态下引导 macOS 与 Android

## 结论

**可以，而且在拯救者 Y700 5代（TB-323FU）上，通过 LTBox + `efisp` 保持 BL 锁定（`ro.boot.flash.locked=1`，Verified Boot `green`）是目前最安全、且已实机验证可行的方案。**

在 `tb323fu-linux` 的真机实测（ZUI 18.0.12.104）中，经典解锁 BL 会清空数据、回锁基本不可行，且原厂 fastboot 本身不支持刷写；而 `efisp` 方案可以做到：

1. **全程保持 BL 锁定 / 绿标**，不触发清数据，保留 Widevine L1 与 Play Integrity。
2. **仅需写入 `boot_a`** 即可引导未签名的自定义内核 / Stage 0 + SM8850 UEFI（`UniXNU.efi`）。
3. **随时可无损退回原厂**：只需在 Android Root 下还原 `boot_a`、卸载 KernelSU 并清空 `efisp`。

---

## 工作原理

```text
XBL → ABL (已锁定)
       │
       ├─ 读取 efisp 分区中 LTBox 写入的 gbl_root_baldur (generic_superfastboot_*.efi)
       │    └─ 在内存中对 ABL 打补丁：放行 boot_a / init_boot_a 的 AVB 校验，
       │       同时对外仍报告 locked=1 / green
       │
       └─ 加载 boot_a (96 MiB)
            └─ Stage 0 (boot/stage0)
                 ├─ 默认 / 音量键 → 内置 SM8850 UEFI (baldurPkg) → UniXNU.efi
                 │    ├─ macOS (从 macos_esp 或 microSD 读取 BOOT.BIN → DarwinBoot → XNU EL1)
                 │    └─ Linux (可选，从 microSD 读取)
                 └─ 切回 Android → 跳转原厂 Android 内核 (或切换至 boot_b 备份)
```

---

## 必须遵守的 4 条红线（防变砖 / 防掉 Key）

1. **严禁手动刷写来历不明的 `efisp`（尤其是上游 `superturtlee/gbl_root_canoe`）**：
   - `tb323fu-linux` 与 LTBox 文档均明确警告：在锁 BL 状态下直接手动刷上游 `gbl_root_canoe` 会导致 Google 停止向该设备下发远程密钥（Play Integrity 永久失效、Widevine 永久降级 L3，且卸载 Root 后仍无法恢复）。
   - **必须由 [LTBox](https://github.com/miner7222/LTBox) 自动识别设备区域（ROW / PRC）并校验后写入对应的 `gbl_root_baldur` EFI。**
2. **锁 BL 状态下只允许改动 `boot_a`（以及 LTBox 管理的 `init_boot_a`）**：
   - 严禁修改 `recovery`、`dtbo`、`vbmeta`、`vendor_boot` 或 `super` 中任何分区，否则会直接触发红屏 `Your device is corrupt` 并把整个槽位标为不可启动（只能进 9008 EDL 重写分区表救砖）。
3. **重打包 `boot_a` 必须以目标机当前系统的原厂/现役 `boot` 备份（如 `boot_b.img`）为底座**：
   - 免解 `efisp` 的 ABL 仍会校验 `boot_a` 尾部 vbmeta 签名与当前槽位 `vbmeta_a` 的防回滚索引（rollback index）。跨区（ROW vs CN）或跨版本（例如用旧版 9008 包的 `boot.img` 给新版 ZUI / ColorOS 17 打包）都会导致 ABL 拒载直进 fastboot。
   - 因此通用刷机流程必须先从目标机现场提取当前 `boot_a`/`boot_b`，再用 `boot-repack-kernel.py <本机boot备份> <纯内核载荷> <输出boot.img>` 合成。
4. **不要把 `UniXNU.efi` 直接塞进 `efisp` 替代 GBL**：
   - `efisp` 仅有 3 MiB，且替换掉 `gbl_root_baldur` 会失去内存补丁与原厂 Android Root 兼容性，并存在 RKP/Key 风险。正确做法是 **`efisp` 留给 LTBox 的 `gbl_root_baldur`，Stage 0 + SM8850 UEFI 放在 `boot_a`（96 MiB）**。
4. **第一时间禁用系统 OTA**：
   - 官方 OTA 可能封堵 `efisp` 漏洞或覆盖 `init_boot_a` / `boot_b`。Root 后立即禁用 OTA 应用；在拿到机器后的第一步，务必先通过 LTBox 9008 完整备份除 `userdata` 外的全部 142 个分区（尤其是不可再生的 `persist`、`devinfo`、`oemowninfo`、`modemst1/2`、`uefivarstore`）。
