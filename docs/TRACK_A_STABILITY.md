# Track A: System Stability & Driver Robustness (`opt/track-a-stability`)

This document records the tablet-log root-cause findings, kernel/userland stability fixes, instant rollback boot-args, and silicon verification plan for **Lenovo Legion Tab Y700 5th Gen (`TB-323FU` / `baldur`)**.

## 1. Evidence & Root Causes (Tablet Telemetry)

| # | Symptom (Observed on TB-323FU) | Root Cause | Fix & Location |
|---|---|---|---|
| **A1** | **483×** `[powerd] Invalid notChargingReason, skip battery charging state update` (every 3 s) in `unified_6h_compact.log` | `AppleSmartBattery::apply()` published `IsCharging`, `FullyCharged`, and `ExternalConnected` without `NotChargingReason` / `ChargerData["NotChargingReason"]`. | `xnu-kit/drivers/soc/power/PowerSourceMap.h`, `xnu-kit/drivers/soc/power/PowerSource.cpp` |
| **A2a** | **486×** `[bluetoothd] [Stack.VSC] status 701` (`clearDuplicateFilterCache failed with result 1`) + repeated `V:fce9(...)=01` in `ioreg` | `BaldurBtHciShim::handleVsc()` routed `0xfce9` (`BD_VSC_LE_META_REMV_MULTIPLE_DUPLICATE_ENTRIE_ADV_MATCHING_RULE`) to `unknownVsc()` returning status `0x01`. | `xnu-kit/drivers/soc/bluetooth/BaldurBtHciShim.h`, `xnu-kit/drivers/soc/bluetooth/Sm8750Bluetooth.cpp` |
| **A2b** | **22/22** `shutdown_stall_*.shutdownStall` with `IOUserBluetoothSerialDriver` still alive past shutdown capture | `Sm8750Bluetooth::systemWillShutdown()` only called `quiesce()` without stopping the worker, signaling H4 EOF/disconnect, or terminating `fRadio` outside `fLock`. | `xnu-kit/drivers/soc/bluetooth/BaldurBtHciShim.h`, `xnu-kit/drivers/soc/bluetooth/Sm8750Bluetooth.cpp` |
| **A2c** | BLE mice/peripherals stuck in slow power-save intervals when host rejects `< 15 ms` LE connection parameter requests | Missing `HCI_LE_Remote_Connection_Parameter_Request` (`0x3E/0x06`) interval floor clamp in H4 RX forwarding. | `xnu-kit/drivers/soc/bluetooth/BaldurBtHciShim.h`, `xnu-kit/drivers/soc/bluetooth/Sm8750Bluetooth.cpp` |
| **A3** | High idle USB polling (`32.41/s` polls, `65.81/s` secondary callbacks), dual-port dwell shortened by kicks, secondary interrupter UAF & sleep-over-unstopped-nub races | `Sm8750UsbHost` rearmed 250 ms fast polls on empty idle ports, counted ticks instead of 15 s elapsed time, used raw fields for secondary IRQs, and released `gNub` before drain confirmation. | `xnu-kit/drivers/soc/usb/host/Sm8750UsbHost/{BaldurHostSleep.h,NubInterrupt.h,Sm8750UsbHost.cpp}` |
| **A4a** | **28.19 s** `baldur-osk` hang (`532.32 MB` peak footprint) during IR3 shader compilation on e-core (`priority 20`) | `tools/baldur-osk/org.baldur.osk.plist` lacked `<key>ProcessType</key><string>Interactive</string>`. | `tools/baldur-osk/org.baldur.osk.plist` |
| **A4b** | **3×** `baldur-osk_*.spin` (`3.99 s`, `5.02 s`, `4.27 s`) with `WindowServer` stuck in `NativeGopDisplay::swap_wait` | `SwapChainTimeline` issued unbounded `waitBudgetNs == 0` waits on `mode > kSwapWaitPowerOff` (`targetSwapID == 0`, `timeoutMs == 0`) with no quiescing/abort helper. | `xnu-kit/drivers/soc/display/SwapChainTimeline.h` |
| **A5** | **390+×** `mobileactivationd` crashes driving **7,793.57 s** CPU & **2,159 MB** writes in `coresymbolicationd`; **140×** benign `fsck_apfs_error.log` `result=65` live-mount warnings; `baldur-pen-bridge` missing `kTCCServicePostEvent` | No unified read-only stability audit & reversible mitigation guard; `fsck_apfs_error.log` `result=65` is benign live-mount `-l`; `baldur-pen-bridge` TCC insert lacked `csreq` value. | `tools/baldur-stability-guard/baldur-stability-guard.sh` |

## 2. Instant Rollback Controls (Boot-Args & Environment Variables)

Every Track A behavioral change can be disabled cleanly without reflashing or modifying system partitions:

