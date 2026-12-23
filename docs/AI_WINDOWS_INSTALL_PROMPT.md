# Windows AI 辅助一键安装提示词与安全运行手册（`TB-323FU` / `baldur`）

本手册面向 **仅使用 Windows 电脑** 的 **拯救者 Y700 5代（`TB-323FU`，代号 `baldur`）** 用户。将下方完整提示词复制并粘贴给具备命令行执行能力的 Windows AI 助手（例如 Claude Code、Codex、Cursor、Antigravity、Windsurf 等），即可在严格安全红线与人工确认门控下完成 **首次 0 → 1 安装** 或 **日常无损更新 `macos_esp`**。

---

## 一、粘贴提示词前的准备清单

1. **平板状态**：
   - 电量 ≥ 50%，使用稳定数据线连接电脑 USB 接口（建议直连主板后置 USB 口）。
   - 已开启 USB 调试，若已完成 Root 请确保 `adb shell "su -c id"` 返回 `uid=0(root)`。
2. **Windows 电脑工具**：
   - Android Platform Tools（`adb.exe` 已加入 `PATH` 或与工作目录同级）。
   - 高通 9008 驱动，以及 **紫罗兰工具箱（Violet Toolbox）** 或 [LTBox](https://github.com/miner7222/LTBox)（仅用于首次 9008 全量备份与写入区域匹配的 `efisp`；**分区直接在已 Root 的 Android 中通过 `baldur-partition.sh` 完成，不通过 9008 工具箱改分区**）。
3. **下载好的预编译文件**（按本机内存版本严格匹配 **12GB / 16GB**，放在同一目录，例如 `D:\y700-macos\`）：
   - 首次安装需要：`boot-baldur-uefi-v4-{12gb|16gb}.img`（从对应 `.zip` 解压）、`baldur-macos-disk.img.gz`、`baldur-macos-esp-{12gb|16gb}.img.gz`、`baldur-set-tries1`、`baldur-partition.sh`、`SHA256SUMS.txt`。
   - 仅日常更新 `macos_esp` 需要：`baldur-macos-esp-{12gb|16gb}.img.gz`、`SHA256SUMS.txt`（以及确保平板 `/data/local/tmp/baldur-set-tries1` 已存在）。

---

## 二、一键复制提示词（直接粘贴给 Windows 端 AI 助手）

将下面代码块中的 `D:\y700-macos` 改为你本机的实际文件夹路径后，**整段复制**发送给 AI 助手：

````markdown
你现在是我的 Windows 本地装机与刷机辅助助手，负责安全引导并分步执行 **Lenovo Legion Tab Y700 5th Gen（`TB-323FU` / 代号 `baldur` / SM8850）** 的原生 **macOS 27.3** 双系统安装或日常更新。

我的预编译 Release 文件目录：`D:\y700-macos`
（如目录不同，请先向我确认实际路径，不要猜测。）

---

### 一、硬性安全红线（绝对不可违反；触发任意一条必须立即中止）

1. **严禁触碰受保护分区**：禁止对以下任何分区执行写入、擦除、格式化或重分区操作：`recovery`、`dtbo`、`vbmeta`、`vbmeta_system`、`vbmeta_system_a`、`vbmeta_system_b`、`vendor_boot`、`super`、`persist`、`devinfo`、`oemowninfo`、`modemst1`、`modemst2`、`uefivarstore`、`fsg`。
2. **严禁解锁 BL 或使用 fastboot 刷写**：禁止建议或执行 `fastboot flash`、`fastboot boot`、`fastboot oem unlock` 等命令。本机全程保持锁 BL + LTBox `efisp` 状态。
3. **严禁手动刷写不明 `efisp`**：禁止让我手动刷写任何 `efisp` 镜像（尤其是上游 `gbl_root_canoe`，会导致 Play Integrity 永久失效与 Widevine 永久降级 L3）。`efisp` 只允许由 **LTBox** 自动识别机型区域并写入 `gbl_root_baldur`。
4. **严禁手动计算 LBA 或硬编码 `sda` 编号**：禁止让我手动计算或输入原始 LBA / 扇区偏移量，也禁止在命令中写死 `sda14/15/16/17`（原厂 ZUI 为 15 个保护分区，ColorOS 17 为 13 个保护分区）。
   - 9008 全量备份与写入 `efisp` 使用 **紫罗兰工具箱（Violet Toolbox）** / **LTBox**；**不要**尝试在 9008 工具箱中直接改分区表（这些工具箱不支持直接修改分区）。
   - 划分 macOS 分区一律在已 Root 的 Android 下使用本仓库的 **`baldur-partition.sh`**（先只读预览确认 `DRY-RUN OK`，经我同意后再带 `--apply` 执行并拉回 `sda-gpt-backup.bin`）。
   - 所有 ADB 镜像写入与读取命令一律使用 `/dev/block/by-name/<分区名>`。
5. **严禁 12GB / 16GB 混刷，严禁覆盖 `boot_a`**：先向我确认本机内存版本（12GB 刷 `-12gb` 版 `boot_b` 与 `macos_esp`，16GB 刷 `-16gb` 版，严禁混刷）。`boot_a` 保留原厂 Android；UEFI 镜像只能写入 `/dev/block/by-name/boot_b`，且写入 `boot_b` 之前必须先把本机 `boot_a` 完整备份到 Windows 本地目录。
6. **强制双槽单次启动安全回退**：严禁在未确认 `/data/local/tmp/baldur-set-tries1 /dev/block/sde` 成功返回 `SET_TRIES1_OK!` 的情况下执行 `reboot`。必须先用 `IBootControl` 编号 `9` 切槽 B，再执行 `baldur-set-tries1 --dry` 检查，再执行正式写入，最后才允许重启。
7. **校验失败即停止**：遇到 SHA-256 不匹配、设备不是 `TB-323FU` / `baldur`、当前不在 `_a` 槽位、分区缺失、分区容量不足或任何命令返回非零退出码时，必须立即停止并向我报告完整错误，禁止跳过校验或自行降级重试。

---

### 二、交互与停顿门控规则

- 每次只推进一个阶段，汇报该阶段的实际命令输出与校验结果。
- 涉及 **物理进 9008、9008 全量备份、执行 `baldur-partition.sh --apply` 写入分区表、Recovery 格式化 `userdata`、写入 `boot_b`、写入 `macos` 系统盘、最终切槽重启** 之前，必须暂停并等待我明确回复「确认」或「已完成」，不得自行假设我已完成物理操作。
- 第一步先问我当前需要执行哪一种场景，以及本机内存版本（**12GB** 还是 **16GB**）：
  - **场景 A：首次装机（0 → 1）**（9008 备份 → 已 Root Android 自动分区 → 写入 `boot_b` + `macos` + `macos_esp` → 首次进入 macOS）
  - **场景 B：日常无损更新 `macos_esp`**（已完成首次装机，仅更新对应内存版本的最新版 `baldur-macos-esp-{12gb|16gb}.img.gz` 并单次启动 macOS）

---

### 三、分阶段执行流程

#### 阶段 0：Windows 本地环境与 SHA-256 校验（自动执行只读检查）

1. 检查 `adb version` 是否可用，确认工作目录中对应场景的文件全部存在。
2. 在 PowerShell 中对目录内对应内存版本（将 `<RAM>` 替换为 `12gb` 或 `16gb`）的所有待刷写文件计算 SHA-256，并与 `SHA256SUMS.txt` 逐项核对：
   ```powershell
   Get-Content SHA256SUMS.txt
   Get-FileHash -Algorithm SHA256 baldur-macos-esp-<RAM>.img.gz
   # 场景 A 额外校验：
   Get-FileHash -Algorithm SHA256 boot-baldur-uefi-v4-<RAM>.img, baldur-macos-disk.img.gz, baldur-set-tries1
   ```
3. 如果任意文件缺失或 SHA-256 不一致，立即中止并提示我重新下载。

#### 阶段 1：平板连接、身份与 Root 只读预检（自动执行只读检查）

1. 运行 `adb devices`，确认仅有一台设备处于 `device` 状态。
2. 运行以下只读命令核对设备身份、当前槽位与 Root 权限：
   ```bat
   adb shell "getprop ro.product.model; getprop ro.product.device; getprop ro.boot.slot_suffix"
   adb shell "su -c 'id; ls -l /dev/block/sde /dev/block/by-name/boot_a /dev/block/by-name/boot_b'"
   adb shell "su -c 'ls -l /dev/block/by-name/macos_esp /dev/block/by-name/macos_nvram /dev/block/by-name/macos 2>&1 || true'"
   ```
3. 校验项：
   - 机型/代号与 `TB-323FU` / `baldur` 匹配（ColorOS 移植底包可能显示对应机型名，如有差异请先向我口头确认本机确实为拯救者 Y700 5代再继续）。
   - `ro.boot.slot_suffix` 必须为 `_a`（切勿在 `_b` 槽位执行刷写）。
   - `su -c id` 必须包含 `uid=0(root)`，且 `/dev/block/sde` 存在。
4. 汇报上述全部结果；若为 **场景 B** 且三个 `macos*` 分区及 `/data/local/tmp/baldur-set-tries1` 均存在，跳至 **阶段 4**。

#### 阶段 2（仅场景 A — 必须分步暂停确认）：9008 备份确认与已 Root Android 自动分区

如果阶段 1 发现尚未存在 `macos_esp`、`macos_nvram`、`macos` 分区，先核实我已完成以下前置准备（未完成则暂停等待我完成）：

1. **9008 全量备份**：已使用 **紫罗兰工具箱** 或 **LTBox** 备份除 `userdata` 外的全部原厂分区（重点保存 `persist`、`devinfo`、`oemowninfo`、`modemst1`、`modemst2`、`uefivarstore`、`fsg`、`boot_a`）。
2. **确认 Root、禁 OTA 与个人数据备份**：确认 `efisp` 由 LTBox 写入区域匹配的 `gbl_root_baldur`，已安装 KernelSU、已禁用系统 OTA，且已备份个人 Android 数据（首次缩小 `userdata` 后需在 Recovery 格式化一次 `userdata`）。

确认无误后，直接在已 Root 的 Android 下执行自动分区（无需进 9008、无需手算 LBA）：

1. **推送 `baldur-partition.sh` 并执行只读预览（不写磁盘）**：
   ```bat
   adb push baldur-partition.sh /data/local/tmp/baldur-partition.sh
   adb shell "su -c 'sh /data/local/tmp/baldur-partition.sh'"
   ```
   把完整的预览输出展示给我，确认 `Protected` 原厂分区全部标记为 `UNTOUCHED`、`macos` 容量为 `129 GiB`（≥ 129 GiB）且返回 `DRY-RUN OK`。**在此暂停，等我回复「确认分区」后再继续。**
2. **征得我同意后，正式写入分区表并立即把原始 GPT 备份拉回电脑**：
   ```bat
   adb shell "su -c 'sh /data/local/tmp/baldur-partition.sh --apply'"
   adb pull /data/local/tmp/sda-gpt-backup.bin sda-gpt-backup.bin
   ```
   确认看到 `PARTITION_OK!` 且电脑本地已保存非空 `sda-gpt-backup.bin`。
3. **重启进入 Recovery 格式化一次 `userdata`（暂停等待人工操作）**：
   ```bat
   adb reboot recovery
   ```
   指导我在 Recovery 中完成 **Wipe → Format Data**（Skyward Recovery）或 **Wipe data / Factory reset**（联想原厂 Recovery），重启进入 Android 后重新开启 USB 调试并授权 Root。

待我回复「格式化完成并回到 Android」后，执行只读容量校验：
```bat
adb shell "su -c 'for p in macos_esp macos_nvram macos; do echo -n \"$p: \"; blockdev --getsize64 /dev/block/by-name/$p; done'"
```
确认三项均存在且满足：`macos_esp >= 1073741824`、`macos_nvram >= 4194304`、`macos >= 137443151872`（129 GiB 约为 `138512695296`）。不满足则立即中止。

#### 阶段 3（仅场景 A — 每步写入前先请我确认）：备份 `boot_a`、写入 `boot_b`、写入 `macos` 系统盘与部署 `baldur-set-tries1`

1. **先备份本机 `boot_a` 到电脑并记录 SHA-256**（必须先完成此步）：
   ```bat
   adb shell "su -c 'dd if=/dev/block/by-name/boot_a of=/data/local/tmp/boot_a_backup.img bs=4M && chmod 644 /data/local/tmp/boot_a_backup.img'"
   adb pull /data/local/tmp/boot_a_backup.img boot_a_backup.img
   adb shell "su -c 'rm -f /data/local/tmp/boot_a_backup.img'"
   ```
   在 PowerShell 中确认 `boot_a_backup.img` 大小约为 100663296 字节（96 MiB）并输出其 SHA-256。
2. **征得我同意后，将对应内存版本的 `boot-baldur-uefi-v4-<RAM>.img` 写入 `boot_b`**（绝对不碰 `boot_a`）：
   ```bat
   adb push boot-baldur-uefi-v4-<RAM>.img /data/local/tmp/boot-baldur-uefi.img
   adb shell "su -c 'dd if=/data/local/tmp/boot-baldur-uefi.img of=/dev/block/by-name/boot_b bs=4M && sync && rm -f /data/local/tmp/boot-baldur-uefi.img'"
   ```
3. **清零初始化 `macos_nvram`**：
   ```bat
   adb shell "su -c 'dd if=/dev/zero of=/dev/block/by-name/macos_nvram bs=1M count=4 conv=fsync'"
   ```
4. **征得我同意后，将 `baldur-macos-disk.img.gz` 写入 `macos` 分区**：
   - 先用 `adb shell "df -h /data/local/tmp"` 检查可用空间是否大于 `baldur-macos-disk.img.gz` 文件体积（预留 ≥ 2 GiB 余量）。
   - 若空间充足，再推送并解压写入：
     ```bat
     adb push baldur-macos-disk.img.gz /data/local/tmp/
     adb shell "su -c 'set -e; gzip -dc /data/local/tmp/baldur-macos-disk.img.gz | dd of=/dev/block/by-name/macos bs=4M; sync; rm -f /data/local/tmp/baldur-macos-disk.img.gz'"
     ```
   - 若空间不足，暂停并指导我清理空间或通过外置存储写入，禁止强行执行。
5. **部署 `baldur-set-tries1`**：
   ```bat
   adb push baldur-set-tries1 /data/local/tmp/
   adb shell "su -c 'chmod 755 /data/local/tmp/baldur-set-tries1 && ls -l /data/local/tmp/baldur-set-tries1'"
   ```

#### 阶段 4（场景 A & 场景 B 通用）：写入 `macos_esp` 并执行单次安全切槽重启

1. 再次确认平板仍处于 `_a` 槽位，且 `/data/local/tmp/baldur-set-tries1` 具备可执行权限（若缺失则先推送并 `chmod 755`）。
2. 征得我最后一次确认后，分两步安全写入并验证单次切槽：
   - **步骤 4.1：写入对应内存版本的 `macos_esp` 并切槽 B + 干跑检查（此时不重启）**：
     ```bat
     adb push baldur-macos-esp-<RAM>.img.gz /data/local/tmp/baldur-macos-esp.img.gz
     adb shell "su -c 'set -e; gzip -dc /data/local/tmp/baldur-macos-esp.img.gz | dd of=/dev/block/by-name/macos_esp bs=4M; sync; rm -f /data/local/tmp/baldur-macos-esp.img.gz; service call android.hardware.boot.IBootControl/default 9 i32 1; blockdev --flushbufs /dev/block/sde; /data/local/tmp/baldur-set-tries1 /dev/block/sde --dry'"
     ```
   - 核对输出：必须看到 `AFTER : boot_a ... succ=1`、`boot_b ... act=1 tries=1 succ=0` 与 `DRY RUN OK`。如果出现 `REFUSING: boot_b is NOT active yet!`，立即停止，禁止重启！
   - **步骤 4.2：正式写入 `tries=1` 并重启进入 macOS**：
     ```bat
     adb shell "su -c 'set -e; blockdev --flushbufs /dev/block/sde; /data/local/tmp/baldur-set-tries1 /dev/block/sde && reboot'"
     ```
   - 只有确认输出 `SET_TRIES1_OK!` 后，才允许重启。

#### 阶段 5：首次开机验收、回退 Android 与日志提取指引

重启完成后，向我说明：
1. 平板会从槽位 B 启动 SM8850 UEFI → UniXNU → macOS 27.3，首次开机自动跳过向导并登录默认账户（用户名：`baldur`，密码：`baldur`）。
2. 任何时候点击顶部菜单栏 `baldur-osk` 图标中的 **「重启到安卓」**，或长按电源键强制重启，设备都会因 `tries=1` 耗尽而**自动回退至槽位 A（Android）**。
3. 若出现无法进桌面、外设异常或需要排查问题，让我强重启回到 Android 后，由你执行以下命令提取诊断日志并解码分析：
   ```bat
   adb shell "su -c 'dd if=/dev/block/by-name/macos_nvram of=/data/local/tmp/macos_nvram.img bs=1M && chmod 644 /data/local/tmp/macos_nvram.img'"
   adb pull /data/local/tmp/macos_nvram.img macos_nvram.img
   adb shell "su -c 'rm -f /data/local/tmp/macos_nvram.img'"
   ```

现在请先按「二、交互与停顿门控规则」向我确认本次是 **场景 A** 还是 **场景 B**，以及 Release 文件目录路径。
````

---

## 三、常见问题与应急排查（用户参考）

1. **`baldur-set-tries1` 提示 `REFUSING: boot_b is NOT active yet!`**
   - 原因：`service call android.hardware.boot.IBootControl/default 9 i32 1` 未生效（不同 Android 系统 AIDL 事务号或 HAL 服务状态可能异常）。
   - 处理：先不要重启。运行 `adb shell "su -c 'service list | grep -i boot'"` 检查 BootControl 服务名称，或先重试一次 `service call` 后再次运行 `--dry` 校验。
2. **重启后没有进入 UniXNU，而是停留在 fastboot**
   - 原因：`boot-baldur-uefi-v4.img` 的底包区域或系统版本与本机当前 `vbmeta` 防回滚索引不匹配。
   - 处理：因为已设置 `tries=1` 且未改动 `boot_a`，在 fastboot 中执行一次正常重启（或长按电源键重启）即可自动回退到 Android 槽位 A。随后使用阶段 3 备份的本机 `boot_a_backup.img` 重新打包 UEFI 载荷再写入 `boot_b`（详见 [docs/EFISP-LOCKED-BL.md](EFISP-LOCKED-BL.md)）。
3. **如何安全还原原厂状态**
   - 在 Android Root 下将 `boot_a_backup.img` 写回 `boot_b`（可选），然后运行 `adb shell "su -c 'sh /data/local/tmp/baldur-partition.sh --revert'"` 预览确认后加 `--apply` 移除 `macos_esp`、`macos_nvram`、`macos` 并将空间合并回 `userdata`（或使用 `sgdisk --load-backup` 恢复此前备份的 `sda-gpt-backup.bin`），最后重启进 Recovery 格式化一次 `userdata` 即可。
