// SPDX-License-Identifier: BSD-2-Clause-Patent
// Compile from the repository root with -Itools/baldur-osk and
// -Ixnu-kit/drivers/board/baldur/input/BaldurButtons.
#include "ScreenKey.h"
#include "BaldurOskCore.h"
#include <cassert>
#include <cstdio>

using namespace baldurbuttons;

// Sweep every millisecond of the OSK's 150 ms poll interval. The display
// server stays awake. Key-down at +60 and release at +120 can both fall
// between samples. Simulate the window callback after the lock request.
static void rapidWake(unsigned phase, unsigned drawMs)
{
    ScreenKey screen;
    screen.display(1, 0);
    screen.followLock(true);
    BaldurPowerKeyState key{};
    unsigned locks = 0, wakes = 0;
    bool off = false, ready = false;
    auto poll = [&](unsigned count) {
        const auto sample = screen.sample(count);
        const auto action = baldur_power_key_sample(&key, sample.presses, sample.requestedOff, off,
                                                    sample.offSerial, sample.pendingOn);
        if (action == kBaldurPowerKeyTurnOff || action == kBaldurPowerKeyLockAndWake) ++locks;
        if (action != kBaldurPowerKeyNone) off = action == kBaldurPowerKeyTurnOff;
    };
    poll(10);
    assert(screen.press() == ScreenStep::none);
    assert(screen.release(false, 100) == ScreenStep::turnOff);
    for (unsigned ms = 0; ms <= phase + drawMs + 300; ++ms) {
        auto step = screen.display(1, 100 + ms);
        if (ms == 60) {
            assert(step == ScreenStep::none);
            step = screen.press();
        }
        if (ms == 120) assert(screen.release(false, 220) == ScreenStep::none);
        if (step == ScreenStep::turnOn) {
            assert(locks == 1 && ready && ms >= 60);
            ++wakes;
        }
        if (ms % 150 == phase) poll(ms >= 120 ? 12 : 11);
        if (ms == phase + drawMs) {
            assert(locks == 1);
            ready = screen.lockReady(screen.lockRequest());
        }
    }
    assert(ready && locks == 1 && wakes == 1 && !off && !screen.off());
}

int main()
{
    for (unsigned phase = 0; phase < 150; ++phase) {
        rapidWake(phase, 32);
        rapidWake(phase, 200);  // The next poll can precede the frame callback.
    }
    std::puts("power_wake_test: 150 poll phases x 2 draw delays passed");
}