| Change | Boot-Arg / Env Var | Default | Instant Rollback |
|---|---|---|---|
| `AppleSmartBattery` `NotChargingReason` + `ChargerData` | `baldur-power-not-charging-reason` | `1` (enabled) | `baldur-power-not-charging-reason=0` |
| Bluetooth VSC `0xfce9` local status `0x00` ACK | `baldur-bt-vsc-fce9` | `1` (enabled) | `baldur-bt-vsc-fce9=0` |
| Bluetooth BLE `0x3E/0x06` interval floor clamp | `baldur-bt-ble-clamp` | `1` (`12` = 15 ms floor; or pass `6..3200`) | `baldur-bt-ble-clamp=0` |
| Bluetooth clean shutdown teardown (`fRadio` + H4 EOF) | `baldur-bt-shutdown-clean` | `1` (enabled) | `baldur-bt-shutdown-clean=0` |
| USB idle empty-port fast-poll suppression | `baldur-usb-idle-opt` | `1` (enabled) | `baldur-usb-idle-opt=0` |
| `SwapChainTimeline` bounded VBlank wait & quiesce guard | `baldur-swap-wait-bound` (post-PR-#111 hook) | `1` (2000 ms ceiling) | `baldur-swap-wait-bound=0` |
| `baldur-osk` LaunchAgent `ProcessType` | `org.baldur.osk.plist` `<key>ProcessType</key>` | `Interactive` | Remove `<key>ProcessType</key>` and reload agent |
| Stability guard script execution | `BALDUR_STABILITY_GUARD_DISABLE` | `0` (audit only) | `BALDUR_STABILITY_GUARD_DISABLE=1` / `--revert` |

## 3. Companion Post-PR-#111 Hook for `NativeGopDisplay.cpp`

`xnu-kit/drivers/soc/display/NativeGopDisplay/NativeGopDisplay.cpp` is intentionally untouched on this branch to maintain zero merge conflicts with open PR `#111`. After PR `#111` merges, wire `SwapChainTimeline`'s new helpers with 3 lines:

```cpp
// 1. In NativeGopDisplay::start():
fSwapTimeline.setBoundUnboundedWait(bootArg("baldur-swap-wait-bound", 1) != 0);

// 2. On display power-off / disable (under fSwapWaitLock):
fSwapTimeline.abortAllPending();
thread_wakeup(reinterpret_cast<event_t>(&fSwapTimeline));

// 3. In NativeGopDisplay::swap_wait() when timeout == 0 && decision.waitBudgetNs != 0:
if (!deadlineAbs && decision.waitBudgetNs)
    clock_interval_to_deadline(decision.waitBudgetNs, 1, &deadlineAbs);
// And on display power-on (under fSwapWaitLock):
fSwapTimeline.setDisplayQuiescing(false);
```

## 4. Safety Invariants

- **SPMI v8 XPU safety preserved**: `Sm8750Bluetooth.cpp` retains `bus0 + bus1 <= 8192`, `owner == 0` (EE 0), and read-only `ExtReadL` `TYPE/SUBTYPE` verification before any PMIC write.
- **Protected partitions untouched**: No scripts touch `recovery`, `dtbo`, `vbmeta`, `vbmeta_system`, `vendor_boot`, `super`, `persist`, `devinfo`, or `oemowninfo`.
- **Single-shot ESP flashing**: Mac packaging enforces `tries=1` via `baldur-arm-once.sh --update-esp-stdin`, `ARMED_OK` gating, and full `/dev/block/by-name/macos_esp` SHA-256 readback verification; `baldur-reset-after` is never added.

## 5. Host Verification & Silicon Acceptance

### Host Tests (Linux/macOS ASan + UBSan)
- `xnu-kit/drivers/soc/power/tests/power_not_charging_host.cpp` (plus `telemetry.cpp`, `reserve.cpp`)
- `xnu-kit/drivers/soc/bluetooth/tests/bt_stability_host.cpp` (plus `hci_shim.cpp`)
- `xnu-kit/drivers/soc/usb/host/tests/usb_stability_idle_host.cpp` (plus `baldur_host_sleep.cpp`, `nub_interrupt.cpp`)
- `xnu-kit/drivers/soc/display/NativeGopDisplay/tests/swap_timeline_stability_host.cpp` (plus `swap-timeline.cpp`, `gop_host.cpp`)
- `tools/baldur-stability-guard/tests/test_stability_guard.sh`

### Live Silicon Verification (TB-323FU macOS 27.3)
Run the exported `tests/verify_track_a_silicon.sh` (or `tools/baldur-stability-guard/baldur-stability-guard.sh --audit`) over SSH after booting the Track A ESP:
1. `ioreg -lrc AppleSmartBattery` shows `"NotChargingReason"` and `"ChargerData"` with non-negative value; `log show --last 5m --predicate 'process == "powerd"'` reports `0` `Invalid notChargingReason` lines.
2. `ioreg -lrc Sm8750Bluetooth` shows `sm8750-bt-vsc-fce9-acked > 0`; `log show --last 5m --predicate 'process == "bluetoothd"'` reports `0` `Stack.VSC status 701` / `clearDuplicateFilterCache failed` lines.
3. `ioreg -lrc Sm8750UsbHost` idle poll rate drops from `~32.4/s` toward `~9.8/s` (-70%) when both USB-C ports are empty.
4. `plutil -extract ProcessType raw /System/Library/LaunchAgents/org.baldur.osk.plist` returns `Interactive`, and `baldur-osk` triggers zero e-core shader compilation hangs.
5. Reboot/shutdown cycle produces zero new `IOUserBluetoothSerialDriver` `shutdown_stall` reports.
