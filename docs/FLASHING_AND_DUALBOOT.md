# 刷机、分区与双系统使用指南（Lenovo Legion Tab Y700 5th Gen / `TB-323FU`）

本指南面向 **拯救者 Y700 5代（`TB-323FU`，代号 `baldur`）**，采用 **锁 BL（`efisp`）+ A/B 双槽安全回退** 方案：

- **槽位 A（`boot_a`）**：保留原厂 Android（ZUI / ColorOS + KernelSU Root），日常不改动。
- **槽位 B（`boot_b`）**：存放 SM8850 UEFI（`baldurPkg` + `UniXNU.efi`），仅用于引导 macOS 27.3。
- **单次启动保护**依赖 ABL 能够运行。若 B 槽早期固件缺失，启动可能在处理 `tries=1` 前就中断，无法保证自动回退。

> **Windows 用户一键 AI 辅助装机**：如果你在 Windows 电脑上已准备好 Release 预编译包与 Root 权限，可以直接复制 [docs/AI_WINDOWS_INSTALL_PROMPT.md](AI_WINDOWS_INSTALL_PROMPT.md) 中的完整提示词交给 AI 助手，按安全门控逐步完成装机或日常更新。

---

## 操作前必读

1. **确认已使用免解 BL 的 `efisp` 且 Android 已 Root**（原理与风险见 [docs/EFISP-LOCKED-BL.md](EFISP-LOCKED-BL.md)）。
2. **不要改动 Android 的系统与校验分区**：锁 BL 状态下写入 `recovery`、`dtbo`、`vbmeta`、`vbmeta_system`、`vendor_boot`、`super` 会导致无法开机。本指南的步骤都不涉及这些分区。
3. **禁用系统 OTA**：防止官方更新覆盖 `efisp` 或提升防回滚索引。
4. **备份个人 Android 数据**：首次分区后需要格式化一次 `userdata`。

---

## 一、首次装机流程（0 → 1）

### 步骤 1：确认免解 `efisp` 与 Root，并禁用 OTA

1. 确认平板已使用免解 BL 的 `efisp`，且 Android 已获取 Root。
2. 开机连接 USB，在电脑端执行 `adb shell "su -c id"`，确认输出包含 `uid=0(root)`。
3. 在 Android 系统中禁用官方 OTA 更新服务。
4. **确保 B 槽位非空**：部分全新出厂或从未 OTA 升级过的机器 **B 槽位为空**，直接切换可能导致设备无法启动。若遇到 B 槽位为空的情况，只需任选以下一种方式把 B 槽补齐，再继续后续写入 `boot_b` 的步骤即可：
   - 在 **Recovery** 中刷入一次**同版本官方卡刷包**（自动填充 B 槽）；
   - 或在已 Root 环境下将 **A 槽位对应的分区文件 `dd` 同步到 B 槽位**（注意不要改动 `boot_a` 及受保护的现役 A 槽系统）。

### 步骤 2：在已 Root 的 Android 中自动划分 macOS 分区（`baldur-partition.sh`）

> **说明**：分区请直接在已 Root 的 Android 系统中运行本仓库提供的 [tools/baldur-partition.sh](../tools/baldur-partition.sh) 完成：
> - 底层调用 Android 系统自带的 `/system/bin/sgdisk`（长参数模式），**无需手动计算 LBA、无需手填 GPT Type GUID**；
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

