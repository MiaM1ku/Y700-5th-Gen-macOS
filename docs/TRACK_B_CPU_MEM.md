# Track B — CPU Scheduling, DVFS Dampening & Memory Bandwidth/Latency Policy (`baldur` / SM8850)

> Scope: Lenovo Legion Tab Y700 5th Gen (`TB-323FU`, Qualcomm SM8850 / `kaanapali`, codename `baldur`), branch `opt/track-b-cpu-mem` (based on `v0.3.8` / `08d805e`).
> Binary/API compatibility: `Sm8750Thermal.cpp`, `PowerBudgetGovernor.h`, kernel `series`, and `host-tests.toml` remain strictly untouched to avoid any conflict with open upstream PRs (`#101`, `#106`, `#107`, `#112`, `#113`, `#115`).

---

## 1. Real Tablet Telemetry Evidence

Captured on live TB-323FU macOS 27.3 (`uptime = 37 min`, `baldur-thermal=1 baldur-cpufreq=1`, Balanced profile):

| Metric | Source | Observed Value | Engineering Diagnosis |
| --- | --- | --- | --- |
| `cpu0-level-changes` / `cpu0-csw-updates` | `ioreg Sm8750Thermal` | `315,763` / `313,972` | 99.4% of Perf SCMI doorbells originate from context switches |
| `cpu1-level-changes` / `cpu1-csw-updates` | `ioreg Sm8750Thermal` | `201,826` / `194,354` | Combined **517,589** SCMI DVFS transitions in 37 min (**~233/s**) |
| `cpu1-peak-temp-deci-c` / `cpu0-peak-temp-deci-c` | `ioreg Sm8750Thermal` | `1058` (105.8 °C) / `1042` (104.2 °C) | Prime repeatedly hits `kFloorDeciC = 1050` (OPP 0 collapse) |
| `junction-limited-ms` | `ioreg Sm8750Thermal` | `456,385 ms` (**7.6 min** / 20.5% of uptime) | Sustained load triggers sharp drop-to-53%/OPP0 → climb-to-100% sawtooth (`t+157s..t+170s` in `baldur-diag.txt`) |
| DDR BWMON v5 raw register | Reference SM8850 hardware | `0x30000300` (48 MiB read) | Status bits `[29:28]` reject unmasked reads → passive 44.2–46.6 GB/s cap instead of 64.9–65 GB/s |
| 64 MiB random memory latency | Reference TB-323FU Linux | `127 ns` without `memlat` → `68–69 ns` with CPUCP `memlat` | One-shot CPUCP SCMI `0x80` (`MEMLAT`) init with polling **OFF** cuts latency by ~46% with 0 idle CPUCP IRQs |

---

## 2. Architecture & Component Summary

### B1: DVFS Churn Dampening, QoS Class Isolation & Cross-Cluster Prime Assist
- **Files**: [`Governor.h`](../xnu-kit/drivers/soc/thermal/Governor.h), [`SchedulerCallbacks.inc`](../xnu-kit/drivers/soc/thermal/SchedulerCallbacks.inc)
- **Root Cause**: On SM8850's fine-grained 28/29-OPP domains (~120 MHz / ~3.3% per OPP), 120 Hz / 165 Hz frame periods (`6.06–8.33 ms`) just exceed `kDownRateLimitUs = 5000 us`. Every inter-frame gap triggers a `-1..-2 OPP` drop followed 0.5–2 ms later by a `+1..+2 OPP` rise, yielding ~233 SCMI doorbells/s.
- **Solution**:
  1. **`governor::DvfsDampener`**:
     - Deadband & reversal hysteresis on micro-steps (`-1 OPP` holds `3x..4x downRateLimitAbs` + 2-hit confirmation; `-2..-3 OPP` partial drops hold `2x..3x downRateLimitAbs`; small `+1..+2 OPP` active micro-rises hold `1x..2x downRateLimitAbs`).
     - **Immediate (`<= 500 us`) ramp-up preserved** for: wakeups from OPP 0, `QUANTUM_EXPIRY`, saturation bursts (`>= 80%` / `kTargetPermille` / top OPP), ramping up to interactive/input boost floors, and large demand jumps (`>= 3 OPPs` on SM8850).
     - Full idle release (`target == 0` from `>= OPP 2`) stays governed by stock `downRateLimitAbs` so idle power never regresses.
     - Tracks suppressed doorbell writes in `schedState.churnSuppressed[2]`.
  2. **QoS Tier Isolation (`classifyThreadClass`)**:
     - Separates `IdleOrBg` (`IDLE`, `BACKGROUND`, `UTILITY` — e.g. `mds_stores`, `mediaanalysisd`, `coresymbolicationd`), `Foreground` (`NONUI`, `KERNEL`), and `Interactive` (`REALTIME`, `UI`, `ABOVEUI` — e.g. WindowServer, HID, Audio RT).
     - Background/Utility threads are strictly blocked from triggering interactive burst floors or Prime cross-cluster assist.
  3. **Adaptive Input Boost (`adaptiveInputBoostDurationAbs`)**:
     - Single isolated taps/clicks receive a 40 ms micro-burst window (halving idle hold tail); rapid follow-up events within 80 ms promote to the full 80 ms sustained scroll/drag window.
  4. **Bounded Cross-Cluster Prime Assist (`crossClusterAssistKhz`)**:
     - When Perf (`d == 0`, 6 cores) runs an interactive/foreground thread at `>= 70%` utilization, pre-warms Prime (`d == 1`) to an efficient mid-cluster floor (`52%` of Prime max ≈ `2.40 GHz`, capped at `2.65 GHz` and strictly subordinate to `thermalCapKhz`).
     - Proactive `d == 0 -> d == 1` nudge for saturated `Interactive` threads runs strictly after releasing `fcLock[0]` via non-blocking `IOSimpleLockTryLock(fcLock[1])` (zero lock-order inversion risk).

