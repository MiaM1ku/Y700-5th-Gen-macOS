// SPDX-License-Identifier: BSD-2-Clause-Patent
// BaldurOskCore.h: Portable C99 logic for Lenovo Legion Tab Y700 5th Gen (TB-323FU / baldur)
// Liquid Glass Control Center, Touch Lock Screen, Dynamic Volume Keys, External Physical
// Keyboard Auto-Hide, and Refresh-Preserving HiDPI Mode Selection.
//
// Zero Apple framework dependencies so host unit tests run directly under ASan+UBSan.
#pragma once

#include <ctype.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

// -----------------------------------------------------------------------------
// 1. String & Secure Memory Utilities
// -----------------------------------------------------------------------------
static inline void baldur_secure_zero(void *ptr, size_t len) {
    if (!ptr || len == 0) return;
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    while (len--) *p++ = 0u;
}

static inline bool baldur_ct_equal(const uint8_t *a, const uint8_t *b, size_t len) {
    if (!a || !b) return false;
    uint8_t diff = 0u;
    for (size_t i = 0; i < len; ++i) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0u;
}

static inline bool baldur_str_eq_ci(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

static inline bool baldur_str_contains_ci(const char *haystack, const char *needle) {
    if (!haystack || !needle || !*needle) return false;
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; ++p) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            ++i;
        }
        if (i == nlen) return true;
    }
    return false;
}

// -----------------------------------------------------------------------------
// 2. Physical External Keyboard Classification (USB & Bluetooth)
//    Excludes BaldurVirtualKbdHID (0x0627:0x0001), BaldurVkbdCtrlHID (0x1af4:0x4b42),
//    BaldurButtonsHID (0x1af4:0x5042), BLE styluses, and composite gaming-mouse
//    macro keyboard endpoints. Does NOT reject Built-In=Yes on USB because
//    Sm8750UsbHostStackA2 marks external USB devices Built-In=Yes.
// -----------------------------------------------------------------------------
enum {
    kBaldurHidPageGenericDesktop = 0x01u,
    kBaldurHidPageKeyboard       = 0x07u,
    kBaldurHidPageLEDs           = 0x08u,
    kBaldurHidUsageMouse         = 0x02u,
    kBaldurHidUsageKeyboard      = 0x06u,
};

typedef struct {
    uint32_t vendorId;
    uint32_t productId;
    uint32_t primaryUsagePage;
    uint32_t primaryUsage;
    int bootProtocol;                  // -1 if unknown, 0=none, 1=Boot Keyboard, 2=Boot Mouse
    bool hasMouseSiblingOnSameLocation;
    const char *transport;             // "USB", "Bluetooth", "Bluetooth Low Energy", "SPMI", "SPI", "Virtual"
    const char *product;
    const char *serial;
} BaldurHidKeyboardInfo;

static inline bool baldur_hid_is_bluetooth_transport(const char *transport) {
    return baldur_str_eq_ci(transport, "Bluetooth") || baldur_str_eq_ci(transport, "Bluetooth Low Energy");
}

static inline uint32_t baldur_hid_keyboard_range_mask(uint32_t minimum, uint32_t maximum,
                                                      uint32_t first, uint32_t last, uint32_t selectorOffset,
                                                      uint32_t *requiredSelectors) {
    if ((minimum >> 16) != kBaldurHidPageKeyboard || (maximum >> 16) != kBaldurHidPageKeyboard) return 0;
    uint32_t rangeMinimum = minimum;
    if (minimum < first) minimum = first;
    if (maximum > last) maximum = last;
    if (minimum > maximum) return 0;
    *requiredSelectors = selectorOffset + (maximum - rangeMinimum) + 1;
    return ((1u << (maximum - minimum + 1)) - 1u) << (minimum - first);
}

typedef struct {
    bool hasMouseApplication;
    bool mouseMacro;
    bool typingKeyboard;
    bool typingKeyboardWithLEDs;
} BaldurHidReportTraits;

static inline int64_t baldur_hid_signed_item(uint32_t value, size_t size) {
    uint64_t range = UINT64_C(1) << (size * 8);
    return value & (range >> 1) ? (int64_t)value - (int64_t)range : (int64_t)value;
}

static inline BaldurHidReportTraits baldur_hid_report_traits(const uint8_t *report, size_t length) {
    const BaldurHidReportTraits unknown = {0};
    if (!report || length > UINT16_MAX) return unknown;
    struct {
        uint32_t page, reportSize, reportCount;
        int64_t logicalMinimum, logicalMaximum;
    } globals = {0}, savedGlobals[8];
    size_t savedGlobalCount = 0;
    uint32_t usage = 0, usageMinimum = 0, localUsageCount = 0;
    uint32_t localLetterSelectors = 0, localModifierSelectors = 0;
    size_t collectionDepth = 0, keyboardDepth = 0;
    uint32_t localLetters = 0, localModifiers = 0, letters = 0, modifiers = 0;
    bool localLEDUsage = false, applicationLEDs = false;
    bool mouse = false, keyboardApplication = false, typingKeyboard = false;
    bool typingKeyboardWithLEDs = false;
    for (size_t index = 0; index < length;) {
        uint8_t item = report[index++];
        size_t size = item & 3u;
        if (size == 3) size = 4;
        if (item == 0xfe || size > length - index) return unknown;
        uint32_t value = 0;
        for (size_t byte = 0; byte < size; ++byte) value |= (uint32_t)report[index++] << (byte * 8);

        uint8_t tag = item & 0xfcu;
        switch (tag) {
            case 0x04: globals.page = value; break; // Usage Page
            case 0x14: globals.logicalMinimum = baldur_hid_signed_item(value, size); break;
            case 0x24:
                globals.logicalMaximum = globals.logicalMinimum < 0 ? baldur_hid_signed_item(value, size) : value;
                break;
            case 0x74: globals.reportSize = value; break; // Report Size
            case 0x94: globals.reportCount = value; break; // Report Count
            case 0x18: usageMinimum = size == 4 ? value : (globals.page << 16) | value; break; // Usage Minimum
            case 0x08: // Usage
            case 0x28: { // Usage Maximum
                uint32_t maximum = size == 4 ? value : (globals.page << 16) | value;
                uint32_t minimum = usageMinimum;
                if (tag == 0x08) {
                    usage = maximum;
                    minimum = maximum;
                }
                if ((minimum >> 16) != (maximum >> 16) || minimum > maximum) break;
                localLetters |= baldur_hid_keyboard_range_mask(minimum, maximum, 0x00070004u, 0x0007001du,
                                                               localUsageCount, &localLetterSelectors); // A–Z
                localModifiers |= baldur_hid_keyboard_range_mask(minimum, maximum, 0x000700e0u, 0x000700e7u,
                                                                 localUsageCount, &localModifierSelectors);
                localUsageCount += maximum - minimum + 1;
                localLEDUsage |= (minimum >> 16) == kBaldurHidPageLEDs && (maximum & 0xffffu) != 0;
                break;
            }
            case 0xa4: // Push global state
                if (savedGlobalCount == sizeof(savedGlobals) / sizeof(savedGlobals[0])) return unknown;
                savedGlobals[savedGlobalCount++] = globals;
                break;
            case 0xb4: // Pop global state
                if (!savedGlobalCount) return unknown;
                globals = savedGlobals[--savedGlobalCount];
                break;
            case 0x80: // Data, Absolute Input
                if (keyboardDepth && globals.reportSize && globals.reportCount && !(value & 5u)) {
                    if (!(value & 2u)) {
                        // Letters and modifiers can occupy different selector ranges or use separate Input items.
                        int64_t logicalCount = globals.logicalMaximum - globals.logicalMinimum + 1;
                        int64_t fieldCount = INT64_C(1) << (globals.reportSize < 32 ? globals.reportSize : 32);
                        int64_t selectorCount = logicalCount < fieldCount ? logicalCount : fieldCount;
                        if (selectorCount >= localLetterSelectors) letters |= localLetters;
                        if (selectorCount >= localModifierSelectors) modifiers |= localModifiers;
                    } else if (globals.reportCount >= localUsageCount) {
                        letters |= localLetters;
                        modifiers |= localModifiers;
                    }
                }
                break;
            case 0x90: // Output
                applicationLEDs |= keyboardDepth && localLEDUsage && globals.reportSize &&
                    globals.reportCount && !(value & 5u) &&
                    (!(value & 2u) || globals.reportCount >= localUsageCount);
                break;
            case 0xa0: // Collection
                ++collectionDepth;
                if (value == 1 && (usage >> 16) == kBaldurHidPageGenericDesktop) {
                    mouse |= (usage & 0xffffu) == kBaldurHidUsageMouse;
                    if (!keyboardDepth && (usage & 0xffffu) == kBaldurHidUsageKeyboard) {
                        keyboardDepth = collectionDepth;
                    }
                }
                break;
            case 0xc0: // End Collection
                if (!collectionDepth) return unknown;
                if (keyboardDepth == collectionDepth) {
                    bool applicationTyping = letters == 0x03ffffffu && modifiers == 0xffu;
                    keyboardApplication = true;
                    typingKeyboard |= applicationTyping;
                    typingKeyboardWithLEDs |= applicationTyping && applicationLEDs;
                    keyboardDepth = 0;
                    letters = 0;
                    modifiers = 0;
                    applicationLEDs = false;
                }
                --collectionDepth;
                break;
        }
        if ((item & 0x0cu) == 0) { // Local items expire after a Main item.
            usage = 0;
            usageMinimum = 0;
            localUsageCount = 0;
            localLetterSelectors = 0;
            localModifierSelectors = 0;
            localLetters = 0;
            localModifiers = 0;
            localLEDUsage = false;
        }
    }
    if (collectionDepth || savedGlobalCount) return unknown;
    // Bluetooth composite keyboards need letter and modifier input coverage. Macro collections may expose LEDs.
    BaldurHidReportTraits traits = {
        .hasMouseApplication = mouse,
        .mouseMacro = mouse && keyboardApplication && !typingKeyboard,
        .typingKeyboard = typingKeyboard,
        .typingKeyboardWithLEDs = typingKeyboardWithLEDs,
    };
    return traits;
}

