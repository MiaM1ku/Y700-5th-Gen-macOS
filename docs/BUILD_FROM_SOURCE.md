# 从源码完整编译指南（Lenovo Legion Tab Y700 5th Gen / `baldur`）

本指南说明如何在 **x86_64 Linux（推荐 Ubuntu 24.04，≥ 8 核 CPU、≥ 16 GiB RAM、≥ 120 GiB 可用磁盘，启用 `/dev/kvm`）+ 系统级 Docker** 环境下，从本仓库源码编译出可直接刷入 `macos_esp` 的 `baldur-macos-esp.img.gz`，并说明 **KDK `25F84`** 与 **GitHub Actions CI** 的实际能力边界。

---

## 一、主机环境与输入准备

### 1. 基础依赖

```bash
sudo apt-get update
sudo apt-get install -y \
  git python3 python3-pip python3-cryptography docker.io \
  dosfstools mtools device-tree-compiler gcc-aarch64-linux-gnu \
  gcc-13 7zip qemu-system-x86 busybox-static liblzfse1 libelf1t64
sudo usermod -aG docker,kvm "$USER"
```

> **说明**：如果当前 Ubuntu 源没有 `libelf1t64`，请改安装 `libelf1`。`xnu-kit/tools/build` 的 Apple 链接器容器需要系统级 Docker（支持 `SYS_ADMIN`、`SYS_PTRACE` 与 `seccomp=unconfined`），不建议使用 rootless Docker 或 Podman。

### 2. 准备 `../inputs/` 目录（仓库不包含专有文件）

在仓库同级目录建立 `../inputs/`（或通过 `--inputs` 指定路径）。各类输入的获取方式与校验来源如下：

| 文件 / 目录 | 获取方式 | 用途与固定校验 |
| --- | --- | --- |
| `Kernel_Debug_Kit_26.5.2_build_25F84.dmg` | **可免登录直连镜像下载**（Dortania KdkSupportPkg）或 Apple Developer | 仅通过 `kdk-headers.py` 提取 XNU 12377 编译期私有头文件（固定 SHA-256 见 `xnu-kit/pins/kernel-build.lock.toml`） |
| `iPhoneOS26.5.sdk/` | **需 Apple Developer 登录下载** `Xcode_26.5_Apple_silicon.xip` 并解包 | 编译 XNU `xnu-12377.121.6` 内核与原生 IOKit kext（`SDKSettings.json` SHA-256 `6d01ffc01efe09ccb1bbaf5e90a96a34b07bfe049ee77e7352303984193f83f0`） |
| `MacOSX26.1.sdk/` | **需 Apple Developer 登录下载** `Xcode_26.1_Apple_silicon.xip` 并解包 | 编译 macOS ARM64e 用户态组件（`baldur-osk`、`sm8750-rotated`、`sm8750-wifi-*`、`NativeAdrenoMetal`）与 `display-abi`（`SDKSettings.json` SHA-256 `5129596158c8ed65953feb9f40eac98e74c8e4fcf5acb5629a0642f3f65663ff`） |
| `CLTools-052-59890.pkg`、`apple-codesign-0.29.0`、`debs_20260608.zip` | **公开地址自动拉取**（`xnu-kit/tools/build` 自动下载并校验） | 交叉链接器、内核运行时与 Mach-O 签名工具 |
| macOS 27.3（`26C5035r`）与 27.0.1（`26A434`）IPSW 组件 | **公开 CDN 自动按需分段拉取**（`xnu-kit/tools/fetch-inputs.py`，见 `xnu-kit/pins/apple.lock.toml`） | 提供 `kernelcache.release.mac17j`（`desktop_collection`）、`kernelcache.release.vma2`（`display_reference`）及构建系统卷所需的 OS / Cryptex 镜像 |
| `linux-image-6.14.0-29-generic_*.deb` 等 3 个内核包 | **公开地址自动拉取**（见 `xnu-kit/pins/image-tools.lock.toml`） | `build_volumes.py` 与 `tools/build-baldur-project.py` 的 QEMU APFS 辅助虚拟机内核 |

#### 2.1 下载并校验 KDK `26.5.2`（Build `25F84`）

`xnu-kit/pins/kernel-build.lock.toml` 固定的 `[kdk]` 正是 `Kernel_Debug_Kit_26.5.2_build_25F84.dmg`。可直接从 Dortania 镜像拉取并与固定 SHA-256 核对，无需 Apple Developer 登录：

