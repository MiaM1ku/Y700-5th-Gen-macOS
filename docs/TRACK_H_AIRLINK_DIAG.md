# Track H — AirLink Stability, Panel/DPU Cadence Diagnostics & Unified A/B Perf Gate (`baldur`)

This document describes the Track H engineering changes (`opt/track-h-airlink-diag`) for Lenovo Legion Tab Y700 5th Gen (`TB-323FU` / `baldur`, SM8850):

- **H1 (`Sm8750AirLink`)**: Eliminates the `awdl0` medium-reporting mismatch (`IOSelectedMedium=""`) and adds a bounded, workLoop-serialized AW-Start keepalive & stall-quiesce state machine to prevent the 4 s `IO80211AWDLPeerManager::monitorAWEvents` CoreCapture dump storm.
- **H2 (`BaldurPanel` + `Sm8750Dpu`)**: Hardens DSI0 readback verification classification (`dsi0-rdbk-unverified` vs genuine ESD fault) with a bounded probe ceiling and adds HBLANK / underrun cadence anomaly tracking plus 165 Hz vs 164 Hz / 144 Hz timing classification.
- **H3 (`baldur-doctor.sh`)**: Extends the sanitized hardware doctor with full tablet-log health signatures (`--extended` / `--health` / `--json`) while keeping the bare 29-key contract and `BALDUR_DOCTOR_BASIC=1` opt-out 100% compatible with [test_doctor.py](../tools/baldur-doctor/test_doctor.py).
- **H4 (`baldur_perf_ab.py`)**: Provides a zero-dependency Python 3 A/B regression gate unifying `[NM-PROF]` traces, `ioreg`/`sysctl`/`baldur-doctor` snapshots, sibling track JSON benchmarks (`baldur-membench`, `baldur-smooth`, `baldur-vt-verify`, `baldur-prod-bench`), and `DiagnosticReports`/`CoreCapture` crash counts.

---

## 1. Evidence Summary (Silicon Telemetry)

| Symptom | Observed Evidence on `baldur` | Track H Mitigation |
|---|---|---|
| AWDL CoreCapture storm | 5× CoreCapture dumps (`AWDL AW Start events missing` at 4,037–4,396 ms; `lastAWStartTime == 0`) | Bounded AW keepalive & stall-recovery/quiesce FSM in `Sm8750AirLink` (warn 1000 ms, recover < 3500 ms, quiesce after 3 consecutive stalls) |
| `awdl0` Wi-Fi medium mismatch | `484×` `IOgPTPPlugin priorityCalculationInputs awdl0 isWiFiInterface:0`; `Sm8750AirLinkController` `IOSelectedMedium=""` | Publish `IFM_IEEE80211 \| IFM_AUTO` (`0x00000080`) medium dictionary and `setSelectedMedium` in `Sm8750AirLinkController::start` |
| Panel ESD readback ambiguity | `BaldurPanelWatchHook="dsi0-rdbk-unverified"`, `BaldurPanelWatchEnabled=No` | Explicit `ReadbackHookState` & `FaultClass` classification with bounded unverified probe ceiling (`kWatchMaxUnverifiedProbes`) |
| 165 Hz tight-HBLANK underrun risk | `NativeGopDisplay` `frames-copied=32471`, `frames-flipped=0`; vendor 165 Hz mode has tighter HBLANK than 164 Hz / 144 Hz | `PanelTimingSpec` + `classifyPanelTiming` + `CadenceAnomalyTracker` in `DpuCadence.h` |
| Unsurfaced health regressions | Missing `NotChargingReason`, BT `0xfce9` VSC errors, `shutdown_stall`, `MTLAssetUpgraderD` / `mobileactivationd` crashes, DVFS churn, `zc-hits=0`, `nmv2-air-cache dir=0`, `baldur-pen-bridge` TCC denial | Typed, PII-redacted extended fields in `baldur-doctor.sh` + automated PASS/FAIL gating in `baldur_perf_ab.py` |

---

## 2. Implementation Architecture

