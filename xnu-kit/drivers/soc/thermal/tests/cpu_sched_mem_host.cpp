// SPDX-License-Identifier: BSD-2-Clause-Patent
// Track B host unit test suite covering:
//   B1: DVFS churn dampening (>= 50% reduction on jittery load, <= 500 us burst ramp),
//       QoS class isolation (BG/UTILITY vs UI/REALTIME), adaptive input boost,
//       and bounded Perf->Prime cross-cluster assist (opt-out: baldur-cpufreq-opt=0).
//   B2: Smooth thermal junction sawtooth recovery + unweakened safety trips (opt-out: baldur-thermal-smooth=0).
//   B3: SM8850 BWMON v5 12-bit/28-bit status-bit masking (0x30000300 -> 44..65 GB/s demand curve,
//       opt-out: baldur-mem-bw=0) and CPUCP SCMI QCOM Generic Extension (0x80 "MEMLAT")
//       one-shot wire framing with polling strictly OFF (opt-out: baldur-memlat=0).

#include "BaldurMemBandwidth.h"
#include "BaldurThermalBoard.h"
#include "Governor.h"
#include "Scmi.h"
#include "ThermalEnvelope.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#define CHECK(cond)                                                              \
  do {                                                                           \
    if (!(cond)) {                                                               \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);       \
      std::abort();                                                              \
    }                                                                            \
  } while (0)

using namespace sm8750thermal;

namespace {

// Representative SM8850 Perf (28 OPPs, 384..3628.8 MHz) and Prime (29 OPPs, 768..4608 MHz) domains.
scmi::Domain makeSm8850PerfDomain()
{
  scmi::Domain d{};
  d.count = 28;
  d.canSet = true;
  d.rateLimitUs = 45;
  for (unsigned i = 0; i < d.count; ++i) {
    d.levels[i].khz = (i == 27u) ? 3628800u : (384000u + i * 120000u);
    d.levels[i].key = i;
    d.levels[i].latencyUs = 30;
  }
  return d;
}

scmi::Domain makeSm8850PrimeDomain()
{
  scmi::Domain d{};
  d.count = 29;
  d.canSet = true;
  d.rateLimitUs = 45;
  for (unsigned i = 0; i < d.count; ++i) {
    d.levels[i].khz = (i == 28u) ? 4608000u : (768000u + i * 137000u);
    d.levels[i].key = i;
    d.levels[i].latencyUs = 30;
  }
  return d;
}

// ============================================================================
// Minimal XNU SchedulerCallbacks.inc host harness with full XNU QoS classes
// ============================================================================
namespace sched_harness {

enum perfcontrol_event { CONTEXT_SWITCH, QUANTUM_EXPIRY, THREAD_GROUP_UPDATE, PERFCONTROL_ATTR_UPDATE };
enum {
  PERFCONTROL_CLASS_IDLE = 1,
  PERFCONTROL_CLASS_UTILITY = 2,
  PERFCONTROL_CLASS_BACKGROUND = 3,
  PERFCONTROL_CLASS_NONUI = 6,
  PERFCONTROL_CLASS_UI = 7,
  PERFCONTROL_CLASS_ABOVEUI = 8,
  PERFCONTROL_CLASS_REALTIME = 9,
  SCHED_PERFCONTROL_CALLBACKS_VERSION_5 = 5,
};
struct perfcontrol_thread_data {
  int perfctl_class;
  void *perfctl_state;
};
struct perfcontrol_cpu_counters {};
struct sched_perfcontrol_callbacks {
  unsigned version;
  void (*csw)(perfcontrol_event, uint32_t, uint64_t, uint32_t, perfcontrol_thread_data *,
              perfcontrol_thread_data *, perfcontrol_cpu_counters *, uint64_t *);
  void (*state_update)(perfcontrol_event, uint32_t, uint64_t, uint32_t, perfcontrol_thread_data *, uint64_t *);
};

sched_perfcontrol_callbacks installed{};
void sched_perfcontrol_register_callbacks(sched_perfcontrol_callbacks *table, unsigned bytes)
{
  CHECK(bytes == (table ? sizeof(governor::ThreadLoad) : 0));
  installed = table ? *table : sched_perfcontrol_callbacks{};
}

struct IOSimpleLock {
  bool held = false;
  unsigned tryMisses = 0;
};
using IOInterruptState = bool;
bool IOSimpleLockTryLock(IOSimpleLock *lock)
{
  if (lock->held) {
    ++lock->tryMisses;
    return false;
  }
  lock->held = true;
  return true;
}
IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *lock)
{
  CHECK(!lock->held);
  lock->held = true;
  return false;
}
void IOSimpleLockUnlock(IOSimpleLock *lock)
{
  CHECK(lock->held);
  lock->held = false;
}
void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *lock, IOInterruptState) { IOSimpleLockUnlock(lock); }
constexpr bool FALSE = false;
void cpu_broadcast_xcall_simple(bool, void (*)(void *), void *) {}
void IOSleep(unsigned) {}

uint64_t gClockUs = 0;
uint64_t mach_absolute_time() { return gClockUs; }
int cpuMode = 2;
bool gHasCpufreqOptBootArg = false;
uint32_t gBootArgCpufreqOpt = 1u;

bool PE_parse_boot_argn(const char *name, void *buf, int len)
{
  if (!name || !buf || len < int(sizeof(uint32_t))) return false;
  if (std::strcmp(name, "baldur-cpufreq-opt") == 0 && gHasCpufreqOptBootArg) {
    std::memcpy(buf, &gBootArgCpufreqOpt, sizeof(gBootArgCpufreqOpt));
    return true;
  }
  return false;
}

#include "../SchedulerCallbacks.inc"

struct Fixture {
  IOSimpleLock locks[2]{};
  uint32_t mmio[2]{};
  uint32_t db[2]{};

