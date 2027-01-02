// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for NativeGopDisplay idle 1 Hz VBL throttling (GopIdleThrottle.h)
// and media-aware refresh drop policy (hz_policy.h).
#include <cassert>
#include <cstdio>

#include "GopIdleThrottle.h"
#include "hz_policy.h"

static void testKernelIdleThrottle()
{
    using namespace goprefresh;
    constexpr uint64_t kSec = 1000000000ull;

    // Disabled (idleVblHz == 0) never throttles.
    auto r = evaluateIdleThrottle({60u, 0u, false, false, 10 * kSec, 0u});
    assert(!r.throttled && r.effectiveHz == 60u);

    // Static screen past 3s threshold, no media, no pending work -> throttles to 1 Hz.
    r = evaluateIdleThrottle({60u, 1u, false, false, 10 * kSec, 5 * kSec});
    assert(r.throttled && r.effectiveHz == 1u);

    // Active media playback blocks throttling immediately.
    r = evaluateIdleThrottle({60u, 1u, true, false, 10 * kSec, 0u});
    assert(!r.throttled && r.effectiveHz == 60u);

    // Pending frame swap wakes immediately with zero latency.
    r = evaluateIdleThrottle({60u, 1u, false, true, 10 * kSec, 0u});
    assert(!r.throttled && r.effectiveHz == 60u);

    // Recent frame swap (< 3s) stays at full panel rate.
    r = evaluateIdleThrottle({120u, 1u, false, false, 7 * kSec, 5 * kSec});
    assert(!r.throttled && r.effectiveHz == 120u);

    // Clock backward jump does not underflow.
    r = evaluateIdleThrottle({60u, 1u, false, false, 2 * kSec, 5 * kSec});
    assert(!r.throttled && r.effectiveHz == 60u);

    // Clamping > 60 Hz caps safely at 60 Hz.
    assert(sanitizeIdleVblHz(120u) == 60u);
    assert(sanitizeIdleVblHz(1u) == 1u);
}

static void testMediaAwareHzPolicy()
{
    BaldurHzPolicyConfig cfg;
    baldurHzPolicyDefaults(&cfg);
    assert(cfg.idleHzEnable && cfg.idleHz == 60 && cfg.idleVblHz == 1 && cfg.idleOnAc);

    // Idle > 5s with NO media playing -> 60 Hz panel + 1 Hz kernel VBL throttle.
    BaldurHzInput in = {true, false, false, false, 8.0, false};
    BaldurHzDecision d = baldurHzPolicyDecide(&cfg, &in);
    assert(d.targetHz == 60 && d.isIdleDropped && d.kernelIdleVblHz == 1 && !d.kernelMediaActive);

    // Idle > 5s WITH media playing -> stays at full AC 165 Hz and disables 1 Hz VBL throttle.
    in.mediaActive = true;
    d = baldurHzPolicyDecide(&cfg, &in);
    assert(d.targetHz == 165 && !d.isIdleDropped && d.kernelIdleVblHz == 0 && d.kernelMediaActive);

    // User input (hidIdleSec = 0.2s) -> restores full rate immediately.
    in.mediaActive = false;
    in.hidIdleSec = 0.2;
    d = baldurHzPolicyDecide(&cfg, &in);
    assert(d.targetHz == 165 && !d.isIdleDropped && d.kernelIdleVblHz == 0);
}

int main()
{
    testKernelIdleThrottle();
    testMediaAwareHzPolicy();
    std::printf("idle_throttle_host: all passed\n");
    return 0;
}
