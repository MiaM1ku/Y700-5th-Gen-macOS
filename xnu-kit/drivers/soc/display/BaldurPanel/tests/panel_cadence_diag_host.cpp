// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for BaldurPanel/PanelHealthWatch.h readback classification & opt-out
// and Sm8750Dpu/DpuCadence.h HBLANK/165Hz-vs-164Hz underrun & cadence anomaly diagnostics.
#include "../PanelHealthWatch.h"
#include "../../Sm8750Dpu/DpuCadence.h"
#include <cstdio>
#include <cstring>

using namespace baldurpanel;
using namespace sm8750dpu;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

namespace {

void testPanelWatchOptBootArgAndClassification()
{
    // Opt-out boot-arg `baldur-panel-watch-opt=0` disables enhanced classification cleanly.
    CHECK(parseWatchOptBootArg(false, 0u));
    CHECK(parseWatchOptBootArg(true, 1u));
    CHECK(!parseWatchOptBootArg(true, 0u));

    // Unverified DSI0 hook (mirrors `BaldurPanelWatchHook="dsi0-rdbk-unverified"` on tablet):
    // 3 silent probes stand down cleanly as ReadbackUnverified (never ESD fault, never restart).
    HealthWatch w{};
    watchConfigureOpt(w, true, false);
    CHECK(w.hookState == ReadbackHookState::Unverified);
    CHECK(std::strcmp(watchHookStateName(w.hookState), "dsi0-rdbk-unverified") == 0);
    uint32_t t = 1000u;
    CHECK(watchStep(w, t, true) == WatchAction::Nothing);
    CHECK(w.hookState == ReadbackHookState::Probing);
    t += kWatchSettleMs;

    for (uint32_t i = 0; i < kWatchMaxUnverifiedProbes; ++i) {
        CHECK(watchStep(w, t, true) == WatchAction::Read);
        watchHeard(w, t, false, 0u);
        t += kWatchAgainMs;
    }
    CHECK(w.alone);
    CHECK(!w.known && !w.hookVerified);
    CHECK(w.unverifiedProbes == kWatchMaxUnverifiedProbes);
    CHECK(w.esdFaults == 0u && w.restarted == 0u);
    CHECK(w.hookState == ReadbackHookState::Unverified);
    CHECK(w.faultClass == FaultClass::ReadbackUnverified);
    CHECK(watchClassifyFault(w) == FaultClass::ReadbackUnverified);
    CHECK(std::strcmp(faultClassName(w.faultClass), "readback-unverified") == 0);
    CHECK(watchStep(w, t + 60000u, true) == WatchAction::Nothing);

    // Unexpected valid DCS response byte (not 0x9c) on never-known panel marks hook Unsupported, no restart.
    HealthWatch oddPanel{};
    watchConfigureOpt(oddPanel, true, false);
    uint32_t t2 = 2000u;
    (void)watchStep(oddPanel, t2, true);
    t2 += kWatchSettleMs;
    for (uint32_t i = 0; i < kWatchBadInARow; ++i) {
        CHECK(watchStep(oddPanel, t2, true) == WatchAction::Read);
        watchHeard(oddPanel, t2, true, 0x08u);
        t2 += kWatchAgainMs;
    }
    CHECK(oddPanel.alone && oddPanel.restarted == 0u && oddPanel.esdFaults == 0u);
    CHECK(oddPanel.hookState == ReadbackHookState::Unsupported);
    CHECK(oddPanel.faultClass == FaultClass::ReadbackUnverified);
}

void testPanelWatchRealEsdVsTransientGlitchAndOptOut()
{
    HealthWatch w{};
    watchConfigureOpt(w, true, false);
    uint32_t t = 5000u;
    (void)watchStep(w, t, true);
    t += kWatchSettleMs;

    // First good 0x9c promotes hook to Verified.
    CHECK(watchStep(w, t, true) == WatchAction::Read);
    watchHeard(w, t, true, kWatchPowerModeOn);
    CHECK(w.known && w.hookVerified);
    CHECK(w.hookState == ReadbackHookState::Verified);
    CHECK(w.faultClass == FaultClass::None);
    t += kWatchEveryMs;

    // Single bad reply -> TransientGlitch -> recovers on retry -> glitches++, zero restarts/ESD.
    CHECK(watchStep(w, t, true) == WatchAction::Read);
    watchHeard(w, t, true, 0x10u);
    CHECK(w.faultClass == FaultClass::TransientGlitch);
    CHECK(watchClassifyFault(w) == FaultClass::TransientGlitch);
    t += kWatchAgainMs;
    CHECK(watchStep(w, t, true) == WatchAction::Read);
    watchHeard(w, t, true, kWatchPowerModeOn);
    CHECK(w.glitches == 1u && w.esdFaults == 0u && w.faultClass == FaultClass::None);
    t += kWatchEveryMs;

    // 3 consecutive bad probes on Verified panel -> EsdSuspected -> Restart -> recovers.
    for (uint32_t i = 0; i < kWatchBadInARow; ++i) {
        CHECK(watchStep(w, t, true) == WatchAction::Read);
        watchHeard(w, t, false, 0u);
        t += kWatchAgainMs;
    }
    CHECK(w.esdFaults == 1u);
    CHECK(w.hookState == ReadbackHookState::FaultEsd);
    CHECK(w.faultClass == FaultClass::EsdSuspected);
    CHECK(watchClassifyFault(w) == FaultClass::EsdSuspected);
    CHECK(watchStep(w, t, true) == WatchAction::Restart);
    watchRestarted(w, t);
    t += kWatchAgainMs;
    CHECK(watchStep(w, t, true) == WatchAction::Read);
    watchHeard(w, t, true, kWatchPowerModeOn);
    CHECK(w.helped == 1u && w.hookState == ReadbackHookState::Verified && w.faultClass == FaultClass::None);

    // Exhaust restart budget on verified panel -> RestartBudgetExhausted.
    t += kWatchEveryMs;
    for (uint32_t r = 0; r < kWatchRestarts; ++r) {
        for (uint32_t i = 0; i < kWatchBadInARow; ++i) {
            CHECK(watchStep(w, t, true) == WatchAction::Read);
            watchHeard(w, t, false, 0u);
            t += kWatchAgainMs;
        }
        CHECK(watchStep(w, t, true) == WatchAction::Restart);
        watchRestarted(w, t);
        t += kWatchAgainMs;
    }
    for (uint32_t i = 0; i < kWatchBadInARow; ++i) {
        CHECK(watchStep(w, t, true) == WatchAction::Read);
        watchHeard(w, t, false, 0u);
        t += kWatchAgainMs;
    }
    CHECK(w.alone && w.faultClass == FaultClass::RestartBudgetExhausted);
    CHECK(watchClassifyFault(w) == FaultClass::RestartBudgetExhausted);

    // Unlit clears fault state while preserving hookVerified for next wake.
    CHECK(watchStep(w, t + 1000u, false) == WatchAction::Nothing);
    CHECK(!w.alone && w.hookVerified && w.hookState == ReadbackHookState::Verified && w.faultClass == FaultClass::None);

    // Opt-out (`baldur-panel-watch-opt=0`): legacy watch behavior without enhanced fault counters.
    HealthWatch legacy{};
    watchConfigureOpt(legacy, false, false);
    CHECK(legacy.hookState == ReadbackHookState::Disabled);
    uint32_t tl = 1000u;
    (void)watchStep(legacy, tl, true);
    tl += kWatchSettleMs;
    for (uint32_t i = 0; i < kWatchBadInARow; ++i) {
        CHECK(watchStep(legacy, tl, true) == WatchAction::Read);
        watchHeard(legacy, tl, false, 0u);
        tl += kWatchAgainMs;
    }
    CHECK(legacy.alone && legacy.unverifiedProbes == 0u && legacy.esdFaults == 0u);
    CHECK(legacy.hookState == ReadbackHookState::Disabled);
    CHECK(watchClassifyFault(legacy) == FaultClass::None);
}

void testDpuTimingClassification165Vs164Vs144()
{
    // Vendor 165 Hz with tight HBLANK (< 120 px / < 6% of 1904) -> TightHblank165Hz.
    const PanelTimingSpec vendor165{1904u, 1984u, 3040u, 3100u, 165u, 1015000u};
    CHECK(hblankPixels(vendor165) == 80u);
    CHECK(hblankPermille(vendor165) == 42u);
    CHECK(classifyPanelTiming(vendor165) == RefreshTimingClass::TightHblank165Hz);
    CHECK(std::strcmp(refreshTimingClassName(classifyPanelTiming(vendor165)), "tight-hblank-165hz") == 0);
    CHECK(targetFramePeriodUs(165u) == kPeriod165HzUs);

    // 164 Hz using 120 Hz horizontal blanking (>= 160 px HBLANK) -> Safe164Hz.
    const PanelTimingSpec safe164{1904u, 2064u, 3040u, 3100u, 164u, 1049000u};
    CHECK(hblankPixels(safe164) == 160u);
    CHECK(hblankPermille(safe164) == 84u);
    CHECK(classifyPanelTiming(safe164) == RefreshTimingClass::Safe164Hz);
    CHECK(targetFramePeriodUs(164u) == kPeriod164HzUs);

    // 144 Hz using 164 Hz horizontal timing + longer VFP -> Safe144Hz.
    const PanelTimingSpec safe144{1904u, 2064u, 3040u, 3530u, 144u, 1049000u};
    CHECK(classifyPanelTiming(safe144) == RefreshTimingClass::Safe144Hz);
    CHECK(targetFramePeriodUs(144u) == kPeriod144HzUs);

    // 120 Hz standard -> SafeStandard.
    const PanelTimingSpec safe120{1904u, 2064u, 3040u, 3100u, 120u, 767000u};
    CHECK(classifyPanelTiming(safe120) == RefreshTimingClass::SafeStandard);
    CHECK(targetFramePeriodUs(120u) == kPeriod120HzUs);

    // Non-165Hz tight HBLANK -> UnderrunProne; malformed timing -> Unknown.
    const PanelTimingSpec tight120{1904u, 1960u, 3040u, 3100u, 120u, 729000u};
    CHECK(classifyPanelTiming(tight120) == RefreshTimingClass::UnderrunProne);
    const PanelTimingSpec bad{1904u, 1904u, 3040u, 3100u, 120u, 0u};
    CHECK(classifyPanelTiming(bad) == RefreshTimingClass::Unknown);
}

void testCadenceAnomalyTrackerAndFallbackRecommendation()
{
    // 1. Vendor 165 Hz tight HBLANK with repeated underruns -> recommends 164 Hz fallback.
    const PanelTimingSpec vendor165{1904u, 1984u, 3040u, 3100u, 165u, 1015000u};
    CadenceAnomalyTracker tr{};
    tr.configure(vendor165);
    CHECK(tr.timingClass == RefreshTimingClass::TightHblank165Hz);
    CHECK(tr.targetPeriodUs == kPeriod165HzUs);
    CHECK(!tr.recommend164HzFallback());

    // Record 2 clean flips, 1 idle gap (ignored for jitter), and 3 underruns (2 consecutive).
    tr.recordFrame(6050u, true, 0u);
    tr.recordFrame(6100u, true, 0u);
    tr.recordFrame(250000u, true, 0u);   // idle gap
    tr.recordFrame(6061u, true, 1u << 26);
    tr.recordFrame(12122u, true, 1u << 26); // missed deadline + consecutive underrun
    CHECK(tr.idleGaps == 1u);
    CHECK(tr.underrunEvents == 2u);
    CHECK(tr.hblankUnderrunSuspects == 2u);
    CHECK(tr.maxConsecutiveUnderruns == 2u);
    CHECK(tr.missedDeadlines == 1u);
    CHECK(tr.recommend164HzFallback());

    // 2. Simulate tablet_logs NativeGopDisplay CPU-copy fallback (18-23 ms copies, 0 flips).
    const PanelTimingSpec safe164{1904u, 2064u, 3040u, 3100u, 164u, 1049000u};
    tr.reset();
    tr.configure(safe164);
    for (int i = 0; i < 10; ++i) {
        tr.recordFrame(20500u, false, 0u);
    }
    CHECK(tr.framesTotal == 10u && tr.framesFlipped == 0u && tr.framesCopied == 10u);
    CHECK(tr.copyFallbackPct() == 100u);
    CHECK(tr.severeStalls == 10u && tr.missedDeadlines == 10u && tr.jitterAnomalies == 10u);
    CHECK(!tr.recommend164HzFallback());  // 164 Hz is already safe horizontal timing

    // 3. Opt-out mode disables anomaly classification and fallback recommendation cleanly.
    tr.reset();
    tr.configure(vendor165, 0u, false);
    tr.recordFrame(22000u, false, 1u << 26);
    tr.recordFrame(22000u, false, 1u << 26);
    tr.recordFrame(22000u, false, 1u << 26);
    CHECK(tr.framesTotal == 3u && tr.underrunEvents == 3u);
    CHECK(tr.jitterAnomalies == 0u && tr.severeStalls == 0u && tr.hblankUnderrunSuspects == 0u);
    CHECK(!tr.recommend164HzFallback());
}

}  // namespace

int main()
{
    testPanelWatchOptBootArgAndClassification();
    testPanelWatchRealEsdVsTransientGlitchAndOptOut();
    testDpuTimingClassification165Vs164Vs144();
    testCadenceAnomalyTrackerAndFallbackRecommendation();
    if (failures) {
        std::printf("panel_cadence_diag_host: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("panel_cadence_diag_host: PASS\n");
    return 0;
}