static inline bool baldur_hid_report_is_mouse_macro(const uint8_t *report, size_t length) {
    return baldur_hid_report_traits(report, length).mouseMacro;
}

static inline bool baldur_hid_should_read_keyboard_report(const BaldurHidKeyboardInfo *info) {
    return baldur_hid_is_bluetooth_transport(info->transport) ||
        (baldur_str_eq_ci(info->transport, "USB") && info->bootProtocol != 1 && info->bootProtocol != 2);
}

static inline bool baldur_hid_is_known_usb_combo(const BaldurHidKeyboardInfo *info) {
    return (info->vendorId == 0x046du && info->productId == 0xc52bu) ||
        baldur_str_contains_ci(info->product, "Keyboard") ||
        baldur_str_contains_ci(info->product, "Kbd") ||
        baldur_str_contains_ci(info->product, "Unifying") ||
        baldur_str_contains_ci(info->product, "Bolt") ||
        baldur_str_contains_ci(info->product, "Combo");
}

static inline bool baldur_is_physical_external_keyboard_with_report(const BaldurHidKeyboardInfo *info,
                                                                    const uint8_t *report, size_t length) {
    if (!info) return false;
    // Must be a primary Generic Desktop Keyboard (0x01 / 0x06).
    if (info->primaryUsagePage != kBaldurHidPageGenericDesktop ||
        info->primaryUsage != kBaldurHidUsageKeyboard) {
        return false;
    }
    // Exclude our own virtual keyboard, control HID, buttons, debug HID, and known BLE pens.
    if (info->vendorId == 0x0627u && info->productId == 0x0001u) return false; // BaldurVirtualKbdHID
    if (info->vendorId == 0x1af4u && info->productId == 0x4b42u) return false; // BaldurVkbdCtrlHID
    if (info->vendorId == 0x1af4u && info->productId == 0x5042u) return false; // BaldurButtonsHID
    if (info->vendorId == 0x1af4u && info->productId == 0x5055u) return false; // USB debug HID
    if (info->vendorId == 0x00d2u && info->productId == 0x0580u) return false; // BLE Pencil button

    // M585/M590 advertises a full typing report and may lack a descriptor in IOKit.
    if (baldur_hid_is_bluetooth_transport(info->transport) &&
        ((info->vendorId == 0x046du && info->productId == 0xb01bu) ||
         baldur_hid_report_is_mouse_macro(report, length))) {
        return false;
    }

    // Exclude virtual and internal bus transports.
    if (info->transport && info->transport[0]) {
        if (baldur_str_eq_ci(info->transport, "Virtual") ||
            baldur_str_eq_ci(info->transport, "SPMI") ||
            baldur_str_eq_ci(info->transport, "SPI") ||
            baldur_str_eq_ci(info->transport, "I2C") ||
            baldur_str_eq_ci(info->transport, "Serial")) {
            return false;
        }
    }

    if (info->serial && (strcmp(info->serial, "BaldurVkbd0") == 0 ||
                         strcmp(info->serial, "BaldurVkbdCtrl0") == 0)) {
        return false;
    }

    if (info->product && info->product[0]) {
        if (baldur_str_contains_ci(info->product, "Baldur Virtual") ||
            baldur_str_contains_ci(info->product, "Baldur Keyboard Control") ||
            baldur_str_contains_ci(info->product, "Baldur Buttons") ||
            baldur_str_contains_ci(info->product, "Pencil") ||
            baldur_str_contains_ci(info->product, "Stylus")) {
            return false;
        }
    }

    if (baldur_str_eq_ci(info->transport, "USB")) {
        if (info->bootProtocol == 2) return false;
        if (info->bootProtocol != 1) {
            BaldurHidReportTraits traits = baldur_hid_report_traits(report, length);
            // A shared report can identify a full typing keyboard directly. Separate interfaces also need LED output.
            bool fullKeyboard = traits.hasMouseApplication ? traits.typingKeyboard : traits.typingKeyboardWithLEDs;
            if ((traits.hasMouseApplication || info->hasMouseSiblingOnSameLocation) &&
                !fullKeyboard && !baldur_hid_is_known_usb_combo(info)) return false;
        }
    }

    return true;
}

