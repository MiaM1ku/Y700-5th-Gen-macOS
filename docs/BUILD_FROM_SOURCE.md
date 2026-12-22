# 从源码完整编译指南（Lenovo Legion Tab Y700 5th Gen / `baldur`）

本指南说明如何在 **Linux（推荐 Ubuntu 24.04 x86_64，≥ 16 GiB RAM、≥ 120 GiB 可用磁盘）+ Docker** 环境下，从本仓库源码完整编译出可直接刷入 `macos_esp` 的 `baldur-macos-esp.img.gz`。

---

## 一、主机环境与输入准备

### 1. 基础依赖

```bash
sudo apt-get update
sudo apt-get install -y git python3 python3-pip docker.io dosfstools mtools device-tree-compiler gcc-aarch64-linux-gnu
sudo usermod -aG docker "$USER"
```

### 2. 准备 `inputs/` 目录（需自行合法获取，仓库不包含专有文件）

在仓库同级目录建立 `../inputs/`（或通过 `--inputs` 指定路径），放入以下文件：

| 文件 / 目录 | 用途 |
| --- | --- |
| `MacOSX26.1.sdk/` | 编译 macOS ARM64e 用户态工具（`baldur-osk`、`sm8750-rotated`、`sm8750-wifi-*`） |
| `iPhoneOS26.5.sdk/` | 编译 XNU 内核与原生 IOKit kext |
| `Kernel_Debug_Kit_26.5.2_build_25F84.dmg` | XNU 构建与 KDK 符号/头文件 |
| `CLTools-*.pkg` / `apple-codesign-*.tar.gz` | 交叉链接与 Mach-O 签名工具 |
| `linux-image-6.14.0-29-generic_*.deb` | `build_volumes.py` 构建 APFS `Project` 叠加镜像用的 guest 内核 |

### 3. 从本机提取厂商固件（放入 `build/baldur-fw/`）

在已 Root 的 TB-323FU Android 系统中提取以下固件文件并放置到对应路径：

| 路径 | 来源 |
| --- | --- |
| `build/baldur-fw/WCN7860/` | `amss20.bin`, `phy_ucode20.elf`, `aux_ucode20.elf`, `bdwlan.elf`, `regdb.bin`, `qdss_trace_config_v2.cfg` |
| `build/baldur-fw/touch/novatek_ts_fw.bin` | 本机 `/vendor/firmware/novatek_ts_fw.bin` |
| `build/baldur-fw/baldur-sensors-fallback.pack` | 用 `tools/baldur-pack-sensors.c` 打包本机 `/mnt/vendor/persist/sensors/` 与 `/vendor/etc/sensors/` |

---

## 二、离线板级契约自检

```bash
python3 tools/check-board-contract.py
python3 firmware/baldur/validate_memory_map.py
```

---

## 三、编译 SM8850 UEFI（`boot_b` 镜像，仅首次或改动 UEFI 时需要）

```bash
bash tools/build-baldur-uefi.sh
```

输出位于 `build/uefi/`，将纯内核载荷通过本机原厂 `boot` 备份重打包后写入 `boot_b`。

---

## 四、编译 XNU 内核集合、驱动与用户态组件

### 1. 编译持久化 `kernelcollection-persistent.bin` 与 Wi-Fi / 自动旋屏守护进程

```bash
./xnu-kit/tools/build collection --persistent-data --output build/xnu-sm8850 --inputs ../inputs
./xnu-kit/tools/build wifi       --persistent-data --output build/xnu-sm8850 --inputs ../inputs
./xnu-kit/tools/build rotate     --persistent-data --output build/xnu-sm8850 --inputs ../inputs

cp -f build/xnu-sm8850/kernelcollection-persistent.bin build/xnu/kernelcollection.bin
cp -f build/xnu-sm8850/rotate/install/usr/local/libexec/sm8750-rotated build/baldur-fw/userland/sm8750-rotated
```

### 2. 编译 Liquid Glass 虚拟键盘（`baldur-osk`）

```bash
docker run --rm -v "$(pwd)/..:/work" gunyahvm-macos-kit-build:1a685a24600754c0 bash -lc '
set -e
clang -target arm64-apple-macos15.0 -isysroot /work/inputs/MacOSX26.1.sdk -fuse-ld=lld \
  -O2 -Wall -Wextra -fobjc-arc \
  -framework Cocoa -framework CoreGraphics -framework CoreServices \
  -framework ApplicationServices -framework IOKit -framework QuartzCore \
  -Wl,-adhoc_codesign \
  -o /work/y700-5th-macos/build/baldur-fw/userland/baldur-osk \
  /work/y700-5th-macos/tools/baldur-osk/baldur-osk.m
'
```

### 3. 编译 Android 端安全切槽工具（`baldur-set-tries1`）

```bash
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
    root / "build/baldur-fw/metal-addon/GPUBundles/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal",
    root / "build/baldur-fw/metal-addon/GPUBundles/NativeAdrenoMetal.bundle/Contents/MacOS/libvulkan_freedreno.dylib",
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

# 2. 构建 Project APFS 叠加镜像 (scratch-project.img)
PATH="$(pwd)/build/host-bin:$PATH" python3 tools/build-baldur-project.py

# 3. 打包 1 GiB FAT32 macos_esp 镜像并压缩、生成 SHA-256
python3 tools/pack-baldur-esp.py
mkdir -p build/release
gzip -c -1 build/esp/baldur-macos-esp.img > build/release/baldur-macos-esp.img.gz
sha256sum build/release/baldur-macos-esp.img.gz > build/release/SHA256SUMS.txt
```

完成后即可按 [docs/FLASHING_AND_DUALBOOT.md](FLASHING_AND_DUALBOOT.md) 刷入设备。