### B2: Smooth Thermal Junction Sawtooth Recovery
- **Files**: [`BaldurThermalBoard.h`](../xnu-kit/drivers/soc/thermal/BaldurThermalBoard.h), [`ThermalEnvelope.h`](../xnu-kit/drivers/soc/thermal/ThermalEnvelope.h)
- **Solution**:
  - Preserves **100% of existing safety trips untouched and unweakened**: `kHotDeciC = 1150` (115.0 °C), `kFloorDeciC = 1050` (105.0 °C → immediate OPP 0), `kCriticalDebounceDeciC = 1180` (118.0 °C × 3), `kCriticalImmediateDeciC = 1220` (122.0 °C immediate halt), and immediate full-budget drops at `>= kJunctionKnees[profile][2]`.
  - Adds oscillation-aware smooth recovery to `envelope::JunctionCeiling`: once `>= 2` distinct drop episodes occur within `kSawtoothWindowMs = 6000 ms`, widens recovery hysteresis (`+2.0 °C` → `+4.0 °C`), slows climb cadence (`200 ms` → `400 ms`, `+1 OPP`/step near knee), holds recovery during positive heating slope within `6.0 °C` of `knee[0]`, and bounds climb near the running equilibrium floor (`settledFloorLevel + 2 OPPs`) until the die cools `>= 15.0 °C` below `knee[0]` (where rapid `+2/+4 OPP` recovery immediately resumes).

### B3: SM8850 BWMON v5 Masking & CPUCP SCMI `memlat` One-Shot Policy
- **Files**: [`Scmi.h`](../xnu-kit/drivers/soc/thermal/Scmi.h), [`BaldurMemBandwidth.h`](../xnu-kit/drivers/soc/thermal/BaldurMemBandwidth.h)
- **Solution**:
  1. **Strictly additive SCMI vendor-extension transport in `Scmi.h`**:
     - `Channel::callProtocol(...)`, `kProtocolQcomGeneric = 0x80`, `kQcomSetParam`..`kQcomStopActivity` (`0x10..0x13`), `buildQcomExtRequest`, `decodeQcomExtHeader`, `queryQcomGenericVersion`, and `qcomExt{SetParam,GetParam,StartActivity,StopActivity}`. Zero changes to existing `0x13` Perf signatures.
  2. **Pure-integer header-only `BaldurMemBandwidth.h`**:
     - **`bwmon`**: SM8850 BWMON v5 (`0x31091000`) masking (`kNarrowMask = 0xfff`, `kWideMask = 0x0fffffff`, `kTimerMask = 0xfffff`), 19.2 MHz rate math (`kShortWindowTicks = 38400` = 2 ms), MCCC period decode (`0x310ba050`), and 10-rung LPDDR5X/LLCC `DemandPolicy` (up to `5333 MHz DDR / 1350 MHz LLCC` for 65 GB/s sustained bandwidth) with 5-sample down-shift hysteresis and thermal/screen-off caps.
     - **`memlat`**: Exact SM8850 (`kaanapali`) CPUCP `MEMLAT` (`0x4d454d4c4154`) one-shot configuration (3 groups: DDR 4 monitors, LLCC 3 monitors, DDR_QOS_MOBILE 4 monitors; 77 messages once at boot; `sample_ms = 4`; `legacy_freq_method = 1`) with **periodic polling strictly OFF (`kPollingIntervalMs = 0`)** to avoid 920 CPUCP IRQ/s idle overhead.

### B4: Standalone `baldur-membench` Benchmark Suite
- **Files**: [`baldur_membench.c`](../tools/baldur-membench/baldur_membench.c), [`test_membench_host.c`](../tools/baldur-membench/tests/test_membench_host.c)
- Portable C11 (zero `pthread_barrier_t`, zero Linux-only extensions; compiles cleanly on Linux `gcc` and macOS arm64e `clang`):
  1. **STREAM Sequential Bandwidth** (Read / Write / Copy / Triad) across `32 KiB` (L1) → `128 MiB` (DDR), `1..N` threads.
  2. **Random Pointer-Chasing Latency** using Sattolo single-cycle Hamiltonian permutation at 64 B cache-line stride across `16 KiB` → `64 MiB` (directly reproducing the `127 ns → 68–69 ns` 64 MiB measurement).
  3. **P/E Core & QoS Wakeup Jitter** (`p50 / p95 / p99 / max` us under `QOS_CLASS_USER_INTERACTIVE` vs `QOS_CLASS_BACKGROUND` on Darwin) + multi-thread compute scaling.
  4. Machine-readable `--json` (`baldur-membench/1`) and CI-fast `--quick` modes.

