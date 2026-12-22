// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

// Policy for automatically showing macOS's Accessibility Keyboard when neither
// the magnetic cover nor an external physical keyboard is attached.
enum BaldurOskAction {
    BALDUR_OSK_NONE = 0,
    BALDUR_OSK_SHOW = 1,
    BALDUR_OSK_HIDE = 2,
};

typedef struct {
    bool initialized;
    bool coverAttached;
    unsigned externalCount;
    bool lastHasKeyboard;
} BaldurOskPolicy;

typedef struct {
    enum BaldurOskAction action;
    bool hasKeyboard;
    const char *reason;
} BaldurOskDecision;

static inline void baldur_osk_init(BaldurOskPolicy *p) {
    memset(p, 0, sizeof(*p));
}

static inline bool baldur_osk_streq(const char *a, const char *b) {
    return a && b && strcmp(a, b) == 0;
}

// USB HID Usage Tables 1.4: Generic Desktop Page (0x01), Keyboard (0x06).
#define BALDUR_OSK_HID_PAGE_GENERIC_DESKTOP 0x01u
#define BALDUR_OSK_HID_USAGE_GD_KEYBOARD 0x06u

// Classify an IOHIDDevice as an external physical keyboard. The tablet's own HID services publish Built-In
// (the pogo cover's keyboard is tracked through BaldurKeyboard's baldur-keyboard-attached instead), software
// keyboards must not hide the on-screen keyboard, and composite non-keyboard HID devices (such as BLE
// styluses, mice, gamepads, or consumer remotes whose PrimaryUsage is not Generic Desktop / Keyboard) must
// not suppress OSK merely because they expose a secondary keyboard shortcut collection in DeviceUsagePairs.
static inline bool baldur_osk_is_external_keyboard(bool builtIn,
                                                  uint32_t vendorId,
                                                  uint32_t productId,
                                                  const char *transport,
                                                  uint32_t primaryUsagePage,
                                                  uint32_t primaryUsage) {
    if (builtIn) return false;
    if (primaryUsagePage != BALDUR_OSK_HID_PAGE_GENERIC_DESKTOP ||
        primaryUsage != BALDUR_OSK_HID_USAGE_GD_KEYBOARD) {
        return false;
    }
    // The same cover paired over Bluetooth uses a non-Serial transport and counts.
    if (vendorId == 0x22d9u && productId == 0x3869u && baldur_osk_streq(transport, "Serial")) return false;
    return !baldur_osk_streq(transport, "Virtual");
}

static inline BaldurOskDecision baldur_osk_evaluate(BaldurOskPolicy *p,
                                                  bool coverAttached,
                                                  unsigned externalCount,
                                                  bool oskEnabled,
                                                  bool switchControlActive) {
    p->coverAttached = coverAttached;
    p->externalCount = externalCount;
    const bool hasKeyboard = coverAttached || externalCount > 0;
    BaldurOskDecision out = {BALDUR_OSK_NONE, hasKeyboard, "unchanged"};
    const bool wasInit = p->initialized;
    const bool changed = !wasInit || (hasKeyboard != p->lastHasKeyboard);
    p->initialized = true;
    p->lastHasKeyboard = hasKeyboard;
    if (!changed) return out;

    // Never interfere when Switch Control is active.
    if (switchControlActive) {
        out.reason = "switch-control-active";
        return out;
    }

    if (!hasKeyboard) {
        if (oskEnabled) {
            out.reason = wasInit ? "already-shown" : "startup-already-shown";
            return out;
        }
        out.action = BALDUR_OSK_SHOW;
        out.reason = wasInit ? "keyboard-removed" : "startup-no-keyboard";
        return out;
    }

    if (!oskEnabled) {
        out.reason = wasInit ? "already-hidden" : "startup-already-hidden";
        return out;
    }
    out.action = BALDUR_OSK_HIDE;
    out.reason = wasInit ? "keyboard-present" : "startup-keyboard-present";
    return out;
}

#ifdef __cplusplus
}
#endif