> **重要（12GB / 16GB / 24GB 必须严格对应，严禁混刷）**：请先前往 [QQ 交流群【Y700 5代 MacOS】](../README.md#交流群) 群文件下载对应内存版本的刷机包：
> - **12GB RAM（12+256）**：`boot-baldur-uefi-v4-12gb.zip`（解压得 `boot-baldur-uefi-v4-12gb.img`）+ `baldur-macos-esp-12gb.img.gz` + 通用 `baldur-macos-disk.img.gz`
> - **16GB RAM（16+512）**：`boot-baldur-uefi-v4-16gb.zip`（解压得 `boot-baldur-uefi-v4-16gb.img`）+ `baldur-macos-esp-16gb.img.gz` + 通用 `baldur-macos-disk.img.gz`
> - **24GB RAM（24+1024）**：`boot-baldur-uefi-v4-24gb.zip`（解压得 `boot-baldur-uefi-v4-24gb.img`）+ `baldur-macos-esp-24gb.img.gz` + 通用 `baldur-macos-disk.img.gz`
>
> 严禁覆盖 `boot_a`，写入 `boot_b` 前必须先备份本机当前 `boot_a`。

1. 解压对应内存版本的 UEFI 压缩包，得到 `boot-baldur-uefi-v4-{12gb|16gb|24gb}.img`。

2. 在 Android Root 下将本机现役 `boot_a` 备份到电脑保存：

```bat
adb shell "su -c 'dd if=/dev/block/by-name/boot_a of=/data/local/tmp/boot_a_backup.img bs=4M && chmod 644 /data/local/tmp/boot_a_backup.img'"
adb pull /data/local/tmp/boot_a_backup.img boot_a_backup.img
adb shell "su -c 'rm -f /data/local/tmp/boot_a_backup.img'"
```

3. 用本机的 `boot_a_backup.img` 重打包 UEFI 镜像，再写入 **`boot_b`**。不要直接刷入预编译镜像：防回滚值与本机不匹配时会黑屏。把 `boot_a_backup.img`、`boot-baldur-uefi-v4-16gb.img` 与 `boot-repack-kernel.py` 放在同一目录执行（需 Python 3）：

```bat
:: 16GB 机型示例（12GB / 24GB 机型请将文件名中的 16gb 全部替换为 12gb 或 24gb）
python -c "import struct; b=open('boot-baldur-uefi-v4-16gb.img','rb').read(); n=struct.unpack_from('<I',b,8)[0]; open('baldur-uefi-kernel.img','wb').write(b[4096:4096+n]); print('OK', n)"
python boot-repack-kernel.py --self-test boot_a_backup.img
python boot-repack-kernel.py boot_a_backup.img baldur-uefi-kernel.img boot-baldur-uefi-v4-16gb-custom.img
adb push boot-baldur-uefi-v4-16gb-custom.img /data/local/tmp/boot-baldur-uefi.img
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

6. 从同一版本的发布包取出 `baldur-set-tries1` 和 [baldur-arm-once.sh](../tools/baldur-boot-gui/ksu_module/dualboot_bootmenu/baldur-arm-once.sh)，保持脚本的 LF 换行。首次使用和升级时都要推送这两个文件，并运行只读预检。

```bat
adb push baldur-set-tries1 baldur-arm-once.sh /data/local/tmp/ && adb shell "su -c 'chmod 755 /data/local/tmp/baldur-set-tries1 && /data/local/tmp/baldur-set-tries1 --check-b-slot --require-sync'"
```

`--require-sync` 用于拒绝不会检查 GPT 同步和关闭错误的旧工具。若出现用法提示，请更新工具，切勿删除参数重试。预检成功只输出当前启动盘路径。工具先确认 `boot_a`、`boot_b` 是同一启动盘上的不同块设备，再读取 `xbl_b`、`xbl_config_b`、`uefi_b`、`abl_b`、`tz_b`、`init_boot_b` 各自开头最多 1 MiB。缺失、无法完整读取、小于 4 KiB、样本全零或全为 `0xff` 都会中止。**抽样无法证明固件版本匹配或一定能启动。** 失败时请留在 Android 排查，切勿跳过检查。

7. 按下节为这台平板生成并写入独立身份，同时更新 `macos_esp`；确认单次启动设置成功后再重启，从图形菜单选择 macOS 27.3。首次启动会自动跳过设置向导并登录默认账户（用户名：`baldur`，密码：`baldur`）。

---

## 二、日常更新 `macos_esp` 与单次启动 macOS

前往 [QQ 交流群【Y700 5代 MacOS】](../README.md#交流群) 下载对应内存版本的最新 ESP（**12GB 刷 `baldur-macos-esp-12gb.img.gz`，16GB 刷 `baldur-macos-esp-16gb.img.gz`，24GB 刷 `baldur-macos-esp-24gb.img.gz`**），确认设备处于 Android 槽位 A（`adb shell getprop ro.boot.slot_suffix` 输出 `_a`），先按上文第 6 步更新工具，然后在 Windows CMD 中执行：

```bat
:: 16GB 机型示例（12GB / 24GB 机型请将文件名替换为 baldur-macos-esp-12gb.img.gz 或 baldur-macos-esp-24gb.img.gz）
adb shell -T "su -c 'sh /data/local/tmp/baldur-arm-once.sh --update-esp-stdin'" < baldur-macos-esp-16gb.img.gz
```

保留 `-T` 和 `<`，用 Windows CMD 直接传入压缩包。请确保 `/data` 有足够空间暂存一份压缩包。装有旧版 KernelSU 菜单模块时，先[更新或停用自动预置](DUALBOOT_BOOT_GUI.md)，防止它在更新中断后重新选择 B。

### 每台平板的本机身份

通用 ESP 镜像里的 `macOS` 型号、MLB、ECID 与网络地址是构建占位值。每台平板的 v2 身份由主机在安装时随机生成（ECID、Wi-Fi MAC/ROM、10 位序列号、17 位 MLB，附 CRC-32），保存在 ESP 的 `EFI/DARWIN/IDENTITY.BIN`。启动时由支持该文件的 DarwinLoader 读取并注入设备树与 NVRAM；更换 ECID 会使 `IOPlatformUUID`、蓝牙配对、钥匙串和公平播放状态失效。

首次安装或已有 `identity/IDENTITY.BIN` 的工作目录，在运行上面的 ESP 命令**之前**先在电脑上执行：

```bat
python tools/baldur-identity.py ensure -o identity/IDENTITY.BIN
adb push identity/IDENTITY.BIN /data/local/tmp/baldur-identity.new
```

`ensure` 在原文件存在时先验证并继续使用，缺失时才生成新的 v2 文件；主机副本以仅当前用户可读写的方式保存，不要提交或分享。随后照常运行 `baldur-arm-once.sh --update-esp-stdin`。脚本在覆盖前从旧 ESP 保存已有身份；新镜像写入并回读一致后，优先原样写回旧身份并输出 `IDENTITY_PRESERVED`，全新安装才写入暂存的新身份并输出 `IDENTITY_INSTALLED`。身份写入、同步和逐字节回读都成功后才清除不完整标记并预置 B 槽；失败时保持下一次启动为 A，不要重启。

以后升级继续使用同一个 `identity/IDENTITY.BIN`，仍然先 `ensure` 再推送暂存。即使主机副本丢失，只要旧 ESP 的身份有效，更新脚本也会保留原身份。**此流程要求 `boot_b` 使用包含运行时身份注入的 UEFI；不读取 `IDENTITY.BIN` 的旧预编译 UEFI 会忽略该文件并保留构建占位值。**

> **断代迁移警告**：从“旧预编译 UEFI、ESP 上没有 `IDENTITY.BIN`”的安装首次切到本流程属于断代更新。旧 ADT 中是构建占位身份，首次生成的随机 ECID、序列号、MLB 与网络地址会改变 `IOPlatformUUID` 及其派生的系统认证状态；实测可能导致系统钥匙串、软件 SecureToken、蓝牙配对或 Apple 登录状态失效，表现为系统身份认证失败或反复要求重新登录。已有旧安装迁移时，建议先备份个人文件，再整体重刷并重新初始化 macOS 系统盘，而不是只替换 ESP 或 `boot_b`。本流程生效后的后续 ESP 更新会原样保留 `IDENTITY.BIN`，不再发生第二次身份断代。

手动更新、KernelSU 自动预置和菜单部署时的 ESP 挂载共用 `/data/adb/baldur-arm-once.lock` 目录锁。

1. 脚本检查当前系统运行在 A，预检 B 槽固件，确认 ESP 容量、gzip 完整性和 1 GiB 镜像长度。校验、写入和回读使用同一份私有压缩包。
2. **覆盖 ESP 前必须确认下一次启动为 A。** 如果菜单已经预置 B，脚本先请求切回 A，同步并重新查询。查询失败、结果不明确或未切回 A 时不会写入 ESP。
3. 写入前创建 `/data/adb/baldur-esp-incomplete`，同步并逐字节比对写入的 1 GiB 内容后才清除。出现写入或回读错误时，留在 Android，排查后重做完整更新。新版菜单模块发现标记会拒绝预置 B，请勿手动删除标记。
4. 覆盖前暂存旧 ESP 的 `EFI/DARWIN/IDENTITY.BIN`；新镜像回读通过后，原样恢复旧身份，或为首次安装写入主机暂存的新身份并再次回读。没有旧身份也未暂存新文件时保留上游占位值并给出提示。

若出现 `Cannot acquire`，请停止操作，检查是否有其他更新或菜单预置正在运行。正常退出和可处理的错误都会释放锁。若断电或进程被强制终止后锁仍存在，请先核实所有更新进程均已结束、下一次启动槽位安全，再检查残留目录，切勿在运行中强行解锁。

ESP 验证完成并再次通过固件预检后，脚本请求切 B、刷新缓存、干跑检查 GPT 和活动槽，再正式写入 `tries=1, successful=0`。工具写入前还会复查固件和启动盘。只有写入、同步和最后一次刷新全部通过才会输出 `ARMED_OK`。**仅当上一条命令退出码为 0 且看到该标记，才单独执行以下命令。**

```bat
adb reboot
```

使用内置图形菜单的镜像时，首次启动默认选中 Android。**在 8 秒内按音量键暂停倒计时，选中 macOS 后短按电源键确认。** 此后默认选中上次手动确认的系统。macOS 正常重启可回到菜单。若希望每次从 Android 重启也显示菜单，请安装 [KernelSU 自动预置模块](DUALBOOT_BOOT_GUI.md)。

### 切槽失败时的处理

**报错或连接中断时不要重启，也不要单独重试切 B。** 从请求切 B 开始，脚本遇到错误会尝试请求切回 A 并查询下一次启动槽位。请保留完整日志，按以下结果排查。

- `ROLLBACK_CONFIRMED` 表示 BootControl 已报告下次启动为 A。本次安装仍然失败，请先查明原始报错。
- `ROLLBACK_FAILED` 表示回退请求或同步失败，或下一次启动仍指向 B。
- `ROLLBACK_UNVERIFIED` 表示未能读取可靠的活动槽位。不要将请求已发出视为回退成功。

在 Android 端可以单独查询下一次启动槽位。只有命令成功且输出 `0` 才能确认 A，`1` 表示 B。

```bat
adb shell "su -c 'sh /data/local/tmp/baldur-arm-once.sh --next-slot'"
```

脚本优先使用 `bootctl get-active-boot-slot`，仅在系统没有该命令时查询 AIDL BootControl 的 `getActiveBootSlot`。查询失败请保持供电，留在 Android 排查。`ro.boot.slot_suffix` 只说明当前运行槽位。突然断电或进程被强制终止时，脚本可能来不及回退。

---

## 三、日常交互与快捷键说明

- **短按电源键**：按一下熄屏，再按一下亮屏，熄屏期间系统继续运行；熄屏满 5 分钟且没有应用要求保持唤醒时自动进入 S2idle 休眠，按电源键唤醒。
- **长按电源键（≥ 1.2 秒）**：呼出 macOS 原生「重新启动 / 睡眠 / 关机」弹窗。
- **音量加 / 音量减**：调节系统音量，显示 macOS 原生音量指示。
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
