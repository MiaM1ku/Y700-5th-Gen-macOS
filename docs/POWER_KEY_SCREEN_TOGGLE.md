# 电源键短按「物理息屏 / 亮屏」逻辑（`BaldurButtons` / `ScreenKey`）

> 短按电源键控制背光和触控。启用「亮屏 / 唤醒时自动锁屏」后，`baldur-osk` 还会准备 PIN 或手势锁。下文的直接亮屏示例适用于未启用触控锁的情况。
> 不涉及内核 / 系统盘 / 双系统切换（那些见 [FLASHING_AND_DUALBOOT.md](FLASHING_AND_DUALBOOT.md)、[POWER_POLICY_AND_BENCHMARK.md](POWER_POLICY_AND_BENCHMARK.md)）。
> 适用设备：联想拯救者 Y700 五代（`TB-323FU` / `baldur`，SM8850）。文中行号对应当前 `main` 上的源码，源码改动后请以代码为准。

---

## 1. 一句话结论

| 操作 | 行为 |
|---|---|
| **短按电源键**（按住 < 1200 ms 就松手） | 关闭或恢复背光与触控。启用触控锁时，唤醒后按设置验证身份 |
| **长按电源键**（按住 ≥ 1200 ms） | 电源键事件才按 HID Power 上报给 macOS → 弹 macOS 原生「关机 / 重新启动 / 睡眠」菜单 |

- 开关参数：boot-arg 里的 **`baldur-buttons-sleep`**
  - `baldur-buttons-sleep=0`（**v0.2.8 起官方打包脚本默认**，见 `tools/pack-baldur-esp.py`）→ 短按 = 物理息屏 / 亮屏（上表第一行）；
  - `baldur-buttons-sleep=1`（旧默认）→ 短按 = 走 **s2idle 系统睡眠**（`IOPMrootDomain::receivePowerNotification(kIOPMSleepNow)`）；唤醒后停在**锁屏**，而悬浮键盘不在锁屏层 → 没外接键盘就进不去系统（历史老问题：要密码 + 无键盘）。
- 官方更新日志（[CHANGELOG.md](../CHANGELOG.md)）的原话：
  > 「短按电源键直接物理关断 / 开启 AW99706A 背光并静音 / 恢复触控，不再误触发 macOS 锁屏；长按 (≥ 1.2s) 保留 macOS 原生关机 / 重启弹窗。」
- 旧镜像的「补丁」本质就是：把 `baldur-buttons-sleep` 的值字节 `'1'` 改成 `'0'`（**只改这 1 个字节**，boot-args 长度不变）。v0.2.8 起打包脚本已直接写入 `=0`，**不再需要任何补丁**。

---

## 2. 逻辑在代码里的位置

驱动 `BaldurButtons`（kext），目录 `xnu-kit/drivers/board/baldur/input/BaldurButtons/`：`BaldurButtons.cpp`（轮询 / HID 上报）、`PowerKey.h`（长按阈值与睡眠门控）、`ScreenKey.h`（开关屏幕状态机）、`tests/buttons_host.cpp`（`ScreenKey` 的主机侧单测）。

### 2.1 启动时读参数、决定走哪条路

```cpp
// BaldurButtons.cpp 62-68 行
void readArgs()
{
  gArgs.level = bootArg("baldur-buttons", 0);
  gArgs.baldur = bootArg("baldur-buttons-hw", gArgs.level ? 1 : 0) != 0;
  const bool s2idleOn = bootArg("baldur-s2idle", 0) == 1u || bootArg("sm8750-sleep", 0) == 1u;
  gArgs.sleepTrigger = baldurSleepTriggerEnabled(s2idleOn, bootArg("baldur-buttons-sleep", 0));
}
```

```cpp
// PowerKey.h 90-96 行：只有「内核 s2idle 开」且「baldur-buttons-sleep=1」才触发系统睡眠
constexpr bool baldurSleepTriggerEnabled(bool s2idleEnabled, uint32_t buttonsSleepArg)
{
  return s2idleEnabled && buttonsSleepArg == 1u;
}
```

