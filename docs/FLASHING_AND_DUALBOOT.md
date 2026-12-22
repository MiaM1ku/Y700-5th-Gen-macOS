# 刷机、分区与双系统使用指南（Lenovo Legion Tab Y700 5th Gen / `TB-323FU`）

本指南面向 **拯救者 Y700 5代（`TB-323FU`，代号 `baldur`）**，全程采用 **锁 BL（`efisp`）+ A/B 双槽安全回退**方案：
- **槽位 A (`boot_a`)**：原厂 Android（ZUI / ColorOS + KernelSU Root），日常保持不动；
- **槽位 B (`boot_b`)**：SM8850 UEFI（`baldurPkg` + `UniXNU.efi`），仅用于引导 macOS 27.3；
- **单次启动保护 (`baldur-set-tries1`)**：从 Android 切入 macOS 时仅给槽位 B 设置 `tries=1, successful=0`，因此无论在 macOS 中正常重启、长按电源键强重启还是遇到异常，下一次开机均**自动回退至槽位 A（Android）**，无需按键进 9008！

---

## 安全红线（操作前必读）

1. **必须先做 9008 全量备份**：备份除 `userdata` 外的所有分区（尤其是不可再生的 `persist`、`devinfo`、`oemowninfo`、`modemst1`、`modemst2`、`uefivarstore`、`fsg`）。
2. **严禁修改关键校验分区**：锁 BL 状态下**绝不可**写入或清空 `recovery`、`dtbo`、`vbmeta`、`vbmeta_system`、`vendor_boot`、`super`。
3. **严禁手刷不明 `efisp`**：只能由 [LTBox](https://github.com/miner7222/LTBox) 自动识别机型与区域并写入 `gbl_root_baldur`（详见 [EFISP-LOCKED-BL.md](EFISP-LOCKED-BL.md)）。
4. **第一时间关闭系统 OTA**：避免官方更新覆盖 `efisp` 或更改防回滚索引。

---

## 一、首次装机流程（0 → 1）

### 步骤 1：获取锁 BL Root 与禁用 OTA

1. 使用 LTBox 通过 9008 完整备份原厂分区。
2. 按 LTBox 流程写入 `gbl_root_baldur` 到 `efisp` 并安装 KernelSU，验证 `adb shell su -c id` 返回 `uid=0(root)`。
3. 立即禁用系统 OTA 更新服务。

### 步骤 2：在 UFS LUN0 划分 macOS 分区

保持 `userdata` 起始 LBA (`5921576`) 之前的 15 个原厂分区一字节不动，将原 `userdata` 空间切分为：

| 分区名 | 分区号 (LUN0) | 推荐大小 | 文件系统 | 用途 |
| --- | --- | --- | --- | --- |
| `userdata` | `sda14` | 按需（如 200 GiB） | F2FS / ext4 | Android 原厂数据 |
| `macos_esp` | `sda15` | **1 GiB** (`0x40000000`) | FAT32 (ESP) | `UniXNU.efi`、内核、ADT、TrustCache、Project 叠加盘 |
| `macos_nvram` | `sda16` | **4 MiB** | Raw | macOS NVRAM 与诊断日志回传分区 |
| `macos` | `sda17` | **≥ 64 GiB**（建议 128 GiB） | Apple APFS | macOS 27.3 主容器（Macintosh HD + Data + Preboot + VM） |

> 仓库提供分区辅助脚本 `tools/partition-baldur.py`，首次缩小 `userdata` 需要清空一次 Android 用户数据（格式化 `userdata`），此后升级 macOS 均 100% 无损。

### 步骤 3：写入 `boot_b`（UEFI）、`macos` 系统盘与 `macos_esp`

1. 在 Android Root 下先将本机 `boot_a` 备份保存至电脑，再将编译好的 `baldur` UEFI `boot` 镜像写入 **`boot_b`**（切勿覆盖 `boot_a`）：
   ```bat
   adb push boot-baldur-uefi.img /data/local/tmp/
   adb shell "su -c 'dd if=/data/local/tmp/boot-baldur-uefi.img of=/dev/block/by-name/boot_b bs=4M && sync && rm -f /data/local/tmp/boot-baldur-uefi.img'"
   ```
2. 将构建好的 macOS 27.3 APFS 容器镜像写入 `macos` (`sda17`)。
3. 推送 `baldur-set-tries1` 工具到 `/data/local/tmp/` 并赋予执行权限（仅首次需要）：
   ```bat
   adb push baldur-set-tries1 /data/local/tmp/
   adb shell "su -c 'chmod 755 /data/local/tmp/baldur-set-tries1'"
   ```
4. 执行下方「日常刷写 `macos_esp` 并启动」命令即可进入 macOS 27.3！

---

## 二、日常更新 `macos_esp` 与一键切入 macOS

从 Release 下载（或本地编译生成）最新版 `baldur-macos-esp.img.gz`，先核对 SHA-256，然后在 Windows CMD 中执行一行命令：

```bat
adb push baldur-macos-esp.img.gz /data/local/tmp/ && adb shell "su -c 'set -e; gzip -dc /data/local/tmp/baldur-macos-esp.img.gz | dd of=/dev/block/by-name/macos_esp bs=4M; sync; rm -f /data/local/tmp/baldur-macos-esp.img.gz; service call android.hardware.boot.IBootControl/default 9 i32 1; blockdev --flushbufs /dev/block/sde; /data/local/tmp/baldur-set-tries1 /dev/block/sde && reboot'"
```

命令说明：
- `gzip -dc ... | dd of=/dev/block/by-name/macos_esp`：无损更新 1 GiB ESP 分区，不动 `macos` 数据盘与 Android；
- `service call android.hardware.boot.IBootControl/default 9 i32 1`：通过 Android AIDL BootControl HAL 将活动槽位切换至 **B**；
- `/data/local/tmp/baldur-set-tries1 /dev/block/sde`：仅将 LUN4 (`sde`) GPT 中 `boot_b` 的剩余尝试次数设为 `1`（并重算主/备 GPT CRC32），确保**本次进 macOS，下次重启自动回 Android**。

---

## 三、日常交互与快捷键说明

- **短按电源键**：通过 `BaldurBacklight` (AW99706A) 物理熄灭/点亮背光，并自动屏蔽/恢复触控（不触发 macOS 锁屏，秒亮回桌面）。
- **长按电源键 (≥ 1.2 秒)**：呼出 macOS 原生「重新启动 / 睡眠 / 关机」弹窗。
- **音量加 / 音量减**：硬件音量步进 + 顶部 Liquid Glass 音量 OSD。
- **顶部菜单栏键盘图标（`baldur-osk`）**：
  - 切换悬浮迷你 / 底部全宽停靠键盘、开关输入框自动弹出；
  - 切换 **100%–250% 全局 HiDPI 缩放**（默认 200%）；
  - 开关 **重力感应自动旋转** / 手动旋转并锁定方向；
  - 点击 **「重启到安卓 (Restart to Android)」** 一键安全切回 Android。

---

## 四、问题排查与诊断日志提取

macOS 启动后，内置守护进程会定时将 `dmesg`、`ioreg`（Wi-Fi / 蓝牙 / USB / 电池 / 背光 / 按键 / 传感器 / GPU）、`pmset` 与 `baldur-osk` / `sm8750-wifi-join` 日志自动写入 LUN0 的 `macos_nvram` (`sda16`) 分区。

重启回到 Android 后，执行以下命令即可导出完整诊断包用于提交 Issue：

```bat
adb shell "su -c 'dd if=/dev/block/by-name/macos_nvram of=/data/local/tmp/macos_nvram.img bs=1M && chmod 644 /data/local/tmp/macos_nvram.img'" && adb pull /data/local/tmp/macos_nvram.img macos_nvram.img
```

解码查看文本日志（Linux / macOS / Python 3）：

```bash
python3 -c '
data = open("macos_nvram.img", "rb").read()
idx = data.find(b"BALDUR_DIAG_V1")
if idx >= 0:
    print(data[idx:].split(b"\x00", 1)[0].decode("utf-8", "replace"))
'
```
