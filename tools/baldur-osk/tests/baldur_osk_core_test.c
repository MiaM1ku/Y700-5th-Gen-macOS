// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for BaldurOskCore.h (physical keyboard detection, dynamic volume keys,
// 9-dot pattern midpoint auto-insertion, PBKDF2-SHA256 verification, lockout tiers, and
// refresh-rate-preserving HiDPI display mode selection).
#include "../BaldurOskCore.h"
#include "../touchkeys/BaldurKeyBoard.h"
#include "../touchkeys/BaldurOskFocus.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void testPhysicalKeyboardClassifier(void) {
    // 1. Self virtual keyboard (BaldurVirtualKbdHID 0x0627:0x0001) MUST be excluded
    BaldurHidKeyboardInfo selfVkbd = {
        0x0627, 0x0001, 0x01, 0x06, -1, false, "USB", "Baldur Virtual Keyboard", "BaldurVkbd0"
    };
    assert(!baldur_is_physical_external_keyboard(&selfVkbd));

    // 2. Virtual keyboard control HID (0x1af4:0x4b42) MUST be excluded (even if usage forged)
    BaldurHidKeyboardInfo ctrl = {
        0x1af4, 0x4b42, 0x01, 0x06, -1, false, "SPI", "Baldur Keyboard Control", "BaldurVkbdCtrl0"
    };
    assert(!baldur_is_physical_external_keyboard(&ctrl));

    // 3. BaldurButtons (0x1af4:0x5042) MUST be excluded
    BaldurHidKeyboardInfo btns = {
        0x1af4, 0x5042, 0x0c, 0x01, -1, false, "SPMI", "Baldur Buttons", ""
    };
    assert(!baldur_is_physical_external_keyboard(&btns));
    btns.primaryUsagePage = 0x01;
    btns.primaryUsage = 0x06;
    assert(!baldur_is_physical_external_keyboard(&btns));

    // 4. Composite gaming mouse macro endpoint (live hardware: MCHOSE A7 V2 Pro, BootProtocol=0 + mouse sibling)
    BaldurHidKeyboardInfo gamingMouseMacro = {
        0x3837, 0x100a, 0x01, 0x06, 0, true, "USB", "MCHOSE A7 V2 Pro", "0123456789"
    };
    assert(!baldur_is_physical_external_keyboard(&gamingMouseMacro));

    // 5. Real USB physical keyboard (even though Sm8750UsbHost sets Built-In=Yes) -> MUST count!
    BaldurHidKeyboardInfo usbKbd = {
        0x3434, 0x0404, 0x01, 0x06, 1, false, "USB", "Keychron K2 Pro", ""
    };
    assert(baldur_is_physical_external_keyboard(&usbKbd));

    // 6. Standalone NKRO USB keyboard (BootProtocol=0, no mouse sibling) -> MUST count!
    BaldurHidKeyboardInfo nkroUsb = {
        0xfeed, 0x1234, 0x01, 0x06, 0, false, "USB", "Custom QMK", ""
    };
    assert(baldur_is_physical_external_keyboard(&nkroUsb));

    // 7. Wireless keyboard+mouse combo dongle with BootProtocol=1 -> MUST count!
    BaldurHidKeyboardInfo logiCombo = {
        0x046d, 0xc52b, 0x01, 0x06, 1, true, "USB", "USB Receiver", ""
    };
    assert(baldur_is_physical_external_keyboard(&logiCombo));
    logiCombo.bootProtocol = 0;
    assert(baldur_is_physical_external_keyboard(&logiCombo));

    BaldurHidKeyboardInfo mouseReceiver = gamingMouseMacro;
    mouseReceiver.product = "USB Receiver";
    assert(!baldur_is_physical_external_keyboard(&mouseReceiver));
    mouseReceiver.product = "Wireless Keyboard and Mouse Combo";
    assert(baldur_is_physical_external_keyboard(&mouseReceiver));

    // 8. Real Bluetooth / BLE keyboard -> MUST count!
    BaldurHidKeyboardInfo btKbd = {
        0x05ac, 0x029c, 0x01, 0x06, -1, false, "Bluetooth Low Energy", "Magic Keyboard", ""
    };
    assert(baldur_is_physical_external_keyboard(&btKbd));
    btKbd.hasMouseSiblingOnSameLocation = true;
    btKbd.product = "Bluetooth Keyboard and Trackpad";
    assert(baldur_is_physical_external_keyboard(&btKbd));

    // M585/M590 shares a descriptor across keyboard and mouse collections (OnePlus #831).
    BaldurHidKeyboardInfo btMouse = {
        0x046d, 0xb01b, 0x01, 0x06, -1, false, "Bluetooth Low Energy", "M585/M590", ""
    };
    assert(!baldur_is_physical_external_keyboard(&btMouse));
    btMouse.transport = "Bluetooth";
    assert(!baldur_is_physical_external_keyboard(&btMouse));

    // 9. BLE Stylus / Pencil -> MUST be excluded!
    BaldurHidKeyboardInfo pen = {
        0x17ef, 0x6001, 0x01, 0x06, -1, false, "Bluetooth Low Energy", "Lenovo Tab Pencil", ""
    };
    assert(!baldur_is_physical_external_keyboard(&pen));

    // 10. Non-keyboard primary usage (mouse) -> MUST be excluded!
    BaldurHidKeyboardInfo mouse = {
        0x046d, 0xb034, 0x01, 0x02, 2, false, "USB", "MX Master", ""
    };
    assert(!baldur_is_physical_external_keyboard(&mouse));
    mouse.primaryUsage = 0x06;
    assert(!baldur_is_physical_external_keyboard(&mouse));
}

static const uint8_t keyboardLEDs[] = {
    0x05, 0x08, 0x09, 0x02, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x91, 0x02,
    0x75, 0x07, 0x95, 0x01, 0x91, 0x01,
};

static void testMouseMacroReportDescriptor(void) {
    // Keyboard first, followed by a mouse application collection. The keyboard can
    // emit letter usages for macros, with no LED output (OnePlus #831).
    const uint8_t keyboardAndMouse[] = {
        0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x01, // Keyboard application
        0x05, 0x07, 0x19, 0x00, 0x29, 0xa4, 0x15, 0x00, 0x26, 0xa4, 0x00,
        0x75, 0x08, 0x95, 0x06, 0x81, 0x00, 0xc0,
        0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x85, 0x02, // Mouse application
        0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x02, 0x81, 0x06, 0xc0,
    };
    assert(baldur_hid_report_is_mouse_macro(keyboardAndMouse, sizeof(keyboardAndMouse)));
    BaldurHidKeyboardInfo composite = {0, 0, 1, 6, -1, false, "Bluetooth Low Energy", NULL, NULL};
    assert(!baldur_is_physical_external_keyboard_with_report(&composite, keyboardAndMouse, sizeof(keyboardAndMouse)));
    assert(baldur_is_physical_external_keyboard(&composite));
    assert(!baldur_hid_report_is_mouse_macro(keyboardAndMouse, sizeof(keyboardAndMouse) - 1));
    enum { keyboardEnd = 25 }; // Offset of the keyboard End Collection item.
    assert(!baldur_hid_report_is_mouse_macro(keyboardAndMouse, keyboardEnd + 1));
    assert(!baldur_hid_report_is_mouse_macro(NULL, 0));

    BaldurHidKeyboardInfo usbMacro = composite;
    usbMacro.transport = "USB";
    usbMacro.bootProtocol = 0;
    assert(baldur_hid_should_read_keyboard_report(&usbMacro));
    assert(!baldur_is_physical_external_keyboard_with_report(&usbMacro, keyboardAndMouse, sizeof(keyboardAndMouse)));
    assert(baldur_is_physical_external_keyboard_with_report(&usbMacro, keyboardAndMouse, sizeof(keyboardAndMouse) - 1));
    assert(baldur_is_physical_external_keyboard(&usbMacro));

    uint8_t macroWithLEDs[sizeof(keyboardAndMouse) + sizeof(keyboardLEDs)];
    memcpy(macroWithLEDs, keyboardAndMouse, keyboardEnd);
    memcpy(macroWithLEDs + keyboardEnd, keyboardLEDs, sizeof(keyboardLEDs));
    memcpy(macroWithLEDs + keyboardEnd + sizeof(keyboardLEDs), keyboardAndMouse + keyboardEnd,
           sizeof(keyboardAndMouse) - keyboardEnd);
    assert(baldur_hid_report_is_mouse_macro(macroWithLEDs, sizeof(macroWithLEDs)));
    assert(!baldur_is_physical_external_keyboard_with_report(&composite, macroWithLEDs, sizeof(macroWithLEDs)));
    assert(!baldur_is_physical_external_keyboard_with_report(&usbMacro, macroWithLEDs, sizeof(macroWithLEDs)));

    const uint8_t sparseKeyboard[] = {
        0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x01,
        0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01,
        0x75, 0x01, 0x95, 0x08, 0x81, 0x02, // Modifiers
        0x09, 0x04, 0x09, 0x05, 0x75, 0x01, 0x95, 0x02, 0x81, 0x02, // A and B only
        0x75, 0x06, 0x95, 0x01, 0x81, 0x01,
    };
    uint8_t sparseWithLEDs[sizeof(sparseKeyboard) + sizeof(keyboardLEDs) + sizeof(keyboardAndMouse) - keyboardEnd];
    memcpy(sparseWithLEDs, sparseKeyboard, sizeof(sparseKeyboard));
    memcpy(sparseWithLEDs + sizeof(sparseKeyboard), keyboardLEDs, sizeof(keyboardLEDs));
    memcpy(sparseWithLEDs + sizeof(sparseKeyboard) + sizeof(keyboardLEDs), keyboardAndMouse + keyboardEnd,
           sizeof(keyboardAndMouse) - keyboardEnd);
    assert(baldur_hid_report_is_mouse_macro(sparseWithLEDs, sizeof(sparseWithLEDs)));
    assert(!baldur_is_physical_external_keyboard_with_report(&composite, sparseWithLEDs, sizeof(sparseWithLEDs)));
    composite.transport = "Bluetooth";
    assert(!baldur_is_physical_external_keyboard_with_report(&composite, sparseWithLEDs, sizeof(sparseWithLEDs)));
}

