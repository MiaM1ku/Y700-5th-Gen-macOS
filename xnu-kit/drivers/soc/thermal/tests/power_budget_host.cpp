// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for PowerBudgetGovernor.h (AC 20W unlimited, Battery <=7W, Battery LPM <=5W).
#include <cassert>
#include <cstdio>

#include "PowerBudgetGovernor.h"

static void testAcUnlimited20W()
{
    using namespace sm8750thermal::powerbudget;
    Governor gov;
    auto d = gov.update({Mode::AcUnlimited20W, 0u, 18500u, 0u});
    assert(d.cpu0CapKhz == 0u && d.cpu1CapKhz == 0u && d.gpuCapKhz == 0u);
    assert(d.activeBudgetMw == 20000u && d.step == 0u);

    // Explicit user GPU cap still respected on AC when non-zero.
    d = gov.update({Mode::AcUnlimited20W, 0u, 19500u, 902000u});
    assert(d.gpuCapKhz == 902000u);
}

static void testBatteryNormal7WClosedLoop()
{
    using namespace sm8750thermal::powerbudget;
    Governor gov;

    // Initial entry applies base <= 7W CPU/GPU ceilings.
    auto d = gov.update({Mode::BatNormal7W, 0u, 6200u, 0u});
    assert(d.activeBudgetMw == 7000u && d.step == 0u);
    assert(d.cpu0CapKhz == kBatNormalLadder[0].cpu0Khz);
    assert(d.cpu1CapKhz == kBatNormalLadder[0].cpu1Khz);
    assert(d.gpuCapKhz == kBatNormalLadder[0].gpuKhz);

    // 1st overrun tick does not step yet (debounce = 2 ticks).
    d = gov.update({Mode::BatNormal7W, 0u, 7600u, 0u});
    assert(d.step == 0u);
    // 2nd consecutive overrun tick steps down to step 1.
    d = gov.update({Mode::BatNormal7W, 0u, 7800u, 0u});
    assert(d.step == 1u && d.gpuCapKhz == kBatNormalLadder[1].gpuKhz);

    // Stay in hysteresis band (6300..7000 mW): no oscillation.
    for (int i = 0; i < 5; ++i) {
        d = gov.update({Mode::BatNormal7W, 0u, 6600u, 0u});
        assert(d.step == 1u);
    }

    // Drop below 88% recovery threshold (< 6160 mW) for 3 ticks -> recovers to step 0.
    d = gov.update({Mode::BatNormal7W, 0u, 5500u, 0u});
    assert(d.step == 1u);
    d = gov.update({Mode::BatNormal7W, 0u, 5500u, 0u});
    assert(d.step == 1u);
    d = gov.update({Mode::BatNormal7W, 0u, 5500u, 0u});
    assert(d.step == 0u);
}

static void testBatteryLpm5WFloorAndModeSwitch()
{
    using namespace sm8750thermal::powerbudget;
    Governor gov;

    auto d = gov.update({Mode::BatLpm5W, 0u, 4500u, 0u});
    assert(d.activeBudgetMw == 5000u && d.step == 0u);
    assert(d.cpu0CapKhz == kBatLpmLadder[0].cpu0Khz && d.gpuCapKhz == kBatLpmLadder[0].gpuKhz);

    // Sustained overrun drives down to absolute OPP floor (step 3) without exceeding array bounds.
    for (int i = 0; i < 10; ++i) {
        d = gov.update({Mode::BatLpm5W, 0u, 5800u, 0u});
    }
    assert(d.step == kBatLpmSteps - 1u);
    assert(d.cpu0CapKhz == 384000u && d.cpu1CapKhz == 768000u && d.gpuCapKhz == 160000u);

    // Plugging AC immediately clears all ceilings and resets step.
    d = gov.update({Mode::AcUnlimited20W, 0u, 15000u, 0u});
    assert(d.step == 0u && d.cpu0CapKhz == 0u && d.cpu1CapKhz == 0u && d.gpuCapKhz == 0u);
}

int main()
{
    testAcUnlimited20W();
    testBatteryNormal7WClosedLoop();
    testBatteryLpm5WFloorAndModeSwitch();
    std::printf("power_budget_host: all passed\n");
    return 0;
}
