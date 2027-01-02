// SPDX-License-Identifier: BSD-2-Clause-Patent
// The power key as a screen switch (baldur-buttons-sleep=0): one press turns the screen off, one press turns it on, as on Android.
// Dark is either this switch's own doing (backlight off, touch muted) or WindowServer's (its display power, NativeGopDisplay's
// "sm8750-display-power"), so a press on a dark screen always lights it, whoever darkened it.
//   screen lit    a press released before the long press turns it off
//   screen dark   key-down requests light. A registered lock must be drawn first.
// WindowServer powering its display on (a mouse, a keyboard, a notification) ends this switch's off as well: without that the
// panel would be lit with the touch still muted and the next press would appear to do nothing.
// WindowServer follows a press late (baldur-osk asks it to), so quick presses see its previous answer: a screen just turned on
// counts as lit although WindowServer still says off, and a power-on that arrives within kSettleMs of turning the screen off
// belongs to the press before: the screen is turned off again.
// Portable (no kernel headers): BaldurButtons.cpp drives it from its poll thread, tests/buttons_host.cpp tests it.
#ifndef BALDUR_BUTTONS_SCREEN_KEY_H
#define BALDUR_BUTTONS_SCREEN_KEY_H
#include "BaldurScreenSample.h"

namespace baldurbuttons {

constexpr uint64_t kSettleMs = 1500;

enum class ScreenStep { none, turnOff, turnOn };

class ScreenKey {
 public:
  // display: WindowServer's display power, 1 on, 0 off, negative unknown. Every sample, before press and release.
  ScreenStep display(int state, uint64_t ms)
  {
    const bool woke = display_ == 0 && state == 1;
    if (state != display_) lit_ = false;
    display_ = state;
    // A sleeping WindowServer stops display links. Let it wake its panel,
    // never light the old scanout ourselves while its display is asleep.
    if (state == 0) request_ = 0;
    if (pendingOn_) return requestOn();
    if (!woke || !off_) return ScreenStep::none;
    if (ms - offAt_ < kSettleMs) return ScreenStep::turnOff;
    off_ = false;
    return ScreenStep::turnOn;
  }
  ScreenStep press()
  {
    used_ = !pendingOn_ && (off_ || (display_ == 0 && !lit_));
    return used_ ? requestOn() : ScreenStep::none;
  }
  // longPress: macOS already has the press (its power dialog), so the screen stays as it is.
  ScreenStep release(bool longPress, uint64_t ms)
  {
    const bool used = used_;
    used_ = false;
    if (used || longPress) return ScreenStep::none;
    off_ = true;
    pendingOn_ = false;
    offAt_ = ms;
    if (++offSerial_ == 0) ++offSerial_;
    request_ = followsLock_ && display_ != 0 ? offSerial_ : 0;
    return ScreenStep::turnOff;
  }
  // After a system sleep: the tablet was woken to be used. True when this switch had the screen off.
  bool wake()
  {
    const bool was = off_;
    off_ = used_ = lit_ = false;
    display_ = -1;
    request_ = 0;
    pendingOn_ = false;
    return was;
  }
  void followLock(bool enabled) { followsLock_ = enabled; if (!enabled) request_ = 0; }
  bool lockReady(uint32_t serial)
  {
    if (!serial || serial != request_) return false;
    request_ = 0;
    return true;
  }
  ScreenStep externalWake() { return off_ || display_ == 0 ? requestOn() : ScreenStep::none; }
  uint32_t lockRequest() const { return request_; }
  BaldurScreenSample sample(uint32_t presses) const
  {
    return {presses, offSerial_, off_ && !pendingOn_, request_, pendingOn_};
  }
  bool canLight(int display) const { return !followsLock_ || display != 0; }
  bool pendingOn() const { return pendingOn_; }
  bool off() const { return off_; }

 private:
  ScreenStep requestOn()
  {
    pendingOn_ = request_ || !canLight(display_);
    if (pendingOn_) return ScreenStep::none;
    off_ = false;
    lit_ = true;
    return ScreenStep::turnOn;
  }
  bool off_ = false, used_ = false, lit_ = false, followsLock_ = false, pendingOn_ = false;
  uint32_t request_ = 0, offSerial_ = 0;
  uint64_t offAt_ = 0;
  int display_ = -1;
};

}  // namespace baldurbuttons
#endif