static void testKeyboardPointerReportDescriptor(void) {
    // LED-less ZMK-style keyboard reports with the standard eight modifier bits.
    const uint8_t keyboard[] = {
        0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x01,
        0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01,
        0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
        0x75, 0x08, 0x95, 0x01, 0x81, 0x01, // Reserved byte
    };
    const uint8_t keyInputs[][14] = {
        {0x19, 0x00, 0x29, 0x65, 0x15, 0x00, 0x25, 0x65, 0x75, 0x08, 0x95, 0x06, 0x81, 0x00}, // Key array
        {0x19, 0x00, 0x29, 0x73, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x74, 0x81, 0x02}, // NKRO bitmap
    };
    const uint8_t pointer[] = {
        0xc0, // End the keyboard application.
        0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x85, 0x02, // Mouse application
        0x09, 0x01, 0xa1, 0x00, // Physical pointer collection
        0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01,
        0x75, 0x01, 0x95, 0x03, 0x81, 0x02, 0x75, 0x05, 0x95, 0x01, 0x81, 0x01,
        0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7f,
        0x75, 0x08, 0x95, 0x02, 0x81, 0x06, 0xc0, 0xc0,
    };
    BaldurHidKeyboardInfo toucan = {0, 0, 1, 6, -1, false, "Bluetooth Low Energy", "Toucan", NULL};
    BaldurHidKeyboardInfo usbKeyboard = {0, 0, 1, 6, 0, false, "USB", NULL, NULL};
    BaldurHidKeyboardInfo logitech = {0x046d, 0xb01b, 1, 6, -1, false, "Bluetooth Low Energy", "M585/M590", NULL};
    uint8_t report[sizeof(keyboard) + sizeof(keyInputs[0]) + sizeof(pointer)];
    uint8_t reportWithLEDs[sizeof(report) + sizeof(keyboardLEDs)];
    size_t keyboardSize = sizeof(keyboard) + sizeof(keyInputs[0]);
    memcpy(report, keyboard, sizeof(keyboard));
    memcpy(report + keyboardSize, pointer, sizeof(pointer));
    memcpy(reportWithLEDs + keyboardSize, keyboardLEDs, sizeof(keyboardLEDs));
    memcpy(reportWithLEDs + keyboardSize + sizeof(keyboardLEDs), pointer, sizeof(pointer));
    for (size_t i = 0; i < sizeof(keyInputs) / sizeof(keyInputs[0]); ++i) {
        memcpy(report + sizeof(keyboard), keyInputs[i], sizeof(keyInputs[i]));
        assert(!baldur_hid_report_is_mouse_macro(report, sizeof(report)));
        assert(baldur_is_physical_external_keyboard_with_report(&toucan, report, sizeof(report)));
        assert(baldur_is_physical_external_keyboard_with_report(&usbKeyboard, report, sizeof(report)));
        assert(!baldur_is_physical_external_keyboard_with_report(&logitech, report, sizeof(report)));
        memcpy(reportWithLEDs, report, keyboardSize);
        assert(baldur_hid_report_traits(reportWithLEDs, sizeof(reportWithLEDs)).typingKeyboardWithLEDs);
        assert(baldur_is_physical_external_keyboard_with_report(&toucan, reportWithLEDs, sizeof(reportWithLEDs)));
        assert(baldur_is_physical_external_keyboard_with_report(&usbKeyboard, reportWithLEDs, sizeof(reportWithLEDs)));
        assert(!baldur_is_physical_external_keyboard_with_report(&logitech, reportWithLEDs, sizeof(reportWithLEDs)));
    }
}

static void testUsbReceiverReportDescriptor(void) {
    // The receiver's keyboard interface is non-boot and its mouse is a separate IOKit device.
    const uint8_t keyboard[] = {
        0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x01, // Keyboard application, report ID 1
        0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01,
        0x75, 0x01, 0x95, 0x08, 0x81, 0x02, // Eight modifier bits
        0x75, 0x08, 0x95, 0x01, 0x81, 0x01, // Reserved byte
        0x19, 0x00, 0x29, 0x65, 0x15, 0x00, 0x25, 0x65,
        0x75, 0x08, 0x95, 0x06, 0x81, 0x00, // Six-key array
    };
    const uint8_t leds[] = {
        0x05, 0x08, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01,
        0x75, 0x01, 0x95, 0x03, 0x91, 0x02, // Num Lock, Caps Lock, Scroll Lock
        0x75, 0x05, 0x95, 0x01, 0x91, 0x01, 0xc0,
    };
    const uint8_t sparseMacro[] = {
        0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x01,
        0x05, 0x07, 0x09, 0x04, 0x09, 0x05, 0x15, 0x00, 0x25, 0x01,
        0x75, 0x01, 0x95, 0x02, 0x81, 0x02, // Two keys for programmable mouse buttons
        0x75, 0x06, 0x95, 0x01, 0x81, 0x01,
    };
    const uint8_t arrayKeyboard[] = {
        0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x01,
        0x05, 0x07, 0x19, 0x00, 0x29, 0xe7, 0x15, 0x00, 0x26, 0xe7, 0x00,
        0x75, 0x08, 0x95, 0x06, 0x81, 0x00, // One array for ordinary keys and modifiers
    };
    BaldurHidKeyboardInfo receiver = {0x3938, 0x1031, 1, 6, 0, true, "USB", "USB Receiver", NULL};
    uint8_t report[sizeof(keyboard) + sizeof(leds)];
    memcpy(report, keyboard, sizeof(keyboard));
    memcpy(report + sizeof(keyboard), leds, sizeof(leds));
    assert(baldur_hid_should_read_keyboard_report(&receiver));
    assert(baldur_is_physical_external_keyboard_with_report(&receiver, report, sizeof(report)));
    report[sizeof(keyboard) - 11] = 0xe7; // Usage Maximum includes modifiers, but their bits are reported separately.
    assert(baldur_is_physical_external_keyboard_with_report(&receiver, report, sizeof(report)));
    report[sizeof(keyboard) - 11] = 0x65;
    receiver.bootProtocol = -1;
    assert(baldur_is_physical_external_keyboard_with_report(&receiver, report, sizeof(report)));

    for (size_t length = 0; length < sizeof(report); ++length) {
        assert(!baldur_is_physical_external_keyboard_with_report(&receiver, report, length));
    }
    receiver.primaryUsage = kBaldurHidUsageMouse;
    assert(!baldur_is_physical_external_keyboard_with_report(&receiver, report, sizeof(report)));
    receiver.primaryUsage = kBaldurHidUsageKeyboard;
    receiver.bootProtocol = 2;
    assert(!baldur_is_physical_external_keyboard_with_report(&receiver, report, sizeof(report)));
    receiver.bootProtocol = 0;

    report[sizeof(keyboard) - 5] = 0x01; // A one-bit Array selector cannot address the key range.
    assert(!baldur_is_physical_external_keyboard_with_report(&receiver, report, sizeof(report)));
    report[sizeof(keyboard) - 5] = 0x08;
    report[sizeof(keyboard) - 1] = 0x02; // Six Variable fields cannot carry the full declared range.
    assert(!baldur_is_physical_external_keyboard_with_report(&receiver, report, sizeof(report)));
    report[sizeof(keyboard) - 1] = 0x00;
    report[sizeof(keyboard)] = 0xc0;
    assert(!baldur_is_physical_external_keyboard_with_report(&receiver, report, sizeof(keyboard) + 1));

    const size_t applicationHeaderLength = 8;
    uint8_t separateLEDApplication[sizeof(keyboard) + 1 + applicationHeaderLength + sizeof(leds)];
    memcpy(separateLEDApplication, report, sizeof(keyboard) + 1);
    memcpy(separateLEDApplication + sizeof(keyboard) + 1, keyboard, applicationHeaderLength);
    separateLEDApplication[sizeof(keyboard) + applicationHeaderLength] = 0x02; // Report ID 2
    memcpy(separateLEDApplication + sizeof(keyboard) + 1 + applicationHeaderLength, leds, sizeof(leds));
    assert(!baldur_is_physical_external_keyboard_with_report(&receiver, separateLEDApplication,
                                                             sizeof(separateLEDApplication)));

    memcpy(report, sparseMacro, sizeof(sparseMacro));
    memcpy(report + sizeof(sparseMacro), leds, sizeof(leds));
    assert(!baldur_is_physical_external_keyboard_with_report(&receiver, report, sizeof(sparseMacro) + sizeof(leds)));
    memcpy(report + applicationHeaderLength, leds, sizeof(leds));
    assert(!baldur_is_physical_external_keyboard_with_report(&receiver, report, applicationHeaderLength + sizeof(leds)));

    uint8_t arrayReport[sizeof(arrayKeyboard) + sizeof(leds)];
    memcpy(arrayReport, arrayKeyboard, sizeof(arrayKeyboard));
    memcpy(arrayReport + sizeof(arrayKeyboard), leds, sizeof(leds));
    assert(baldur_is_physical_external_keyboard_with_report(&receiver, arrayReport, sizeof(arrayReport)));
    arrayReport[sizeof(arrayKeyboard) - 8] = 0x65; // Letters remain reachable, but this report has no modifier bits.
    assert(!baldur_is_physical_external_keyboard_with_report(&receiver, arrayReport, sizeof(arrayReport)));
    arrayReport[sizeof(arrayKeyboard) - 8] = 0x01; // Logical Maximum 1 makes the wide usage list unreachable.
    assert(!baldur_is_physical_external_keyboard_with_report(&receiver, arrayReport, sizeof(arrayReport)));
}