  void setup(bool optEnabled, bool explicitBootArg = false)
  {
    gClockUs = 1000000ULL;
    gHasCpufreqOptBootArg = explicitBootArg;
    gBootArgCpufreqOpt = optEnabled ? 1u : 0u;
    cpuMode = 2;
    schedState = {};
    tracker = {};
    locks[0] = {};
    locks[1] = {};
    mmio[0] = mmio[1] = 0;
    db[0] = db[1] = 0;

    schedState.domains[0] = makeSm8850PerfDomain();
    schedState.domains[1] = makeSm8850PrimeDomain();
    for (auto &cd : schedState.coreDomain) cd = -1;
    for (unsigned c = 0; c < 6; ++c) {
      schedState.coreDomain[c] = 0;
      schedState.domainMask[0] |= 1ULL << c;
    }
    for (unsigned c = 6; c < 8; ++c) {
      schedState.coreDomain[c] = 1;
      schedState.domainMask[1] |= 1ULL << c;
    }
    for (unsigned d = 0; d < 2; ++d) {
      const auto &dom = schedState.domains[d];
      schedState.fcLock[d] = &locks[d];
      schedState.fcSet[d] = {&mmio[d], &db[d], 4, 1, 0, 45};
      schedState.curKhz[d] = dom.levels[0].khz;
      schedState.maxKhz[d] = dom.levels[dom.count - 1u].khz;
      schedState.sched[d].upRateLimitAbs = governor::upRateLimitUs(dom, 45);
      schedState.sched[d].downRateLimitAbs = governor::downRateLimitUs(dom, 45);
      schedState.sched[d].maxLevel = dom.count - 1u;
      schedState.sched[d].nextLevel = 0u;
    }
    schedState.fastSwitchReady = 1u;
    schedState.inputBoostDurationAbs = uint64_t(governor::kInputBoostDurationMs) * 1000ULL;
    tracker.halfLife = 32000ULL;
    tracker.base = gClockUs;
    registerPerfcontrol();
  }

  ~Fixture() { unregisterPerfcontrol(); }
};

struct TraceMetrics {
  uint64_t perfChanges = 0;
  uint64_t primeChanges = 0;
  uint64_t suppressedPerf = 0;
  uint64_t burstRampUs = 0;
};

// Realistic 5-second mixed 120 Hz desktop + background jitter trace matching real tablet ioreg (~233/s churn):
//   - Work-conserving 120 Hz compositor/app worker (6.5 Mcycles/frame: ~2.9 ms at 2.2 GHz) on CPU 0
//     alternating with ~5.4 ms inter-frame idle gaps (> 5 ms downRateLimitUs), PLUS periodic background
//     daemon wakes on CPU 1..2 that sample slightly decayed PELT during inter-frame gaps.
//   - Followed by a sudden genuine interactive saturation burst (>= 94% util) verifying <= 500 us ramp-up.
TraceMetrics runJitterTrace(bool optEnabled)
{
  Fixture fx;
  fx.setup(optEnabled, true);
  CHECK(schedState.cpufreqOptEnabled == (optEnabled ? 1u : 0u));

  governor::ThreadLoad frameW{}, worker2{}, bgJitter{}, burstT{};
  perfcontrol_thread_data pFrame{PERFCONTROL_CLASS_NONUI, &frameW};
  perfcontrol_thread_data pW2{PERFCONTROL_CLASS_NONUI, &worker2};
  perfcontrol_thread_data pBg{PERFCONTROL_CLASS_BACKGROUND, &bgJitter};
  perfcontrol_thread_data pBurst{PERFCONTROL_CLASS_UI, &burstT};
  perfcontrol_thread_data pIdle{PERFCONTROL_CLASS_IDLE, nullptr};

  // Pre-warm frameW & worker2 to ~52% utilization (typical sustained 120 Hz UI/app load on SM8850 Perf).
  uint64_t t = gClockUs + 1000ULL;
  frameW.stamp = t - 1000ULL;
  frameW.util = (governor::kUtilOne * 54u) / 100u;
  frameW.fiUtil = (governor::kUtilOne * 54u) / 100u;
  frameW.fiEst = (governor::kUtilOne * 54u) / 100u;
  worker2 = frameW;
  bgJitter.stamp = t - 2000ULL;
  bgJitter.util = (governor::kUtilOne * 12u) / 100u;
  bgJitter.fiUtil = (governor::kUtilOne * 12u) / 100u;
  bgJitter.fiEst = (governor::kUtilOne * 12u) / 100u;

  // 400 frames at 120 Hz (8333 us period = 3.33 s) with work-conserving CPU time = workCycles / curKhz.
  // Fixed work per frame = 7.4e9 kHz*us (~3.2 ms at 2.3 GHz, ~3.7 ms at 2.0 GHz).
  constexpr uint64_t kFrameWorkKhzUs = 7400000000ULL;
  constexpr uint64_t kFramePeriodUs = 8333ULL;
  for (unsigned frame = 0; frame < 400; ++frame) {
    const uint64_t frameStart = t;
    // Slight realistic frame-to-frame work jitter (+/- 12%)
    const uint64_t work = kFrameWorkKhzUs + ((frame % 5u) * 420000000ULL) - 840000000ULL;
    gClockUs = frameStart;
    installed.csw(CONTEXT_SWITCH, 0, frameStart, 0, &pIdle, &pFrame, nullptr, nullptr);

    const uint32_t curKhz = schedState.curKhz[0] ? schedState.curKhz[0] : 1996800u;
    uint64_t runUs = work / curKhz;
    if (runUs < 1500ULL) runUs = 1500ULL;
    if (runUs > 5000ULL) runUs = 5000ULL;

    // Mid-frame worker handoff on CPU 2 (typical Metal/IPC split)
    const uint64_t mid = frameStart + runUs / 2u;
    gClockUs = mid;
    installed.csw(CONTEXT_SWITCH, 2, mid, 0, &pIdle, &pW2, nullptr, nullptr);
    gClockUs = mid + 600ULL;
    installed.csw(CONTEXT_SWITCH, 2, gClockUs, 0, &pW2, &pIdle, nullptr, nullptr);

    // Frame completes on CPU 0 -> goes idle
    const uint64_t frameEnd = frameStart + runUs;
    gClockUs = frameEnd;
    installed.csw(CONTEXT_SWITCH, 0, frameEnd, 0, &pFrame, &pIdle, nullptr, nullptr);

    // Inter-frame background timer/daemon wake at +5.1 ms after mid-frame (just past 5 ms downRateLimitUs):
    // PELT decays by 1-2 OPPs over the idle gap, triggering legacy down-step + next-frame up-step ping-pong!
    const uint64_t bgWake = frameStart + kFramePeriodUs - 900ULL;
    if (bgWake > frameEnd + 200ULL) {
      gClockUs = bgWake;
      installed.csw(CONTEXT_SWITCH, 1, bgWake, 0, &pIdle, &pBg, nullptr, nullptr);
      gClockUs = bgWake + 120ULL;
      installed.csw(CONTEXT_SWITCH, 1, gClockUs, 0, &pBg, &pIdle, nullptr, nullptr);
    }

    t = frameStart + kFramePeriodUs;
  }

  // Genuine interactive saturation burst (>= 94% utilization): MUST ramp to top OPP in <= 500 us!
  t += 600ULL;
  gClockUs = t;
  const uint64_t burstStart = t;
  burstT.stamp = t;
  burstT.util = (governor::kUtilOne * 94u) / 100u;
  burstT.fiUtil = (governor::kUtilOne * 94u) / 100u;
  burstT.fiEst = (governor::kUtilOne * 94u) / 100u;
  installed.csw(CONTEXT_SWITCH, 0, t, 0, &pIdle, &pBurst, nullptr, nullptr);
  uint64_t rampUs = UINT64_MAX;
  if (schedState.sched[0].nextLevel == schedState.domains[0].count - 1u) {
    rampUs = gClockUs - burstStart;
  } else {
    t += 500ULL;
    gClockUs = t;
    installed.csw(CONTEXT_SWITCH, 1, t, 0, &pIdle, &pBurst, nullptr, nullptr);
    if (schedState.sched[0].nextLevel == schedState.domains[0].count - 1u) {
      rampUs = gClockUs - burstStart;
    }
  }

  return {
      schedState.levelChanges[0],
      schedState.levelChanges[1],
      schedState.churnSuppressed[0],
      rampUs,
  };
}

