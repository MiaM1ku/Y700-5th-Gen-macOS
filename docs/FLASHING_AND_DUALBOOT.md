# 刷机、分区与双系统使用指南（Lenovo Legion Tab Y700 5th Gen / `TB-323FU`）

本指南面向 **拯救者 Y700 5代（`TB-323FU`，代号 `baldur`）**，采用 **锁 BL（`efisp`）+ A/B 双槽安全回退** 方案：

- **槽位 A（`boot_a`）**：保留原厂 Android（ZUI / ColorOS + KernelSU Root），日常不改动。
- **槽位 B（`boot_b`）**：存放 SM8850 UEFI（`baldurPkg` + `UniXNU.efi`），仅用于引导 macOS 27.3。
- **单次启动保护（`baldur-set-tries1`）**：从 Android 切入 macOS 时，工具仅给槽位 B 设置 `tries=1, successful=0`。无论在 macOS 中正常重启、长按电源键强制重启还是发生异常，下一次开机都会**自动回退至槽位 A（Android）**，无需进入 9008。

> **Windows 用户一键 AI 辅助装机**：如果你在 Windows 电脑上已准备好 Release 预编译包与 Root 权限，可以直接复制 [docs/AI_WINDOWS_INSTALL_PROMPT.md](AI_WINDOWS_INSTALL_PROMPT.md) 中的完整提示词交给 AI 助手，按安全门控逐步完成装机或日常更新。

---

## 安全红线（操作前必读）

> **注意（防变砖与防掉 Key）**：以下四条规则为硬性红线，操作前必须全部满足。