- `baldur-s2idle=1`（官方 boot-args 里有）只是「允许 s2idle」；
- **真正决定短按行为的是 `baldur-buttons-sleep`**：
  - `=1` 且 s2idle 开 → `sleepTrigger = true` → 短按走系统睡眠；
  - `=0`（或 s2idle 没开）→ `sleepTrigger = false` → 短按走物理息屏分支。
- 启动日志与 IOReg 属性都会反映：`setProperty("baldur-buttons-sleep", gArgs.sleepTrigger)`（`BaldurButtons.cpp` 235 行），启动日志结尾是 `; short-press Power switches the screen` 或 `; short-press Power requests system sleep (baldur-buttons-sleep=1)`。

### 2.2 电源键短按 / 长按判定与分支（核心，`BaldurButtons.cpp` 552-596 行）

```cpp
// 552-596 行（节选）
constexpr uint64_t kBaldurLongMs = 1200;
if (!gArgs.sleepTrigger) {
  if (power != bool(fBaldurPwrSince) || external || fScreen.lockRequest() || fScreen.pendingOn()) followLock();
  screen(fScreen.display(fDisplay.state(), at));
  if (external) screen(fScreen.externalWake());
}
if (power) {
  if (!fBaldurPwrSince) {
    fBaldurPwrSince = at ? at : 1;                // 按下
    fBaldurPwrLongSent = false;
    if (!gArgs.sleepTrigger) screen(fScreen.press());   // 灭屏时按下 → 请求亮屏
  } else if (!fBaldurPwrLongSent && (at - fBaldurPwrSince >= kBaldurLongMs)) {
    fBaldurPwrLongSent = true;                    // ≥ 1200 ms：记为长按，开始把 Power 位送给 macOS
    note("baldur: power key long-press (>= %llu ms) -> forwarding HID Power to macOS", ...);
  }
} else if (fBaldurPwrSince) {                     // 松手
  const uint64_t held = at - fBaldurPwrSince;
  fBaldurPwrSince = 0;
  if (wasLong || held >= kBaldurLongMs) {
    (void)fScreen.release(true, at);              // 长按：屏幕状态不动，交给 macOS 弹窗
  } else {
    ++fBaldurPwrShortCount;
    if (gArgs.sleepTrigger) {
      // 分支 A（旧默认 =1）：有 Sm8750Policy → askPolicy()；否则 root->receivePowerNotification(kIOPMSleepNow)
    } else {
      screen(fScreen.release(false, at));         // 分支 B（=0）：短按松手 → 息屏（若按下时已亮屏）
    }
    setProperty("baldur-power-short", uint64_t(fBaldurPwrShortCount), 32);
  }
}
publishScreen();  // 将本轮状态作为一份样本发布给触控锁。只有长按才上报 HID Power
const uint8_t baldurReport = uint8_t((down & ~kKeyPower) | (fBaldurPwrLongSent ? kKeyPower : 0));
if (baldurReport != fSent) send(baldurReport);
```

要点：

1. **短按不发送 HID Power**。`baldur-osk` 从 `baldur-screen-sample` 一次读取短按计数、熄屏序号、请求状态、待绘制序号与待唤醒标记。即使连续按键都落在同一个采样间隔里，熄屏序号仍能触发上锁。
2. **长按才上报**：按住到 1200 ms 时 `fBaldurPwrLongSent` 置位，HID Power 立刻送给 macOS → macOS 原生关机 / 重启 / 睡眠弹窗（在 macOS 里长按 = 系统事件，不是硬件断电）；
3. 阈值 `kBaldurLongMs = 1200`，`held` 由 10 ms / 40 ms 轮询采样得到，误差约一个轮询周期。

### 2.3 开关屏幕状态机（`ScreenKey.h`）

`sleepTrigger = false` 时，短按动作完全由 `ScreenKey` 决定（纯逻辑、无内核头文件，`tests/buttons_host.cpp` 可直接测）：