```bash
mkdir -p ../inputs
curl -fL --retry 3 \
  -o ../inputs/Kernel_Debug_Kit_26.5.2_build_25F84.dmg \
  "https://github.com/dortania/KdkSupportPkg/releases/download/25F84/Kernel_Debug_Kit_26.5.2_build_25F84.dmg"
echo "faef4393becf65c88a2791770904909babf1826d23d2ea478bf878a6417851ab  ../inputs/Kernel_Debug_Kit_26.5.2_build_25F84.dmg" | sha256sum -c -
```

#### 2.2 在 Linux 上解包 Xcode SDK

从 Apple Developer 下载 `Xcode_26.5_Apple_silicon.xip` 与 `Xcode_26.1_Apple_silicon.xip` 后，直接用仓库脚本解包并校验 `SDKSettings.json`：

```bash
python3 ./xnu-kit/tools/apple-sdk --inputs ../inputs \
  /path/to/Xcode_26.5_Apple_silicon.xip \
  /path/to/Xcode_26.1_Apple_silicon.xip
```

### 3. 从本机提取厂商固件（放入 `build/baldur-fw/`，已被 `.gitignore` 忽略，严禁提交到 Git）

在已 Root 的 `TB-323FU` Android 系统中提取以下固件文件并放置到对应路径：

| 路径 | 来源 | 用途 |
| --- | --- | --- |
| `build/baldur-fw/WCN7860/` | `amss20.bin`、`phy_ucode20.elf`、`aux_ucode20.elf`、`bdwlan.elf`、`regdb.bin`、`qdss_trace_config_v2.cfg` | WCN7860 Wi-Fi / 蓝牙固件 |
| `build/baldur-fw/touch/novatek_ts_fw.bin` | 本机 `/vendor/firmware/novatek_ts_fw.bin` | Novatek NT36536 触控固件 |
| `build/baldur-fw/audio/aw882xx_acf.bin` | 本机 `/vendor/firmware/aw882xx_acf.bin` | 2× AW88461 扬声器功放 ACF 配置（打包进 Project `/Library/Firmware/BaldurAudio/aw882xx_acf.bin`，配合 `baldur-audio=3` 启用内置双扬声器与 WCD9395 麦克风） |
| `build/baldur-fw/video/vpu40_2v.mbn` | 本机 `/vendor/firmware/vpu40_2v.mbn` | Iris VPU 4.0 视频硬解固件（打包进 Project `/Library/Firmware/Sm8750Video/vpu40_2v.mbn`） |
| `build/baldur-fw/baldur-sensors-fallback.pack` | 使用 `tools/baldur-pack-sensors.c` 打包本机 `/mnt/vendor/persist/sensors/` 与 `/vendor/etc/sensors/` | ADSP 6 轴 IMU 传感器校准数据 |

从本机 Android Root 提取音频与视频固件示例：

```bash
adb shell "su -c 'cp /vendor/firmware/aw882xx_acf.bin /vendor/firmware/vpu40_2v.mbn /data/local/tmp/ && chmod 644 /data/local/tmp/aw882xx_acf.bin /data/local/tmp/vpu40_2v.mbn'"
mkdir -p build/baldur-fw/audio build/baldur-fw/video
adb pull /data/local/tmp/aw882xx_acf.bin build/baldur-fw/audio/aw882xx_acf.bin
adb pull /data/local/tmp/vpu40_2v.mbn build/baldur-fw/video/vpu40_2v.mbn
adb shell "su -c 'rm -f /data/local/tmp/aw882xx_acf.bin /data/local/tmp/vpu40_2v.mbn'"
```

---

## 二、离线板级契约自检

```bash
python3 tools/check-board-contract.py
python3 firmware/baldur/validate_memory_map.py
```

---

## 三、编译 SM8850 UEFI（`boot_b` 镜像，仅首次或改动 UEFI 时需要）

```bash
bash tools/build-baldur-uefi.sh               # 16GB (默认)
bash tools/build-baldur-uefi.sh --ram-gb 12   # 12GB
bash tools/build-baldur-uefi.sh --ram-gb 24   # 24GB
```

输出位于 `build/uefi/`。重打包 `boot-baldur-uefi-v4.img` 时，必须使用目标机本机备份的 `boot_a` 作为底座，再写入 `boot_b`。

---

## 四、编译 XNU 内核集合、驱动与用户态组件

### 1. 编译持久化 `kernelcollection-persistent.bin`、Wi-Fi、自动旋屏和视频插件