void testDvfsDampeningAndOptOut()
{
  const TraceMetrics legacy = runJitterTrace(false);
  const TraceMetrics opt = runJitterTrace(true);
  const double reductionPct =
      legacy.perfChanges ? (100.0 * double(legacy.perfChanges - opt.perfChanges) / double(legacy.perfChanges)) : 0.0;
  std::printf("[B1] DVFS jitter trace: legacy=%llu writes, opt=%llu writes (%.1f%% reduction, suppressed=%llu, burstRamp=%llu us)\n",
              (unsigned long long)legacy.perfChanges, (unsigned long long)opt.perfChanges, reductionPct,
              (unsigned long long)opt.suppressedPerf, (unsigned long long)opt.burstRampUs);

  CHECK(legacy.perfChanges >= 200u);
  CHECK(opt.perfChanges * 2u <= legacy.perfChanges);  // >= 50% reduction in SCMI doorbell churn!
  CHECK(opt.suppressedPerf > 0u);
  CHECK(opt.burstRampUs <= 500u);                     // sub-millisecond ramp-up preserved on saturation burst!
  CHECK(legacy.suppressedPerf == 0u);                 // baldur-cpufreq-opt=0 disables dampener verbatim!
}

void testQosIsolationAndAdaptiveInputBoost()
{
  Fixture fx;
  fx.setup(true, true);

  // Verify class differentiation.
  perfcontrol_thread_data idleT{PERFCONTROL_CLASS_IDLE, nullptr};
  perfcontrol_thread_data bgT{PERFCONTROL_CLASS_BACKGROUND, nullptr};
  perfcontrol_thread_data utilT{PERFCONTROL_CLASS_UTILITY, nullptr};
  perfcontrol_thread_data nonuiT{PERFCONTROL_CLASS_NONUI, nullptr};
  perfcontrol_thread_data uiT{PERFCONTROL_CLASS_UI, nullptr};
  perfcontrol_thread_data aboveUiT{PERFCONTROL_CLASS_ABOVEUI, nullptr};
  perfcontrol_thread_data rtT{PERFCONTROL_CLASS_REALTIME, nullptr};

  CHECK(classifyThreadClass(&idleT) == governor::ThreadClassTier::IdleOrBg);
  CHECK(classifyThreadClass(&bgT) == governor::ThreadClassTier::IdleOrBg);
  CHECK(classifyThreadClass(&utilT) == governor::ThreadClassTier::IdleOrBg);
  CHECK(classifyThreadClass(&nonuiT) == governor::ThreadClassTier::Foreground);
  CHECK(classifyThreadClass(&uiT) == governor::ThreadClassTier::Interactive);
  CHECK(classifyThreadClass(&aboveUiT) == governor::ThreadClassTier::Interactive);
  CHECK(classifyThreadClass(&rtT) == governor::ThreadClassTier::Interactive);
  CHECK(!interactiveFloorEligible(&bgT) && !interactiveFloorEligible(&utilT));
  CHECK(interactiveFloorEligible(&nonuiT) && interactiveFloorEligible(&uiT) && interactiveFloorEligible(&rtT));

  // Heavy BACKGROUND + UTILITY handoffs (simulating mds_stores / mediaanalysisd / coresymbolicationd)
  // at 92% utilization on Perf MUST NOT trip interactive floor or Prime cross-cluster assist!
  governor::ThreadLoad bgA{}, bgB{};
  bgA.stamp = gClockUs + 500ULL;
  bgA.util = (governor::kUtilOne * 92u) / 100u;
  bgA.fiUtil = (governor::kUtilOne * 92u) / 100u;
  bgB = bgA;
  perfcontrol_thread_data mds{PERFCONTROL_CLASS_BACKGROUND, &bgA};
  perfcontrol_thread_data media{PERFCONTROL_CLASS_UTILITY, &bgB};

  gClockUs += 1000ULL;
  installed.csw(CONTEXT_SWITCH, 0, gClockUs, 0, &idleT, &mds, nullptr, nullptr);
  gClockUs += 200ULL;
  installed.csw(CONTEXT_SWITCH, 0, gClockUs, 0, &mds, &media, nullptr, nullptr);
  gClockUs += 200ULL;
  installed.csw(CONTEXT_SWITCH, 0, gClockUs, 0, &media, &mds, nullptr, nullptr);

  CHECK(tracker.domainInteractiveFloorKhz(schedState.domainMask[0], gClockUs) == 0u);
  CHECK(tracker.domainInteractiveUtilPermille(schedState.domainMask[0], gClockUs, false) == 0u);
  CHECK(schedState.crossClusterAssists == 0u);
  CHECK(schedState.levelChanges[1] == 0u);
  CHECK(schedState.sched[1].nextLevel == 0u);

  // Adaptive input boost: single isolated tap gets 40 ms micro-burst window;
  // follow-up touch within 80 ms promotes to full 80 ms sustained scroll window!
  gClockUs += 200000ULL;
  const uint64_t tap1 = gClockUs;
  boostInputNow();
  CHECK(tracker.inputBoostFloorKhz(0, tap1 + 39999ULL) == governor::kInputBoostFloorPerfKhz);
  CHECK(tracker.inputBoostFloorKhz(0, tap1 + 40000ULL) == 0u);

  // Sustained scroll event 25 ms after tap1 promotes to full 80 ms window.
  gClockUs = tap1 + 25000ULL;
  const uint64_t scroll2 = gClockUs;
  boostInputNow();
  CHECK(tracker.inputBoostFloorKhz(0, scroll2 + 79999ULL) == governor::kInputBoostFloorPerfKhz);
  CHECK(tracker.inputBoostFloorKhz(0, scroll2 + 80000ULL) == 0u);

  // Opt-out (baldur-cpufreq-opt=0): isolated tap gets full legacy 80 ms.
  CHECK(governor::adaptiveInputBoostDurationAbs(tap1, 0, 80000ULL, false) == 80000ULL);
  CHECK(governor::adaptiveInputBoostDurationAbs(tap1, 0, 80000ULL, true) == 40000ULL);
  CHECK(governor::adaptiveInputBoostDurationAbs(tap1 + 25000ULL, tap1, 80000ULL, true) == 80000ULL);
  std::printf("[B1] QoS isolation & adaptive input boost (40 ms micro / 80 ms sustained): PASS\n");
}