static inline bool baldur_is_physical_external_keyboard(const BaldurHidKeyboardInfo *info) {
    return baldur_is_physical_external_keyboard_with_report(info, NULL, 0);
}

// -----------------------------------------------------------------------------
// 3. Rotation Normalization & Dynamic Volume Keys Mapping
//    TB-323FU (baldur) physical buttons lie on the right edge in portrait (0 deg):
//    Vol+ upper, Vol- lower. Under CGDisplayRotation (TouchRotation.h):
//      0 deg   (top edge up)    -> Vol+ up,    Vol- down  -> swap = false
//      90 deg  (left edge up)   -> Vol+ right, Vol- left  -> swap = false
//      180 deg (bottom edge up) -> Vol+ down,  Vol- up    -> swap = true
//      270 deg (right edge up)  -> Vol+ left,  Vol- right -> swap = true
// -----------------------------------------------------------------------------
static inline int baldur_normalize_rotation_deg(int deg) {
    int m = ((deg % 360) + 360) % 360;
    if (m >= 45 && m < 135) return 90;
    if (m >= 135 && m < 225) return 180;
    if (m >= 225 && m < 315) return 270;
    return 0;
}

static inline bool baldur_should_swap_volume_keys(int rotDeg, bool dynamicEnabled) {
    if (!dynamicEnabled) return false;
    int norm = baldur_normalize_rotation_deg(rotDeg);
    return (norm == 180 || norm == 270);
}

// -----------------------------------------------------------------------------
// On-screen keyboard focus and visibility. The caller owns the retained AX element
// and compares it with the new element before delivering a focus result.
// -----------------------------------------------------------------------------
typedef enum {
    kBaldurOskFocusUnavailable,
    kBaldurOskFocusNonText,
    kBaldurOskFocusText,
} BaldurOskFocusKind;

static inline bool baldur_osk_focus_belongs_to_owner(int32_t ownerPID, int32_t elementPID,
                                                     int32_t oskPID, bool fromOwnerApplication) {
    // The owner's AX application can identify a focus element hosted in another process.
    return ownerPID > 0 && ownerPID != oskPID && elementPID > 0 && elementPID != oskPID &&
        (fromOwnerApplication || elementPID == ownerPID);
}

typedef enum {
    kBaldurOskNoChange,
    kBaldurOskShow,
    kBaldurOskHide,
} BaldurOskAction;

typedef enum {
    kBaldurOskHidden,
    kBaldurOskManual,
    kBaldurOskTextFocus,
    kBaldurOskSecureInput,
    kBaldurOskNativeLock,
} BaldurOskVisibility;

typedef struct {
    bool displayAsleep;
    bool systemLocked;
    bool touchLocked;
    bool automaticEnabled;
    bool externalKeyboard;
    bool secureInput;
} BaldurOskGuards;

typedef struct {
    BaldurOskGuards guards;
    int32_t focusPID;
    int32_t pendingDismissalPID;
    uint64_t pendingDismissalGeneration;
    bool unresolvedFocusEvent;
    bool dismissed;
    bool secureDismissed;
    bool visible;
    BaldurOskVisibility visibility;
} BaldurOskState;

static inline BaldurOskAction baldur_osk_set_visibility(BaldurOskState *state,
                                                       BaldurOskVisibility visibility) {
    bool wasVisible = state->visible;
    state->visibility = visibility;
    state->visible = visibility != kBaldurOskHidden;
    if (wasVisible == state->visible) return kBaldurOskNoChange;
    return state->visible ? kBaldurOskShow : kBaldurOskHide;
}

static inline void baldur_osk_sync_visibility(BaldurOskState *state, bool visible) {
    if (state->visible != visible) {
        baldur_osk_set_visibility(state, visible ? kBaldurOskManual : kBaldurOskHidden);
    }
}

static inline bool baldur_osk_should_read_focus(const BaldurOskState *state) {
    const BaldurOskGuards *g = &state->guards;
    return !g->displayAsleep && !g->systemLocked && !g->touchLocked &&
        g->automaticEnabled && !g->externalKeyboard && !g->secureInput;
}

static inline void baldur_osk_await_dismissal_confirmation(BaldurOskState *state, int32_t pid,
                                                          uint64_t generation) {
    state->pendingDismissalPID = pid;
    state->pendingDismissalGeneration = generation;
}

static inline void baldur_osk_cancel_pending_dismissal(BaldurOskState *state) {
    baldur_osk_await_dismissal_confirmation(state, 0, 0);
}

// The caller retains the validated element when this consumes a confirmation.
static inline bool baldur_osk_bind_pending_dismissal(BaldurOskState *state, int32_t pid,
                                                     uint64_t generation) {
    if (!baldur_osk_should_read_focus(state) || pid <= 0 || state->pendingDismissalPID != pid ||
        state->pendingDismissalGeneration != generation) return false;
    baldur_osk_cancel_pending_dismissal(state);
    state->unresolvedFocusEvent = false;
    state->focusPID = pid;
    state->dismissed = true;
    return true;
}

static inline BaldurOskAction baldur_osk_change_focus_owner(BaldurOskState *state, int32_t pid) {
    if (state->pendingDismissalPID != pid) baldur_osk_cancel_pending_dismissal(state);
    if (pid <= 0 || !state->focusPID || state->focusPID == pid) return kBaldurOskNoChange;
    state->focusPID = 0;
    state->dismissed = false;
    if (state->visibility == kBaldurOskTextFocus) {
        // A password prompt can take activation while the previous field's keyboard is up.
        return baldur_osk_set_visibility(state, state->guards.secureInput ? kBaldurOskSecureInput : kBaldurOskHidden);
    }
    return kBaldurOskNoChange;
}

static inline BaldurOskAction baldur_osk_apply_guards(BaldurOskState *state, BaldurOskGuards guards) {
    BaldurOskGuards previous = state->guards;
    state->guards = guards;
    if (state->pendingDismissalPID && !baldur_osk_should_read_focus(state)) {
        baldur_osk_cancel_pending_dismissal(state);
    }
    if (!guards.secureInput || !previous.secureInput) state->secureDismissed = false;
    if (guards.displayAsleep) return baldur_osk_set_visibility(state, kBaldurOskHidden);
    // A notification wake can leave loginwindow above a pending PIN. In that
    // case updateLockScreenKeyboard owns automatic presentation. A focus tick
    // must neither expand the manual summon button nor hide keys opened by hand.
    if (guards.systemLocked && guards.touchLocked) return kBaldurOskNoChange;
    if (guards.systemLocked) return baldur_osk_set_visibility(state, kBaldurOskNativeLock);
    if (guards.touchLocked || (guards.externalKeyboard && !previous.externalKeyboard)) {
        return baldur_osk_set_visibility(state, kBaldurOskHidden);
    }

    bool automatic = state->visibility == kBaldurOskTextFocus || state->visibility == kBaldurOskSecureInput;
    if (!guards.automaticEnabled || guards.externalKeyboard) {
        return (automatic || previous.systemLocked) ? baldur_osk_set_visibility(state, kBaldurOskHidden) : kBaldurOskNoChange;
    }
    if (guards.secureInput && !state->secureDismissed && (!state->visible || previous.systemLocked)) {
        // A password prompt can temporarily cover a dismissed field without changing it.
        return baldur_osk_set_visibility(state, kBaldurOskSecureInput);
    }
    if (previous.systemLocked || (!guards.secureInput && state->visibility == kBaldurOskSecureInput)) {
        return baldur_osk_set_visibility(state, kBaldurOskHidden);
    }
    return kBaldurOskNoChange;
}