### H1: `Sm8750AirLink` Stability & Media Publication
- [Sm8750AirLinkState.h](../xnu-kit/drivers/soc/wifi/Sm8750AirLink/Sm8750AirLinkState.h): Adds portable `AwPhase`, `AwWatchdog`, `AwAction`, `parseAwFixBootArg`, `selectedWifiMedium`, and pure state-transition helpers (`awConfigure`, `awOnStateChange`, `awOnTimerTick`, `awOnProgress`, `awOnRadioState`, `awOnTeardown`, `formatAwHealth`).
- [Sm8750AirLinkController.cpp](../xnu-kit/drivers/soc/wifi/Sm8750AirLink/Sm8750AirLinkController.cpp): Publishes `IONetworkMedium::medium(kMediaWifiAuto, 0)` (`0x80` = `IFM_IEEE80211 | IFM_AUTO`), sets `Sm8750AirLinkAwFix` and `Sm8750AirLinkMediumPublished`, and drains `pendingCreate_` cleanly under `createLock_` in `stop()`. Zero virtual methods are added or reordered, preserving the verified 471-slot ABI (see [WIFI_AWDL_FIX.md](WIFI_AWDL_FIX.md)).
- [Sm8750AirLinkInterface.cpp](../xnu-kit/drivers/soc/wifi/Sm8750AirLink/Sm8750AirLinkInterface.cpp): Uses a workLoop-serialized `IOTimerEventSource` slot table (leaving `Sm8750AirLinkInterface.h` and its 585-slot vtable untouched) to drive keepalive cadence, RX progress feeding, sleep/wake reset, `disable()` quiesce, and terminal `retire()`/`free()` drain, exporting sanitized `Sm8750AirLinkAwHealth`. No unverified `postMessage` ordinal is emitted by default.
- Host tests: [awdl_stability_host.cpp](../xnu-kit/drivers/soc/wifi/Sm8750AirLink/tests/awdl_stability_host.cpp) alongside existing [airlink_state_host.cpp](../xnu-kit/drivers/soc/wifi/Sm8750AirLink/tests/airlink_state_host.cpp).

### H2: `BaldurPanel` Watch Hardening & `Sm8750Dpu` Cadence Diagnostics
- [PanelHealthWatch.h](../xnu-kit/drivers/soc/display/BaldurPanel/PanelHealthWatch.h): Preserves 100% source compatibility with `BaldurPanel.cpp` and [panel_health_watch_host.cpp](../xnu-kit/drivers/soc/display/BaldurPanel/tests/panel_health_watch_host.cpp). Adds `ReadbackHookState`, `FaultClass`, `parseWatchOptBootArg`, `watchConfigureOpt`, `watchClassifyFault`, and bounded retry ceilings so missing DSI0 readback hooks stay classified as `UnverifiedReadback` instead of false-positive ESD panel resets.
- [DpuCadence.h](../xnu-kit/drivers/soc/display/Sm8750Dpu/DpuCadence.h): Preserves `Hist`, `Band`, and `cleanBand` unchanged. Adds `PanelTimingSpec`, `RefreshTimingClass`, `hblankPixels`, `hblankPermille`, `classifyPanelTiming` (identifying tight-HBLANK 165 Hz vs safe 164 Hz / 144 Hz modes), and `CadenceAnomalyTracker` (tracking jitter anomalies, missed deadlines, >=18 ms stalls, underrun suspects, copy-fallback percentage, and 164 Hz fallback recommendation).
- Host tests: [panel_cadence_diag_host.cpp](../xnu-kit/drivers/soc/display/BaldurPanel/tests/panel_cadence_diag_host.cpp).

### H3: `baldur-doctor.sh` Extended Health Mode
- [baldur-doctor.sh](../tools/baldur-doctor/baldur-doctor.sh):
  - Default invocation emits the exact legacy 29-key report expected by [test_doctor.py](../tools/baldur-doctor/test_doctor.py).
  - `--extended` / `--health` (or `BALDUR_DOCTOR_EXTENDED=1`) appends strictly typed, redacted fields: `gpu.{stalls,smmu_faults}`, `apple.not_charging_reason`, `panel.{watch_enabled,watch_hook}`, `thermal.{cpu0_level_changes,cpu1_level_changes,junction_limited_ms,skin_limited_ms,hottest_soc_deci_c,cpu1_peak_temp_deci_c}`, `display.{frames_flipped,frames_copied,refresh_hz}` (selecting the internal `NativeGopDisplay` node over `external-dp`), `video.{dec_ok,dec_err,frames,enc_ok,enc_err,enc_frames,zc_hits}`, `airlink.{state,aw_fix,medium,aw_phase,aw_recoveries,aw_quiesces,cc_aw_missing_dumps}`, `bt.vsc_0xfce9_errors`, and `diag.{shutdown_stalls,mtl_asset_upgrader_crashes,mobileactivationd_crashes,nmv2_air_cache_dir0,pen_bridge_tcc}`.
  - `--json` outputs machine-readable JSON (`"schema": "baldur-doctor/v2"`) consumed directly by `baldur_perf_ab.py`.
  - Redaction guarantee: only allowlisted typed scalars/enums and aggregate file/pattern counts are ever emitted; no serial numbers, MAC addresses, hostnames, tokens, or log lines are printed.