static void testFocusElementOwnership(void) {
    const int32_t ownerPID = 101;
    const int32_t remotePID = 202;
    const int32_t oskPID = 303;
    assert(baldur_osk_focus_belongs_to_owner(ownerPID, ownerPID, oskPID, true));
    assert(baldur_osk_focus_belongs_to_owner(ownerPID, ownerPID, oskPID, false));
    assert(baldur_osk_focus_belongs_to_owner(ownerPID, remotePID, oskPID, true));
    assert(!baldur_osk_focus_belongs_to_owner(ownerPID, remotePID, oskPID, false));
    assert(!baldur_osk_focus_belongs_to_owner(ownerPID, oskPID, oskPID, true));
    assert(!baldur_osk_focus_belongs_to_owner(ownerPID, oskPID, oskPID, false));
    assert(!baldur_osk_focus_belongs_to_owner(oskPID, oskPID, oskPID, false));
    assert(!baldur_osk_focus_belongs_to_owner(oskPID, remotePID, oskPID, true));
    assert(!baldur_osk_focus_belongs_to_owner(0, remotePID, oskPID, true));
    assert(!baldur_osk_focus_belongs_to_owner(-1, remotePID, oskPID, true));
    assert(!baldur_osk_focus_belongs_to_owner(ownerPID, 0, oskPID, true));
    assert(!baldur_osk_focus_belongs_to_owner(ownerPID, -1, oskPID, true));
}

static void testFocusAndDismissal(void) {
    BaldurOskState state = {0};
    BaldurOskGuards guards = { .automaticEnabled = true };
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskNoChange);
    assert(baldur_osk_should_read_focus(&state));
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusNonText, 101, 1, false) == kBaldurOskNoChange);
    assert(!state.visible && state.focusPID == 0);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, false) == kBaldurOskShow);
    assert(state.visible && state.focusPID == 101);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusUnavailable, 101, 1, false) == kBaldurOskNoChange);
    assert(state.visible && state.focusPID == 101);

    assert(baldur_osk_manual_dismiss(&state) == kBaldurOskHide);
    // A moved element compares equal. A transient failure times out before element equality is available.
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, true) == kBaldurOskNoChange);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusUnavailable, 101, 1, false) == kBaldurOskNoChange);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, true) == kBaldurOskNoChange);
    assert(!state.visible && state.dismissed && state.focusPID == 101);

    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, false) == kBaldurOskShow);
    assert(baldur_osk_manual_dismiss(&state) == kBaldurOskHide);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 202, 1, true) == kBaldurOskShow);
    assert(baldur_osk_manual_dismiss(&state) == kBaldurOskHide);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusUnavailable, 101, 1, false) == kBaldurOskNoChange);
    assert(!state.dismissed && state.focusPID == 0);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, false) == kBaldurOskShow);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusNonText, 101, 1, false) == kBaldurOskHide);
    assert(state.focusPID == 0 && !state.dismissed);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, true) == kBaldurOskShow);

    assert(baldur_osk_manual_show(&state) == kBaldurOskNoChange);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusNonText, 101, 1, false) == kBaldurOskNoChange);
    assert(state.visible && state.visibility == kBaldurOskManual);
}

static void testDismissalAfterFocusQueryTimeout(void) {
    BaldurOskState state = {.guards = {.automaticEnabled = true}};
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, false) == kBaldurOskShow);
    baldur_osk_await_dismissal_confirmation(&state, 101, 1);
    assert(baldur_osk_manual_dismiss(&state) == kBaldurOskHide);
    // No notification and no element identity from either the confirmation or the next poll.
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusUnavailable, 101, 1, false) == kBaldurOskNoChange);
    assert(!state.pendingDismissalPID && !state.pendingDismissalGeneration);
    assert(state.dismissed && !state.visible && state.focusPID == 101);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusUnavailable, 101, 1, false) == kBaldurOskNoChange);

    // Recover directly on B in the same application. Only the first poll should show the keyboard.
    BaldurOskState onB = state;
    assert(baldur_osk_apply_focus(&onB, kBaldurOskFocusText, 101, 1, false) == kBaldurOskShow);
    assert(onB.visible && !onB.dismissed);
    assert(baldur_osk_apply_focus(&onB, kBaldurOskFocusText, 101, 1, true) == kBaldurOskNoChange);

    // Recovering on A instead must preserve its dismissal.
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, true) == kBaldurOskNoChange);
    assert(!state.visible && state.dismissed && state.focusPID == 101);
}

static void testDismissalBeforeFocusResolution(void) {
    BaldurOskState state = {.guards = {.automaticEnabled = true}};
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, false) == kBaldurOskShow);
    // B's focus notification arrived before dismissal, but AX has not identified B yet.
    state.unresolvedFocusEvent = true;
    baldur_osk_await_dismissal_confirmation(&state, 101, 1);
    assert(baldur_osk_manual_dismiss(&state) == kBaldurOskHide);
    assert(!state.visible && state.dismissed);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusUnavailable, 101, 1, false) == kBaldurOskNoChange);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusUnavailable, 101, 1, false) == kBaldurOskNoChange);
    assert(state.pendingDismissalPID == 101 && state.pendingDismissalGeneration == 1 && !state.visible);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, false) == kBaldurOskNoChange);
    assert(!state.pendingDismissalPID && !state.pendingDismissalGeneration && state.dismissed && !state.visible);
    assert(!state.unresolvedFocusEvent);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, true) == kBaldurOskNoChange);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, false) == kBaldurOskShow);
}

static void testDismissalBoundBeforeClassification(void) {
    BaldurOskState state = {.guards = {.automaticEnabled = true}};
    assert(baldur_osk_manual_show(&state) == kBaldurOskShow);
    baldur_osk_await_dismissal_confirmation(&state, 101, 1);
    assert(baldur_osk_manual_dismiss(&state) == kBaldurOskHide);
    assert(!state.focusPID && !state.dismissed);

    // The confirmation resolves the element's identity before its classification is available.
    assert(baldur_osk_bind_pending_dismissal(&state, 101, 1));
    assert(!state.pendingDismissalPID && !state.pendingDismissalGeneration);
    assert(state.focusPID == 101 && state.dismissed && !state.visible);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusUnavailable, 101, 1, false) == kBaldurOskNoChange);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, true) == kBaldurOskNoChange);
    assert(state.dismissed && !state.visible);

    // An unavailable confirmation for a new element binds the dismissal before the next field appears.
    baldur_osk_await_dismissal_confirmation(&state, 101, 1);
    assert(baldur_osk_manual_dismiss(&state) == kBaldurOskNoChange);
    assert(baldur_osk_bind_pending_dismissal(&state, 101, 1));
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusUnavailable, 101, 1, false) == kBaldurOskNoChange);
    assert(!baldur_osk_bind_pending_dismissal(&state, 101, 1));
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, false) == kBaldurOskShow);
    assert(state.visible && !state.dismissed);
}

static void testPendingDismissalGeneration(void) {
    BaldurOskState state = {.guards = {.automaticEnabled = true}};
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, false) == kBaldurOskShow);
    baldur_osk_await_dismissal_confirmation(&state, 101, 1);
    assert(baldur_osk_manual_dismiss(&state) == kBaldurOskHide);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 2, false) == kBaldurOskShow);
    assert(!state.pendingDismissalPID && !state.pendingDismissalGeneration && !state.dismissed);

    baldur_osk_await_dismissal_confirmation(&state, 101, 2);
    assert(baldur_osk_manual_dismiss(&state) == kBaldurOskHide);
    assert(!baldur_osk_bind_pending_dismissal(&state, 101, 1));
    assert(!baldur_osk_bind_pending_dismissal(&state, 202, 2));
    assert(state.pendingDismissalPID == 101 && state.pendingDismissalGeneration == 2);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusUnavailable, 101, 3, false) == kBaldurOskNoChange);
    assert(!state.pendingDismissalPID && !state.pendingDismissalGeneration);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 3, true) == kBaldurOskNoChange);
    assert(state.dismissed && !state.visible);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 3, false) == kBaldurOskShow);
}