---

## 3. Instant Rollback Boot-Args

Every Track B behavioral change has an explicit, zero-rebuild boot-arg opt-out:

| Boot-arg | Default | Opt-out (`=0`) Behavior | Component |
| --- | --- | --- | --- |
| `baldur-cpufreq-opt` | `1` (enabled) | Restores legacy `Governor.h` / `SchedulerCallbacks.inc` transitions, fixed 80 ms input boost, and disables cross-cluster Prime assist | B1 |
| `baldur-thermal-smooth` | `1` (enabled) | Restores legacy `JunctionCeiling` recovery cadence and hysteresis verbatim | B2 |
| `baldur-mem-bw` | `1` (enabled) | Disables BWMON v5 DDR/LLCC demand votes (rung `0` / no CPU bus vote) | B3 |
| `baldur-memlat` | `1` (enabled) | Skips CPUCP SCMI `0x80` `MEMLAT` initialization completely (0 messages sent) | B3 |

---

## 4. Host Simulation & Verification Results

| Test Suite | Key Quantitative Result |
| --- | --- |
| `cpu_sched_mem_host.cpp` (B1 jitter trace) | 120 Hz desktop + BG jitter: **801 → 357 SCMI writes (-55.4% churn)**, `suppressed=485`, saturation burst ramp `0 us` (`<= 500 us`) |
| `cpu_sched_mem_host.cpp` (B1 QoS & assist) | `BACKGROUND`/`UTILITY` 92% load → 0 interactive floor, 0 Prime assists; `UI` burst → Prime assist `2396 MHz` (thermal-capped, lock-safe) |
| `cpu_sched_mem_host.cpp` (B2 2-node thermal plant) | 30 s sustained load: **31 → 12 ceiling transitions (-61.3%)**, `held=207`, `105 °C → OPP 0` & `118/122 °C` safety trips 100% intact |
| `cpu_sched_mem_host.cpp` (B3 BWMON v5) | `0x30000300` masked → `768` units (48 MiB); `44,564 → 65,011 MB/s` drives rung 9 (`5333 MHz DDR / 1350 MHz LLCC`) |
| `cpu_sched_mem_host.cpp` (B3 SCMI `memlat`) | Protocol `0x80` `"MEMLAT"` one-shot: 3 groups, 11 monitors, 77 msgs, `pollingEnabled=false`, `allowPolling=true` rejected (`-2`) |
| `envelope_governor.cpp` + `governor-model.cpp` | 100% backward compatibility with all existing SM8850 & SM8750 thermal/governor tests and untouched `Sm8750Thermal.cpp` callers |
| `test_membench_host.c` + `baldur_membench --quick --json` | Sattolo full-coverage & derangement verified across `1..16384` nodes; STREAM math & JSON schema validated |

---

## 5. Silicon A/B Benchmark Plan (TB-323FU)

Flash strictly via the locked-BL `tries=1` workflow documented in [FLASHING_AND_DUALBOOT.md](FLASHING_AND_DUALBOOT.md) (`baldur-arm-once.sh --update-esp-stdin` with full `macos_esp` SHA-256 readback):

1. **Baseline Run (A)**: Boot with `baldur-cpufreq-opt=0 baldur-thermal-smooth=0 baldur-mem-bw=0 baldur-memlat=0` (or stock `v0.3.8` ESP).
   - Start at matching chassis `quiet-mC` (`~28–30 °C`), AC powered, 165 Hz display.
   - Run `run_track_b_silicon_bench.sh baseline` (captures `baldur-membench --json` + 60 s `ioreg -l -r -c Sm8750Thermal` delta of `cpu0/1-level-changes`, `junction-limited-ms`, `cpu1-peak-temp-deci-c`).
2. **Optimized Run (B)**: Boot Track B ESP with default boot-args (all Track B optimizations enabled).
   - Repeat at identical starting temperature: `run_track_b_silicon_bench.sh track_b`.
3. **Acceptance Criteria**:
   - **DVFS churn**: `cpu0-level-changes + cpu1-level-changes` per second reduced by **>= 50%** during 120/165 Hz desktop + scroll without regressing interactive wakeup p95 or Geekbench 6 single/multi scores.
   - **Thermal stability**: `junction-limited-ms` sawtooth transitions reduced during 5-min sustained multi-core load; zero regression in `105 °C / 118 °C / 122 °C` thermal guards.
   - **Memory subsystem**: `baldur-membench` 64 MiB sequential read/copy bandwidth and 64 MiB random pointer-chasing latency recorded cleanly for baseline vs BWMON/`memlat` comparison.
   - **Rollback check**: Booting with `baldur-cpufreq-opt=0 baldur-thermal-smooth=0 baldur-mem-bw=0 baldur-memlat=0` reproduces baseline telemetry.
