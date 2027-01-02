// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdbool.h>
void juniorCancelVoice(void);
void juniorShowModelSettings(void);
bool juniorCanPost(void);
bool juniorVoiceEnabled(void);
bool juniorVoiceOnly(void);
void juniorSetVoiceOnly(bool on);
void juniorToggleVoice(void);
bool juniorFollowsInput(void);
void juniorToggleFollow(void);
bool juniorTrialFocused(void);
bool juniorAutoPopupEnabled(void);
void juniorToggleAutoPopup(void);
#import <AppKit/AppKit.h>
bool juniorSettingsKey(CGEventRef event);
void juniorTrialKey(uint16_t code, CGEventFlags flags);
NSString *baldurVoiceModelFolder(void);
bool baldurVoiceModelAvailable(void);
void baldurPromptInstallVoiceModel(void);
void baldurOpenOskSettings(void);
void baldurKeysRecreatePanel(void);
void baldurKeysRaiseAboveLockScreen(void);
bool baldurKeysFloating(void);
bool baldurKeysNine(void);
bool baldurKeysChinese(void);
bool baldurKeysVoicePrefEnabled(void);
void baldurKeysSetVoicePrefEnabled(bool enabled);
void baldurKeysRefreshVoice(void);
double baldurKeysScale(double *minOut, double *maxOut);
void baldurKeysSetScale(double scale);
void baldurKeysResetGeometry(void);
// The tablet's own on-screen keyboard: a panel that is made once and then only shown and hidden (Apple's Accessibility Keyboard is a program
// that starts anew each time). The touch screen's reports drive it, all ten fingers; clicks count only when no finger is about (a mouse).
// Main thread only, except baldurKeysShown(). Nothing that is typed or touched is ever logged.
#include "BaldurOskFocus.h"

void baldurKeysPrepare(void (^closed)(void), void (^changed)(void));
// The keyboard as a layer the display driver draws under macOS's picture: a full-width keyboard gives up its window to the driver,
// which moves the screen up when the keyboard would cover the text. Prepare before baldurKeysPrepare().
void baldurKeysPrepareLift(void (*fingers)(const uint8_t *report, long length), void (^typed)(void));
void baldurKeysShow(CGPoint finger, bool hasFinger);            // finger: in display points, y down; puts the keyboard away from it
void baldurKeysHide(void);
void baldurKeysFloat(bool floating);                            // 26 keys: floating block or full-width
void baldurKeysLayout(bool chinese, bool nine);                 // false: English; true, true: nine-key Pinyin
void baldurKeysLift(bool lift);                                 // whether a full-width keyboard takes the driver's layer
void baldurKeysKeep(CGRect mark);                               // what must stay visible while the keyboard is in the layer (display points)
bool baldurKeysWide(void);                                      // the full-width keyboard is on the screen
bool baldurKeysLifted(void);                                    // ... and the display driver has it
CGRect baldurKeysFrame(double *top);                            // display points; *top: where the menu bar ends
void baldurKeysToTop(void);                                     // moves the full-width keyboard to the upper edge
void baldurKeysDigits(void);                                    // switch to the number page (for a field that wants them)
void baldurKeysTouches(const CGPoint at[OskSlots], const OskContact now[OskSlots]);
void baldurKeysGlass(const CGPoint at[OskSlots], const OskContact now[OskSlots]);
bool baldurKeysShown(void);
bool baldurKeysAt(CGPoint p);
void baldurKeysPicture(void);                                   // a screenshot, as Command-Shift-4