| 当前状态 | 动作 | 结果 |
|---|---|---|
| 屏幕亮 | 按下 → 松手（且未达 1200 ms） | 松手时 **息屏**（`turnOff`） |
| 屏幕灭 | 按下 | 请求唤醒，松手不再切换。触控锁已登记时按下文的顺序恢复 |
| 屏幕灭 | 长按 | 按下先请求唤醒，长按仍交给 macOS |

- `ScreenKey::display(state, ms)` 每轮采样跟随 WindowServer 的 display power（`NativeGopDisplay` 的 `sm8750-display-power`）：WindowServer 自己把屏幕重新点亮时（鼠标、键盘、通知），本状态机也同步结束「息屏」状态，避免「屏亮了但触控还静音 / 下一次按没反应」；
- `kSettleMs = 1500` 用于识别旧按键导致的迟到亮屏。已有明确唤醒请求时，驱动跟随新请求。

在单内屏、已启用触控锁且原生唤醒密码确认关闭时，驱动接受当前控制台中具有平台签名的 `org.baldur.osk` 登记。显示器仍醒着且原生界面未接管时，驱动等待本次锁窗提交并经过刷新机会，才执行待处理的亮屏请求。再次熄屏会使旧确认失效。显示器已睡眠时，按键请求由系统恢复显示。系统锁屏、充电提示和整机恢复有独立的显示路径。刷新回调不能证明物理面板的首帧内容。

### 2.4 真正的关 / 开屏动作（`BaldurButtons.cpp` 609-631 行）

```cpp
void BaldurButtons::screen(ScreenStep step)
{
  if (step == ScreenStep::none) return;
  const bool on = step == ScreenStep::turnOn;
  // 懒查找并按类名缓存两个服务：BaldurBacklight（背光）、BaldurTouchHID（触控）
  find(fBaldurBacklight, "BaldurBacklight");
  find(fBaldurTouch, "BaldurTouchHID");
  // 背光：BaldurBacklightDisplay(off?0:1, ..., 1)  → AW99706A 硬件开关
  if (fBaldurBacklight && (!on || fScreen.canLight(fDisplay.state())))
    light = fBaldurBacklight->callPlatformFunction("BaldurBacklightDisplay", false,
              (void*)(uintptr_t)on, nullptr, nullptr, (void*)(uintptr_t)1);
  // 触控：BaldurTouchMute(off?1:0) → NT36536 屏蔽 / 恢复上报
  touch = fBaldurTouch->callPlatformFunction("BaldurTouchMute", false,
              (void*)(uintptr_t)!on, nullptr, nullptr, nullptr);
  setProperty("baldur-screen-off", !on);
  note("baldur: screen %s (display power %d, backlight %#x, touch %#x)", ...);
}
```

1. **息屏 = 双动作**：`BaldurBacklightDisplay(0)` 硬件关背光（AW99706A 的 `CFGD` enable 位清零，屏是真灭、不是黑遮罩）+ `BaldurTouchMute(1)` 屏蔽触控（防止黑屏时误触）；
2. **亮屏 = 反向**：`BaldurBacklightDisplay(1)` 恢复背光（亮度沿用原 request）+ `BaldurTouchMute(0)` 恢复触控；
3. 按键驱动通过第四个参数请求同步更新背光。显示驱动还有独立的系统电源路径。
4. 状态同步到 IORegistry：`baldur-screen-off`（Yes/No）方便诊断；短按次数在 `baldur-power-short`。

### 2.5 s2idle 唤醒后的开屏联动（`BaldurButtons.cpp` 462-468 行）

```cpp
if (input->park()) {          // 从系统睡眠唤醒：按键重新采样基线
  ...
  input->followLock();
  if (input->fScreen.wake()) input->screen(ScreenStep::turnOn);
  input->publishScreen();
  ...
}
```

这一步保证「物理息屏状态下被系统睡眠 / 唤醒」时触控不会一直哑；`=0` 的日常纯物理息屏路径不依赖它。