1. **必须先完成 9008 全量备份**：进入 9008 模式后，使用 **紫罗兰工具箱（Violet Toolbox）** 或 [LTBox](https://github.com/miner7222/LTBox) 备份除 `userdata` 外的所有原厂分区，重点保存不可再生的 `persist`、`devinfo`、`oemowninfo`、`modemst1`、`modemst2`、`uefivarstore`、`fsg` 以及 `boot_a`。
2. **严禁修改受保护的 AVB / 系统分区**：锁 BL 状态下，禁止对 `recovery`、`dtbo`、`vbmeta`、`vbmeta_system`、`vendor_boot`、`super` 执行任何写入或擦除操作。
3. **严禁手动刷写不明 `efisp`**：只允许使用 LTBox 自动识别机型与区域并写入 `gbl_root_baldur`（原理与风险见 [docs/EFISP-LOCKED-BL.md](EFISP-LOCKED-BL.md)）。
4. **第一时间禁用系统 OTA**：获得 Root 后立即关闭 Android 系统更新，防止官方 OTA 覆盖 `efisp` 或提升防回滚索引。

---

## 一、首次装机流程（0 → 1）

### 步骤 1：完成 9008 备份、获取锁 BL Root 并禁用 OTA

1. 将平板进入 9008 模式，使用 **紫罗兰工具箱** 或 **LTBox** 完整备份除 `userdata` 外的原厂分区，并将备份妥善保存在电脑或外置硬盘。
2. 按 LTBox 流程自动写入区域匹配的 `gbl_root_baldur` 到 `efisp`，安装 KernelSU。
3. 开机连接 USB，在电脑端执行 `adb shell "su -c id"`，确认输出包含 `uid=0(root)`。
4. 在 Android 系统中立即禁用官方 OTA 更新服务。

### 步骤 2：在已 Root 的 Android 中自动划分 macOS 分区（`baldur-partition.sh`）

> **说明**：紫罗兰工具箱与 LTBox 仅用于步骤 1 的 9008 全量备份与写入 `efisp`，**不具备直接修改/拆分 GPT 分区表的功能**。分区请直接在已 Root 的 Android 系统中运行本仓库提供的 [tools/baldur-partition.sh](../tools/baldur-partition.sh) 完成：
> - 底层调用 Android 系统自带的 `/system/bin/sgdisk`（长参数模式），**全程无需进 9008、无需手动计算 LBA、无需手填 GPT Type GUID**；
> - 自动识别本机是 **原厂 ZUI（`userdata` 前 15 个保护分区）** 还是 **ColorOS 17（13 个保护分区）**，以及 **256 GB / 512 GB** 容量，严格保持 `userdata` 之前的所有原厂保护分区一字节不动；
> - **首次缩小 `userdata` 前请先备份平板中的 Android 个人文件**（因为 Android 的 `userdata` 采用 FBE 硬件加密 F2FS，调整大小后必须在 Recovery 中格式化一次 `userdata`；此后日常升级或重刷 macOS 均 100% 无损，不再影响 Android 数据）。

分区后 UFS LUN0（`/dev/block/sda`，4096 字节/扇区）尾部将自动规划如下：

| 分区名 | 默认大小 | 文件系统 | GPT Type GUID | 用途 |
| --- | --- | --- | --- | --- |
| `userdata` | 全部剩余空间（256 GB 约 83 GiB；512 GB 约 321 GiB） | Android F2FS | `1B81E7E6-F50D-419B-A739-2AEEF8DA3335` | Android 原厂用户数据 |
| `macos_esp` | **1 GiB**（1024 MiB） | FAT32（4096 字节扇区，ESP） | `C12A7328-F81F-11D2-BA4B-00A0C93EC93B` | `UniXNU` 配置、XNU 内核集合、ADT、TrustCache、Project 叠加盘 |
| `macos_nvram` | **8 MiB**（兼容 4–8 MiB） | Raw（无需格式化） | `7E0056A9-C6BC-4A77-BDBA-D5535F1C827B` | macOS NVRAM 与诊断日志回传分区 |
| `macos` | **129 GiB**（预编译 128 GiB 镜像需 ≥ 129 GiB） | Apple APFS | `7C3457EF-0000-11AA-AA11-00306543ECAC` | macOS 27.3 持久化系统主容器（128 GiB APFS + 4 MiB `SHNGDATA` 头） |

在已 Root 的 Android 系统中连接 USB（确保处于槽位 A），在 Windows CMD 中依次执行：

1. **推送脚本并先执行只读预览（默认不改动磁盘，核对保护分区与分配容量）**：

```bat
adb push baldur-partition.sh /data/local/tmp/baldur-partition.sh
adb shell "su -c 'sh /data/local/tmp/baldur-partition.sh'"
```

   确认输出中 `Protected : #1..#15`（原厂 ZUI）或 `#1..#13`（ColorOS 17）标记为 `UNTOUCHED`，且尾部显示 `DRY-RUN OK`。

2. **正式执行分区（脚本会自动将原始 GPT 备份到 `/data/local/tmp/sda-gpt-backup.bin` 后再写入）**：

```bat
adb shell "su -c 'sh /data/local/tmp/baldur-partition.sh --apply'"
```

   > 若 512 GB 机型希望给 macOS 分配更大空间（例如 200 GiB），可附加参数 `--macos-gib 200`；请勿小于 `129` GiB，否则放不下 128 GiB 预编译系统盘与 `SHNGDATA` 头部。看到 `Warning: The kernel is still using the old partition table` 与 `PARTITION_OK!` 即表示新 GPT 已成功写入闪存。

3. **立即把原始 GPT 备份拉回电脑妥善保存，随后重启进入 Recovery**：

```bat
adb pull /data/local/tmp/sda-gpt-backup.bin sda-gpt-backup.bin
adb reboot recovery
```

4. **在 Recovery 中格式化一次 `userdata` 并重启进入 Android**：
   - **Skyward / 第三方 Recovery**：点击 **Wipe → Format Data**，输入 `yes` 确认后重启进系统；
   - **联想原厂 Recovery（锁 BL ZUI）**：选择 **Wipe data / Factory reset（清除数据 / 恢复出厂设置）** 后重启进系统（若未主动进 Recovery 而直接开机，系统检测到加密 `userdata` 边界变化后也会自动弹出恢复出厂界面，确认清除一次即可）。

5. **重新进入 Android 后，重新打开 USB 调试并确认 Root 权限，运行以下命令验证三个新分区均已按名称识别**：

```bat
adb shell "su -c 'ls -l /dev/block/by-name/macos_esp /dev/block/by-name/macos_nvram /dev/block/by-name/macos && for p in macos_esp macos_nvram macos; do echo -n \"$p: \"; blockdev --getsize64 /dev/block/by-name/$p; done'"
```

   确认三项均存在且字节数满足：`macos_esp >= 1073741824`、`macos_nvram >= 4194304`、`macos >= 137443151872`（129 GiB 约为 `138512695296`）。

> **说明（卸载 macOS / 还原单系统分区）**：如需完全移除 macOS 并把空间合并回 Android `userdata`，在已 Root 的 Android 下执行 `adb shell "su -c 'sh /data/local/tmp/baldur-partition.sh --revert'"` 预览确认无误后，再加 `--apply` 执行（或直接 `sgdisk --load-backup` 恢复先前保存的 `sda-gpt-backup.bin`），最后重启进 Recovery 格式化一次 `userdata` 即可。离线查看规划命令也可使用宿主机脚本 [tools/partition-baldur.py](../tools/partition-baldur.py)。

### 步骤 3：按本机内存版本下载镜像，备份 `boot_a`，写入 `boot_b`（UEFI）与 `macos` 系统盘

> **重要（12GB / 16GB 必须严格对应，严禁混刷）**：请先前往 [QQ 交流群【Y700 5代 MacOS】](../README.md#交流群) 群文件下载对应内存版本的刷机包并核对 `SHA256SUMS.txt`：
> - **12GB RAM（12+256）**：`boot-baldur-uefi-v4-12gb.zip`（解压得 `boot-baldur-uefi-v4-12gb.img`）+ `baldur-macos-esp-12gb.img.gz` + 通用 `baldur-macos-disk.img.gz`
> - **16GB RAM（16+512）**：`boot-baldur-uefi-v4-16gb.zip`（解压得 `boot-baldur-uefi-v4-16gb.img`）+ `baldur-macos-esp-16gb.img.gz` + 通用 `baldur-macos-disk.img.gz`
>
> 严禁覆盖 `boot_a`，写入 `boot_b` 前必须先备份本机当前 `boot_a`。

1. 解压对应内存版本的 UEFI 压缩包，在 Windows PowerShell 中校验 SHA-256（CMD 可改用 `certutil -hashfile <文件名> SHA256`；12GB 机型请将下方 `16gb` 替换为 `12gb`）：

```powershell
Get-FileHash -Algorithm SHA256 boot-baldur-uefi-v4-16gb.img, baldur-macos-disk.img.gz, baldur-macos-esp-16gb.img.gz, baldur-set-tries1
```

2. 在 Android Root 下将本机现役 `boot_a` 备份到电脑保存：

```bat
adb shell "su -c 'dd if=/dev/block/by-name/boot_a of=/data/local/tmp/boot_a_backup.img bs=4M && chmod 644 /data/local/tmp/boot_a_backup.img'"
adb pull /data/local/tmp/boot_a_backup.img boot_a_backup.img
adb shell "su -c 'rm -f /data/local/tmp/boot_a_backup.img'"
```

3. 将对应内存版本的 SM8850 UEFI 镜像写入 **`boot_b`**（16GB 用 `boot-baldur-uefi-v4-16gb.img`，12GB 用 `boot-baldur-uefi-v4-12gb.img`）：

```bat
:: 16GB 机型示例（12GB 机型请将文件名替换为 boot-baldur-uefi-v4-12gb.img）
adb push boot-baldur-uefi-v4-16gb.img /data/local/tmp/boot-baldur-uefi.img
adb shell "su -c 'dd if=/data/local/tmp/boot-baldur-uefi.img of=/dev/block/by-name/boot_b bs=4M && sync && rm -f /data/local/tmp/boot-baldur-uefi.img'"
```

4. 清零初始化 `macos_nvram`（首次装机建议执行一次）：

```bat
adb shell "su -c 'dd if=/dev/zero of=/dev/block/by-name/macos_nvram bs=1M count=4 conv=fsync'"
```

5. 将 macOS 27.3 APFS 容器镜像（`baldur-macos-disk.img.gz`）写入 `macos` 分区（请先确认 `/data/local/tmp` 有足够剩余空间，或改用外部存储路径）：

```bat
adb push baldur-macos-disk.img.gz /data/local/tmp/
adb shell "su -c 'set -e; gzip -dc /data/local/tmp/baldur-macos-disk.img.gz | dd of=/dev/block/by-name/macos bs=4M; sync; rm -f /data/local/tmp/baldur-macos-disk.img.gz'"
```

6. 推送 `baldur-set-tries1` 工具到 `/data/local/tmp/` 并赋予执行权限（仅首次需要）：

```bat
adb push baldur-set-tries1 /data/local/tmp/
adb shell "su -c 'chmod 755 /data/local/tmp/baldur-set-tries1'"
```

7. 执行下方「二、日常更新 `macos_esp` 与一键切入 macOS」命令即可进入 macOS 27.3。首次启动会自动跳过设置向导并登录默认账户（用户名：`baldur`，密码：`baldur`）。

---

## 二、日常更新 `macos_esp` 与一键切入 macOS

前往 [QQ 交流群【Y700 5代 MacOS】](../README.md#交流群) 下载对应内存版本的最新 ESP（**16GB 刷 `baldur-macos-esp-16gb.img.gz`，12GB 刷 `baldur-macos-esp-12gb.img.gz`**），先校验 SHA-256，确认设备处于 Android 槽位 A（`adb shell getprop ro.boot.slot_suffix` 输出 `_a`），然后在 Windows CMD 中执行：

```bat
:: 16GB 机型示例（12GB 机型请将文件名替换为 baldur-macos-esp-12gb.img.gz）
adb push baldur-macos-esp-16gb.img.gz /data/local/tmp/baldur-macos-esp.img.gz && adb shell "su -c 'set -e; gzip -dc /data/local/tmp/baldur-macos-esp.img.gz | dd of=/dev/block/by-name/macos_esp bs=4M; sync; rm -f /data/local/tmp/baldur-macos-esp.img.gz; service call android.hardware.boot.IBootControl/default 9 i32 1; blockdev --flushbufs /dev/block/sde; /data/local/tmp/baldur-set-tries1 /dev/block/sde && reboot'"
```

命令说明：

- `gzip -dc ... | dd of=/dev/block/by-name/macos_esp`：无损更新 1 GiB `macos_esp` 分区，不改动 `macos` 数据盘与 Android 系统。
- `service call android.hardware.boot.IBootControl/default 9 i32 1`：通过 Android AIDL BootControl HAL 将活动槽位切换至 **B**。
- `/data/local/tmp/baldur-set-tries1 /dev/block/sde`：仅将 UFS LUN4（`sde`）GPT 中 `boot_b` 的剩余尝试次数设为 `1`（并重算主/备 GPT CRC32），确保**本次启动进入 macOS，下一次重启自动回退 Android**。如果该命令未返回成功，`&& reboot` 不会触发重启。

---

## 三、日常交互与快捷键说明

- **短按电源键**：通过 `BaldurBacklight`（AW99706A）物理关闭或开启背光，同时屏蔽或恢复触控（不触发 macOS 锁屏，瞬时亮屏回桌面）。
- **长按电源键（≥ 1.2 秒）**：呼出 macOS 原生「重新启动 / 睡眠 / 关机」弹窗。
- **音量加 / 音量减**：调节系统音量并显示顶部 Liquid Glass 音量指示条。
- **顶部菜单栏键盘图标（`baldur-osk`）**：
  - 切换悬浮迷你或底部全宽停靠虚拟键盘，开关输入框自动弹出。
  - 切换 **100%–250% 全局 HiDPI 缩放**（默认 200%）。
  - 开关 **重力感应自动旋转** 或手动旋转并锁定方向。
  - 点击 **「重启到安卓 (Restart to Android)」** 安全切回 Android。

---

## 四、问题排查与诊断日志提取

macOS 启动后，内置守护进程会定时将 `dmesg`、`ioreg`（Wi-Fi / 蓝牙 / USB / 电池 / 背光 / 按键 / 传感器 / GPU）、`pmset` 与 `baldur-osk` / `sm8750-wifi-join` 日志写入 `macos_nvram` 分区。

重启回到 Android 后，在 Windows CMD 中执行以下命令导出诊断镜像用于排查或提交 Issue：

```bat
adb shell "su -c 'dd if=/dev/block/by-name/macos_nvram of=/data/local/tmp/macos_nvram.img bs=1M && chmod 644 /data/local/tmp/macos_nvram.img'" && adb pull /data/local/tmp/macos_nvram.img macos_nvram.img && adb shell "su -c 'rm -f /data/local/tmp/macos_nvram.img'"
```

使用 Python 3（Windows / Linux / macOS 通用）解码查看文本日志：

```bash
python3 -c '
data = open("macos_nvram.img", "rb").read()
idx = data.find(b"BALDUR_DIAG_V1")
if idx >= 0:
    print(data[idx:].split(b"\x00", 1)[0].decode("utf-8", "replace"))
'
```
