// SPDX-License-Identifier: BSD-2-Clause-Patent
// The power key as a screen switch (baldur-buttons-sleep=0): one press turns the screen off, one press turns it on, as on Android.
// Dark is either this switch's own doing (backlight off, touch muted) or WindowServer's (its display power, NativeGopDisplay's
// "sm8750-display-power"), so a press on a dark screen always lights it, whoever darkened it.
//   screen lit    a press released before the long press turns it off
//   screen dark   the press turns it on at once, when the key goes down, and its release does nothing
// WindowServer powering its display on (a mouse, a keyboard, a notification) ends this switch's off as well: without that the
// panel would be lit with the touch still muted and the next press would appear to do nothing.
// WindowServer follows a press late (baldur-osk asks it to), so quick presses see its previous answer: a screen just turned on
// counts as lit although WindowServer still says off, and a power-on that arrives within kSettleMs of turning the screen off
// belongs to the press before: the screen is turned off again.
// Portable (no kernel headers): BaldurButtons.cpp drives it from its poll thread, tests/buttons_host.cpp tests it.
#ifndef BALDUR_BUTTONS_SCREEN_KEY_H
#define BALDUR_BUTTONS_SCREEN_KEY_H
#include <stdint.h>

namespace baldurbuttons {

constexpr uint64_t kSettleMs = 1500;
// If WindowServer has not brought display power back to 1 within this window after a wake press,
// clear lit_ so the next press retries waking instead of mistakenly turning the screen off.
constexpr uint64_t kWakeAckTimeoutMs = 1200;

enum class ScreenStep { none, turnOff, turnOn };

class ScreenKey {
 public:
  // display: WindowServer's display power, 1 on, 0 off, negative unknown. Every sample, before press and release.
  ScreenStep display(int state, uint64_t ms)
  {
    const bool woke = display_ == 0 && state == 1;
    if (state != display_) {
      lit_ = false;
      litAt_ = 0;
    } else if (state == 0 && lit_ && ms >= litAt_ && (ms - litAt_ >= kWakeAckTimeoutMs)) {
      lit_ = false;
      litAt_ = 0;
    }
    display_ = state;
    if (!woke || !off_) return ScreenStep::none;
    if (offAt_ && ms >= offAt_ && (ms - offAt_ < kSettleMs)) return ScreenStep::turnOff;
    off_ = false;
    offAt_ = 0;
    return ScreenStep::turnOn;
  }
  ScreenStep press(uint64_t ms = 0)
  {
    used_ = off_ || (display_ == 0 && !lit_);
    if (!used_) return ScreenStep::none;
    wakeHost_ = (display_ == 0);
    off_ = false;
    offAt_ = 0;
    lit_ = true;
    litAt_ = ms;
    return ScreenStep::turnOn;
  }
  // longPress: macOS already has the press (its power dialog), so the screen stays as it is.
  ScreenStep release(bool longPress, uint64_t ms)
  {
    const bool used = used_;
    used_ = false;
    if (used || longPress) return ScreenStep::none;
    off_ = true;
    lit_ = false;
    litAt_ = 0;
    wakeHost_ = false;
    offAt_ = ms;
    return ScreenStep::turnOff;
  }
  // After a system sleep: the tablet was woken to be used. True when this switch had the screen off.
  bool wake()
  {
    const bool was = off_;
    off_ = used_ = lit_ = wakeHost_ = false;
    offAt_ = litAt_ = 0;
    display_ = -1;
    return was;
  }
  bool consumeHostWake()
  {
    const bool need = wakeHost_;
    wakeHost_ = false;
    return need;
  }
  bool off() const { return off_; }

 private:
  bool off_ = false, used_ = false, lit_ = false, wakeHost_ = false;
  uint64_t offAt_ = 0, litAt_ = 0;
  int display_ = -1;
};

}  // namespace baldurbuttons
#endif