static void testPendingDismissalCancellation(void) {
    BaldurOskState state = {.guards = {.automaticEnabled = true}};
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, false) == kBaldurOskShow);
    baldur_osk_await_dismissal_confirmation(&state, 101, 1);
    assert(baldur_osk_manual_dismiss(&state) == kBaldurOskHide);
    baldur_osk_cancel_pending_dismissal(&state); // A newer focus event supersedes the confirmation.
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, true) == kBaldurOskNoChange);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, false) == kBaldurOskShow);

    baldur_osk_await_dismissal_confirmation(&state, 101, 1);
    assert(baldur_osk_manual_dismiss(&state) == kBaldurOskHide);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusNonText, 101, 1, false) == kBaldurOskNoChange);
    assert(!state.pendingDismissalPID && !state.pendingDismissalGeneration && !state.dismissed);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, false) == kBaldurOskShow);

    baldur_osk_await_dismissal_confirmation(&state, 101, 1);
    assert(baldur_osk_manual_dismiss(&state) == kBaldurOskHide);
    assert(baldur_osk_change_focus_owner(&state, 0) == kBaldurOskNoChange);
    assert(!state.pendingDismissalPID && !state.pendingDismissalGeneration && state.dismissed);
    baldur_osk_await_dismissal_confirmation(&state, 101, 1);
    assert(baldur_osk_change_focus_owner(&state, 202) == kBaldurOskNoChange);
    assert(!state.pendingDismissalPID && !state.pendingDismissalGeneration && !state.dismissed);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 202, 2, false) == kBaldurOskShow);

    baldur_osk_await_dismissal_confirmation(&state, 202, 2);
    assert(baldur_osk_manual_dismiss(&state) == kBaldurOskHide);
    assert(baldur_osk_manual_show(&state) == kBaldurOskShow);
    assert(!state.pendingDismissalPID && !state.pendingDismissalGeneration);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 202, 2, false) == kBaldurOskNoChange);
    assert(state.visible && !state.dismissed);
}

static void testPendingDismissalWithExternalKeyboard(void) {
    BaldurOskGuards guards = {.automaticEnabled = true};
    BaldurOskState state = {.guards = guards};
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, false) == kBaldurOskShow);
    baldur_osk_await_dismissal_confirmation(&state, 101, 1);
    assert(baldur_osk_manual_dismiss(&state) == kBaldurOskHide);

    guards.externalKeyboard = true;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskNoChange);
    assert(!state.pendingDismissalPID && !state.pendingDismissalGeneration && state.dismissed);
    assert(!baldur_osk_bind_pending_dismissal(&state, 101, 1));
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, false) == kBaldurOskNoChange);

    guards.externalKeyboard = false;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskNoChange);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 2, false) == kBaldurOskShow);
    assert(state.visible && !state.dismissed);
}

static void testFocusOwnerChanges(void) {
    BaldurOskState state = {0};
    BaldurOskGuards guards = { .automaticEnabled = true };
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskNoChange);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, false) == kBaldurOskShow);
    assert(baldur_osk_change_focus_owner(&state, 0) == kBaldurOskNoChange);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusUnavailable, 101, 1, false) == kBaldurOskNoChange);
    assert(state.visible && state.focusPID == 101);
    assert(baldur_osk_change_focus_owner(&state, 202) == kBaldurOskHide);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusUnavailable, 202, 1, false) == kBaldurOskNoChange);
    assert(!state.visible && !state.focusPID);

    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 202, 1, false) == kBaldurOskShow);
    assert(baldur_osk_manual_dismiss(&state) == kBaldurOskHide);
    assert(baldur_osk_change_focus_owner(&state, 0) == kBaldurOskNoChange);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 202, 1, true) == kBaldurOskNoChange);
    assert(state.dismissed && state.focusPID == 202);
    assert(baldur_osk_change_focus_owner(&state, 101) == kBaldurOskNoChange);
    assert(!state.dismissed && !state.focusPID);

    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, false) == kBaldurOskShow);
    assert(baldur_osk_manual_show(&state) == kBaldurOskNoChange);
    assert(baldur_osk_change_focus_owner(&state, 202) == kBaldurOskNoChange);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusUnavailable, 202, 1, false) == kBaldurOskNoChange);
    assert(state.visible && state.visibility == kBaldurOskManual);
}

static void testSecureInputWithoutAx(void) {
    BaldurOskState state = {0};
    BaldurOskGuards guards = { .automaticEnabled = true };
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskNoChange);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusUnavailable, 101, 1, false) == kBaldurOskNoChange);
    guards.secureInput = true;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskShow);
    assert(state.visible && state.visibility == kBaldurOskSecureInput);
    assert(!baldur_osk_should_read_focus(&state));
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, false) == kBaldurOskNoChange);
    assert(state.focusPID == 0);
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskNoChange);
    guards.secureInput = false;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskHide);
    assert(baldur_osk_should_read_focus(&state));

    guards.secureInput = true;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskShow);
    assert(baldur_osk_manual_dismiss(&state) == kBaldurOskHide);
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskNoChange);
    guards.secureInput = false;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskNoChange);

    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, false) == kBaldurOskShow);
    guards.secureInput = true;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskNoChange);
    guards.secureInput = false;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskNoChange);
    assert(state.visible && state.visibility == kBaldurOskTextFocus);

    // Secure input may rise before the password prompt takes activation.
    guards.secureInput = true;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskNoChange);
    assert(baldur_osk_change_focus_owner(&state, 202) == kBaldurOskNoChange);
    assert(state.visible && state.visibility == kBaldurOskSecureInput && !state.focusPID);
    guards.secureInput = false;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskHide);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, false) == kBaldurOskShow);
    assert(baldur_osk_manual_dismiss(&state) == kBaldurOskHide);
    guards.secureInput = true;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskShow);
    guards.secureInput = false;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskHide);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, true) == kBaldurOskNoChange);
    assert(state.dismissed && !state.visible);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, false) == kBaldurOskShow);

    guards.displayAsleep = true;
    guards.secureInput = true;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskHide);
    guards.displayAsleep = false;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskShow);
    assert(!baldur_osk_should_read_focus(&state));
    assert(baldur_osk_manual_dismiss(&state) == kBaldurOskHide);
    guards.displayAsleep = true;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskNoChange);
    guards.displayAsleep = false;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskNoChange);

    guards.secureInput = false;
    guards.systemLocked = true;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskShow);
    guards.secureInput = true;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskNoChange);
    assert(state.visibility == kBaldurOskNativeLock);
    guards.systemLocked = false;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskNoChange);
    assert(state.visible && state.visibility == kBaldurOskSecureInput);
    guards.secureInput = false;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskHide);

    guards.externalKeyboard = true;
    guards.secureInput = true;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskNoChange);
    guards.externalKeyboard = false;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskShow);
    assert(!baldur_osk_should_read_focus(&state));
    assert(baldur_osk_change_focus_owner(&state, 202) == kBaldurOskNoChange);
    assert(state.visible && !state.focusPID && state.visibility == kBaldurOskSecureInput);
    assert(baldur_osk_manual_show(&state) == kBaldurOskNoChange);
    guards.secureInput = false;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskNoChange);
    assert(state.visible && state.visibility == kBaldurOskManual);
}

static void testLockAndDisplayGuards(void) {
    BaldurOskState state = {0};
    BaldurOskGuards guards = { .externalKeyboard = true, .automaticEnabled = true };
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskNoChange);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusUnavailable, 101, 1, false) == kBaldurOskNoChange);

    guards.systemLocked = true;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskShow);
    assert(state.visible && state.visibility == kBaldurOskNativeLock && !baldur_osk_should_read_focus(&state));
    assert(baldur_osk_manual_dismiss(&state) == kBaldurOskHide);
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskShow);
    guards.displayAsleep = true;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskHide);
    assert(baldur_osk_manual_show(&state) == kBaldurOskNoChange);
    assert(!baldur_osk_should_read_focus(&state));
    guards.displayAsleep = false;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskShow);
    guards.systemLocked = false;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskHide);

    guards.externalKeyboard = false;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskNoChange);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, false) == kBaldurOskShow);
    guards.touchLocked = true;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskHide);
    assert(baldur_osk_manual_show(&state) == kBaldurOskNoChange);
    assert(!baldur_osk_should_read_focus(&state));
    guards.touchLocked = false;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskNoChange);
    assert(baldur_osk_should_read_focus(&state));
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, true) == kBaldurOskShow);
}