```bash
./xnu-kit/tools/build collection --persistent-data --output build/xnu-sm8850 --inputs ../inputs
./xnu-kit/tools/build wifi       --persistent-data --output build/xnu-sm8850 --inputs ../inputs
./xnu-kit/tools/build rotate     --persistent-data --output build/xnu-sm8850 --inputs ../inputs
./xnu-kit/tools/build utilities  --output build/xnu-sm8850 --inputs ../inputs

mkdir -p build/xnu build/baldur-fw/userland
cp -f build/xnu-sm8850/kernelcollection-persistent.bin build/xnu/kernelcollection.bin
cp -f build/xnu-sm8850/rotate/install/usr/local/libexec/sm8750-rotated build/baldur-fw/userland/sm8750-rotated
```

### 2. 编译虚拟键盘与桌面套件（`baldur-osk` + TouchKeys + `sherpa-onnx`）

```bash
# 提前缓存 sherpa-onnx v1.12.23 静态库（SHA-256 校验，仅编入引擎，不含 228 MB 语音模型）
mkdir -p ../inputs/sherpa-onnx
curl -fL --retry 3 -o ../inputs/sherpa-onnx/sherpa-onnx-v1.12.23-osx-universal2-static-no-tts.tar.bz2 \
  https://github.com/k2-fsa/sherpa-onnx/releases/download/v1.12.23/sherpa-onnx-v1.12.23-osx-universal2-static-no-tts.tar.bz2
tar -xjf ../inputs/sherpa-onnx/sherpa-onnx-v1.12.23-osx-universal2-static-no-tts.tar.bz2 -C ../inputs/sherpa-onnx

docker run --rm -v "$(pwd)/..:/work" gunyahvm-macos-kit-build:1a685a24600754c0 bash -lc '
set -e
SDK=/work/inputs/sherpa-onnx/sherpa-onnx-v1.12.23-osx-universal2-static-no-tts
clang -target arm64-apple-macos15.0 -isysroot /work/inputs/MacOSX26.1.sdk -fuse-ld=lld \
  -O2 -Wall -Wextra -fobjc-arc \
  -I"$SDK/include" -I/work/y700-5th-macos/tools/baldur-osk -I/work/y700-5th-macos/tools/baldur-osk/touchkeys \
  /work/y700-5th-macos/tools/baldur-osk/baldur-osk.m \
  /work/y700-5th-macos/tools/baldur-osk/touchkeys/BaldurKeys.m \
  /work/y700-5th-macos/tools/baldur-osk/touchkeys/BaldurPinyin.m \
  "$SDK"/lib/*.a -lc++ \
  -framework Cocoa -framework Carbon -framework CoreGraphics -framework CoreServices \
  -framework ApplicationServices -framework IOKit -framework QuartzCore \
  -framework Accelerate -framework AVFoundation -framework CoreML -framework CoreMedia \
  -framework AudioToolbox -framework CoreText -framework Security -lcurl \
  -Wl,-sectcreate,__TEXT,__info_plist,/work/y700-5th-macos/tools/baldur-osk/Info.plist \
  -Wl,-dead_strip \
  -o /work/y700-5th-macos/build/baldur-fw/userland/baldur-osk
clang -target arm64-apple-macos15.0 -isysroot /work/inputs/MacOSX26.1.sdk -fuse-ld=lld \
  -O2 -Wall -Wextra -Werror \
  -I/work/y700-5th-macos/tools/baldur-pen \
  /work/y700-5th-macos/tools/baldur-pen/baldur-pen-bridge.c \
  -framework ApplicationServices -framework IOKit -framework CoreFoundation \
  -Wl,-adhoc_codesign \
  -o /work/y700-5th-macos/build/baldur-fw/userland/baldur-pen-bridge
'
build/xnu-sm8850/graphics-tools/rcodesign sign --config-file /dev/null \
  --binary-identifier org.baldur.osk \
  --info-plist-file tools/baldur-osk/Info.plist \
  build/baldur-fw/userland/baldur-osk
```

### 3. 编译 Android 端安全切槽工具（`baldur-set-tries1`）

```bash
mkdir -p build/release
cp tools/baldur-boot-gui/ksu_module/dualboot_bootmenu/baldur-arm-once.sh build/release/
aarch64-linux-gnu-gcc -O2 -static -Wall -Wextra -o build/release/baldur-set-tries1 tools/baldur-set-tries1.c
```

---

## 五、生成 TrustCache、Project 叠加盘并打包 1 GiB ESP