### H4: Unified Silicon A/B Perf Gate (`baldur_perf_ab.py`)
- [baldur_perf_ab.py](../tools/baldur-perf-ab/baldur_perf_ab.py): Zero-dependency Python 3 CLI accepting baseline (`A`) and candidate (`B`) files or capture directories:
  - Parses `[NM-PROF]` traces (steady-state `last_n=400`, frame boundary at `total >= 25.0 ms`, `ms/f`, FPS, `sys`/`gmem`/`cs`/`other`, Top 12 normalized passes, `fs=` hex decode into `full`/`spill`/`ilen`).
  - Parses `ioreg`, `sysctl`, and `baldur-doctor` text/JSON telemetry.
  - Parses sibling track JSON results (`baldur-membench`, `baldur-smooth`, `baldur-vt-verify`, `baldur-prod-bench`) with metric directionality.
  - Counts `DiagnosticReports` and `CoreCapture` crashes/stalls (`shutdown_stall`, `MTLAssetUpgraderD`, `mobileactivationd`, `Client-Mac-Shipping`, `baldur-osk`, `awdl_aw_missing`, `panic`, `other_crashes`).
  - Exits `1` on `BaldurGpuStalls > 0`, `BaldurGpuSmmuFaults > 0`, new crashes, `[NM-PROF]` `ms/f` regression (`> 3.0%` standard, `> 1.5%` `--strict`), or sibling benchmark failure/regression (`> 5.0%` standard, `> 2.0%` `--strict`).
- Unit & integration tests: [test_perf_ab.py](../tools/baldur-perf-ab/tests/test_perf_ab.py).

---

## 3. Instant Rollback & Opt-Out Controls

| Control | Scope | Effect |
|---|---|---|
| `sm8750-airlink-aw-fix=0` | Kernel boot-arg | Disables Track H AirLink AW watchdog/keepalive and IEEE 802.11 medium publication, restoring baseline behavior |
| `sm8750-airlink-aw-msg=<uint32>` | Kernel boot-arg (default `0`) | Opt-in bringup hook for posting a verified `APPLE80211_M_*` AW message ID once pinned in the ABI table |
| `baldur-panel-watch-opt=0` | Kernel boot-arg | Disables Track H bounded DSI0 readback retry classification in `PanelHealthWatch.h` |
| `BALDUR_DOCTOR_BASIC=1` | Environment variable | Forces `baldur-doctor.sh` to emit the legacy 29-key report even if `--extended` or `BALDUR_DOCTOR_EXTENDED=1` is set |
| `--no-fail` | `baldur_perf_ab.py` flag | Evaluates and reports PASS/FAIL accurately while forcing exit code `0` for advisory runs |

---

## 4. Usage & Verification Commands

### Host Verification (Linux / macOS)
```bash
# H1 AirLink host tests (existing + new)
g++ -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
  -Ixnu-kit/drivers/soc/wifi/Sm8750AirLink -Ixnu-kit/drivers/soc/wifi/include \
  xnu-kit/drivers/soc/wifi/Sm8750AirLink/tests/airlink_state_host.cpp -o /tmp/airlink_state_host && /tmp/airlink_state_host
g++ -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
  -Ixnu-kit/drivers/soc/wifi/Sm8750AirLink -Ixnu-kit/drivers/soc/wifi/include \
  xnu-kit/drivers/soc/wifi/Sm8750AirLink/tests/awdl_stability_host.cpp -o /tmp/awdl_stability_host && /tmp/awdl_stability_host

# H2 Panel / DPU cadence host tests (existing + new)
g++ -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
  -Ixnu-kit/drivers/soc/display/BaldurPanel \
  xnu-kit/drivers/soc/display/BaldurPanel/tests/panel_health_watch_host.cpp -o /tmp/panel_health_watch_host && /tmp/panel_health_watch_host
g++ -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
  -Ixnu-kit/drivers/soc/display/BaldurPanel -Ixnu-kit/drivers/soc/display/Sm8750Dpu \
  xnu-kit/drivers/soc/display/BaldurPanel/tests/panel_cadence_diag_host.cpp -o /tmp/panel_cadence_diag_host && /tmp/panel_cadence_diag_host

# H1 ABI self-test, H3 doctor tests, H4 perf-ab tests
python3 xnu-kit/drivers/soc/wifi/tooling/awdl-abi.py self-test
python3 -m unittest tools/baldur-doctor/test_doctor.py -v
python3 -m unittest discover -s tools/baldur-perf-ab/tests -v
```

### Silicon A/B Gate Example
```bash
# Collect extended sanitized doctor snapshot on baldur
tools/baldur-doctor/baldur-doctor.sh --extended --json > /tmp/cand/doctor.json

# Run unified A/B gate against baseline capture directory
python3 tools/baldur-perf-ab/baldur_perf_ab.py \
  --baseline /path/to/baseline_capture \
  --candidate /path/to/candidate_capture \
  --strict \
  --markdown-out /tmp/ab_report.md \
  --json-out /tmp/ab_report.json
```