static void testExternalKeyboardVisibility(void) {
    BaldurOskState state = {0};
    BaldurOskGuards guards = { .automaticEnabled = true };
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskNoChange);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, false) == kBaldurOskShow);

    guards.externalKeyboard = true;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskHide);
    assert(!baldur_osk_should_read_focus(&state));
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, true) == kBaldurOskNoChange);
    guards.secureInput = true;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskNoChange);
    assert(baldur_osk_manual_show(&state) == kBaldurOskShow);
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskNoChange);

    guards.secureInput = false;
    guards.externalKeyboard = false;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskNoChange);
    guards.automaticEnabled = false;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskNoChange);
    assert(state.visible && !baldur_osk_should_read_focus(&state));
    baldur_osk_sync_visibility(&state, false);
    assert(!state.visible && !state.dismissed);
    guards.automaticEnabled = true;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskNoChange);
    assert(baldur_osk_apply_focus(&state, kBaldurOskFocusText, 101, 1, true) == kBaldurOskShow);
    guards.automaticEnabled = false;
    assert(baldur_osk_apply_guards(&state, guards) == kBaldurOskHide);
}

static int fixtureMainActivity;
static int fixtureChildActivity;

static int recordFixtureMainActivity(int argc, const char *const argv[]) {
    assert(argc == 1 && strcmp(argv[0], "baldur-osk-focus-test") == 0 && !argv[1]);
    ++fixtureMainActivity;
    return 0;
}

static int recordFixtureChildActivity(void) {
    ++fixtureChildActivity;
    return 0;
}

static void testFixtureEntryGuards(void) {
    const char *const commands[][4] = {
        { "baldur-osk-focus-test", "--force-slot-a", NULL },
        { "baldur-osk-focus-test", "--probe-slot-a", NULL },
        { "baldur-osk-focus-test", "--reboot-android", NULL },
        { "baldur-osk-focus-test", "--root-screenlock", "off", NULL },
    };
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i) {
        int argc = commands[i][2] ? 3 : 2;
        assert(baldur_osk_fixture_main_entry(argc, commands[i], recordFixtureMainActivity) == 2);
        assert(fixtureMainActivity == 0);
        assert(baldur_osk_fixture_child_entry(argc, commands[i], recordFixtureChildActivity) == 2);
        assert(fixtureChildActivity == 0);
    }

    const char *const argv[] = { "baldur-osk-focus-test", NULL };
    assert(baldur_osk_fixture_main_entry(1, argv, recordFixtureMainActivity) == 0);
    assert(fixtureMainActivity == 1 && fixtureChildActivity == 0);
    assert(baldur_osk_fixture_child_entry(1, argv, recordFixtureChildActivity) == 0);
    assert(fixtureMainActivity == 1 && fixtureChildActivity == 1);
    assert(baldur_osk_fixture_child_role('1') == kBaldurOskFixtureChildOne);
    assert(baldur_osk_fixture_child_role('2') == kBaldurOskFixtureChildTwo);
    assert(baldur_osk_fixture_child_role('\0') == kBaldurOskFixtureNoChild);
    assert(baldur_osk_fixture_child_role('3') == kBaldurOskFixtureNoChild);
}

static void testDynamicVolumeKeys(void) {
    assert(baldur_normalize_rotation_deg(0) == 0);
    assert(baldur_normalize_rotation_deg(90) == 90);
    assert(baldur_normalize_rotation_deg(180) == 180);
    assert(baldur_normalize_rotation_deg(270) == 270);
    assert(baldur_normalize_rotation_deg(-90) == 270);
    assert(baldur_normalize_rotation_deg(450) == 90);

    // Dynamic enabled: 0 & 90 keep polarity, 180 & 270 invert polarity
    assert(!baldur_should_swap_volume_keys(0, true));
    assert(!baldur_should_swap_volume_keys(90, true));
    assert(baldur_should_swap_volume_keys(180, true));
    assert(baldur_should_swap_volume_keys(270, true));

    // Dynamic disabled: never swaps
    assert(!baldur_should_swap_volume_keys(180, false));
    assert(!baldur_should_swap_volume_keys(270, false));
}

static void testPatternMidpointsAndPin(void) {
    // Exact 8 collinear midpoint pairs
    assert(baldur_pattern_midpoint(0, 2) == 1 && baldur_pattern_midpoint(2, 0) == 1);
    assert(baldur_pattern_midpoint(0, 6) == 3 && baldur_pattern_midpoint(6, 0) == 3);
    assert(baldur_pattern_midpoint(0, 8) == 4 && baldur_pattern_midpoint(8, 0) == 4);
    assert(baldur_pattern_midpoint(1, 7) == 4 && baldur_pattern_midpoint(7, 1) == 4);
    assert(baldur_pattern_midpoint(2, 6) == 4 && baldur_pattern_midpoint(6, 2) == 4);
    assert(baldur_pattern_midpoint(2, 8) == 5 && baldur_pattern_midpoint(8, 2) == 5);
    assert(baldur_pattern_midpoint(3, 5) == 4 && baldur_pattern_midpoint(5, 3) == 4);
    assert(baldur_pattern_midpoint(6, 8) == 7 && baldur_pattern_midpoint(8, 6) == 7);
    // Knight moves / adjacents have no midpoint
    assert(baldur_pattern_midpoint(0, 5) == -1);
    assert(baldur_pattern_midpoint(0, 1) == -1);
    assert(baldur_pattern_midpoint(0, 4) == -1);

    // Auto-insertion sequence: 0 -> 2 -> 8 -> 6 becomes 0-1-2-5-8-7-6
    int nodes[9];
    int count = 0;
    assert(baldur_pattern_append_node(nodes, &count, 9, 0));
    assert(baldur_pattern_append_node(nodes, &count, 9, 2)); // auto-inserts 1
    assert(baldur_pattern_append_node(nodes, &count, 9, 8)); // auto-inserts 5
    assert(baldur_pattern_append_node(nodes, &count, 9, 6)); // auto-inserts 7
    assert(!baldur_pattern_append_node(nodes, &count, 9, 2)); // duplicate ignored
    char fmt[32];
    assert(baldur_pattern_format(nodes, count, fmt, sizeof(fmt)));
    assert(strcmp(fmt, "0-1-2-5-8-7-6") == 0);

    // PIN validation
    assert(baldur_pin_valid("1234"));
    assert(baldur_pin_valid("000000"));
    assert(!baldur_pin_valid("123"));
    assert(!baldur_pin_valid("12a4"));
    assert(!baldur_pin_valid("123456789"));
}

static void testCryptoAndLockout(void) {
    // RFC 6070 PBKDF2-HMAC-SHA256 test vector: password="password", salt="salt", c=1
    // Expected: 120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b
    uint8_t dk[32];
    char hex[65];
    baldur_pbkdf2_sha256((const uint8_t *)"password", 8, (const uint8_t *)"salt", 4, 1, dk);
    baldur_hex_encode(dk, 32, hex);
    assert(strcmp(hex, "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b") == 0);

    // Round-trip hex decode + constant-time equal
    uint8_t dk2[32];
    assert(baldur_hex_decode(hex, dk2, 32));
    assert(baldur_ct_equal(dk, dk2, 32));
    dk2[15] ^= 1u;
    assert(!baldur_ct_equal(dk, dk2, 32));

    // Lockout tiers: 5 -> 30s, 8 -> 300s, 10 -> forceNativePassword
    BaldurLockoutState st = {0, 0, false};
    int64_t t = 1000;
    for (int i = 0; i < 4; ++i) {
        BaldurLockoutDecision d = baldur_lockout_record_fail(&st, t);
        assert(d.allowed && d.triesUntilNextLock == (uint32_t)(4 - i));
    }
    BaldurLockoutDecision d5 = baldur_lockout_record_fail(&st, t);
    assert(!d5.allowed && d5.cooldownRemaining == 30 && !d5.forceNativePassword);
    // After 30s cooldown expires
    BaldurLockoutDecision after30 = baldur_lockout_evaluate(&st, t + 30);
    assert(after30.allowed && after30.triesUntilNextLock == 3);
    baldur_lockout_record_fail(&st, t + 30); // #6
    baldur_lockout_record_fail(&st, t + 30); // #7
    BaldurLockoutDecision d8 = baldur_lockout_record_fail(&st, t + 30); // #8
    assert(!d8.allowed && d8.cooldownRemaining == 300 && !d8.forceNativePassword);
    baldur_lockout_record_fail(&st, t + 400); // #9
    BaldurLockoutDecision d10 = baldur_lockout_record_fail(&st, t + 400); // #10
    assert(!d10.allowed && d10.forceNativePassword);
    baldur_lockout_record_success(&st);
    BaldurLockoutDecision reset = baldur_lockout_evaluate(&st, t + 400);
    assert(reset.allowed && reset.failCount == 0 && !reset.forceNativePassword);
}