void testCrossClusterPrimeAssistAndThermalCap()
{
  // 1. Pure formula checks.
  const uint32_t primeMax = 4608000u;
  CHECK(governor::crossClusterAssistKhz(0u, 900u, true, primeMax, primeMax, true) == 0u);
  CHECK(governor::crossClusterAssistKhz(1u, 699u, true, primeMax, primeMax, true) == 0u);
  CHECK(governor::crossClusterAssistKhz(1u, 950u, false, primeMax, primeMax, true) == 0u);
  CHECK(governor::crossClusterAssistKhz(1u, 950u, true, primeMax, primeMax, false) == 0u);
  const uint32_t assist = governor::crossClusterAssistKhz(1u, 750u, true, primeMax, primeMax, true);
  CHECK(assist >= 2300000u && assist <= governor::kCrossClusterAssistMaxKhz);
  // Strictly bounded by thermal ceiling!
  CHECK(governor::crossClusterAssistKhz(1u, 950u, true, primeMax, 1689600u, true) == 1689600u);

  // 2. Live SchedulerCallbacks.inc proactive Perf->Prime assist on saturated UI burst.
  {
    Fixture fx;
    fx.setup(true, true);
    governor::ThreadLoad uiLoad{};
    uiLoad.stamp = gClockUs + 500ULL;
    uiLoad.util = (governor::kUtilOne * 82u) / 100u;
    uiLoad.fiUtil = (governor::kUtilOne * 82u) / 100u;
    perfcontrol_thread_data uiThread{PERFCONTROL_CLASS_UI, &uiLoad};
    perfcontrol_thread_data idleT{PERFCONTROL_CLASS_IDLE, nullptr};

    // Contended Prime lock must skip non-blockingly without deadlock!
    fx.locks[1].held = true;
    gClockUs += 1000ULL;
    installed.csw(CONTEXT_SWITCH, 0, gClockUs, 0, &idleT, &uiThread, nullptr, nullptr);
    CHECK(fx.locks[1].tryMisses == 1u && schedState.crossClusterAssists == 0u);
    fx.locks[1].held = false;

    // Now uncontended: saturated UI thread on Perf warms Prime to assist floor!
    gClockUs += 1000ULL;
    installed.csw(CONTEXT_SWITCH, 0, gClockUs, 0, &idleT, &uiThread, nullptr, nullptr);
    CHECK(schedState.crossClusterAssists == 1u);
    CHECK(schedState.curKhz[1] >= assist);
    CHECK(schedState.curKhz[1] <= governor::kCrossClusterAssistMaxKhz + 150000u);

    // Thermal ceiling strictly caps cross-cluster assist!
    schedState.sched[1].maxLevel = 4u;  // low thermal cap
    schedState.sched[1].nextLevel = 0u;
    schedState.curKhz[1] = schedState.domains[1].levels[0].khz;
    gClockUs += 2000ULL;
    installed.csw(CONTEXT_SWITCH, 1, gClockUs, 0, &idleT, &uiThread, nullptr, nullptr);
    CHECK(schedState.sched[1].nextLevel <= 4u);
    CHECK(schedState.curKhz[1] <= schedState.domains[1].levels[4].khz);
  }

  // 3. Opt-out baldur-cpufreq-opt=0 completely disables cross-cluster assist.
  {
    Fixture fx;
    fx.setup(false, true);
    governor::ThreadLoad uiLoad{};
    uiLoad.stamp = gClockUs + 500ULL;
    uiLoad.util = (governor::kUtilOne * 88u) / 100u;
    uiLoad.fiUtil = (governor::kUtilOne * 88u) / 100u;
    perfcontrol_thread_data uiThread{PERFCONTROL_CLASS_UI, &uiLoad};
    perfcontrol_thread_data idleT{PERFCONTROL_CLASS_IDLE, nullptr};
    gClockUs += 1000ULL;
    installed.csw(CONTEXT_SWITCH, 0, gClockUs, 0, &idleT, &uiThread, nullptr, nullptr);
    CHECK(schedState.crossClusterAssists == 0u && schedState.levelChanges[1] == 0u);
  }
  std::printf("[B1] Cross-cluster Prime assist (assist=%u kHz, thermal-capped, lock-safe, opt-out): PASS\n", assist);
}

}  // namespace sched_harness