### 2.6 「开屏」相关的硬件 / 服务对应关系

| 服务 / 属性 | 说明 |
|---|---|
| `BaldurBacklight` (`org.baldur.driver.Backlight`) | Awinic AW99706A 背光驱动（I2C @0x76，GPIO 208/209 软件 I2C）；`callPlatformFunction("BaldurBacklightDisplay", on?1:0, ..., 1)` 开 / 关屏；`baldur-backlight-diag` 可见当前状态 |
| `BaldurTouchHID` | 触控驱动（Novatek NT36536）；`callPlatformFunction("BaldurTouchMute", mute?1:0)` 屏蔽 / 恢复触控 |
| IOReg `BaldurButtons` | `baldur-buttons-sleep`（Yes/No，= `sleepTrigger`）、`baldur-screen-off`（Yes/No）、`baldur-screen-sample`（按键与熄屏请求快照）、`baldur-power-short`（短按计数）、`baldur-buttons-live`（三键边沿与计数） |
| 日志行 | `BaldurButtons: baldur: screen off/on (display power %d, backlight %#x, touch %#x)`；长按：`baldur: power key long-press (>= 1200 ms) -> forwarding HID Power to macOS`；=1 路径：`baldur: power key short-press #%u (%llu ms) -> IOPMrootDomain kIOPMSleepNow (%#x)` |

### 2.7 息屏 ≠ 休眠：与 `baldur-osk` / S2idle 的分工

短按先关闭背光和触控。`baldur-osk` 读取 `baldur-screen-sample`，按原有流程请求显示器休眠。熄屏 5 分钟后，程序会检查外接电源和应用的防休眠请求，符合条件时才主动请求整机休眠。系统也可能自行更早休眠。锁窗回执不改变这些时间。

> 另有一个可选项 `--with panel-sleep`（默认关，对应 `sm8750-dpu-panel=1`）：在 macOS 把 display 关掉时，`BaldurPanel`（`xnu-kit/drivers/soc/display/BaldurPanel/PanelSleep.h`）让面板控制器真正进 sleep 以再省约 0.5 W。它挂在 `NativeGopDisplay` 的 display power 上，和本状态机通过 `BaldurBacklightDisplay` 走的物理熄屏是两条独立路径，互不依赖。

---

## 3. 这个开关在 ESP 里的位置（boot-args 那 1 个字节）

ESP 镜像（如 `baldur-macos-esp-16gb.img`）里，`/chosen/baldur-boot-args` 字符串含：

```
... baldur-s2idle=1 baldur-s2idle-state=1 baldur-buttons-sleep=0 sm8750-wifi-sleepoff=0 ...
```

以 v0.2.8 官方 16 GB 镜像（1,073,741,824 B）为例：

| 版本 | boot-args 起始偏移 | boot-args 总长 | `baldur-buttons-sleep=` 键起点 | **值字节偏移** | 值 |
|---|---|---|---|---|---|
| **v0.2.8 官方（已默认物理息屏）** | 2799324 | 1067 | 2800194 | **2800215** | **`'0'`** |
| 12-25 早间官方（旧） | 2799324 | 1073 | 2800214 | **2800235** | `'1'` |
| 12-25 早间补丁版（1→0） | 2799324 | 1073 | 2800214 | **2800235** | `'0'` |

> **不要写死偏移**：偏移随 boot-args 内容变化（上面两版就差 20 字节），后续版本的 boot-args 只会更长。永远用「搜索 `baldur-buttons-sleep=` 然后取 `=` 后第 1 个字节」的办法；键后面必须是空格或 NUL。
>
> 只改这 1 个字节（`'1'` ↔ `'0'`），**不能改 boot-args 长度、不能增删参数**（会破坏 FDT / ADT 结构）。

