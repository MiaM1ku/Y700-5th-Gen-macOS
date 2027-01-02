// SPDX-License-Identifier: BSD-2-Clause-Patent
// Runtime Wi-Fi sleep power policy for Sm8750Wifi:
//   - Policy 0 (KeepOn): keep radio alive during system sleep (AC push notifications).
//   - Policy 1 (PowerOffPermanent): legacy power-off without restart.
//   - Policy 2 (PowerOffAndRejoin): power down PCIe0 + WCN7860 on sleep and rejoin on wake.
//   - Policy 3 (AutoByPowerSource): KeepOn (0) when on AC power, PowerOffAndRejoin (2) on battery.
#pragma once
#include <stdint.h>

namespace sm8750wifi {

enum class SleepOffPolicy : uint32_t {
    KeepOn = 0,
    PowerOffPermanent = 1,
    PowerOffAndRejoin = 2,
    AutoByPowerSource = 3,
};

constexpr uint32_t resolveSleepOffMode(uint32_t policy, uint32_t bootSleepOff,
                                       bool externalPower, bool canRestart)
{
    uint32_t mode = bootSleepOff;
    switch (policy) {
        case uint32_t(SleepOffPolicy::KeepOn):
            mode = 0u;
            break;
        case uint32_t(SleepOffPolicy::PowerOffPermanent):
            mode = 1u;
            break;
        case uint32_t(SleepOffPolicy::PowerOffAndRejoin):
            mode = 2u;
            break;
        case uint32_t(SleepOffPolicy::AutoByPowerSource):
            mode = externalPower ? 0u : 2u;
            break;
        default:
            mode = bootSleepOff;
            break;
    }
    if (mode == 2u && !canRestart)
        mode = 1u;
    return mode;
}

} // namespace sm8750wifi