```bash
# 1. 重建包含全部自定义 Mach-O 的 v2 TrustCache
python3 - <<'PY'
import sys, pathlib
sys.path.insert(0, "xnu-kit/tools/build-support")
import trustcache
root = pathlib.Path(".")
machos = [
    root / "build/baldur-fw/metal-addon/GPUBundles/NMAdrenoMetal.bundle/Contents/MacOS/NMAdrenoMetal",
    root / "build/xnu-sm8850/utilities/install/System/Library/Video/Plug-Ins/BaldurVideoService.bundle/Contents/MacOS/BaldurVideoService",
    root / "build/xnu-sm8850/wifi/install/usr/local/libexec/wcn7860-firmware",
    root / "build/xnu-sm8850/wifi/install/usr/local/libexec/sm8750-wifi-controls",
    root / "build/xnu-sm8850/wifi/install/usr/local/libexec/sm8750-wifi-supplicant",
    root / "build/xnu-sm8850/wifi/install/usr/local/libexec/sm8750-wifi-join",
    root / "build/baldur-fw/userland/sm8750-rotated",
    root / "build/baldur-fw/userland/baldur-osk",
]
hashes = [trustcache.cdhash(p) for p in machos]
orig = (root / "build/macos-volumes/volumes/apple.trustcache").read_bytes()
out = trustcache.trust_bundle(hashes, orig, namespace="org.baldur.trustcache")
(root / "build/baldur-fw/baldur.trustcache").write_bytes(out)
print(f"TrustCache updated: {len(hashes)} Mach-Os ({len(out)} bytes)")
PY

# 1b. 编译 baldur-torch / baldur-camera / 摄像头扩展，并把它们加入上一步生成的 TrustCache
python3 tools/build-baldur-camera.py

# 2. 构建 Project APFS 叠加镜像 (scratch-project.img)
PATH="$(pwd)/build/host-bin:$PATH" python3 tools/build-baldur-project.py --xnu-output build/xnu-sm8850

# 3. 完整镜像默认带双语菜单，使用第三节生成的 build/uefi/BaldurButtonsDxe.efi。
# 同步打包 12GB / 16GB / 24GB 1 GiB FAT32 macos_esp 镜像并压缩、生成 SHA-256
mkdir -p build/release
for ram in 12 16 24; do
  python3 tools/pack-baldur-esp.py --ram-gb "$ram" --output "build/esp/baldur-macos-esp-${ram}gb.img"
  gzip -c -1 "build/esp/baldur-macos-esp-${ram}gb.img" > "build/release/baldur-macos-esp-${ram}gb.img.gz"
done
(cd build/release && sha256sum baldur-macos-esp-24gb.img.gz baldur-macos-esp-16gb.img.gz baldur-macos-esp-12gb.img.gz > SHA256SUMS.txt)
```

12 GB、16 GB 和 24 GB 完整镜像都包含[图形菜单](DUALBOOT_BOOT_GUI.md)和 `baldur-menu=1`（打包时传 `--ram-gb {12|16|24}`）。需要关闭 SDAM2 记忆时，在打包命令中加入 `--without menu-memory`。需要原版 UniXNU 菜单时加入 `--without boot-gui`。仅打包内核、未提供 Project 时沿用 UniXNU。

完成后可按 [docs/FLASHING_AND_DUALBOOT.md](FLASHING_AND_DUALBOOT.md) 或 [docs/AI_WINDOWS_INSTALL_PROMPT.md](AI_WINDOWS_INSTALL_PROMPT.md) 刷入设备。

---

## 六、GitHub Actions CI 与 KDK `25F84` 能力边界

本仓库支持通过 Dortania 镜像 URL（`Kernel_Debug_Kit_26.5.2_build_25F84.dmg`）免登录下载并校验 KDK `25F84`，但在 GitHub Actions 环境中必须明确区分 **KDK `25F84` 能提供什么** 与 **它不能提供什么**。

### 1. KDK `25F84` 在构建链中的真实作用