static inline BaldurOskAction baldur_osk_apply_focus(BaldurOskState *state, BaldurOskFocusKind kind,
                                                      int32_t pid, uint64_t generation, bool sameElement) {
    if (!baldur_osk_should_read_focus(state)) return kBaldurOskNoChange;
    if (state->pendingDismissalPID && state->pendingDismissalGeneration != generation) {
        baldur_osk_cancel_pending_dismissal(state);
    }
    if (kind == kBaldurOskFocusUnavailable) {
        // Without a newer focus event, the retained field already owns the dismissal.
        // A failed confirmation must not let a later poll bind it to a different field.
        if (state->pendingDismissalPID && !state->unresolvedFocusEvent && state->focusPID == pid) {
            baldur_osk_cancel_pending_dismissal(state);
        }
        return baldur_osk_change_focus_owner(state, pid);
    }
    state->unresolvedFocusEvent = false;
    if (kind == kBaldurOskFocusNonText) {
        state->focusPID = 0;
        state->dismissed = false;
        baldur_osk_cancel_pending_dismissal(state);
        if (state->visibility == kBaldurOskTextFocus) return baldur_osk_set_visibility(state, kBaldurOskHidden);
    } else if (pid > 0) {
        if (!baldur_osk_bind_pending_dismissal(state, pid, generation)) {
            state->dismissed = state->dismissed && state->focusPID == pid && sameElement;
            baldur_osk_cancel_pending_dismissal(state);
            state->focusPID = pid;
        }
        if (!state->visible && !state->dismissed) return baldur_osk_set_visibility(state, kBaldurOskTextFocus);
    }
    return kBaldurOskNoChange;
}

static inline BaldurOskAction baldur_osk_manual_show(BaldurOskState *state) {
    if (state->guards.displayAsleep || (state->guards.touchLocked && !state->guards.systemLocked)) {
        return kBaldurOskNoChange;
    }
    baldur_osk_cancel_pending_dismissal(state);
    return baldur_osk_set_visibility(state, state->guards.systemLocked ? kBaldurOskNativeLock : kBaldurOskManual);
}

static inline BaldurOskAction baldur_osk_manual_dismiss(BaldurOskState *state) {
    if (!state->guards.systemLocked) {
        if (state->focusPID > 0) state->dismissed = true;
        if (state->guards.secureInput) state->secureDismissed = true;
    }
    return baldur_osk_set_visibility(state, kBaldurOskHidden);
}

// The fixture's public invocation and internal child dispatch both require an empty
// argument list. Only the inherited pipes select a child role.
typedef enum {
    kBaldurOskFixtureNoChild,
    kBaldurOskFixtureChildOne,
    kBaldurOskFixtureChildTwo,
} BaldurOskFixtureChildRole;

static inline bool baldur_osk_fixture_no_arguments(int argc, const char *const argv[]) {
    return argc == 1 && argv && argv[0] && argv[0][0] != '\0' && !argv[1];
}

static inline int baldur_osk_fixture_main_entry(int argc, const char *const argv[],
                                                 int (*run)(int, const char *const [])) {
    if (!baldur_osk_fixture_no_arguments(argc, argv)) return 2;
    return run(argc, argv);
}

static inline int baldur_osk_fixture_child_entry(int argc, const char *const argv[], int (*run)(void)) {
    if (!baldur_osk_fixture_no_arguments(argc, argv)) return 2;
    return run();
}

static inline BaldurOskFixtureChildRole baldur_osk_fixture_child_role(char selector) {
    if (selector == '1') return kBaldurOskFixtureChildOne;
    if (selector == '2') return kBaldurOskFixtureChildTwo;
    return kBaldurOskFixtureNoChild;
}

// -----------------------------------------------------------------------------
// 4. 9-Dot Pattern Geometry (Exact 8 Collinear Midpoint Auto-Insertions) & PIN
// -----------------------------------------------------------------------------
static inline int baldur_pattern_midpoint(int a, int b) {
    if (a == b || a < 0 || a > 8 || b < 0 || b > 8) return -1;
    int ar = a / 3, ac = a % 3;
    int br = b / 3, bc = b % 3;
    int dr = ar - br, dc = ac - bc;
    if ((dr == 0 && (dc == 2 || dc == -2)) ||
        (dc == 0 && (dr == 2 || dr == -2)) ||
        ((dr == 2 || dr == -2) && (dc == 2 || dc == -2))) {
        return ((ar + br) / 2) * 3 + ((ac + bc) / 2);
    }
    return -1;
}

static inline bool baldur_pattern_contains(const int *nodes, int count, int node) {
    for (int i = 0; i < count; ++i) {
        if (nodes[i] == node) return true;
    }
    return false;
}

static inline bool baldur_pattern_append_node(int *nodes, int *count, int maxNodes, int node) {
    if (!nodes || !count || node < 0 || node > 8 || maxNodes <= 0) return false;
    if (baldur_pattern_contains(nodes, *count, node)) return false;
    if (*count > 0) {
        int mid = baldur_pattern_midpoint(nodes[*count - 1], node);
        if (mid >= 0 && !baldur_pattern_contains(nodes, *count, mid)) {
            if (*count >= maxNodes) return false;
            nodes[(*count)++] = mid;
        }
    }
    if (*count >= maxNodes) return false;
    nodes[(*count)++] = node;
    return true;
}

static inline bool baldur_pattern_format(const int *nodes, int count, char *out, size_t cap) {
    if (!nodes || !out || count < 4 || count > 9 || cap < 18) return false;
    size_t pos = 0;
    for (int i = 0; i < count; ++i) {
        if (nodes[i] < 0 || nodes[i] > 8) return false;
        if (i > 0) out[pos++] = '-';
        out[pos++] = (char)('0' + nodes[i]);
    }
    out[pos] = '\0';
    return true;
}

static inline bool baldur_pin_valid(const char *pin) {
    if (!pin) return false;
    size_t len = strlen(pin);
    if (len < 4 || len > 8) return false;
    for (size_t i = 0; i < len; ++i) {
        if (pin[i] < '0' || pin[i] > '9') return false;
    }
    return true;
}

// -----------------------------------------------------------------------------
// 5. Cryptographic Primitives: SHA-256 + HMAC-SHA256 + PBKDF2-HMAC-SHA256
// -----------------------------------------------------------------------------
static inline uint32_t baldur_rotr32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32u - n));
}

static inline uint32_t baldur_load_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline void baldur_store_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xffu);
    p[1] = (uint8_t)((v >> 16) & 0xffu);
    p[2] = (uint8_t)((v >> 8) & 0xffu);
    p[3] = (uint8_t)(v & 0xffu);
}

static inline void baldur_store_be64(uint8_t *p, uint64_t v) {
    for (int i = 7; i >= 0; --i) {
        p[i] = (uint8_t)(v & 0xffu);
        v >>= 8;
    }
}