// ============================================================================
// Task B2: Smooth Thermal Junction Sawtooth Recovery + Unweakened Safety Trips
// ============================================================================
struct ThermalSimResult {
  unsigned ceilingTransitions = 0;
  unsigned floorDrops = 0;
  int32_t peakTempDeciC = 0;
  unsigned steadyMinOpp = 28u;
  unsigned steadyMaxOpp = 0u;
  unsigned heldTicks = 0;
};

// Closed-loop 2-node SM8850 Prime thermal model (fast core hotspot T_j + slower package T_pkg + 1-tick
// SCMI/TSENS actuation lag) under sustained heavy workload (100 ms ticks, 30 s).
// Reproduces the exact baldur-diag.txt:1272-1281 sawtooth: at 4.6 GHz T_j rapidly breaches 100-105 C,
// slamming ceiling to <= 53% / OPP 0, causing T_j to dip toward T_pkg (~82-86 C), where legacy rushes
// back to top OPP and re-trips while smooth dampening settles cleanly onto a sustainable equilibrium OPP!
ThermalSimResult simulateThermalPlant(bool smoothEnabled)
{
  const scmi::Domain prime = makeSm8850PrimeDomain();
  envelope::JunctionCeiling jc{};
  jc.setSmoothEnabled(smoothEnabled);
  jc.reset(prime);

  ThermalSimResult out{};
  // Temperatures in milli-C (0.001 C), deterministic integer physics:
  //   T_pkg: die/vapor-chamber bulk mass (slow, settles ~78-82 C under sustained load)
  //   T_j:   hot Prime core junction (fast ~150 ms tau, superlinear P ~ (f/fmax)^3 above 3.5 GHz)
  int64_t tPkgMilliC = 76000;
  int64_t tJuncMilliC = 82000;
  const int64_t ambientMilliC = 38000;
  const uint64_t maxKhz = prime.levels[prime.count - 1u].khz;
  unsigned prevLevel = jc.level;
  unsigned laggedLevel = jc.level;  // 1-poll (100 ms) sensor/actuation lag

  uint64_t ms = 1000u;
  for (unsigned tick = 0; tick < 300; ++tick, ms += 100u) {
    const uint64_t curKhz = prime.levels[laggedLevel].khz;
    // Cubic V^2*f dynamic power at top boost OPPs (Oryon Prime 4.6 GHz voltage knee).
    const int64_t r = int64_t((curKhz * 1000ULL) / maxKhz);
    const int64_t r3 = (r * r * r) / 1000000;  // 0..1000
    // Fast hotspot equilibrium offset above T_pkg: ~28 C at OPP 28 (4.6 GHz), ~9 C at OPP 18 (~3.2 GHz).
    const int64_t targetDeltaMilliC = 2000 + (r3 * 27000) / 1000;
    const int64_t targetJuncMilliC = tPkgMilliC + targetDeltaMilliC;
    // Fast junction tracks target with 65% per 100 ms tick; slow package tracks average power.
    tJuncMilliC += ((targetJuncMilliC - tJuncMilliC) * 650) / 1000;
    const int64_t pkgHeat = 600 + (r3 * 2400) / 1000;
    const int64_t pkgCool = ((tPkgMilliC - ambientMilliC) * 45) / 1000;
    tPkgMilliC += pkgHeat - pkgCool;

    const int32_t deciC = int32_t(tJuncMilliC / 100);
    if (deciC > out.peakTempDeciC) out.peakTempDeciC = deciC;

    const unsigned lvl = jc.update(prime, deciC, 0u, ms);
    if (lvl != prevLevel) ++out.ceilingTransitions;
    if (lvl == 0u) ++out.floorDrops;
    // Steady-state window after initial 5 s transient (ticks 50..299).
    if (tick >= 50) {
      if (lvl < out.steadyMinOpp) out.steadyMinOpp = lvl;
      if (lvl > out.steadyMaxOpp) out.steadyMaxOpp = lvl;
    }
    laggedLevel = lvl;
    prevLevel = lvl;
  }
  out.heldTicks = jc.smoothHeldTicks;
  return out;
}

void testThermalSmoothSawtoothRecovery()
{
  const ThermalSimResult legacy = simulateThermalPlant(false);
  const ThermalSimResult smooth = simulateThermalPlant(true);
  const unsigned legacySwing = legacy.steadyMaxOpp - legacy.steadyMinOpp;
  const unsigned smoothSwing = smooth.steadyMaxOpp - smooth.steadyMinOpp;

  std::printf("[B2] Thermal sustained-load plant (30s): legacy transitions=%u swing=%u OPPs peak=%d.%dC | "
              "smooth transitions=%u swing=%u OPPs peak=%d.%dC held=%u\n",
              legacy.ceilingTransitions, legacySwing, legacy.peakTempDeciC / 10, legacy.peakTempDeciC % 10,
              smooth.ceilingTransitions, smoothSwing, smooth.peakTempDeciC / 10, smooth.peakTempDeciC % 10,
              smooth.heldTicks);

  CHECK(smooth.ceilingTransitions < legacy.ceilingTransitions);
  CHECK(smoothSwing <= legacySwing);
  CHECK(smooth.heldTicks > 0u);
  CHECK(smooth.peakTempDeciC <= legacy.peakTempDeciC);

  // Verify ALL hard safety invariants remain 100% unweakened with smoothing enabled!
  const scmi::Domain prime = makeSm8850PrimeDomain();
  envelope::JunctionCeiling jc{};
  jc.setSmoothEnabled(true);
  jc.reset(prime);
  uint64_t ms = 1000u;
  // Induce oscillation first so smoothActive == true.
  CHECK(jc.update(prime, 940, 0u, ms += 100u) == 26u);
  CHECK(jc.update(prime, 840, 0u, ms += 200u) == 27u);
  CHECK(jc.update(prime, 940, 0u, ms += 100u) == 25u);
  CHECK(jc.smoothActive);

  // Safety trip 1: >= kFloorDeciC (105.0 C) drops IMMEDIATELY to OPP 0 even when smoothActive!
  CHECK(jc.update(prime, baldur::sm8850::kFloorDeciC, 0u, ms += 100u) == 0u);

  // Safety trip 2: >= knee[2] (100.0 C Balanced) drops IMMEDIATELY to <= 62% budget!
  jc.reset(prime);
  CHECK(jc.update(prime, 940, 0u, ms += 100u) == 26u);
  CHECK(jc.update(prime, 840, 0u, ms += 200u) == 27u);
  CHECK(jc.update(prime, 940, 0u, ms += 100u) == 25u);
  CHECK(jc.smoothActive);
  const unsigned k2Lvl = jc.update(prime, baldur::sm8850::kJunctionKnees[0][2], 0u, ms += 100u);
  CHECK(prime.levels[k2Lvl].khz <= (prime.levels[28].khz * 620u) / 1000u);

  // Safety trip 3: Cool die (>= 15 C below k0) clears smoothActive and recovers rapidly!
  unsigned recoveryMs = 0u;
  while (jc.level < 28u && recoveryMs < 4000u) {
    jc.update(prime, 560, 0u, ms += 100u);
    recoveryMs += 100u;
  }
  CHECK(jc.level == 28u && !jc.smoothActive && recoveryMs <= 1400u);

  // Safety trip 4: Constants & CriticalTracker untouched!
  CHECK(baldur::sm8850::kHotDeciC == 1150);
  CHECK(baldur::sm8850::kFloorDeciC == 1050);
  CHECK(baldur::sm8850::kCriticalDebounceDeciC == 1180);
  CHECK(baldur::sm8850::kCriticalImmediateDeciC == 1220);
  envelope::CriticalTracker crit{};
  CHECK(!crit.step(1180) && !crit.step(1180) && crit.step(1180));
  envelope::CriticalTracker imm{};
  CHECK(imm.step(1220));
  std::printf("[B2] Thermal safety trips & cool-die rapid recovery: PASS\n");
}