static void testDisplayModeSelectionPreservesRefreshRate(void) {
    // 60 Hz appears BEFORE 165 Hz in CGDisplayCopyAllDisplayModes list
    const BaldurDisplayModeDesc modes[] = {
        { 1520, 952, 3040,  60.0 },
        { 1520, 952, 3040,  90.0 },
        { 1520, 952, 3040, 120.0 },
        { 1520, 952, 3040, 165.0 },
        { 1216, 762, 2432,  60.0 },
        { 1216, 762, 2432, 165.0 },
    };
    // Preserves 165 Hz when applying 200% scale in landscape
    assert(baldur_select_display_mode(modes, 6, true, 200, 165.0) == 3);
    // Preserves 90 Hz when user selected 90 Hz
    assert(baldur_select_display_mode(modes, 6, true, 200, 90.0) == 1);
    // Defaults to highest refresh rate when preferredHz == 0
    assert(baldur_select_display_mode(modes, 6, true, 200, 0.0) == 3);
    // Switching to 250% preserves 165 Hz
    assert(baldur_select_display_mode(modes, 6, true, 250, 165.0) == 5);
}

static void testControlCenterPanelFrame(void) {
    const BaldurCCFrame portrait = { 0, 40, 952, 1450 };
    BaldurCCFrame p = baldur_cc_panel_frame(portrait, 920, 344, 686);
    assert(p.x == 600 && p.y == 798 && p.width == 344 && p.height == 686);

    // A short landscape viewport, first with the old anchor, then after the menu bar moves.
    const BaldurCCFrame landscape = { 0, 40, 1216, 660 };
    BaldurCCFrame l = baldur_cc_panel_frame(landscape, 920, 344, 686);
    assert(l.x == 748 && l.y == 46 && l.height == 648);
    l = baldur_cc_panel_frame(landscape, 1190, 344, 686);
    assert(l.x == 864 && l.y + l.height == 694);
    double scroll = baldur_cc_clamp_scroll(100, 686, l.height);
    assert(scroll == 38 && baldur_cc_clamp_scroll(scroll, 686, p.height) == 0);

    // Scaling down can leave a stale button position outside the new screen.
    BaldurCCFrame scaled = baldur_cc_panel_frame(portrait, 1190, 344, 686);
    assert(scaled.x == p.x && scaled.y == p.y);
    BaldurCCFrame left = baldur_cc_panel_frame((BaldurCCFrame){ -1280, -80, 1280, 800 }, -1270, 344, 686);
    assert(left.x == -1272 && left.y == 28);
    BaldurCCFrame small = baldur_cc_panel_frame((BaldurCCFrame){ 20, 30, 320, 220 }, 300, 344, 686);
    assert(small.x == 20 && small.width == 320 && small.y == 36 && small.height == 208);
}

static void testDirectTouchWake(void) {
    const BaldurNativeScreenLockState off = kBaldurNativeScreenLockOff;
    assert(baldur_direct_touch_wake(true, 8, 9, true, true, true, off));
    assert(baldur_direct_touch_wake(true, UINT32_MAX, 0, true, true, true, off));
    assert(!baldur_direct_touch_wake(true, 8, 8, true, true, true, off)); // charging banner
    assert(!baldur_direct_touch_wake(true, 8, 10, true, true, true, off));
    assert(!baldur_direct_touch_wake(false, 8, 9, true, true, true, off));
    assert(!baldur_direct_touch_wake(true, 8, 9, false, true, true, off));
    assert(!baldur_direct_touch_wake(true, 8, 9, true, false, true, off));
    assert(!baldur_direct_touch_wake(true, 8, 9, true, true, false, off));
    assert(!baldur_direct_touch_wake(true, 8, 9, true, true, true, kBaldurNativeScreenLockUnknown));
    assert(!baldur_direct_touch_wake(true, 8, 9, true, true, true, kBaldurNativeScreenLockOn));
}

static void testChargingBannerWake(void) {
    BaldurPowerKeyState key = {0};
    assert(baldur_power_key_sample(&key, 4, false, false, 2, false) == kBaldurPowerKeyNone);
    assert(baldur_power_key_sample(&key, 5, true, false, 3, false) == kBaldurPowerKeyTurnOff);
    assert(baldur_power_key_sample(&key, 5, true, true, 3, false) == kBaldurPowerKeyNone);

    // ScreensDidWake retires the software interval. The driver catches up
    // several polls later. Neither the stale level nor its clearing is a key.
    assert(baldur_power_key_sample(&key, 5, true, false, 3, false) == kBaldurPowerKeyNone);
    assert(baldur_power_key_sample(&key, 5, true, false, 3, false) == kBaldurPowerKeyNone);
    assert(baldur_power_key_sample(&key, 5, false, false, 3, false) == kBaldurPowerKeyNone);
    assert(baldur_power_key_sample(&key, 5, false, false, 3, false) == kBaldurPowerKeyNone);

    // Real presses still win, including off/on/off within one poll, a key
    // down before release updates the count, and a wake from idle display sleep.
    assert(baldur_power_key_sample(&key, 6, true, false, 4, false) == kBaldurPowerKeyTurnOff);
    assert(baldur_power_key_sample(&key, 8, true, true, 5, false) == kBaldurPowerKeyTurnOff);
    assert(baldur_power_key_sample(&key, 9, true, false, 6, false) == kBaldurPowerKeyTurnOff);
    assert(baldur_power_key_sample(&key, 9, false, true, 6, false) == kBaldurPowerKeyTurnOn);
    assert(baldur_power_key_sample(&key, 10, false, false, 6, false) == kBaldurPowerKeyWakeIfAsleep);

    // The first observation may already be off. A later rising edge can be
    // published before the counter. Follow both without relying on a timeout.
    key = (BaldurPowerKeyState){0};
    assert(baldur_power_key_sample(&key, 8, true, false, 7, false) == kBaldurPowerKeyTurnOff);
    assert(baldur_power_key_sample(&key, 8, false, false, 7, false) == kBaldurPowerKeyNone);
    assert(baldur_power_key_sample(&key, 8, true, false, 8, false) == kBaldurPowerKeyTurnOff);
}

static void testRelockOnFastPowerWake(void) {
    BaldurPowerKeyState key = {0};
    assert(baldur_power_key_sample(&key, 10, false, false, 3, false) == kBaldurPowerKeyNone);
    // Key-up followed by key-down between polls, before the second release.
    assert(baldur_power_key_sample(&key, 11, false, false, 4, true) == kBaldurPowerKeyLockAndWake);
    assert(baldur_power_key_sample(&key, 12, false, false, 4, true) == kBaldurPowerKeyNone);
    assert(baldur_power_key_sample(&key, 12, false, false, 4, false) == kBaldurPowerKeyNone);
    assert(baldur_power_key_sample(&key, 14, false, false, 5, false) == kBaldurPowerKeyLockAndWake);
    assert(baldur_power_key_sample(&key, 15, true, false, 6, false) == kBaldurPowerKeyTurnOff);
    assert(baldur_power_key_sample(&key, 15, false, true, 6, true) == kBaldurPowerKeyTurnOn);
    assert(baldur_power_key_sample(&key, 17, false, true, 7, true) == kBaldurPowerKeyLockAndWake);
    key = (BaldurPowerKeyState){0};
    assert(baldur_power_key_sample(&key, UINT32_MAX, false, false, UINT32_MAX, true) == kBaldurPowerKeyLockAndWake);
    assert(baldur_power_key_sample(&key, 0, false, false, 1, true) == kBaldurPowerKeyLockAndWake);
    // A power-key wake from idle sleep has no preceding manual off.
    assert(baldur_power_key_sample(&key, 0, false, false, 1, false) == kBaldurPowerKeyNone);
    assert(baldur_power_key_sample(&key, 0, false, false, 1, true) == kBaldurPowerKeyTurnOn);
}

static void testScreenOffSleepAcrossResume(void) {
    BaldurScreenOffSleep sleep = {0};
    assert(!baldur_screen_off_sleep_due(&sleep, 10.0));

    // Power key -> display sleep -> macOS idle sleep after about 65 s.
    // A stale "off" poll can run before either wake notification. Even if
    // the clock has advanced by the full 410 s, the old interval is over.
    baldur_schedule_screen_off_sleep(&sleep, 10.0, 300.0);
    uint64_t first = sleep.generation;
    assert(baldur_display_request_current(&sleep, first, true, false));
    assert(!baldur_display_request_current(&sleep, first, true, true));
    assert(!baldur_screen_off_sleep_due(&sleep, 75.0));
    baldur_cancel_screen_off_sleep(&sleep);
    assert(!baldur_screen_off_sleep_due(&sleep, 420.0));
    assert(!baldur_display_request_current(&sleep, first, true, false));

    // Another off interval gets the full delay, even after rapid off/on/off.
    baldur_schedule_screen_off_sleep(&sleep, 430.0, 300.0);
    uint64_t second = sleep.generation;
    baldur_cancel_screen_off_sleep(&sleep);
    baldur_schedule_screen_off_sleep(&sleep, 430.2, 300.0);
    assert(!baldur_display_request_current(&sleep, second, true, false));
    assert(!baldur_display_request_current(&sleep, sleep.generation, false, false));
    assert(!baldur_screen_off_sleep_due(&sleep, 730.0));
    assert(baldur_screen_off_sleep_due(&sleep, 730.2));

    // Blockers defer by 30 s. A refused request retries in five minutes.
    baldur_schedule_screen_off_sleep(&sleep, 731.0, 30.0);
    assert(!baldur_screen_off_sleep_due(&sleep, 760.9));
    assert(baldur_screen_off_sleep_due(&sleep, 761.0));
    baldur_schedule_screen_off_sleep(&sleep, 761.0, 300.0);
    assert(!baldur_screen_off_sleep_due(&sleep, 1060.9));
    assert(baldur_screen_off_sleep_due(&sleep, 1061.0));
    baldur_cancel_screen_off_sleep(&sleep);
    assert(!baldur_screen_off_sleep_due(&sleep, 2000.0));
}