typedef struct {
    uint32_t h[8];
    uint8_t buf[64];
    size_t bufLen;
    uint64_t totalBits;
} BaldurSha256Ctx;

static inline void baldur_sha256_init(BaldurSha256Ctx *c) {
    c->h[0] = 0x6a09e667u; c->h[1] = 0xbb67ae85u;
    c->h[2] = 0x3c6ef372u; c->h[3] = 0xa54ff53au;
    c->h[4] = 0x510e527fu; c->h[5] = 0x9b05688cu;
    c->h[6] = 0x1f83d9abu; c->h[7] = 0x5be0cd19u;
    c->bufLen = 0;
    c->totalBits = 0;
}

static inline void baldur_sha256_compress(BaldurSha256Ctx *c, const uint8_t block[64]) {
    static const uint32_t K[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
        0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
        0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
        0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
        0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
        0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
        0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
        0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) w[i] = baldur_load_be32(block + i * 4);
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = baldur_rotr32(w[i - 15], 7) ^ baldur_rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = baldur_rotr32(w[i - 2], 17) ^ baldur_rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3];
    uint32_t e = c->h[4], f = c->h[5], g = c->h[6], hh = c->h[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = baldur_rotr32(e, 6) ^ baldur_rotr32(e, 11) ^ baldur_rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = hh + S1 + ch + K[i] + w[i];
        uint32_t S0 = baldur_rotr32(a, 2) ^ baldur_rotr32(a, 13) ^ baldur_rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = S0 + maj;
        hh = g; g = f; f = e; e = d + t1;
        d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += hh;
    baldur_secure_zero(w, sizeof(w));
}

static inline void baldur_sha256_update(BaldurSha256Ctx *c, const uint8_t *data, size_t len) {
    if (!data || len == 0) return;
    c->totalBits += (uint64_t)len * 8ULL;
    size_t off = 0;
    if (c->bufLen > 0) {
        size_t take = 64u - c->bufLen;
        if (take > len) take = len;
        memcpy(c->buf + c->bufLen, data, take);
        c->bufLen += take;
        off += take;
        if (c->bufLen == 64u) {
            baldur_sha256_compress(c, c->buf);
            c->bufLen = 0;
        }
    }
    while (off + 64u <= len) {
        baldur_sha256_compress(c, data + off);
        off += 64u;
    }
    if (off < len) {
        c->bufLen = len - off;
        memcpy(c->buf, data + off, c->bufLen);
    }
}

static inline void baldur_sha256_final(BaldurSha256Ctx *c, uint8_t out[32]) {
    c->buf[c->bufLen++] = 0x80u;
    if (c->bufLen > 56u) {
        memset(c->buf + c->bufLen, 0, 64u - c->bufLen);
        baldur_sha256_compress(c, c->buf);
        c->bufLen = 0;
    }
    memset(c->buf + c->bufLen, 0, 56u - c->bufLen);
    baldur_store_be64(c->buf + 56u, c->totalBits);
    baldur_sha256_compress(c, c->buf);
    for (int i = 0; i < 8; ++i) baldur_store_be32(out + i * 4, c->h[i]);
    baldur_secure_zero(c, sizeof(*c));
}

static inline void baldur_sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
    BaldurSha256Ctx c;
    baldur_sha256_init(&c);
    baldur_sha256_update(&c, data, len);
    baldur_sha256_final(&c, out);
}

static inline void baldur_pbkdf2_sha256(const uint8_t *pass, size_t passLen,
                                        const uint8_t *salt, size_t saltLen,
                                        uint32_t iterations, uint8_t outKey[32]) {
    if (!outKey || iterations == 0 || saltLen > 64) return;
    uint8_t kPad[64];
    memset(kPad, 0, sizeof(kPad));
    if (passLen > 64) {
        baldur_sha256(pass, passLen, kPad);
    } else if (passLen > 0) {
        memcpy(kPad, pass, passLen);
    }
    uint8_t iPad[64], oPad[64];
    for (size_t i = 0; i < 64; ++i) {
        iPad[i] = (uint8_t)(kPad[i] ^ 0x36u);
        oPad[i] = (uint8_t)(kPad[i] ^ 0x5cu);
    }
    BaldurSha256Ctx baseIn, baseOut;
    baldur_sha256_init(&baseIn);
    baldur_sha256_update(&baseIn, iPad, 64);
    baldur_sha256_init(&baseOut);
    baldur_sha256_update(&baseOut, oPad, 64);

    uint8_t saltBlk[68];
    if (saltLen > 0) memcpy(saltBlk, salt, saltLen);
    baldur_store_be32(saltBlk + saltLen, 1u);

    uint8_t u[32], t[32], tmp[32];
    BaldurSha256Ctx ci = baseIn, co = baseOut;
    baldur_sha256_update(&ci, saltBlk, saltLen + 4u);
    baldur_sha256_final(&ci, tmp);
    baldur_sha256_update(&co, tmp, 32);
    baldur_sha256_final(&co, u);
    memcpy(t, u, 32);

    for (uint32_t it = 1; it < iterations; ++it) {
        ci = baseIn;
        baldur_sha256_update(&ci, u, 32);
        baldur_sha256_final(&ci, tmp);
        co = baseOut;
        baldur_sha256_update(&co, tmp, 32);
        baldur_sha256_final(&co, u);
        for (size_t j = 0; j < 32; ++j) t[j] ^= u[j];
    }
    memcpy(outKey, t, 32);

    baldur_secure_zero(kPad, sizeof(kPad));
    baldur_secure_zero(iPad, sizeof(iPad));
    baldur_secure_zero(oPad, sizeof(oPad));
    baldur_secure_zero(&baseIn, sizeof(baseIn));
    baldur_secure_zero(&baseOut, sizeof(baseOut));
    baldur_secure_zero(saltBlk, sizeof(saltBlk));
    baldur_secure_zero(u, sizeof(u));
    baldur_secure_zero(t, sizeof(t));
    baldur_secure_zero(tmp, sizeof(tmp));
}

static inline void baldur_hex_encode(const uint8_t *in, size_t len, char *out) {
    static const char kHex[] = "0123456789abcdef";
    for (size_t i = 0; i < len; ++i) {
        out[i * 2]     = kHex[(in[i] >> 4) & 0xfu];
        out[i * 2 + 1] = kHex[in[i] & 0xfu];
    }
    out[len * 2] = '\0';
}