| 项目 | KDK `25F84`（macOS `26.5.2`）能否提供 | 技术说明 |
| --- | :---: | --- |
| XNU 12377 编译期私有头文件 | **可以** | `xnu-kit/tools/build-support/kdk-headers.py` 仅从 `KDK_SDK.pkg/Payload` 与 `KDK.pkg/Payload` 提取 `CoreEntitlements`、`TrustCache`、`CodeSignature`、`TrustedExecutionMonitor` 四个头文件目录作为 headers-only `KDKROOT`。该脚本刻意跳过 KDK 静态库（`.a`）与 `25F84` 内核二进制。 |
| 最终 macOS 27.3（`26C5035r`）KernelCollection 底座 | **不能** | 目标运行系统是 **macOS 27.3（`26C5035r` / `Mac17,11`）**，不是 `26.5.2`。链接最终 fileset `kernelcollection-persistent.bin` 必须依赖 `26C5035r` IPSW 的 `kernelcache.release.mac17j`（`desktop_collection`）与 `26A434` 的 `kernelcache.release.vma2`（`display_reference`），由 `xnu-kit/tools/fetch-inputs.py` 从 Apple CDN 自动分段拉取。 |
| `iPhoneOS26.5.sdk` 与 `MacOSX26.1.sdk` | **不能** | 这两份 SDK 分别来自 Xcode 26.5 与 Xcode 26.1，必须登录 Apple Developer 下载并由 `xnu-kit/tools/apple-sdk` 解包；KDK `25F84` 不包含这两份 SDK。 |
| 本机闭源厂商固件（`build/baldur-fw/`） | **不能** | WCN7860 Wi-Fi/BT 固件、NT36536 触控固件、AW88461 音频 ACF（`aw882xx_acf.bin`）、Iris VPU 4.0（`vpu40_2v.mbn`）与传感器校准包必须从本机 `TB-323FU` 提取，不进入 Git 仓库。 |
| GitHub 免费托管 `ubuntu-24.04` Runner 直接端到端出包 | **不能** | `xnu-kit/tools/build-support/preflight.py` 要求 **≥ 8 vCPU**、**≥ 14 GiB 容器内存**、**≥ 75 GiB 可用磁盘**（首次编译）、支持 `SYS_ADMIN`/`SYS_PTRACE`/`seccomp=unconfined` 的 Docker 守护进程以及 **`/dev/kvm`**（APFS 辅助虚拟机）。GitHub 免费托管 Runner 仅提供 4 vCPU、受限磁盘且默认无上述 Xcode SDK 与 `/dev/kvm` 完整环境。 |

### 2. 仓库已配置的两套 GitHub Actions 工作流

1. **`.github/workflows/ci.yml`（默认托管 Runner 轻量校验 + 可选 KDK `25F84` 头文件提取验证）**：
   - 每次 `push` / `pull_request` 仅执行快速离线验证：板级契约检查、UEFI 内存图校验、`baldur-adt.dts` 编译、Python 语法检查、`baldur-pack-sensors` 与 `baldur-set-tries1` 编译、以及旧代号门禁。
   - 在 GitHub Actions 页面手动触发 `workflow_dispatch` 并勾选 `verify_kdk_headers: true` 时，会在标准 `ubuntu-24.04` 托管 Runner 上通过 Dortania 镜像拉取 `Kernel_Debug_Kit_26.5.2_build_25F84.dmg`，核对 `xnu-kit/pins/kernel-build.lock.toml` 固定的 SHA-256，并实测 `kdk-headers.py` 提取全部 4 个私有头文件模块（不影响日常提交速度）。
2. **`.github/workflows/build-baldur.yml`（仅手动触发的自托管 x86_64 Linux Runner 完整构建流水线）**：
   - 面向用户自己搭建的 x86_64 Linux 自托管 Runner（满足 ≥ 8 vCPU、系统 Docker、`/dev/kvm`，并在 `inputs_dir` 中预先放入 `iPhoneOS26.5.sdk` 与 `MacOSX26.1.sdk`）。
   - 支持三种构建档位：
     - `kdk-and-preflight`：自动下载并校验 KDK `25F84` 到 `inputs_dir`，校验两份 Xcode SDK 的 `SDKSettings.json` SHA-256、Docker 与主机环境。
     - `xnu-collection`：在预检基础上自动拉取 `26C5035r` `kernelcache.release.mac17j` 并编译 `collection`、`wifi`、`rotate`。
     - `full-esp`：在自托管 Runner 已放置 `build/baldur-fw/` 与 `build/macos-volumes/volumes/` 的前提下，编译 `baldur-osk`、更新 TrustCache、生成 `scratch-project.img` 与 1 GiB `build/release/baldur-macos-esp.img.gz`。
   - **合规保护**：工作流产物（Artifact）只上传 `SHA256SUMS*.txt` 校验清单，绝不将包含 Apple 或厂商专有二进制的镜像上传到 GitHub Actions。
