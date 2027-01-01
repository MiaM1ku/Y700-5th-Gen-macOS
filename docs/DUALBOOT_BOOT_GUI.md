# Y700 五代 Android / macOS 双系统图形启动菜单（`BaldurBootGui.efi` + KernelSU 自动预置）

> 社区排查、脚本与补丁来源：[`fxxx23333/y700-gen5-macos-bugfixes`](https://github.com/fxxx23333/y700-gen5-macos-bugfixes)

适用设备：**联想拯救者 Y700 五代（`TB323FU` / `baldur`，高通 SM8850）**，已按 `MiaM1ku/Y700-5th-Gen-macOS` 配置好双系统与 `/data/adb/baldur-set-tries1`。

从本版本开始，12 GB 和 16 GB 完整 ESP 默认包含图形菜单、方向及系统记忆标记和 `baldur-menu=1`。按[刷机指南](FLASHING_AND_DUALBOOT.md)预置 B 槽后，重启即可选择系统。

要在每次 Android 启动后自动预置下一次菜单，请按第三节安装 KernelSU 模块。旧版 ESP 也可以通过该安装器添加菜单。

![BaldurBootGui 界面预览](../assets/screenshots/baldur-boot-gui-preview.png)

---

## 一、核心特性

中英双语菜单按 3040×1904 横屏绘制。首次默认选中 Android，首帧绘制完成后开始 **8 秒倒计时**。超时启动当前默认系统。

| 平板按键 | USB 键盘 | 操作 |
| --- | --- | --- |
| 音量加 / 减 | 方向键 | 在 Android、macOS、关机之间切换并暂停倒计时 |
| 短按电源键 | 回车或空格 | 确认选项，选择 macOS 时先执行 [USB30 冷启动修复](USB_OTG_COLD_BOOT_FIX.md)，再直接调用 DarwinBoot |
| 同时按两个音量键 | Esc | 翻转 180° 并暂停倒计时，尝试保存方向 |

菜单在绘图前读取一次输入设备，覆盖固件首次连接 `ConIn` 时可能输出的警告。图片按需分块读取，256 KiB 缓存在交权前释放。图片缺失、读取出错或缓存分配失败时交回 UniXNU。

KernelSU 模块仅在 Android A 槽运行，等待 IBootControl 服务最多 30 秒。安装时和每次自动切槽前都会运行[只读预检](FLASHING_AND_DUALBOOT.md)，确认启动盘及 B 槽固件样本。工具版本过旧、检测到 `baldur-esp-incomplete` 标记或无法查询下一次启动槽位时停止。写入菜单文件前必须确认下次启动为 A，若已预置 B 则先恢复并验证 A。切换到 B 槽后先干跑，再设置 `tries=1, successful=0`。切槽后预置失败会请求切回 A 槽，并在日志中区分[回退已确认、失败和无法验证](FLASHING_AND_DUALBOOT.md#切槽失败时的处理)。

---

## 二、目录结构

```text
tools/baldur-boot-gui/
├── BaldurBootGui.efi                  # 22.5 KiB 文件，36 KiB 装载映像
├── wallpaper.jpg                      # 生成菜单的背景原图
├── deploy_dualboot_gui.sh             # 安装菜单和 KernelSU 模块
├── deploy_otg_fix.sh                  # 仅安装带 USB30 修复的菜单
├── deploy_picker.sh                   # 两个入口共用的 ESP 部署逻辑
├── tests/                             # 主机侧 ESP 和 SDAM2 偏好读写测试
├── ksu_module/
│   └── dualboot_bootmenu/
│       ├── module.prop                # KernelSU 模块元数据
│       ├── baldur-arm-once.sh         # 与手动安装共用的单次启动与失败回退脚本
│       └── service.sh                 # 安卓开机自动预置 Slot B (tries=1) 守护脚本
└── src/
    ├── baldur_boot_gui.c              # UEFI 菜单、偏好存储、USB30 修复与主机预览
    ├── render_assets.py               # 生成背景、选中状态、提示和进度条
    ├── menu_assets.h                  # 资源偏移、尺寸与位置
    ├── menu_assets.rgb                # 配套 RGB888 资源，24,206,562 字节
    └── coff2efi.py                    # 自定义 AArch64 COFF → PE32+ UEFI 链接器（零 DIR64 重定位）
```

---

## 三、一键安装与卸载

### 前置条件
- 已按[双系统指南](FLASHING_AND_DUALBOOT.md)完成安装，将新版 `baldur-set-tries1` 部署到 `/data/adb/baldur-set-tries1` 并赋予可执行权限。先用 `adb shell "su -c '/data/adb/baldur-set-tries1 --check-b-slot --require-sync'"` 验证，更新模块时也需要更新此文件。
- 平板当前处于**已 Root 的安卓系统（Slot A）**，已开启 USB 调试，并通过**长边 USB-C 口**连接电脑。
- 电脑上装有 Bash、ADB、Python 3 和 `shasum`，从仓库根目录执行命令。请保留完整的 `tools/baldur-boot-gui` 目录。

### 1. 一键安装（同时部署 `BaldurBootGui.efi` + 修改 `unixnu.toml` + 安装 KernelSU 模块并立即预置）
```bash
chmod +x tools/baldur-boot-gui/deploy_dualboot_gui.sh
./tools/baldur-boot-gui/deploy_dualboot_gui.sh install
```
安装器将 `BaldurBootGui.efi` 和 `src/menu_assets.rgb` 一起写入 `macos_esp` 的 `EFI/UniXNU/Drivers/`，校验两个文件和 `unixnu.toml` 的 SHA-256。它注册图形菜单，将 UniXNU 的 `timeout` 设为 `0`，移除打包器生成的重复 Android 和关机选项。仅当安装器成功退出且看到 `ARMED_OK` 后才重启平板。

安装器先上传并校验模块，再持锁替换 ESP 文件和 KernelSU 模块。若 KernelSU 已禁用模块或标记为待删除，请先在 KernelSU 中处理该状态。替换失败时尝试恢复原文件。两者已同步但预置失败时，保留配套的新文件，尝试回到 A，并保持自动预置停用。请保留安装器输出和下方日志，核对下一次启动槽位，排查后重新执行完整安装。不要直接删除停用文件或强行重启。

### 跨重启记住方向和上次确认的系统

完整 ESP 已包含 `baldur_pref.cfg`。旧镜像可在安装时加 `--remember`。

```bash
./tools/baldur-boot-gui/deploy_dualboot_gui.sh install --remember
```

在 TB323FU 上，固件可能只读挂载 ESP。`--remember` 核对机型，再在 `EFI/UniXNU/baldur_pref.cfg` 写入 `TB323FU-SDAM2-v1` 和一个 LF。普通安装保留已有标记。缺少标记时，菜单沿用 ESP 上的 `baldur_gui.cfg`（`rot=1` 或 `rot=2`）和 `baldur_os.cfg`（`sys=A` 或 `sys=B`），此时保存需要固件提供写权限。

启用后，翻转只更新方向，手动确认 Android 或 macOS 才更新默认系统。浏览选项、超时和关机均保留上次确认的系统。保存失败时仍可继续启动。

此模式使用 **PMK8850 SDAM2 的 `0xb8–0xb9`**。已在一台 16 GB TB323FU 上验证重启后能读回两项偏好，厂商对这两字节的完整保留用途仍待核实。EFI 写入前检查 SPMI v8、EE0 所有权、两个通道的 TYPE/SUBTYPE、容量和当前记录，仅接受空白 `00 00` 或匹配标记与反码的记录。内容发生变化时跳过写入，写后回读。要停用该模式，移除 `baldur_pref.cfg` 即可，芯片中的两字节会保留。

### macOS 正常重启时再次显示菜单

完整 ESP 已设置 `baldur-menu=1`，可从第 2 步验证。旧镜像需要配套的内核和 Project（含 `baldur-osk` 及重启助手），先确认从 Android 重启能看到菜单。

1. 在 `macos_esp` 的 `EFI/UniXNU/unixnu.toml` 中找到 `id = "macos"` 的 `[[entry]]`。确认 `args` 包含 `data-persist=2`，在原字符串结束引号前追加一个空格和 `baldur-menu=1`，保留其余参数。按本项目打包器的限制，整串参数应短于 250 字节。
2. 从菜单进入 macOS。在终端运行 `ioreg -r -c NativeRamBlock -l | grep baldur-restart-menu`，显示 `enabled` 表示已注册重启通知。
3. 从苹果菜单选择「重新启动」，可以再次选择 Android 或 macOS。要直接进入 Android，使用控制中心的「重启到安卓」。

正常重启时，驱动等待 Data 同步成功，确认 B 槽仍在使用且 A 槽可回退，然后把 LUN 4 主、备 GPT 中 `boot_b` 的剩余尝试次数恢复为 1，核对写入结果。关机、强制重启、同步失败或写入前槽位检查失败时跳过续期。若在续期写入期间断电，下一次启动取决于固件读到的分区表状态。

要让 macOS 正常重启直接回 Android，从上述 `args` 中移除 `baldur-menu=1`，下次进入 macOS 生效。下文的 Android 停用文件只控制 KernelSU 模块。

### 2. 查看 KernelSU 模块自动预置日志（可选）
```bash
adb shell "su -c 'cat /data/adb/dualboot_bootmenu.log'"
```
若安装器提示 `Cleanup incomplete`，请保留锁目录和 ESP 上的 `.baldur-update` 备份，暂时不要重启或再次安装。

若看到 `Cannot acquire`，请按[刷机指南](FLASHING_AND_DUALBOOT.md)检查是否已有 ESP 更新或菜单预置正在执行，切勿强行删除锁。正常输出末尾为 `ARMED_OK: Next reboot/power-on will launch BaldurBootGui.efi (Android / macOS).`

### 3. 临时停用 Android 端自动预置（不卸载）
在安卓端执行：
```bash
adb shell "su -c 'touch /data/adb/dualboot_bootmenu_disable'"
```
恢复启用只需删除该文件：`rm -f /data/adb/dualboot_bootmenu_disable`。

### 4. 卸载安装器部署的菜单和模块
```bash
./tools/baldur-boot-gui/deploy_dualboot_gui.sh uninstall
```
卸载时使用首次安装保存的 `.pre_gui.bak` 恢复配置及已有菜单文件，移除本次新增的菜单文件和记忆标记，卸载 ESP 并再次确认下次启动为 A 后才删除 KernelSU 模块。

若安装前 ESP 已内置菜单，卸载模块会恢复镜像自带的菜单和配置。如需恢复原版 UniXNU，用 `--without boot-gui` [重新打包](BUILD_FROM_SOURCE.md)并更新 ESP。通过 OTG 入口安装的菜单请用同一入口卸载。

---

## 四、从源码自行编译（macOS / Linux + Clang）

仓库已包含配套的 `menu_assets.h` 和 `menu_assets.rgb`。编译 EFI 仅需支持 AArch64 Windows 目标的 Clang 与 Python 3。

```bash
cd tools/baldur-boot-gui/src
clang -target aarch64-unknown-windows-msvc -ffreestanding -fno-stack-protector \
      -fno-builtin -mno-stack-arg-probe -mno-outline-atomics -fshort-wchar \
      -fno-zero-initialized-in-bss -O2 \
      -Wall -Wextra -c baldur_boot_gui.c -o baldur_boot_gui.obj
python3 coff2efi.py baldur_boot_gui.obj ../BaldurBootGui.efi
```

在同一目录渲染 UI 预览图（`3040×1904`）。预览程序在运行时读取当前目录的 `menu_assets.rgb`。
```bash
clang -DHOST_PREVIEW -O2 baldur_boot_gui.c -o host_preview
./host_preview preview.ppm
./host_preview macos.ppm 1 160 0
```

更换样式时，使用 Python 3.10+、Pillow、NumPy 及 Noto Sans SC Medium / Bold 重新生成资源，然后重新编译 EFI。字体在构建时栅格化，设备只需配套的 EFI 和 RGB 文件。Windows 默认查找系统字体目录中的两个 OTF 文件，也可手动指定字体路径。

```bash
python3 render_assets.py --medium ./NotoSansSC-Medium.otf --bold ./NotoSansSC-Bold.otf
```

也可通过 `--theme nebula-dark` 切换内置的**液态星云玻璃暗夜居中主题**（纯程序化渲染，无需外部壁纸，通用无槽位硬编码文案；可加 `--preview-dir ./previews` 同步导出三种状态 PNG 预览）：

```bash
python3 render_assets.py --theme nebula-dark --preview-dir ./previews
```

如需自定义自动启动倒计时秒数（1–8 秒，默认 8 秒），编译 `baldur_boot_gui.c` 时传入 `-DCOUNTDOWN_SECONDS=4` 即可。重新生成 `menu_assets.h` / `menu_assets.rgb` 后务必重新编译 `BaldurBootGui.efi` 使其内联坐标保持同步。

在仓库根目录运行偏好存储测试。测试用内存模拟 ESP 和 SPMI，覆盖只读卷、标记文件、方向与系统组合、写前检查和写后回读。

```bash
sh tools/baldur-boot-gui/tests/test_prefs.sh
```