static void testControlCenterScrollAndPan(void) {
    // 1. Clamping when content fits viewport -> always 0
    assert(baldur_cc_clamp_scroll(50.0, 624.0, 700.0) == 0.0);
    assert(baldur_cc_clamp_scroll(-10.0, 624.0, 500.0) == 0.0);
    assert(baldur_cc_clamp_scroll(200.0, 624.0, 500.0) == 124.0);
    assert(baldur_cc_clamp_scroll(60.0, 624.0, 500.0) == 60.0);

    // 2. Scroll wheel: discrete mouse wheel down (negative scrollingDeltaY) scrolls down (+scrollY)
    double y = baldur_cc_apply_scroll_wheel(0.0, 624.0, 500.0, -3.0, 0.0, false);
    assert(fabs(y - 60.0) < 1e-6);
    // Discrete wheel down past bottom clamps at maxScrollY (124)
    y = baldur_cc_apply_scroll_wheel(y, 624.0, 500.0, -10.0, 0.0, false);
    assert(fabs(y - 124.0) < 1e-6);
    // Legacy deltaY fallback when scrollingDeltaY is 0
    y = baldur_cc_apply_scroll_wheel(y, 624.0, 500.0, 0.0, +2.0, false);
    assert(fabs(y - 84.0) < 1e-6);
    // Precise trackpad delta in points
    y = baldur_cc_apply_scroll_wheel(y, 624.0, 500.0, -14.5, 0.0, true);
    assert(fabs(y - 98.5) < 1e-6);
    // Wheel up clamps at 0
    y = baldur_cc_apply_scroll_wheel(y, 624.0, 500.0, +200.0, 0.0, true);
    assert(fabs(y - 0.0) < 1e-6);

    // 3. Direct 1:1 touch drag in flipped container coords (+Y down):
    // Finger drags UP from y=400 to y=310 (dy=-90) -> scrollY increases by +90
    double ty = baldur_cc_apply_touch_pan(0.0, 400.0, 310.0, 624.0, 500.0);
    assert(fabs(ty - 90.0) < 1e-6);
    // Dragging further UP clamps at maxScrollY (124)
    ty = baldur_cc_apply_touch_pan(0.0, 400.0, 200.0, 624.0, 500.0);
    assert(fabs(ty - 124.0) < 1e-6);
    // Dragging finger DOWN from y=300 to y=370 (dy=+70) -> scrollY decreases by 70
    ty = baldur_cc_apply_touch_pan(100.0, 300.0, 370.0, 624.0, 500.0);
    assert(fabs(ty - 30.0) < 1e-6);

    // 4. Tap vs scroll vs slider disambiguation
    assert(baldur_cc_classify_pan(2.0, 4.0, false, true) == kBaldurPanUndecided);   // tap deadzone
    assert(baldur_cc_classify_pan(2.0, -10.0, false, true) == kBaldurPanScroll);   // vertical touch scroll
    assert(baldur_cc_classify_pan(12.0, 2.0, true, true) == kBaldurPanSlider);     // horizontal slider drag
    assert(baldur_cc_classify_pan(2.0, -12.0, true, true) == kBaldurPanScroll);    // vertical drag over slider scrolls
    assert(baldur_cc_classify_pan(1.0, 1.0, true, false) == kBaldurPanSlider);     // non-scrollable slider engages immediately

    // 5. Scrollbar thumb geometry
    double thumbY = 0.0, thumbH = 0.0;
    assert(!baldur_cc_scrollbar_thumb(0.0, 624.0, 624.0, 600.0, 28.0, &thumbY, &thumbH));
    assert(baldur_cc_scrollbar_thumb(0.0, 624.0, 500.0, 480.0, 28.0, &thumbY, &thumbH));
    assert(fabs(thumbY - 0.0) < 1e-6 && thumbH > 350.0 && thumbH < 400.0);
    double thumbBotY = 0.0, thumbBotH = 0.0;
    assert(baldur_cc_scrollbar_thumb(124.0, 624.0, 500.0, 480.0, 28.0, &thumbBotY, &thumbBotH));
    assert(fabs((thumbBotY + thumbBotH) - 480.0) < 1e-6);
}

static void testNativeKeyboardOnTouchWake(void) {
    const BaldurNativeScreenLockState off = kBaldurNativeScreenLockOff;
    double since = 0;
    // The notification may arrive while dark or first be observed on wake.
    // Neither time asleep nor repeated polls should reveal the keyboard.
    assert(baldur_native_keyboard_mode(true, off, false, 10.0, &since) == kBaldurNativeKeyboardHidden);
    assert(baldur_native_keyboard_mode(true, off, true, 80.0, &since) == kBaldurNativeKeyboardHidden);
    assert(baldur_native_keyboard_mode(true, off, true, 80.4, &since) == kBaldurNativeKeyboardHidden);
    assert(baldur_native_keyboard_mode(true, off, true, 81.0, &since) == kBaldurNativeKeyboardManual);
    assert(baldur_native_keyboard_mode(true, off, true, 90.0, &since) == kBaldurNativeKeyboardManual);
    // Sleeping again without a session unlock restarts the button delay.
    assert(baldur_native_keyboard_mode(true, off, false, 91.0, &since) == kBaldurNativeKeyboardHidden);
    assert(since == 0);
    assert(baldur_native_keyboard_mode(true, off, true, 95.0, &since) == kBaldurNativeKeyboardHidden);
    // A standalone native lock or an enabled/unknown password policy needs keys immediately.
    assert(baldur_native_keyboard_mode(false, off, true, 95.1, &since) == kBaldurNativeKeyboardAuto);
    assert(baldur_native_keyboard_mode(true, kBaldurNativeScreenLockOn, true, 95.2, &since)
           == kBaldurNativeKeyboardAuto);
    assert(baldur_native_keyboard_mode(true, kBaldurNativeScreenLockUnknown, true, 95.3, &since)
           == kBaldurNativeKeyboardAuto);
}

static void testScreenLockSyncAndArbitration(void) {
    // 1. kcpassword decode round-trip against Apple's 11-byte XOR key (matching build-baldur-project.py)
    const uint8_t key[11] = {
        0x7du, 0x89u, 0x52u, 0x23u, 0xd2u, 0xbcu, 0xddu, 0xeau, 0xa3u, 0xb9u, 0x1fu
    };
    const char *plain = "baldur";
    uint8_t enc[12];
    for (size_t i = 0; i < sizeof(enc); ++i) {
        uint8_t b = (i < strlen(plain)) ? (uint8_t)plain[i] : 0u;
        enc[i] = (uint8_t)(b ^ key[i % 11]);
    }
    char decoded[64];
    assert(baldur_kcpassword_decode(enc, sizeof(enc), decoded, sizeof(decoded)));
    assert(strcmp(decoded, "baldur") == 0);
    // Reject empty / truncated output buffer
    assert(!baldur_kcpassword_decode(enc, sizeof(enc), decoded, 4));
    uint8_t emptyEnc[12];
    for (size_t i = 0; i < sizeof(emptyEnc); ++i) emptyEnc[i] = key[i % 11];
    assert(!baldur_kcpassword_decode(emptyEnc, sizeof(emptyEnc), decoded, sizeof(decoded)));

    // 2. sysadminctl -screenLock status parser
    bool imm = false;
    char tok[32];
    assert(baldur_parse_screenlock_status(
               "2026-12-31 12:00:00.123 sysadminctl[999:1234] screenLock is off\n",
               &imm, tok, sizeof(tok)) == kBaldurNativeScreenLockOff);
    assert(!imm && tok[0] == '\0');

    assert(baldur_parse_screenlock_status(
               "2026-12-31 12:00:00.123 sysadminctl[999:1234] screenLock delay is immediate\n",
               &imm, tok, sizeof(tok)) == kBaldurNativeScreenLockOn);
    assert(imm && strcmp(tok, "immediate") == 0);

    assert(baldur_parse_screenlock_status(
               "2026-12-31 12:00:00.123 sysadminctl[999:1234] screenLock delay is 5 seconds\n",
               &imm, tok, sizeof(tok)) == kBaldurNativeScreenLockOn);
    assert(!imm && strcmp(tok, "5") == 0);

    assert(baldur_parse_screenlock_status(
               "2026-12-31 12:00:00.123 sysadminctl[999:1234] screenLock delay is 0 seconds\n",
               &imm, tok, sizeof(tok)) == kBaldurNativeScreenLockOn);
    assert(imm && strcmp(tok, "immediate") == 0);

    assert(baldur_parse_screenlock_status("error: unexpected", &imm, tok, sizeof(tok)) == kBaldurNativeScreenLockUnknown);

    // 3. Mode argument validation for --root-screenlock
    bool isSec = false;
    assert(baldur_validate_screenlock_mode_arg("off", &isSec) && !isSec);
    assert(baldur_validate_screenlock_mode_arg("immediate", &isSec) && !isSec);
    assert(baldur_validate_screenlock_mode_arg("300", &isSec) && isSec);
    assert(!baldur_validate_screenlock_mode_arg("0", &isSec));
    assert(!baldur_validate_screenlock_mode_arg("999999", &isSec));
    assert(!baldur_validate_screenlock_mode_arg("off;id", &isSec));
    assert(!baldur_validate_screenlock_mode_arg("-5", &isSec));

    // 4. Double-lock arbitration
    assert(baldur_touch_unlock_wants_native_screenlock_off(true, true, true));
    assert(!baldur_touch_unlock_wants_native_screenlock_off(false, true, true));
    assert(!baldur_touch_unlock_wants_native_screenlock_off(true, false, true));
    assert(!baldur_touch_unlock_wants_native_screenlock_off(true, true, false));

    BaldurLockArbitrationInput in = {
        .touchUnlockEnabled = true,
        .touchUnlockConfigured = true,
        .lockOnWake = true,
    };
    assert(baldur_touch_lock_action(&in, kBaldurDisplaySleep) == kBaldurTouchLockArm);
    assert(baldur_touch_lock_action(&in, kBaldurDisplayWake) == kBaldurTouchLockArm);

    // Native immediate password or a manual native lock owns the whole cycle.
    in.nativeScreenLockImmediateOnSleep = true;
    assert(baldur_touch_lock_action(&in, kBaldurDisplaySleep) == kBaldurTouchLockNone);
    assert(baldur_touch_lock_action(&in, kBaldurDisplayWake) == kBaldurTouchLockNone);
    in.nativeScreenLockImmediateOnSleep = false;
    in.nativeSystemScreenLocked = true;
    assert(baldur_touch_lock_action(&in, kBaldurDisplaySleep) == kBaldurTouchLockNone);
    assert(baldur_touch_lock_action(&in, kBaldurDisplayWake) == kBaldurTouchLockNone);
    in.nativeSystemScreenLocked = false;
    assert(baldur_touch_lock_action(&in, kBaldurSessionUnlocked) == kBaldurTouchLockNone);
    in.justUnlocked = true;
    assert(baldur_touch_lock_action(&in, kBaldurDisplayWake) == kBaldurTouchLockNone);
}