static inline bool baldur_hex_decode(const char *hex, uint8_t *out, size_t outLen) {
    if (!hex || !out || strlen(hex) != outLen * 2) return false;
    for (size_t i = 0; i < outLen; ++i) {
        int hi = -1, lo = -1;
        char c0 = hex[i * 2], c1 = hex[i * 2 + 1];
        if (c0 >= '0' && c0 <= '9') hi = c0 - '0';
        else if (c0 >= 'a' && c0 <= 'f') hi = 10 + (c0 - 'a');
        else if (c0 >= 'A' && c0 <= 'F') hi = 10 + (c0 - 'A');
        if (c1 >= '0' && c1 <= '9') lo = c1 - '0';
        else if (c1 >= 'a' && c1 <= 'f') lo = 10 + (c1 - 'a');
        else if (c1 >= 'A' && c1 <= 'F') lo = 10 + (c1 - 'A');
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

// -----------------------------------------------------------------------------
// 6. Anti-Bruteforce Lockout Policy (matches OPDUnlockCore.h tiers)
// -----------------------------------------------------------------------------
enum {
    kBaldurLockoutTier1Fails  = 5u,
    kBaldurLockoutTier1Sec    = 30u,
    kBaldurLockoutTier2Fails  = 8u,
    kBaldurLockoutTier2Sec    = 300u,
    kBaldurLockoutForceNative = 10u,
};

typedef struct {
    uint32_t failCount;
    int64_t cooldownUntil;
    bool forceNativePassword;
} BaldurLockoutState;

typedef struct {
    bool allowed;
    uint32_t failCount;
    uint32_t cooldownRemaining;
    uint32_t triesUntilNextLock;
    bool forceNativePassword;
} BaldurLockoutDecision;

static inline BaldurLockoutDecision baldur_lockout_evaluate(const BaldurLockoutState *st, int64_t nowSec) {
    BaldurLockoutDecision d;
    memset(&d, 0, sizeof(d));
    if (!st) { d.allowed = true; d.triesUntilNextLock = kBaldurLockoutTier1Fails; return d; }
    d.failCount = st->failCount;
    d.forceNativePassword = st->forceNativePassword || (st->failCount >= kBaldurLockoutForceNative);
    if (d.forceNativePassword) {
        d.allowed = false;
        return d;
    }
    if (st->cooldownUntil > nowSec) {
        d.allowed = false;
        d.cooldownRemaining = (uint32_t)(st->cooldownUntil - nowSec);
        return d;
    }
    d.allowed = true;
    if (st->failCount < kBaldurLockoutTier1Fails) {
        d.triesUntilNextLock = kBaldurLockoutTier1Fails - st->failCount;
    } else if (st->failCount < kBaldurLockoutTier2Fails) {
        d.triesUntilNextLock = kBaldurLockoutTier2Fails - st->failCount;
    } else if (st->failCount < kBaldurLockoutForceNative) {
        d.triesUntilNextLock = kBaldurLockoutForceNative - st->failCount;
    }
    return d;
}

static inline BaldurLockoutDecision baldur_lockout_record_fail(BaldurLockoutState *st, int64_t nowSec) {
    if (!st) return baldur_lockout_evaluate(NULL, nowSec);
    st->failCount++;
    if (st->failCount >= kBaldurLockoutForceNative) {
        st->forceNativePassword = true;
        st->cooldownUntil = 0;
    } else if (st->failCount == kBaldurLockoutTier2Fails) {
        st->cooldownUntil = nowSec + kBaldurLockoutTier2Sec;
    } else if (st->failCount == kBaldurLockoutTier1Fails) {
        st->cooldownUntil = nowSec + kBaldurLockoutTier1Sec;
    }
    return baldur_lockout_evaluate(st, nowSec);
}

static inline void baldur_lockout_record_success(BaldurLockoutState *st) {
    if (!st) return;
    st->failCount = 0;
    st->cooldownUntil = 0;
    st->forceNativePassword = false;
}

// -----------------------------------------------------------------------------
// 7. Refresh-Rate-Preserving HiDPI Display Mode Selector
// -----------------------------------------------------------------------------
typedef struct {
    size_t width;
    size_t height;
    size_t pixelWidth;
    double refreshHz;
} BaldurDisplayModeDesc;

static inline int baldur_select_display_mode(const BaldurDisplayModeDesc *modes, int count,
                                             bool landscape, int scalePct, double preferredHz) {
    if (!modes || count <= 0 || scalePct < 100 || scalePct > 250) return -1;
    const double shortTarget = 1904.0 * 100.0 / (double)scalePct;
    const double longTarget  = 3040.0 * 100.0 / (double)scalePct;
    const double tw = landscape ? longTarget : shortTarget;
    const double th = landscape ? shortTarget : longTarget;
    const bool wantNative1x = (scalePct <= 105);

    int bestIdx = -1;
    double bestDimDiff = 1e9;
    double bestRateDiff = 1e9;
    double bestHz = -1.0;

    for (int i = 0; i < count; ++i) {
        const BaldurDisplayModeDesc *m = &modes[i];
        if (wantNative1x) {
            if (m->pixelWidth != m->width) continue;
        } else {
            if (m->pixelWidth < m->width * 2) continue;
        }
        if ((landscape && m->width <= m->height) || (!landscape && m->height <= m->width)) continue;
        const double dimDiff = fabs((double)m->width - tw) + fabs((double)m->height - th);
        if (dimDiff >= 40.0) continue;

        const double rateDiff = (preferredHz > 1.0) ? fabs(m->refreshHz - preferredHz) : 0.0;
        bool better = false;
        if (bestIdx < 0) {
            better = true;
        } else if (dimDiff + 0.5 < bestDimDiff) {
            better = true;
        } else if (fabs(dimDiff - bestDimDiff) <= 0.5) {
            if (preferredHz > 1.0) {
                if (rateDiff + 0.5 < bestRateDiff) better = true;
                else if (fabs(rateDiff - bestRateDiff) <= 0.5 && m->refreshHz > bestHz) better = true;
            } else if (m->refreshHz > bestHz) {
                better = true;
            }
        }
        if (better) {
            bestIdx = i;
            bestDimDiff = dimDiff;
            bestRateDiff = rateDiff;
            bestHz = m->refreshHz;
        }
    }
    return bestIdx;
}

// -----------------------------------------------------------------------------
// 8. Control Center Layout, Scroll & Touch-Pan Helpers
// -----------------------------------------------------------------------------
typedef struct {
    double x, y, width, height;
} BaldurCCFrame;

// AppKit screen coordinates in points. Keep the top edge fixed as the viewport shrinks.
static inline BaldurCCFrame baldur_cc_panel_frame(BaldurCCFrame visible, double buttonMidX,
                                                  double preferredW, double contentH) {
    double w = fmin(preferredW, visible.width);
    double marginX = fmin(8.0, (visible.width - w) * 0.5);
    double marginY = visible.height > 12.0 ? 6.0 : 0.0;
    double h = fmin(contentH, visible.height - 2.0 * marginY);
    double x = round(buttonMidX - w * 0.5);
    x = fmax(visible.x + marginX, fmin(x, visible.x + visible.width - marginX - w));
    double y = visible.y + visible.height - marginY - h;
    return (BaldurCCFrame){ x, y, w, h };
}

typedef enum {
    kBaldurPanUndecided = 0,
    kBaldurPanScroll    = 1,
    kBaldurPanSlider    = 2,
} BaldurPanMode;

static inline double baldur_cc_clamp_scroll(double scrollY, double contentH, double viewportH) {
    double maxY = contentH - viewportH;
    if (maxY <= 0.0) return 0.0;
    if (scrollY < 0.0) return 0.0;
    if (scrollY > maxY) return maxY;
    return scrollY;
}

// Apply AppKit scrollWheel deltas in flipped content coordinates (0 = top, maxY = bottom).
// On macOS, negative scrollingDeltaY scrolls viewport downward (increases scrollY).
static inline double baldur_cc_apply_scroll_wheel(double currentScrollY, double contentH, double viewportH,
                                                  double scrollingDeltaY, double legacyDeltaY,
                                                  bool hasPrecise) {
    double deltaPx = 0.0;
    if (hasPrecise) {
        deltaPx = scrollingDeltaY;
    } else {
        double lines = (fabs(scrollingDeltaY) > 1e-6) ? scrollingDeltaY : legacyDeltaY;
        deltaPx = lines * 20.0;
    }
    return baldur_cc_clamp_scroll(currentScrollY - deltaPx, contentH, viewportH);
}

// Direct 1:1 touch/mouse drag scroll in flipped container coordinates (+Y downward):
// dragging finger UP (curContainerY < startContainerY) reveals lower content (scrollY increases).
static inline double baldur_cc_apply_touch_pan(double startScrollY, double startContainerY,
                                               double curContainerY, double contentH, double viewportH) {
    double dy = curContainerY - startContainerY;
    return baldur_cc_clamp_scroll(startScrollY - dy, contentH, viewportH);
}

// Disambiguate tap vs vertical scroll vs horizontal slider drag.
static inline BaldurPanMode baldur_cc_classify_pan(double dx, double dy, bool onSlider, bool scrollable) {
    double adx = fabs(dx);
    double ady = fabs(dy);
    if (!scrollable) {
        return onSlider ? kBaldurPanSlider : kBaldurPanUndecided;
    }
    if (onSlider) {
        if (adx >= 6.0 && adx >= ady) return kBaldurPanSlider;
        if (ady >= 9.0 && ady > adx * 1.35) return kBaldurPanScroll;
        return kBaldurPanUndecided;
    }
    if (ady >= 8.0 && ady >= adx * 0.85) return kBaldurPanScroll;
    return kBaldurPanUndecided;
}

// Compute vertical overlay scrollbar thumb geometry inside a track of height trackH.
// Returns false if content fits inside the viewport (no scrollbar needed).
static inline bool baldur_cc_scrollbar_thumb(double scrollY, double contentH, double viewportH,
                                             double trackH, double minThumbH,
                                             double *outY, double *outH) {
    if (!outY || !outH || contentH <= viewportH + 0.5 || viewportH <= 0.0 || trackH <= 0.0) {
        return false;
    }
    double maxY = contentH - viewportH;
    double clamped = baldur_cc_clamp_scroll(scrollY, contentH, viewportH);
    double thumbH = trackH * (viewportH / contentH);
    if (thumbH < minThumbH) thumbH = minThumbH;
    if (thumbH > trackH) thumbH = trackH;
    double travel = trackH - thumbH;
    double ratio = (maxY > 0.0) ? (clamped / maxY) : 0.0;
    *outY = ratio * travel;
    *outH = thumbH;
    return true;
}

// -----------------------------------------------------------------------------
// 9. Native macOS Screen Lock Sync & Double-Lock Arbitration Helpers
// -----------------------------------------------------------------------------
typedef enum {
    kBaldurNativeScreenLockUnknown = -1,
    kBaldurNativeScreenLockOff     = 0,
    kBaldurNativeScreenLockOn      = 1,
} BaldurNativeScreenLockState;

// Decode macOS /private/etc/kcpassword (11-byte repeating XOR mask, NUL-terminated).
// Returns false on empty/invalid buffer or if decoded length would overflow outCap.
static inline bool baldur_kcpassword_decode(const uint8_t *enc, size_t encLen, char *out, size_t outCap) {
    static const uint8_t kKey[11] = {
        0x7du, 0x89u, 0x52u, 0x23u, 0xd2u, 0xbcu, 0xddu, 0xeau, 0xa3u, 0xb9u, 0x1fu
    };
    if (!enc || encLen == 0 || !out || outCap < 2) return false;
    size_t n = 0;
    for (size_t i = 0; i < encLen; ++i) {
        uint8_t ch = (uint8_t)(enc[i] ^ kKey[i % sizeof(kKey)]);
        if (ch == 0u) {
            out[n] = '\0';
            return n > 0;
        }
        if (n + 1 >= outCap) {
            baldur_secure_zero(out, outCap);
            return false;
        }
        out[n++] = (char)ch;
    }
    out[n] = '\0';
    return n > 0;
}

// Validate a mode argument accepted by `baldur-osk --root-screenlock <mode>`.
// Allowed values: "off", "immediate", or a positive integer number of seconds in [1, 86400].
static inline bool baldur_validate_screenlock_mode_arg(const char *mode, bool *isSecondsOut) {
    if (isSecondsOut) *isSecondsOut = false;
    if (!mode || !mode[0]) return false;
    if (strcmp(mode, "off") == 0 || strcmp(mode, "immediate") == 0) return true;
    unsigned long val = 0;
    for (const char *p = mode; *p; ++p) {
        if (*p < '0' || *p > '9') return false;
        val = val * 10ul + (unsigned long)(*p - '0');
        if (val > 86400ul) return false;
    }
    if (val == 0ul) return false;
    if (isSecondsOut) *isSecondsOut = true;
    return true;
}

// Parse `sysadminctl -screenLock status` output (typically printed to stderr).
// Extracts whether macOS native screen lock is off or on, whether it locks immediately
// on display sleep, and a safe restore token ("immediate" or "<seconds>").
static inline BaldurNativeScreenLockState baldur_parse_screenlock_status(const char *text,
                                                                         bool *isImmediateOut,
                                                                         char *restoreTokenOut,
                                                                         size_t restoreCap) {
    if (isImmediateOut) *isImmediateOut = false;
    if (restoreTokenOut && restoreCap > 0) restoreTokenOut[0] = '\0';
    if (!text || !text[0]) return kBaldurNativeScreenLockUnknown;

    if (baldur_str_contains_ci(text, "screenLock is off")) {
        return kBaldurNativeScreenLockOff;
    }

    const char *needle = "screenLock delay is ";
    size_t nlen = strlen(needle);
    const char *match = NULL;
    for (const char *p = text; *p; ++p) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            ++i;
        }
        if (i == nlen) {
            match = p + nlen;
            break;
        }
    }
    if (!match) return kBaldurNativeScreenLockUnknown;

    while (*match == ' ' || *match == '\t') ++match;
    if (strncmp(match, "immediate", 9) == 0 || strncmp(match, "Immediate", 9) == 0) {
        if (isImmediateOut) *isImmediateOut = true;
        if (restoreTokenOut && restoreCap > 9) {
            snprintf(restoreTokenOut, restoreCap, "immediate");
        }
        return kBaldurNativeScreenLockOn;
    }

    if (*match >= '0' && *match <= '9') {
        unsigned long sec = 0;
        while (*match >= '0' && *match <= '9') {
            if (sec <= 86400ul) sec = sec * 10ul + (unsigned long)(*match - '0');
            ++match;
        }
        if (sec == 0ul) {
            if (isImmediateOut) *isImmediateOut = true;
            if (restoreTokenOut && restoreCap > 9) {
                snprintf(restoreTokenOut, restoreCap, "immediate");
            }
            return kBaldurNativeScreenLockOn;
        }
        if (sec > 86400ul) sec = 86400ul;
        if (restoreTokenOut && restoreCap > 0) {
            snprintf(restoreTokenOut, restoreCap, "%lu", sec);
        }
        return kBaldurNativeScreenLockOn;
    }

    return kBaldurNativeScreenLockOn;
}