// ============================================================================
// Task B3 Part A: SM8850 BWMON v5 12-bit/28-bit Masking & Demand Curve
// ============================================================================
void testBwmonV5MaskingAndDemand()
{
  using namespace mem_bw::bwmon;

  // SM8850 hardware signature: bits [29:28] set (0x30000300) for a 48 MiB read (768 x 64 KiB).
  constexpr uint32_t kRaw16 = 0x30000100u;    // 256 units = 16 MiB
  constexpr uint32_t kRaw48 = 0x30000300u;    // 768 units = 48 MiB
  constexpr uint32_t kRaw400Wide = 0x30001900u;   // 6400 units = 400 MiB (wide 28-bit counter)
  constexpr uint32_t kRaw400Narrow = 0x30000fffu; // saturated 12-bit counter

  // Unmasked read fails calibration (root cause of 44-46 GB/s passive cap!).
  CHECK(!fitsCalibration(kRaw48, 48u));
  CHECK(decodeStatusBits(kRaw48) == 0x3u);
  // Masked read extracts exact 768 units = 48 MiB!
  CHECK(decodeNarrowUnits(kRaw48) == 768u);
  CHECK(decodeWideUnits(kRaw48) == 768u);
  CHECK(fitsCalibration(decodeNarrowUnits(kRaw48), 48u));

  const uint32_t wideSample[3] = {kRaw16, kRaw48, kRaw400Wide};
  const uint32_t narrowSample[3] = {kRaw16, kRaw48, kRaw400Narrow};
  const uint32_t badSample[3] = {0x30000000u, 0x30000000u, 0x30000000u};
  CHECK(classifyWidth(wideSample) == CounterWidth::Wide28Bit);
  CHECK(classifyWidth(narrowSample) == CounterWidth::Narrow12Bit);
  CHECK(classifyWidth(badSample) == CounterWidth::Unusable);

  // 19.2 MHz rate math over 2 ms short window (38,400 ticks):
  //   1360 units -> 44,564 MB/s (~44.6 GB/s passive cap)
  //   1984 units -> 65,011 MB/s (~65.0 GB/s full LPDDR5X peak)
  const uint32_t passiveZones[4] = {0x30000100u, 0x30000550u, 0x30000300u, 0x30000200u};
  const uint32_t peakZones[4] = {0x30000300u, 0x300007c0u, 0x30000600u, 0x30000400u};
  const uint32_t bwPassive = highestShortWindowMBps(passiveZones);
  const uint32_t bwPeak = highestShortWindowMBps(peakZones);
  CHECK(bwPassive >= 44000u && bwPassive <= 45000u);
  CHECK(bwPeak >= 64900u && bwPeak <= 65200u);
  CHECK(shortWindowAgrees(bwPeak, 60000u));
  CHECK(!shortWindowAgrees(bwPeak, 10000u));
  CHECK(rateMBps(768u, 1000u) == kUnknownMBps);  // < 0.1 ms rejected

  // Wide window average with 20-bit timer mask: 48 MiB (0x30000300) in 14800 ticks (~0.77 ms) -> ~65.3 GB/s.
  const uint32_t avgPeak = averageMBps(kRaw48, 0xfff00000u | 14800u, 38400u);
  CHECK(avgPeak >= 65000u && avgPeak <= 65500u);

  // MCCC period decode (5333 MHz LPDDR5X ~ 187.5 ps).
  CHECK(decodeMcccClockMhz(188u) == 5319u);
  CHECK(decodeMcccClockMhz(0u) == 0u && decodeMcccClockMhz(200000u) == 0u);

  // DemandPolicy scaling curve, hysteresis, thermal/screen caps, and baldur-mem-bw=0 opt-out.
  DemandPolicy pol{};
  pol.reset();
  // Idle with low BW -> rung 0.
  DemandInput in{};
  in.bwMBps = 500u;
  CHECK(pol.step(in) == 0u);

  // Moderate traffic (15 GB/s) -> mid rung (~5).
  in.bwMBps = 15000u;
  const uint32_t r15 = pol.step(in);
  CHECK(r15 >= 4u && r15 <= 6u);

  // Full 65 GB/s masked BWMON reading -> climbs immediately to top rung 9 (5333 MHz DDR / 1350 MHz LLCC)!
  in.bwMBps = bwPeak;
  CHECK(pol.step(in) == kTopRung);
  CHECK(pol.currentTarget().ddrKhz == 5333000u && pol.currentTarget().llccKhz == 1350000u);

  // Hysteresis: 4 calm samples hold top rung, 5th drops cleanly to calm peak.
  in.bwMBps = 1000u;
  for (unsigned i = 0; i < kDownPatienceSamples - 1u; ++i) CHECK(pol.step(in) == kTopRung);
  CHECK(pol.step(in) == 0u);

  // Thermal saving & screen-off caps.
  in.bwMBps = bwPeak;
  in.thermalSaving = true;
  CHECK(pol.step(in) == kThermalSavingCapRung);
  in.thermalSaving = false;
  in.displayLit = false;
  pol.reset();
  CHECK(pol.step(in) == kScreenOffCapRung);

  // Opt-out: baldur-mem-bw=0 disables all votes!
  in.displayLit = true;
  pol.setEnabled(false);
  CHECK(pol.step(in) == 0u && pol.currentTarget().ddrKhz == 0u);

  std::printf("[B3] BWMON v5 mask (0x30000300->768u, %u->%u MB/s, rung 9=5333/1350 MHz): PASS\n",
              bwPassive, bwPeak);
}

