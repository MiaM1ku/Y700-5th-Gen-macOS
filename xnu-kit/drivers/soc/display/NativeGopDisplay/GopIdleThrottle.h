// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable idle VBL throttling policy for NativeGopDisplay.
// On non-LTPO IPS LCD panels (e.g. baldur TB-323FU), the physical scanout stays at a safe panel rate
// (such as 60 Hz) while software VBL wakeups and refresh copies throttle down to 1 Hz when the screen
// is static and no media playback is active. Any new frame swap or media activity restores full rate
// with zero latency.
#pragma once
#include <stdint.h>

namespace goprefresh {

constexpr uint64_t kDefaultIdleThrottleThresholdNs = 3000000000ull; // 3 s static screen
constexpr uint32_t kMaxIdleVblHz = 60u;

struct IdleThrottleInput {
    uint32_t panelHz = 60u;
    uint32_t idleVblHz = 0u;        // 0 = disabled; 1..60 = throttled idle VBL cadence (e.g. 1 Hz)
    bool mediaActive = false;       // true while any audio/video playback is active
    bool hasPendingWork = false;    // true if a swap/refresh copy is queued or in-flight
    uint64_t nowNs = 0u;
    uint64_t lastSwapNs = 0u;
    uint64_t thresholdNs = kDefaultIdleThrottleThresholdNs;
};

struct IdleThrottleResult {
    uint32_t effectiveHz = 60u;
    bool throttled = false;
};

constexpr uint32_t sanitizeIdleVblHz(uint32_t hz)
{
    if (hz == 0u)
        return 0u;
    return hz > kMaxIdleVblHz ? kMaxIdleVblHz : hz;
}

constexpr IdleThrottleResult evaluateIdleThrottle(const IdleThrottleInput &in)
{
    const uint32_t panelHz = in.panelHz ? in.panelHz : 60u;
    const uint32_t target = sanitizeIdleVblHz(in.idleVblHz);
    if (!target || target >= panelHz || in.mediaActive || in.hasPendingWork)
        return {panelHz, false};
    if (in.nowNs < in.lastSwapNs)
        return {panelHz, false};
    const uint64_t quietNs = in.nowNs - in.lastSwapNs;
    if (quietNs < in.thresholdNs)
        return {panelHz, false};
    return {target, true};
}

} // namespace goprefresh
