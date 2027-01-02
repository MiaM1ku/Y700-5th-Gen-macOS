// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for Sm8750Wifi runtime sleepoff policy (WifiSleepPolicy.h).
#include <cassert>
#include <cstdio>

#include "WifiSleepPolicy.h"

int main()
{
    using namespace sm8750wifi;
    // Policy 3 (AutoByPowerSource): AC keeps Wi-Fi alive (0), Battery powers off+rejoin (2).
    assert(resolveSleepOffMode(3u, 2u, true, true) == 0u);
    assert(resolveSleepOffMode(3u, 2u, false, true) == 2u);
    // Without restart support, mode 2 degrades safely to mode 1.
    assert(resolveSleepOffMode(3u, 2u, false, false) == 1u);
    // Explicit overrides (0, 1, 2) ignore power source.
    assert(resolveSleepOffMode(0u, 2u, false, true) == 0u);
    assert(resolveSleepOffMode(2u, 0u, true, true) == 2u);
    assert(resolveSleepOffMode(1u, 0u, true, true) == 1u);
    // Unknown policy falls back to bootSleepOff.
    assert(resolveSleepOffMode(99u, 2u, true, true) == 2u);
    std::printf("wifi_sleep_policy_host: all passed\n");
    return 0;
}