// ============================================================================
// Task B3 Part B: CPUCP SCMI QCOM Generic Extension (0x80 "MEMLAT") Wire Protocol
// ============================================================================
void testCpucpScmiMemlatWireProtocol()
{
  using namespace mem_bw::memlat;

  // Verify SM8850 CPUCP TX mailbox is NOT inside the forbidden RX range, whereas reg[0] IS guarded.
  CHECK(scmi::isForbiddenFastChannelWriteAddr(0x17620000ULL, 4u));
  CHECK(!scmi::isForbiddenFastChannelWriteAddr(scmi::sm8850::kCpucpMboxTx, 4u));

  // Verify wire struct word lengths match Linux scmi-qcom-memlat-devfreq.c exactly.
  static_assert(kEvMapWords == 7u && kNodeWords == 9u && kScalarWords == 3u && kMapWords == 13u,
                "MEMLAT wire sizes");

  struct MockCpucp {
    uint32_t shmem[scmi::sm8850::kCpucpShmemBytes / 4]{};
    uint64_t us = 0;
    uint32_t version = scmi::kQcomGenericVersion;
    int32_t injectFailAtParam = -1;
    unsigned rings = 0;
    bool commonEvSet = false;
    unsigned memGroups = 0;
    unsigned grpEvs = 0;
    unsigned monitors = 0;
    unsigned freqMaps = 0;
    uint32_t sampleMs = 0;
    uint32_t freqMethod = 99u;
    bool timerStarted = false;
    bool timerStopped = false;
    uint32_t curDdrKhz = 5333000u;
    uint32_t curLlccKhz = 1350000u;

    MockCpucp() { shmem[scmi::kChanStatus / 4] = scmi::kStatusFree; }

    static uint32_t rd(void *p, uint32_t off)
    {
      CHECK(off + 4u <= scmi::sm8850::kCpucpShmemBytes);
      return static_cast<MockCpucp *>(p)->shmem[off / 4];
    }
    static void wr(void *p, uint32_t off, uint32_t v)
    {
      CHECK(off + 4u <= scmi::sm8850::kCpucpShmemBytes);
      static_cast<MockCpucp *>(p)->shmem[off / 4] = v;
    }
    static uint64_t now(void *p) { return static_cast<MockCpucp *>(p)->us; }
    static void pause(void *p, uint32_t dt) { static_cast<MockCpucp *>(p)->us += dt; }

    static void ring(void *p)
    {
      auto *m = static_cast<MockCpucp *>(p);
      ++m->rings;
      const auto h = scmi::decodeHeader(m->shmem[scmi::kHeader / 4]);
      CHECK(h.protocol == scmi::kProtocolQcomGeneric);
      const uint32_t len = m->shmem[scmi::kLength / 4];
      const unsigned inWords = len >= 4u ? (len - 4u) / 4u : 0u;
      const uint32_t *in = &m->shmem[scmi::kPayload / 4];
      uint32_t *out = &m->shmem[scmi::kPayload / 4];
      unsigned outWords = 1u;
      out[0] = 0u;

      if (h.message == scmi::kVersion) {
        out[1] = m->version;
        outWords = 2u;
      } else {
        scmi::QcomExtHeader eh{};
        CHECK(scmi::decodeQcomExtHeader(in, inWords, eh));
        CHECK(eh.extId == 0u);
        CHECK(eh.algoLow == kAlgoLow && eh.algoHigh == kAlgoHigh);
        const uint32_t *pl = in + scmi::kQcomExtHeaderWords;
        const unsigned plWords = inWords - scmi::kQcomExtHeaderWords;

        if (m->injectFailAtParam >= 0 && int32_t(eh.paramId) == m->injectFailAtParam) {
          out[0] = uint32_t(-2);
          outWords = 1u;
        } else if (h.message == scmi::kQcomSetParam) {
          switch (eh.paramId) {
            case kSetCommonEvMap:
              CHECK(plWords == kEvMapWords && pl[0] == kNumCommonEvs && pl[1] == kHwAll);
              CHECK(pl[2] == kEvInstRetired && pl[3] == kEvCpuCycles && pl[4] == kInvalidEvIdx);
              m->commonEvSet = true;
              break;
            case kSetMemGroup:
              CHECK(plWords == kNodeWords && pl[0] == kKaanapaliCpuMask && pl[2] == 0u && pl[3] == 0u);
              ++m->memGroups;
              break;
            case kSetGrpEvMap:
              CHECK(plWords == kEvMapWords && pl[0] == kNumGrpEvs && pl[2] == kEvL2DRfill);
              ++m->grpEvs;
              break;
            case kSetMonitor:
              CHECK(plWords == kNodeWords && pl[0] != 0u);
              ++m->monitors;
              break;
            case kIpmCeil:
            case kBeStallFloor:
            case kSetMinFreq:
            case kSetMaxFreq:
              CHECK(plWords == kScalarWords);
              break;
            case kMonFreqMap:
              CHECK(plWords == kMapWords && pl[2] > 0u && pl[2] <= kMaxMapEntries);
              ++m->freqMaps;
              break;
            case kSampleMs:
              CHECK(plWords == 1u);
              m->sampleMs = pl[0];
              break;
            case kSetEffectiveFreqMethod:
              CHECK(plWords == 1u);
              m->freqMethod = pl[0];
              break;
            default:
              CHECK(false && "unexpected MEMLAT param_id");
          }
        } else if (h.message == scmi::kQcomStartActivity) {
          CHECK(eh.paramId == kStartTimer && plWords == 0u);
          m->timerStarted = true;
        } else if (h.message == scmi::kQcomStopActivity) {
          CHECK(eh.paramId == kStopTimer && plWords == 0u);
          m->timerStopped = true;
        } else if (h.message == scmi::kQcomGetParam) {
          CHECK(eh.paramId == kGetCurFreq && plWords == kScalarWords);
          const uint32_t hwType = pl[0];
          out[1] = (hwType == kHwDdr) ? m->curDdrKhz : (hwType == kHwLlcc ? m->curLlccKhz : 1u);
          outWords = 2u;
        } else {
          CHECK(false && "unexpected QCOM Generic command");
        }
      }
      m->shmem[scmi::kLength / 4] = 4u + 4u * outWords;
      m->shmem[scmi::kChanStatus / 4] = scmi::kStatusFree;
    }
  };

  // 1. Successful one-shot Kaanapali init (strictly polling OFF!).
  {
    MockCpucp cpucp;
    scmi::Channel ch{};
    ch.shmemBytes = scmi::sm8850::kCpucpShmemBytes;
    ch.io = {&cpucp, MockCpucp::rd, MockCpucp::wr, MockCpucp::ring, MockCpucp::now, MockCpucp::pause};

    InitOptions opts{};
    InitReport rep{};
    CHECK(initKaanapaliOneShot(ch, opts, rep) == 0);
    CHECK(rep.initialized && !rep.skippedByOptOut && !rep.pollingEnabled);
    CHECK(rep.protocolVersion == scmi::kQcomGenericVersion);
    CHECK(rep.groupsConfigured == 3u && rep.monitorsConfigured == 11u);
    CHECK(rep.messagesSent == 77u && cpucp.rings == 77u);
    CHECK(cpucp.commonEvSet && cpucp.memGroups == 3u && cpucp.grpEvs == 3u);
    CHECK(cpucp.monitors == 11u && cpucp.freqMaps == 11u);
    CHECK(cpucp.sampleMs == kKaanapaliSampleMs && cpucp.freqMethod == kKaanapaliFreqMethodLegacy);
    CHECK(cpucp.timerStarted && !cpucp.timerStopped);

    // On-demand readback works cleanly without periodic polling.
    uint32_t ddrKhz = 0u, llccKhz = 0u;
    CHECK(queryMonitorFreqKhz(ch, kHwDdr, 1u, ddrKhz) == 0 && ddrKhz == 5333000u);
    CHECK(queryMonitorFreqKhz(ch, kHwLlcc, 1u, llccKhz) == 0 && llccKhz == 1350000u);

    // Clean stop activity.
    CHECK(stopKaanapali(ch) == 0 && cpucp.timerStopped);
  }

  // 2. Patch 0250 enforcement: allowPolling=true is strictly rejected!
  {
    MockCpucp cpucp;
    scmi::Channel ch{};
    ch.shmemBytes = scmi::sm8850::kCpucpShmemBytes;
    ch.io = {&cpucp, MockCpucp::rd, MockCpucp::wr, MockCpucp::ring, MockCpucp::now, MockCpucp::pause};
    InitOptions badOpts{};
    badOpts.allowPolling = true;
    InitReport rep{};
    CHECK(initKaanapaliOneShot(ch, badOpts, rep) == -2);
    CHECK(!rep.initialized && !rep.pollingEnabled && cpucp.rings == 0u);
  }

  // 3. Opt-out baldur-memlat=0 skips all SCMI traffic cleanly!
  {
    MockCpucp cpucp;
    scmi::Channel ch{};
    ch.shmemBytes = scmi::sm8850::kCpucpShmemBytes;
    ch.io = {&cpucp, MockCpucp::rd, MockCpucp::wr, MockCpucp::ring, MockCpucp::now, MockCpucp::pause};
    InitOptions offOpts{};
    offOpts.enabled = false;
    InitReport rep{};
    CHECK(initKaanapaliOneShot(ch, offOpts, rep) == 0);
    CHECK(!rep.initialized && rep.skippedByOptOut && !rep.pollingEnabled && cpucp.rings == 0u);
  }

  // 4. Error propagation: unsupported version and firmware -2 error fail closed.
  {
    MockCpucp cpucp;
    cpucp.version = 0x00020000u;
    scmi::Channel ch{};
    ch.shmemBytes = scmi::sm8850::kCpucpShmemBytes;
    ch.io = {&cpucp, MockCpucp::rd, MockCpucp::wr, MockCpucp::ring, MockCpucp::now, MockCpucp::pause};
    InitReport rep{};
    CHECK(initKaanapaliOneShot(ch, InitOptions{}, rep) == -1);
    CHECK(!rep.initialized && cpucp.rings == 1u);
  }
  {
    MockCpucp cpucp;
    cpucp.injectFailAtParam = int32_t(kMonFreqMap);
    scmi::Channel ch{};
    ch.shmemBytes = scmi::sm8850::kCpucpShmemBytes;
    ch.io = {&cpucp, MockCpucp::rd, MockCpucp::wr, MockCpucp::ring, MockCpucp::now, MockCpucp::pause};
    InitReport rep{};
    CHECK(initKaanapaliOneShot(ch, InitOptions{}, rep) == -2);
    CHECK(!rep.initialized && rep.failedParamId == kMonFreqMap && !cpucp.timerStarted);
  }

  std::printf("[B3] CPUCP SCMI MEMLAT (proto 0x80, 3 groups / 11 monitors / 77 msgs, polling=OFF): PASS\n");
}

}  // namespace

int main()
{
  sched_harness::testDvfsDampeningAndOptOut();
  sched_harness::testQosIsolationAndAdaptiveInputBoost();
  sched_harness::testCrossClusterPrimeAssistAndThermalCap();
  testThermalSmoothSawtoothRecovery();
  testBwmonV5MaskingAndDemand();
  testCpucpScmiMemlatWireProtocol();
  std::printf("ALL TRACK B CPU/SCHED/THERMAL/MEM HOST TESTS PASSED.\n");
  return 0;
}