// WindowServer can wake the display for a charging banner before BaldurButtons
// has cleared its old off bit. Keep the raw sample across that notification:
// only a new edge or a new press should put the display back to sleep.
typedef struct {
    uint32_t presses, offSerial;
    bool initialized, pendingOn;
    bool off;
} BaldurPowerKeyState;

typedef enum {
    kBaldurPowerKeyNone,
    kBaldurPowerKeyTurnOff,
    kBaldurPowerKeyTurnOn,
    kBaldurPowerKeyWakeIfAsleep,
    kBaldurPowerKeyLockAndWake,
} BaldurPowerKeyAction;

static inline BaldurPowerKeyAction baldur_power_key_sample(BaldurPowerKeyState *key,
                                                            uint32_t presses, bool off, bool screenOff,
                                                            uint32_t serial, bool pendingOn) {
    bool newOff = key->initialized ? serial != key->offSerial : off || pendingOn;
    bool pressed = key->initialized && presses != key->presses;
    bool wake = pendingOn && !key->pendingOn;
    bool wasOff = key->off;
    key->initialized = true;
    key->presses = presses;
    key->offSerial = serial;
    key->pendingOn = pendingOn;
    key->off = off;
    if (off) return (!wasOff || newOff) ? kBaldurPowerKeyTurnOff : kBaldurPowerKeyNone;
    if (newOff) return kBaldurPowerKeyLockAndWake;
    if (screenOff || wake) return kBaldurPowerKeyTurnOn;
    return pressed && !pendingOn ? kBaldurPowerKeyWakeIfAsleep : kBaldurPowerKeyNone;
}