static void testTouchLockSurvivesSessionNotifications(void) {
    BaldurLockArbitrationInput in = {
        .touchUnlockEnabled = true,
        .touchUnlockConfigured = true,
        .lockOnWake = true,
    };
    // Y700: power key -> display sleep -> screenIsLocked -> S2idle ->
    // wake -> screenIsUnlocked. loginwindow never asked for a password.
    assert(baldur_touch_lock_action(&in, kBaldurDisplaySleep) == kBaldurTouchLockArm);
    in.touchLockPending = true;
    assert(baldur_touch_lock_action(&in, kBaldurDisplaySleep) == kBaldurTouchLockNone);
    in.nativeSystemScreenLocked = true;
    assert(baldur_touch_lock_action(&in, kBaldurDisplaySleep) == kBaldurTouchLockNone);
    assert(baldur_touch_lock_action(&in, kBaldurDisplayWake) == kBaldurTouchLockNone);
    in.nativeSystemScreenLocked = false;
    assert(baldur_touch_lock_action(&in, kBaldurSessionUnlocked) == kBaldurTouchLockRestore);

    // A wake can arrive after screenIsUnlocked, or another lock/unlock pair can
    // arrive from CGSession polling. Restore the same challenge every time.
    assert(baldur_touch_lock_action(&in, kBaldurDisplayWake) == kBaldurTouchLockRestore);
    in.nativeSystemScreenLocked = true;
    assert(baldur_touch_lock_action(&in, kBaldurDisplayWake) == kBaldurTouchLockNone);
    in.nativeSystemScreenLocked = false;
    in.justUnlocked = true;
    assert(baldur_touch_lock_action(&in, kBaldurSessionUnlocked) == kBaldurTouchLockRestore);
    assert(baldur_touch_lock_action(&in, kBaldurDisplayWake) == kBaldurTouchLockRestore);

    // Only successful verification ends the challenge. A trailing wake is
    // harmless, but another power press during the unlock fade must re-arm.
    in.touchLockPending = false;
    assert(baldur_touch_lock_action(&in, kBaldurDisplayWake) == kBaldurTouchLockNone);
    assert(baldur_touch_lock_action(&in, kBaldurDisplaySleep) == kBaldurTouchLockArm);
    in.justUnlocked = false;
    in.lockOnWake = false;
    assert(baldur_touch_lock_action(&in, kBaldurDisplaySleep) == kBaldurTouchLockNone);
    assert(baldur_touch_lock_action(&in, kBaldurDisplayWake) == kBaldurTouchLockNone);
}

static void testTouchKeysBoardLayouts(void) {
    // 1. Nine-key Pinyin layout with voice hidden (no SenseVoice model) vs shown
    OskBoard bHidden, bShown;
    OskMode m = {.chinese = true, .nine = true, .hideVoice = true};
    osk_layout(&bHidden, m, OskNineWidth);
    assert(bHidden.block && bHidden.count > 10);
    m.hideVoice = false;
    osk_layout(&bShown, m, OskNineWidth);
    assert(bShown.height == bHidden.height + OskVoiceHeight);

    // 2. Floating and docked 26-key layouts
    OskBoard bFloat, bDock;
    OskMode mf = {.chinese = true, .nine = false, .floating = true, .hideVoice = true};
    osk_layout(&bFloat, mf, 900.0);
    assert(bFloat.block && bFloat.count > 30);
    mf.floating = false;
    osk_layout(&bDock, mf, 1100.0);
    assert(!bDock.block && bDock.count > 30);

    // 3. ASCII key mapping & display rotation coordinate transform
    uint16_t code = 0;
    bool shift = false;
    assert(osk_ascii('a', &code, &shift) && code == 0x00 && !shift);
    assert(osk_ascii('A', &code, &shift) && code == 0x00 && shift);
    double x = 0, y = 0;
    osk_to_desktop(90, 0.25, 0.75, &x, &y);
    assert(fabs(x - 0.25) < 1e-9 && fabs(y - 0.25) < 1e-9);

    // 4. Long-press 中/英 6-row menu (6 * 40pt = 240pt) fits above row 3 (OskGlobe y = OskBar + 3*OskLine = 254pt)
    const double globeY = OskBar + 3.0 * OskLine;
    const double menuH = 6.0 * 40.0;
    assert(globeY - menuH - 8.0 >= 4.0);
}

static void testScreenOffSleepArbitration(void) {
    // External power always prevents forced s2idle sleep while screen is off.
    assert(baldur_screen_off_sleep_action(true, false, false) == kBaldurScreenOffDeferExternalPower);
    assert(baldur_screen_off_sleep_action(true, true, true) == kBaldurScreenOffDeferExternalPower);
    // Unplugging while screen is off resets the idle grace timer instead of sleeping immediately.
    assert(baldur_screen_off_sleep_action(false, false, true) == kBaldurScreenOffResetIdleTimer);
    // App assertion defers sleep on battery.
    assert(baldur_screen_off_sleep_action(false, true, false) == kBaldurScreenOffDeferBlocker);
    assert(baldur_screen_off_sleep_action(false, true, true) == kBaldurScreenOffDeferBlocker);
    // Unplugged, idle, no blocker -> allowed to enter s2idle.
    assert(baldur_screen_off_sleep_action(false, false, false) == kBaldurScreenOffSleepNow);
}

int main(void) {
    testPhysicalKeyboardClassifier();
    testMouseMacroReportDescriptor();
    testKeyboardPointerReportDescriptor();
    testUsbReceiverReportDescriptor();
    testFocusElementOwnership();
    testFocusAndDismissal();
    testDismissalAfterFocusQueryTimeout();
    testDismissalBeforeFocusResolution();
    testDismissalBoundBeforeClassification();
    testPendingDismissalGeneration();
    testPendingDismissalCancellation();
    testPendingDismissalWithExternalKeyboard();
    testFocusOwnerChanges();
    testSecureInputWithoutAx();
    testLockAndDisplayGuards();
    testExternalKeyboardVisibility();
    testFixtureEntryGuards();
    testDynamicVolumeKeys();
    testPatternMidpointsAndPin();
    testCryptoAndLockout();
    testDisplayModeSelectionPreservesRefreshRate();
    testControlCenterPanelFrame();
    testChargingBannerWake();
    testRelockOnFastPowerWake();
    testDirectTouchWake();
    testScreenOffSleepAcrossResume();
    testControlCenterScrollAndPan();
    testNativeKeyboardOnTouchWake();
    testScreenLockSyncAndArbitration();
    testTouchLockSurvivesSessionNotifications();
    testTouchKeysBoardLayouts();
    testScreenOffSleepArbitration();
    printf("baldur_osk_core_test: all checks passed\n");
    return 0;
}
