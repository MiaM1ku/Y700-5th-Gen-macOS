# 待机功耗优化与 CPU/GPU 性能释放实测（三档电源刷新率联动）

> 社区排查、脚本与补丁来源：[`fxxx23333/y700-gen5-macos-bugfixes`](https://github.com/fxxx23333/y700-gen5-macos-bugfixes)

适用设备：**联想拯救者 Y700 五代（`TB323FU` / `baldur`，高通 SM8850P + Adreno 840v2，16 GB / 512 GB）**，原生运行 macOS 27.3（`MiaM1ku/Y700-5th-Gen-macOS` `v0.2.8`）。

---

## 一、待机功耗高与发热根因排查

实机通过 `ioreg -rn AppleSmartBattery` 的芯片级总功耗遥测 `PowerTelemetryData.SystemLoad`（mW）及 `Sm8750Thermal` / `Sm8750Gpu` 排查，定位到未优化状态下待机功耗高达 **12–16 W**（甚至插 15 W 充电器时还会掉电）的主要原因：

1. **旧版 Wi-Fi 脚本强锁 `machdep.sm8750_wifi_ps=0`**：仅此一项在亮屏静置时就会多耗约 **1.71 W**；而实测只要保持 `awdl0 down`，开启 `wifi_ps=1` 依然可跑 **9.00–9.38 MB/s** 满速。
2. **`pmset` 默认禁止息屏与休眠**：`displaysleep=0`、`sleep=0`、`powernap=1`、`tcpkeepalive=1`、`ttyskeepawake=1`，导致 `machdep.sm8750_sleep` 长期 `suspends = 0`。
3. **后台高频唤醒服务**：Spotlight 全盘索引（`mds` / `mds_stores` / `mdworker_shared`）、Time Machine 本地快照在息屏后仍持续拉起 CPU 冲到 3 GHz+。
4. **固定 165 Hz 刷新率**：离电日常轻载时 165 Hz 比 120 Hz / 90 Hz / 60 Hz 额外增加显示与合成器功耗。
5. **隐藏耗电项提醒（iCloud 照片崩溃循环）**：若开启了系统 iCloud 照片同步，`photolibraryd` 在 `v0.2.8` 上可能因 Metal buffer 报错连续 `SIGSEGV` 崩溃重启并拉起 `Sm8750Video` / `Sm8750Gpu` 与 `cloudd` 持续下载。建议在「系统设置 → Apple 账户 → iCloud → 照片」按需手动关闭同步，息屏底噪可稳定压低至 **~3 W**。

---

## 二、第一阶段纯 macOS 层优化前后对比（未修改 ESP）

所有功耗均为 `PowerTelemetryData.SystemLoad` 实测整机功耗：

| 场景 | 优化前均耗 | 优化后均耗（最低值） | 降幅 |
| :--- | :---: | :---: | :---: |
| **165 Hz 亮屏桌面静置（插电均衡）** | 14.15 W | **6.01 W**（最低 **4.68 W**） | **-8.14 W (-57.5%)** |
| **90 Hz 亮屏静置（电池静音档）** | 12.41 W | **7.09 W** *(含前台视频解码瞬态)* | **-5.32 W (-42.9%)** |
| **60 Hz 亮屏静置（电池静音档）** | 10.57 W | **5.92 W**（最低 **4.80 W**） | **-4.65 W (-44.0%)** |
| **息屏待机（Pre-S2idle）** | 7.05 W（最低 4.67 W） | **5.87 W**（最低 **3.14 W**） | **底噪降至 3.14 W** |
| **Wi-Fi 下载速度（`wifi_ps=1 + awdl0 down`）** | 9.38 MB/s | **9.00 MB/s** | 速度无损 |

---

## 三、CPU / GPU 多档压力性能释放与整机功耗汇总

使用 [`tools/baldur-power-policy/bench/baldur_cpu_bench.c`](../tools/baldur-power-policy/bench/baldur_cpu_bench.c)（多线程 FP64/NEON）与 [`tools/baldur-power-policy/bench/baldur_gpu_bench.m`](../tools/baldur-power-policy/bench/baldur_gpu_bench.m)（Adreno 840v2 Metal Compute FMA）实机采集（电池额定约 `34.6–39.8 Wh`）：

| 测试项 | 温控档位 (`thermal_profile`) | 整机均耗 / 峰值 | CPU 频率 (大/超大核) | GPU 占用 / 频率 / DDR 带宽 | 算力输出 | Die 峰值 / 机身壳温 |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| **CPU 单核 (1T)** | Balanced (`0`) | 11.01 W / 13.35 W* | 2.85 / 3.84 GHz | 36% @ 244 MHz | **6.15 GFLOPS** | 98.5°C / 54.2°C |
| **CPU 4 核 (4T)** | Balanced (`0`) | 8.43 W / 10.88 W | 3.16 / 3.42 GHz | 39% @ 437 MHz | **24.64 GFLOPS** | 96.5°C / 54.7°C |
| **CPU 全核 (8T)** | Balanced (`0`) | 11.40 W / 13.33 W | 2.92 / 3.20 GHz | 16% @ 165 MHz | **38.99 GFLOPS** | 96.5°C / 55.4°C |
| **CPU 全核 (8T)** | **Perf (`1`)** | 11.33 W / 13.80 W | 3.06 / **3.56 GHz** | 0% @ 160 MHz | **48.27 GFLOPS** | **100.8°C** / 56.0°C |
| **CPU 全核 (8T)** | **Quiet (`2`)** | **9.71 W / 10.88 W** | 2.82 / 3.39 GHz | 11% @ 160 MHz | **41.35 GFLOPS** | **86.9°C** / 53.3°C |
| **GPU 轻载 (~37%)** | Balanced (`0`) | 11.06 W* / 13.82 W | 1.85 / 2.43 GHz | 37% @ 257 MHz (4.2 GB/s) | 60.2 GFLOPS | 100.0°C / 50.5°C |
| **GPU 中载 (~69%)** | Balanced (`0`) | **7.02 W** / 13.57 W | 2.66 / 2.83 GHz | 69% @ 209 MHz (2.8 GB/s) | 221.2 GFLOPS | 102.7°C / 51.7°C |
| **GPU 满载 (94%)** | Balanced (`0`) | **8.23 W / 11.37 W** | 1.42 / 2.15 GHz | **94% @ 1133 MHz (20.8 GB/s)** | **1796.3 GFLOPS** | **84.5°C / 49.0°C** |
| **CPU 4T + GPU 满载双烤** | Balanced (`0`) | 9.98 W / **17.16 W** | 3.33 / 3.66 GHz | **97% @ 951 MHz (17.8 GB/s)** | 28.15 + 1629.5 GFLOPS | 95.4°C / 55.1°C |

*\*注：`CPU_1T` 与 `GPU_LIGHT` 测时包含优化前 Spotlight + iCloud 照片后台脉冲。*

### 关键结论
- **`Quiet (prof=2)` 是最佳能效甜点**：全核 CPU 均耗降至 `9.71 W`、Die 峰值骤降 `14°C`（`86.9°C`），且持续算力（`41.35 GFLOPS`）甚至略高于易触发撞墙降频的 Balanced 模式。
- **Adreno 840v2 满载能效极佳**：Metal Compute 满载稳跑 **1133 MHz / 20.8 GB/s DDR / ~1.8 TFLOPS**，整机均耗仅 **8.23 W**；CPU+GPU 双烤瞬时峰值达 **17.16 W**（建议重负载配 20W+ PD 充电头）。

---

## 四、三档系统设置与电源/刷新率自动联动方案

本仓库提供一键部署脚本 [`tools/baldur-power-policy/install_power_policy.sh`](../tools/baldur-power-policy/install_power_policy.sh)，会写入系统级 `pmset` 配置、`/etc/baldur_power_policy.conf`，编译安装原生 HiDPI 刷新率切换工具 [`tools/baldur-power-policy/src/baldur_set_hz.m`](../tools/baldur-power-policy/src/baldur_set_hz.m) 到 `/usr/local/bin/baldur-set-hz`，并部署根守护进程 `local.baldur.power-auto` 与用户界面代理 `local.baldur.hz-auto`（每 2 秒响应状态切换）：

| 场景状态 | 屏幕刷新率 | CPU 温控档位 | CPU 频点上限 | 其余系统活动策略 |
| :--- | :---: | :---: | :---: | :--- |
| **连接电源**（默认档位） | **165 Hz** | `Balanced (0)` | 不限频 (`0 / 0`) | `displaysleep 10`、`sleep 0`；从离电插电时自动清除 AC 低电量模式恢复默认档位 |
| **脱离电源**（默认 Quiet） | **120 Hz** | **`Quiet (2)`** | 不额外限频 | 不自动强开系统低电量模式；`displaysleep 3`、`sleep 10`、`lessbright 1` |
| **手动开启低电量模式** *(系统设置或 Status Trio 开关)* | **120 Hz（保持不变）** | **`Quiet (2)`** | **极限省电封顶 `1.11 / 1.38 GHz`** (`1113600 / 1382400 kHz`) | `lowpowermode=1` 原生后台/App Nap/Metal 调度降级 + `displaysleep 2` + Wi-Fi 保持 `wifi_ps=1 & awdl0 down` |

> 说明：不修改 `baldur-buttons-sleep` 与 `sm8750-wifi-sleepoff`——短按电源键保持纯息屏不杀后台下载/音乐，休眠期间 Wi-Fi 不断电。
> 实测底层补充说明：在 `v0.2.8` 默认配置下，离电静置亮屏功耗约 **3.95 W**（操作时 ~5 W）、息屏底噪约 **3.14 W**，主要受两项内核硬件策略限制——① Adreno 840 默认未开启 `gpu-ifpc=1` 帧间断电（`BaldurGpuGxOn=1`）；② 内核针对本机 `TB323FU SM8850` 勘误将运行期 `cpuidle` 封顶在 Level 1 `ret`（不建议强开 `baldur-cpuidle-allow-cluster=1`）。因此日常离电限频主要削减操作时的中高电压频率尖峰。

---

## 五、使用方法

### 1. 一键安装与生效
在平板 macOS 终端进入 `tools/baldur-power-policy` 目录执行（需要已安装 Command Line Tools 提供的 `clang`）：
```bash
chmod +x install_power_policy.sh uninstall_power_policy.sh
sudo ./install_power_policy.sh
```

### 2. 自定义档位参数（无需重装）
编辑 `/etc/baldur_power_policy.conf`（支持自定义 `AC_HZ`、`BAT_QUIET_HZ`、`LPM_HZ`、`LPM_CAP0_KHZ`、`LPM_CAP1_KHZ`），推荐对齐 SM8850 真实硬件 OPP 频点：
- **极限省电（默认低电量档）**：`LPM_CAP0_KHZ=1113600`（1.11 GHz）/ `LPM_CAP1_KHZ=1382400`（1.38 GHz）
- **激进省电**：`LPM_CAP0_KHZ=1440000`（1.44 GHz）/ `LPM_CAP1_KHZ=1747200`（1.75 GHz）
- **均衡省电**：`LPM_CAP0_KHZ=1900800`（1.90 GHz）/ `LPM_CAP1_KHZ=2438400`（2.44 GHz）

修改后重启服务生效：
```bash
sudo launchctl kickstart -k system/local.baldur.power-auto
launchctl kickstart -k "gui/$(id -u)/local.baldur.hz-auto"
```

### 3. 临时暂停自动切换（手动接管）
```bash
touch /tmp/baldur_power_manual   # 暂停自动联动
rm -f /tmp/baldur_power_manual   # 恢复自动联动
```

### 4. 一键卸载并恢复系统默认
```bash
sudo ./uninstall_power_policy.sh
```