// The short-press counter advances on release. The live power counter
// advances on key-down, before the display wake command is sent.
static inline bool baldur_direct_touch_wake(bool armed, uint32_t before, uint32_t current,
                                            bool asleep, bool pending, bool sessionLocked,
                                            BaldurNativeScreenLockState nativePolicy) {
    return armed && current == before + 1u && asleep && pending && sessionLocked &&
           nativePolicy == kBaldurNativeScreenLockOff;
}

// The power key starts one screen-off interval. Display sleep is part of that
// interval, but system sleep fulfils it even if macOS went idle on its own.
// All times supplied here are system uptime in seconds.
typedef struct {
    double checkAt;
    uint64_t generation;
} BaldurScreenOffSleep;

static inline void baldur_schedule_screen_off_sleep(BaldurScreenOffSleep *sleep, double now, double delay) {
    ++sleep->generation;
    sleep->checkAt = delay > 0 ? now + delay : 0;
}

static inline void baldur_cancel_screen_off_sleep(BaldurScreenOffSleep *sleep) {
    ++sleep->generation;
    sleep->checkAt = 0;
}

static inline bool baldur_screen_off_sleep_due(const BaldurScreenOffSleep *sleep, double now) {
    return sleep->checkAt > 0 && now >= sleep->checkAt;
}

static inline bool baldur_display_request_current(const BaldurScreenOffSleep *sleep, uint64_t generation,
                                                   bool screenOff, bool displayAsleep) {
    return generation == sleep->generation && screenOff && !displayAsleep;
}

static inline bool baldur_touch_unlock_wants_native_screenlock_off(bool enabled,
                                                                   bool configured,
                                                                   bool lockOnWake) {
    return enabled && configured && lockOnWake;
}

typedef struct {
    bool touchUnlockEnabled;
    bool touchUnlockConfigured;
    bool lockOnWake;
    bool touchLockPending;
    bool nativeSystemScreenLocked;
    bool nativeScreenLockImmediateOnSleep;
    bool justUnlocked;
} BaldurLockArbitrationInput;

typedef enum {
    kBaldurDisplaySleep,
    kBaldurDisplayWake,
    kBaldurSessionUnlocked,
} BaldurLockEvent;

typedef enum {
    kBaldurTouchLockNone,
    kBaldurTouchLockArm,
    kBaldurTouchLockRestore,
} BaldurTouchLockAction;

// loginwindow can post screenIsLocked / screenIsUnlocked even with screenLock off.
// These events decide which UI is in front. They cannot satisfy a pending challenge.
static inline BaldurTouchLockAction baldur_touch_lock_action(const BaldurLockArbitrationInput *in,
                                                            BaldurLockEvent event) {
    if (!in || in->nativeSystemScreenLocked) return kBaldurTouchLockNone;
    if (in->touchLockPending) {
        return event == kBaldurDisplaySleep ? kBaldurTouchLockNone : kBaldurTouchLockRestore;
    }
    // A standalone native unlock (e.g. Ctrl+Cmd+Q) must never create a new challenge.
    if (event == kBaldurSessionUnlocked || in->nativeScreenLockImmediateOnSleep ||
        !baldur_touch_unlock_wants_native_screenlock_off(in->touchUnlockEnabled,
                                                        in->touchUnlockConfigured,
                                                        in->lockOnWake)) {
        return kBaldurTouchLockNone;
    }
    // Suppress trailing wake notifications, but always protect a new sleep cycle.
    if (event == kBaldurDisplayWake && in->justUnlocked) return kBaldurTouchLockNone;
    return kBaldurTouchLockArm;
}

typedef enum {
    kBaldurScreenOffSleepNow = 0,
    kBaldurScreenOffDeferExternalPower,
    kBaldurScreenOffDeferBlocker,
    kBaldurScreenOffResetIdleTimer,
} BaldurScreenOffSleepAction;

// Screen-off auto-sleep arbitration: never force IOPMSleepSystem while external AC power is
// connected (honoring pmset -c sleep 0 and preventing s2idle from stalling overnight charging).
// When unplugged while the screen is still dark, grant a fresh idle grace period before sleeping.
static inline BaldurScreenOffSleepAction baldur_screen_off_sleep_action(bool externalPower,
                                                                        bool hasSystemBlocker,
                                                                        bool wasDeferredByExternalPower) {
    if (externalPower) return kBaldurScreenOffDeferExternalPower;
    if (hasSystemBlocker) return kBaldurScreenOffDeferBlocker;
    if (wasDeferredByExternalPower) return kBaldurScreenOffResetIdleTimer;
    return kBaldurScreenOffSleepNow;
}

typedef enum {
    kBaldurNativeKeyboardHidden,
    kBaldurNativeKeyboardManual,
    kBaldurNativeKeyboardAuto,
} BaldurNativeKeyboardMode;

// loginwindow briefly reports a lock even on passwordless wake. The touch
// challenge has its own keys. If the native UI persists, offer the summon
// button for an unexpected password prompt without ever auto-opening TouchKeys.
static inline BaldurNativeKeyboardMode baldur_native_keyboard_mode(
    bool touchLockPending, BaldurNativeScreenLockState policy, bool awake, double now, double *awakeSince) {
    if (!awake) *awakeSince = 0;
    else if (!*awakeSince) *awakeSince = now;
    if (!touchLockPending || policy != kBaldurNativeScreenLockOff) return kBaldurNativeKeyboardAuto;
    return awake && now - *awakeSince >= 1.0 ? kBaldurNativeKeyboardManual : kBaldurNativeKeyboardHidden;
}

#ifdef __cplusplus
}
#endif