当前仓库 `tools/pack-baldur-esp.py` 的 `--with` 选项里带 `buttons-sleep`（默认不选）：
`buttons_sleep_val = 1 if "buttons-sleep" in with_set else 0`，写入 boot-args 的 `baldur-buttons-sleep={buttons_sleep_val}`。
所以**默认打包结果就是 `=0`（物理息屏）**；不传该选项即无需手改镜像。`--with panel-sleep` 是另一项独立特性（见 2.7 节），与 `buttons-sleep` 无关。

---

## 4. 想反过来改（物理息屏 ⇄ 系统睡眠）

- **v0.2.8 及以后**：默认就是物理息屏，**什么都不用做**。
- 若哪天想让短按 = 系统睡眠（旧行为）：用 `tools/pack-baldur-esp.py --with buttons-sleep` 重新打包（或在已有镜像里把 `baldur-buttons-sleep=0` 改回 `=1`，1 字节），重压 gz 再写 `macos_esp`——但要接受「唤醒后锁屏 + 无虚拟键盘，需外接键盘」的老问题，**一般不推荐**。
- 旧官方包（如 v0.2.5 / 12-25 早间）想变物理息屏：`=1` → `=0`。做法：在解压后的镜像里定位 `baldur-buttons-sleep=`，只把其后的 1 个字节改成 `'0'`，校验与原镜像「仅差 1 字节」，然后 gzip 重压（`mtime=0`）并回读校验。

### 写入设备（只在 Android 槽 A，root）

```bash
adb push <esp.img.gz> /data/local/tmp/esp.img.gz
adb shell "su -c 'sha256sum /data/local/tmp/esp.img.gz'"       # 先核对 gz sha
adb shell "su -c 'gzip -dc /data/local/tmp/esp.img.gz | dd of=/dev/block/by-name/macos_esp bs=4M; sync; blockdev --flushbufs /dev/block/by-name/macos_esp; sha256sum /dev/block/by-name/macos_esp; rm -f /data/local/tmp/esp.img.gz'"
```

- 回读整盘 sha256 必须等于目标镜像解压后的 sha256，否则不要重启。
- 红线（同 [AGENTS.md](../AGENTS.md)）：16 GB 包只能写 16 GB 机、12 GB 包只能写 12 GB 机；只写 `macos_esp`，不碰 `boot_a` 及其他分区；写前确认、写完回读。

---

## 5. 怎么验证开关屏幕逻辑真的生效

**进 macOS 后直接试**：

1. 短按电源键（< 1.2 s 松手）→ 屏幕背光**物理熄灭**（完全黑，环境光下屏不发光）；
2. 启用触控锁后分别快速连按、等待显示器休眠后再按、整机休眠后再按。用另一台设备逐帧检查 PIN 出现前是否露出桌面或应用内容，再检查能否直接输入。另测锁屏插线、充电提示自行熄灭和接电按键唤醒。
3. 长按 ≥ 1.2 s → 弹出 macOS 原生「关机 / 重新启动 / 睡眠」对话框 → 说明长按通路正常。

**看状态 / 日志（驱动侧）**：

- IORegistry：`BaldurButtons` 下 `baldur-buttons-sleep = No`（物理息屏模式正常值）、`baldur-screen-off = Yes/No`（息屏 / 亮屏即时变化）、`baldur-power-short` 计数 +1；`BaldurBacklight` 的 `baldur-backlight-diag` 里可见背光状态；
- 日志：`baldur: screen off (display power %d, backlight %#x, touch %#x)` / `baldur: screen on (...)`。

---

## 6. 一句话速查

- `baldur-buttons-sleep=0` 时短按控制背光及触控，唤醒验证取决于锁屏设置。长按 ≥ 1.2 s 仍由 macOS 处理。
- 判断代码：`BaldurButtons.cpp` 的 `readArgs()` / 552-596 行分支 / `screen()` 609-631 行，以及 `ScreenKey.h` 状态机；
- 官方打包脚本已默认 `baldur-buttons-sleep=0`，**不需要补丁**；只有旧镜像才需要把该值那 1 个字节从 `'1'` 改成 `'0'`。
