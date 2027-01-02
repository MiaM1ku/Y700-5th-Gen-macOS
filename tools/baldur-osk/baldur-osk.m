// SPDX-License-Identifier: BSD-2-Clause-Patent
// baldur-osk: Liquid Glass Tablet Desktop UX Suite for Lenovo Legion Tab Y700 5th Gen
// (TB-323FU / baldur) running native macOS 27.3.
//
// Features (inspired by OPPO Pad Mini OPDTouchControl & OPDUnlock):
//   - Liquid Glass Control Center popover (Direct Touch / Virtual Trackpad / Virtual Keyboard /
//     Touch Unlock / Tracking & Scroll Sliders / Gestures / Auto-Rotate & Lock / 0/90/180/270 deg /
//     Dynamic Volume Keys / Rotation Fade / External Keyboard Auto-Hide / Refresh Rate & HiDPI)
//   - Liquid Glass Touch Lock Screen (4-digit PIN + 9-dot pattern gesture + OpenDirectory system password)
//   - Liquid Glass Rotation HUD pill + Dynamic Volume Keys (0/90/180/270 deg orientation alignment)
//   - Floating & Docked Liquid Glass Virtual Keyboard with iPadOS key flicks & zero-TCC HID injection
//   - Physical USB & Bluetooth keyboard detection: auto-hides OSK & suppresses auto-popup while
//     attached (excluding BaldurVirtualKbdHID 0x0627:0x0001, BaldurVkbdCtrlHID 0x1af4:0x4b42,
//     BaldurButtonsHID 0x1af4:0x5042, and gaming-mouse macro endpoints), with manual reveal anytime.
//   - 0% idle CPU design: all NSVisualEffectViews deactivated when hidden; transient windows torn down.

#import <ApplicationServices/ApplicationServices.h>
#import <Cocoa/Cocoa.h>
#include <stdatomic.h>
#include <unistd.h>

#import "BaldurOskAXFocus.h"

static const float kBaldurAXTimeout = 0.15f;
static const unsigned kBaldurFocusRetryMaxTicks = 8;
static const unsigned kBaldurFocusValidationTicks = 8;

static BOOL baldurAXAbsent(AXError error) {
    return error == kAXErrorAttributeUnsupported || error == kAXErrorNoValue || error == kAXErrorNotImplemented;
}

static BaldurOskFocusKind baldurAXFocusSearchResult(AXError applicationError, AXError systemError) {
    // App-level absence alone does not establish that the active UI has no focus.
    return baldurAXAbsent(applicationError) && systemError == kAXErrorNoValue
        ? kBaldurOskFocusNonText : kBaldurOskFocusUnavailable;
}

static AXError baldurAXCopy(AXUIElementRef element, CFStringRef attr, CFTypeRef *value,
                            BOOL (^current)(void)) {
    return current() ? AXUIElementCopyAttributeValue(element, attr, value) : kAXErrorCannotComplete;
}

static AXError baldurAXSettable(AXUIElementRef element, CFStringRef attr, Boolean *settable,
                                BOOL (^current)(void)) {
    *settable = false;
    return current() ? AXUIElementIsAttributeSettable(element, attr, settable) : kAXErrorCannotComplete;
}

static BOOL baldurIsOverlayFocusHost(pid_t elementPID) {
#if BALDUR_TEST_HARNESS
    (void)elementPID;
    return NO;
#else
    if (elementPID <= 0 || elementPID == getpid()) return NO;
    NSRunningApplication *app = [NSRunningApplication runningApplicationWithProcessIdentifier:elementPID];
    return app != nil && app.activationPolicy != NSApplicationActivationPolicyRegular;
#endif
}

static BaldurOskFocusKind baldurClassifyFocus(AXUIElementRef element, NSString *bundleID,
                                             BOOL (^current)(void), NSString **classifiedRole) {
    CFTypeRef value = NULL;
    AXError error = baldurAXCopy(element, kAXRoleAttribute, &value, current);
    NSString *role = (error == kAXErrorSuccess && value && CFGetTypeID(value) == CFStringGetTypeID())
        ? (__bridge NSString *)value : nil;
    if (value) CFRelease(value);
    if (!role) return kBaldurOskFocusUnavailable;
    if (classifiedRole) *classifiedRole = role;

    value = NULL;
    error = baldurAXCopy(element, kAXEnabledAttribute, &value, current);
    BOOL disabled = value && CFGetTypeID(value) == CFBooleanGetTypeID() && !CFBooleanGetValue(value);
    if (value) CFRelease(value);
    if (error != kAXErrorSuccess && !baldurAXAbsent(error)) return kBaldurOskFocusUnavailable;
    if (disabled) return kBaldurOskFocusNonText;

    if ([role isEqualToString:@"AXTextField"] || [role isEqualToString:@"AXComboBox"] ||
        [role isEqualToString:@"AXSearchField"]) return kBaldurOskFocusText;

    BOOL textArea = [role isEqualToString:@"AXTextArea"];
    if (textArea && ([bundleID isEqualToString:@"com.apple.Terminal"] ||
                     [bundleID hasPrefix:@"com.googlecode.iterm"])) {
        return kBaldurOskFocusText;
    }

    Boolean editable = false;
    if (textArea) {
        error = baldurAXSettable(element, kAXValueAttribute, &editable, current);
        if (editable) return kBaldurOskFocusText;
        if (error != kAXErrorSuccess && !baldurAXAbsent(error)) return kBaldurOskFocusUnavailable;
    }
    error = baldurAXSettable(element, kAXSelectedTextAttribute, &editable, current);
    if (editable) return kBaldurOskFocusText;
    if (error != kAXErrorSuccess && !baldurAXAbsent(error)) return kBaldurOskFocusUnavailable;
    if ([role isEqualToString:@"AXButton"]) return kBaldurOskFocusNonText;

    value = NULL;
    error = baldurAXCopy(element, kAXSubroleAttribute, &value, current);
    BOOL textSubrole = value && CFGetTypeID(value) == CFStringGetTypeID() &&
        (CFEqual(value, CFSTR("AXSearchField")) || CFEqual(value, CFSTR("AXSecureTextField")));
    if (value) CFRelease(value);
    if (textSubrole) return kBaldurOskFocusText;
    if (error != kAXErrorSuccess && !baldurAXAbsent(error)) return kBaldurOskFocusUnavailable;

    CFStringRef attribute = textArea ? CFSTR("AXInsertionPointLineNumber") : CFSTR("AXEditableAncestor");
    value = NULL;
    error = baldurAXCopy(element, attribute, &value, current);
    editable = error == kAXErrorSuccess && value && (textArea || CFGetTypeID(value) == AXUIElementGetTypeID());
    if (value) CFRelease(value);
    if (error != kAXErrorSuccess && !baldurAXAbsent(error)) return kBaldurOskFocusUnavailable;
    return editable ? kBaldurOskFocusText : kBaldurOskFocusNonText;
}

@interface BaldurOskAXRegistration : NSObject
@property (nonatomic, readonly) AXUIElementRef application;
@property (nonatomic, readonly) AXObserverRef observer;
#if BALDUR_TEST_HARNESS
@property (nonatomic, readonly) pid_t pid;
#endif
- (instancetype)initWithPID:(pid_t)pid callback:(AXObserverCallback)callback;
@end

@implementation BaldurOskAXRegistration
- (instancetype)initWithPID:(pid_t)pid callback:(AXObserverCallback)callback {
    self = [super init];
    if (!self) return nil;
#if BALDUR_TEST_HARNESS
    _pid = pid;
#endif
    _application = AXUIElementCreateApplication(pid);
    if (!_application) return nil;
    AXUIElementSetMessagingTimeout(_application, kBaldurAXTimeout);
    if (AXObserverCreate(pid, callback, &_observer) != kAXErrorSuccess) return nil;
    return self;
}

- (void)dealloc {
    if (_observer) CFRelease(_observer);
    if (_application) CFRelease(_application);
}
@end

#if BALDUR_TEST_HARNESS
@interface BaldurOskObserverAudit : NSObject
- (void)beginOperation;
- (void)endOperation;
- (void)recordAdd:(BaldurOskAXRegistration *)registration result:(AXError)error;
- (void)recordRemoval:(BaldurOskAXRegistration *)registration result:(AXError)error;
- (BaldurOskObserverStats)snapshot;
@end

@implementation BaldurOskObserverAudit {
    NSMutableDictionary<NSValue *, BaldurOskAXRegistration *> *_active;
    BaldurOskObserverStats _stats;
}

- (instancetype)init {
    self = [super init];
    if (self) _active = [NSMutableDictionary new];
    return self;
}

- (void)beginOperation {
    @synchronized (self) { ++_stats.pending; }
}

- (void)endOperation {
    @synchronized (self) { --_stats.pending; }
}

- (void)recordAdd:(BaldurOskAXRegistration *)registration result:(AXError)error {
    @synchronized (self) {
        if (error != kAXErrorSuccess) {
            ++_stats.addFailures;
            _stats.lastAddError = error;
            return;
        }
        // Keep the observer identity alive until its transport removal succeeds.
        _active[[NSValue valueWithPointer:registration.observer]] = registration;
        ++_stats.adds;
        _stats.peak = MAX(_stats.peak, _active.count);
    }
}

- (void)recordRemoval:(BaldurOskAXRegistration *)registration result:(AXError)error {
    @synchronized (self) {
        if (error == kAXErrorSuccess) {
            [_active removeObjectForKey:[NSValue valueWithPointer:registration.observer]];
            ++_stats.removals;
        } else {
            ++_stats.removalFailures;
            _stats.lastRemovalError = error;
        }
    }
}

- (BaldurOskObserverStats)snapshot {
    @synchronized (self) {
        BaldurOskObserverStats stats = _stats;
        stats.active = _active.count;
        if (stats.active == 1) stats.activePID = _active.objectEnumerator.nextObject.pid;
        return stats;
    }
}
@end
#endif

@interface BaldurOskFocusController ()
- (void)receiveFocusNotification:(AXObserverRef)observer;
- (void)pump;
@end

static void baldurOskFocusNotification(AXObserverRef observer, AXUIElementRef element,
                                       CFStringRef notification, void *context) {
    (void)element;
    (void)notification;
    [(__bridge BaldurOskFocusController *)context receiveFocusNotification:observer];
}

@implementation BaldurOskFocusController {
    void (^_actionHandler)(BaldurOskAction);
    BaldurOskState _state;
    id _retainedFocus; // Classified text element or dismissal target, possibly hosted outside the owner process.
    dispatch_queue_t _queue;
    BaldurOskAXRegistration *_registration;
    pid_t _ownerPID;
    NSString *_ownerBundleID;
    _Atomic(uint64_t) _generation;
    uint64_t _focusEventSerial;
    BOOL _stopped;
    BOOL _busy;
    BOOL _registrationAttempted;
    BOOL _needsInspection;
    BOOL _coalescing;
    BaldurOskFocusKind _lastFocusKind;
    BOOL _missedFocusNotificationPending;
    BOOL _pollingAfterMiss;
    unsigned _idleFocusTicks;
    unsigned _retryDelay;
    unsigned _retryTicksRemaining;
    unsigned _ticksSinceTrustCheck;
    int _loggedTrustState;
#if BALDUR_TEST_HARNESS
    BaldurOskObserverAudit *_observerAudit;
    _Atomic(uint64_t) _focusQueryCount;
    _Atomic(uint64_t) _classifierCount;
    uint64_t _acceptedInspectionCount;
    uint64_t _unavailableInspectionCount;
    uint64_t _nativeNotificationCount;
    NSString *_lastClassifiedRole;
    BOOL _forcePolling;
    BOOL _forceUnsupportedNotifications;
#endif
}

- (instancetype)initWithActionHandler:(void (^)(BaldurOskAction action))handler {
    self = [super init];
    if (!self) return nil;
    _actionHandler = [handler copy];
    _queue = dispatch_queue_create("org.baldur.osk.ax", DISPATCH_QUEUE_SERIAL);
    atomic_init(&_generation, 1);
#if BALDUR_TEST_HARNESS
    _observerAudit = [BaldurOskObserverAudit new];
    atomic_init(&_focusQueryCount, 0);
    atomic_init(&_classifierCount, 0);
#endif
    return self;
}

- (void)dealloc {
    if (_registration) {
        CFRunLoopRemoveSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(_registration.observer),
                              kCFRunLoopCommonModes);
        [self unregister:_registration];
    }
}

- (void)unregister:(BaldurOskAXRegistration *)registration {
#if BALDUR_TEST_HARNESS
    BaldurOskObserverAudit *audit = _observerAudit;
    [audit beginOperation];
#endif
    dispatch_async(_queue, ^{
#if BALDUR_TEST_HARNESS
        AXError error =
#endif
            AXObserverRemoveNotification(registration.observer, registration.application,
                                         kAXFocusedUIElementChangedNotification);
#if BALDUR_TEST_HARNESS
        [audit recordRemoval:registration result:error];
        [audit endOperation];
#endif
    });
}

- (void)resetFocusRetry {
    _retryDelay = 0;
    _retryTicksRemaining = 0;
}

- (void)invalidateObserver {
    atomic_fetch_add(&_generation, 1);
    baldur_osk_cancel_pending_dismissal(&_state);
    _state.unresolvedFocusEvent = false;
    _needsInspection = NO;
    _coalescing = NO;
    _registrationAttempted = NO;
    _lastFocusKind = kBaldurOskFocusUnavailable;
    _missedFocusNotificationPending = NO;
    _idleFocusTicks = 0;
    [self resetFocusRetry];
    _ticksSinceTrustCheck = 0;
    if (_registration) {
        CFRunLoopRemoveSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(_registration.observer),
                              kCFRunLoopCommonModes);
        [self unregister:_registration];
        _registration = nil;
    }
}

- (void)applyAction:(BaldurOskAction)action {
    if (action != kBaldurOskNoChange && _actionHandler) _actionHandler(action);
}

- (void)updatePolicy:(BaldurOskFocusPolicy)policy {
    if (_stopped) return;
    BOOL couldRead = baldur_osk_should_read_focus(&_state);
    baldur_osk_sync_visibility(&_state, policy.visible);
    BaldurOskGuards guards = {
        .displayAsleep = policy.displayAsleep,
        .systemLocked = policy.systemLocked,
        .touchLocked = policy.touchLocked,
        .automaticEnabled = policy.autoEnabled,
        .externalKeyboard = policy.externalKeyboard,
        .secureInput = policy.secureInput,
    };
    BaldurOskAction action = baldur_osk_apply_guards(&_state, guards);
    BOOL canRead = baldur_osk_should_read_focus(&_state);
    if (couldRead && !canRead) [self invalidateObserver];
    [self applyAction:action];
    if (!couldRead && canRead) [self pump];
}

- (void)refreshPolicy {
    if (self.policyProvider) [self updatePolicy:self.policyProvider()];
}

- (void)updateOwnerPID:(pid_t)pid {
    if (_stopped) return;
    NSRunningApplication *frontmost = NSWorkspace.sharedWorkspace.frontmostApplication;
    if (pid < 0 || pid == getpid() || pid != frontmost.processIdentifier) pid = 0;
    if (pid == _ownerPID) return;
    [self invalidateObserver];
    _pollingAfterMiss = NO;
    _ownerPID = pid;
    _ownerBundleID = pid ? frontmost.bundleIdentifier : nil;
    BaldurOskAction action = baldur_osk_change_focus_owner(&_state, pid);
    if (!_state.focusPID) _retainedFocus = nil;
    [self applyAction:action];
    [self pump];
}

- (BOOL)hasCurrentOwner {
    if (!_ownerPID || _stopped) return NO;
    if (_ownerPID == NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier) return YES;
    [self updateOwnerPID:0];
    return NO;
}

- (BOOL)hasAccessibilityTrust {
    BOOL trusted = AXIsProcessTrusted() ? YES : NO;
    int state = trusted ? 2 : 1;
    if (_loggedTrustState != state) {
        _loggedTrustState = state;
        if (self.onTrustChanged) self.onTrustChanged(trusted);
    }
    if (trusted) return YES;
    if (_registrationAttempted || _needsInspection || _coalescing) [self invalidateObserver];
    return NO;
}

- (void)tick {
    [self refreshPolicy];
    if (!baldur_osk_should_read_focus(&_state) || ![self hasCurrentOwner]) return;
    // Keep permission checks independent of idle focus validation.
    if (_registrationAttempted && (!_registration || ++_ticksSinceTrustCheck >= 5)) {
        _ticksSinceTrustCheck = 0;
        if (![self hasAccessibilityTrust]) return;
    }
    if (!_registration && _registrationAttempted) _needsInspection = YES;
    if (_registration && !_busy) {
        if (_missedFocusNotificationPending) {
            // A callback arriving just after validation still counts as delivery.
            _missedFocusNotificationPending = NO;
            _pollingAfterMiss = YES;
        }
        if (_retryTicksRemaining) {
            if (--_retryTicksRemaining == 0) _needsInspection = YES;
        } else if (!_needsInspection && !_coalescing &&
                   (_pollingAfterMiss || ++_idleFocusTicks >= kBaldurFocusValidationTicks)) {
            _needsInspection = YES;
        }
    }
    [self pump];
}

- (void)manualShow {
    if (_stopped) return;
    [self refreshPolicy];
    [self applyAction:baldur_osk_manual_show(&_state)];
}

- (void)dismiss {
    if (_stopped) return;
    [self refreshPolicy];
    BOOL confirm = baldur_osk_should_read_focus(&_state) && [self hasCurrentOwner] &&
        [self hasAccessibilityTrust];
    if (confirm) {
        // A pre-dismissal inspection may refer to an earlier field even without a notification.
        ++_focusEventSerial;
        baldur_osk_await_dismissal_confirmation(&_state, _ownerPID, atomic_load(&_generation));
        [self resetFocusRetry];
        _needsInspection = YES;
    }
    [self applyAction:baldur_osk_manual_dismiss(&_state)];
    if (confirm) [self pump];
}

- (void)stop {
    _stopped = YES;
    [self invalidateObserver];
    _retainedFocus = nil;
}

- (void)scheduleFocusNotificationForGeneration:(uint64_t)generation {
    if (generation != atomic_load(&_generation) || !baldur_osk_should_read_focus(&_state) ||
        ![self hasCurrentOwner]) return;
    ++_focusEventSerial;
    // A new event supersedes a dismissal awaiting resolution of the previous event.
    baldur_osk_cancel_pending_dismissal(&_state);
    _state.unresolvedFocusEvent = true;
    _lastFocusKind = kBaldurOskFocusUnavailable;
    _missedFocusNotificationPending = NO;
    [self resetFocusRetry];
    if (_coalescing) return;
    _coalescing = YES;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 25 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        if (generation != atomic_load(&self->_generation)) return;
        self->_coalescing = NO;
        [self refreshPolicy];
        if (generation != atomic_load(&self->_generation)) return;
        self->_needsInspection = YES;
        [self pump];
    });
}

- (void)receiveFocusNotification:(AXObserverRef)observer {
    if (!_registration || _registration.observer != observer) return;
    uint64_t generation = atomic_load(&_generation);
    [self refreshPolicy];
    if (generation != atomic_load(&_generation) || ![self hasCurrentOwner]) return;
#if BALDUR_TEST_HARNESS
    if (self.dropFocusNotifications) return;
    ++_nativeNotificationCount;
#endif
    [self scheduleFocusNotificationForGeneration:generation];
}

- (void)registerForOwner:(pid_t)pid generation:(uint64_t)generation {
#if BALDUR_TEST_HARNESS
    BOOL forceUnsupported = self.forceUnsupportedNotifications;
    [_observerAudit beginOperation];
#endif
    dispatch_async(_queue, ^{
        BaldurOskAXRegistration *registration = nil;
        BOOL trusted = generation == atomic_load(&self->_generation) && AXIsProcessTrusted();
        if (trusted) {
            AXError error = kAXErrorNotificationUnsupported;
            registration = [[BaldurOskAXRegistration alloc] initWithPID:pid callback:baldurOskFocusNotification];
            if (registration && generation == atomic_load(&self->_generation)) {
#if BALDUR_TEST_HARNESS
                if (!forceUnsupported)
#endif
                {
                    error = AXObserverAddNotification(registration.observer, registration.application,
                                                      kAXFocusedUIElementChangedNotification, (__bridge void *)self);
#if BALDUR_TEST_HARNESS
                    [self->_observerAudit recordAdd:registration result:error];
#endif
                }
            }
            if (error != kAXErrorSuccess) registration = nil;
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            [self refreshPolicy];
            BOOL current = generation == atomic_load(&self->_generation) && [self hasCurrentOwner];
            if (current && !trusted) {
                [self invalidateObserver];
            } else if (current) {
                self->_registration = registration;
                if (registration) {
                    CFRunLoopAddSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(registration.observer),
                                       kCFRunLoopCommonModes);
                }
                self->_needsInspection = YES;
            } else if (registration) {
                [self unregister:registration];
            }
#if BALDUR_TEST_HARNESS
            // A stale success remains pending until its retirement is enqueued.
            [self->_observerAudit endOperation];
#endif
            self->_busy = NO;
            [self pump];
        });
    });
}

- (void)inspectOwner:(pid_t)pid bundleID:(NSString *)bundleID generation:(uint64_t)generation {
    uint64_t eventSerial = _focusEventSerial;
#if BALDUR_TEST_HARNESS
    BOOL simulateAXUnavailable = self.simulateAXUnavailable;
#endif
    dispatch_async(_queue, ^{
        BOOL (^current)(void) = ^BOOL{ return generation == atomic_load(&self->_generation); };
        BaldurOskFocusKind kind = kBaldurOskFocusUnavailable;
        id focus = nil;
#if BALDUR_TEST_HARNESS
        NSString *role = nil;
#endif
        BOOL trusted = current() && AXIsProcessTrusted();
        if (trusted
#if BALDUR_TEST_HARNESS
            && !simulateAXUnavailable
#endif
        ) {
            AXUIElementRef application = AXUIElementCreateApplication(pid);
            if (application) {
                AXUIElementSetMessagingTimeout(application, kBaldurAXTimeout);
                CFTypeRef value = NULL;
                AXError error = kAXErrorCannotComplete;
                if (current()) {
#if BALDUR_TEST_HARNESS
                    atomic_fetch_add(&self->_focusQueryCount, 1);
#endif
                    error = AXUIElementCopyAttributeValue(application, kAXFocusedUIElementAttribute, &value);
                }
                BOOL fromOwnerApplication = error == kAXErrorSuccess;
                if (baldurAXAbsent(error) && current()) {
                    AXUIElementRef system = AXUIElementCreateSystemWide();
                    if (system) {
                        AXError applicationError = error;
                        if (value) CFRelease(value);
                        value = NULL;
                        AXUIElementSetMessagingTimeout(system, kBaldurAXTimeout);
                        error = kAXErrorCannotComplete;
                        if (current()) {
#if BALDUR_TEST_HARNESS
                            atomic_fetch_add(&self->_focusQueryCount, 1);
#endif
                            error = AXUIElementCopyAttributeValue(system, kAXFocusedUIElementAttribute, &value);
                        }
                        kind = baldurAXFocusSearchResult(applicationError, error);
                        CFRelease(system);
                    }
                }
                CFRelease(application);
                if (error == kAXErrorSuccess && value && CFGetTypeID(value) == AXUIElementGetTypeID()) {
                    AXUIElementRef element = (AXUIElementRef)value;
                    pid_t elementPID = 0;
                    if (AXUIElementGetPid(element, &elementPID) == kAXErrorSuccess && current() &&
                        (baldur_osk_focus_belongs_to_owner(pid, elementPID, getpid(), fromOwnerApplication) ||
                         (!fromOwnerApplication && baldurIsOverlayFocusHost(elementPID)))) {
                        AXUIElementSetMessagingTimeout(element, kBaldurAXTimeout);
#if BALDUR_TEST_HARNESS
                        atomic_fetch_add(&self->_classifierCount, 1);
                        kind = baldurClassifyFocus(element, bundleID, current, &role);
#else
                        kind = baldurClassifyFocus(element, bundleID, current, NULL);
#endif
                        focus = CFBridgingRelease(value);
                        value = NULL;
                    }
                }
                if (value) CFRelease(value);
            }
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            [self refreshPolicy];
            BOOL sameGeneration = generation == atomic_load(&self->_generation);
            if (sameGeneration && !trusted) {
                [self invalidateObserver];
            } else if (sameGeneration && eventSerial == self->_focusEventSerial && [self hasCurrentOwner] &&
                       baldur_osk_should_read_focus(&self->_state) &&
                       (!self->_state.pendingDismissalPID || [self hasAccessibilityTrust])) {
                BOOL same = self->_state.focusPID == pid && self->_retainedFocus && focus &&
                    CFEqual((__bridge CFTypeRef)self->_retainedFocus, (__bridge CFTypeRef)focus);
                // Identity can resolve a dismissal even while the AX attributes needed for classification fail.
                BOOL boundDismissal = kind == kBaldurOskFocusUnavailable && focus &&
                    baldur_osk_bind_pending_dismissal(&self->_state, pid, generation);
                self->_idleFocusTicks = 0;
                BaldurOskFocusKind lastKind = self->_lastFocusKind;
                BOOL changedKind = kind != kBaldurOskFocusUnavailable && kind != lastKind;
                // Binding can replace the previously classified element before the retry compares it.
                BOOL changedElement = !same && (kind == kBaldurOskFocusText ||
                                                (boundDismissal && lastKind == kBaldurOskFocusText));
                if (self->_registration && !self->_pollingAfterMiss && lastKind != kBaldurOskFocusUnavailable &&
                    (changedKind || changedElement)) {
                    self->_missedFocusNotificationPending = YES;
                }
                if (kind != kBaldurOskFocusUnavailable) self->_lastFocusKind = kind;
                BaldurOskAction action = baldur_osk_apply_focus(&self->_state, kind, pid, generation, same);
                if (kind == kBaldurOskFocusText || boundDismissal) self->_retainedFocus = focus;
                else if (!self->_state.focusPID) self->_retainedFocus = nil;
                if (kind == kBaldurOskFocusUnavailable && self->_registration && !self->_pollingAfterMiss) {
                    // A notifying observer can retry with backoff. Known-silent observers stay on the tick.
                    self->_retryDelay = self->_retryDelay ? MIN(2 * self->_retryDelay, kBaldurFocusRetryMaxTicks) : 1;
                    self->_retryTicksRemaining = self->_retryDelay;
                } else {
                    [self resetFocusRetry];
                }
#if BALDUR_TEST_HARNESS
                ++self->_acceptedInspectionCount;
                self->_lastClassifiedRole = kind == kBaldurOskFocusUnavailable ? nil : role;
                if (kind == kBaldurOskFocusUnavailable) ++self->_unavailableInspectionCount;
#endif
                [self applyAction:action];
            }
            self->_busy = NO;
            [self pump];
        });
    });
}

- (void)pump {
    if (_busy || !baldur_osk_should_read_focus(&_state) || ![self hasCurrentOwner]) return;
    if (!_registrationAttempted) {
        if (![self hasAccessibilityTrust]) return;
        _registrationAttempted = YES;
#if BALDUR_TEST_HARNESS
        if (!_forcePolling)
#endif
        {
            _busy = YES;
            [self registerForOwner:_ownerPID generation:atomic_load(&_generation)];
            return;
        }
        _needsInspection = YES;
    }
    if (_needsInspection && !_coalescing) {
        _needsInspection = NO;
        _busy = YES;
        [self inspectOwner:_ownerPID bundleID:_ownerBundleID generation:atomic_load(&_generation)];
    }
}

#if BALDUR_TEST_HARNESS
- (void)setForcePolling:(BOOL)forcePolling {
    if (_forcePolling == forcePolling) return;
    _forcePolling = forcePolling;
    [self invalidateObserver];
    [self pump];
}

- (void)setForceUnsupportedNotifications:(BOOL)forceUnsupportedNotifications {
    if (_forceUnsupportedNotifications == forceUnsupportedNotifications) return;
    _forceUnsupportedNotifications = forceUnsupportedNotifications;
    [self invalidateObserver];
    [self pump];
}

- (void)setSimulateAXUnavailable:(BOOL)simulateAXUnavailable {
    if (_simulateAXUnavailable == simulateAXUnavailable) return;
    _simulateAXUnavailable = simulateAXUnavailable;
    ++_focusEventSerial;
}

- (uint64_t)focusQueryCount { return atomic_load(&_focusQueryCount); }
- (uint64_t)classifierCount { return atomic_load(&_classifierCount); }
- (uint64_t)acceptedInspectionCount { return _acceptedInspectionCount; }
- (uint64_t)unavailableInspectionCount { return _unavailableInspectionCount; }
- (uint64_t)nativeNotificationCount { return _nativeNotificationCount; }
- (BOOL)focusWorkPending { return _busy || _needsInspection || _coalescing || _retryTicksRemaining > 0; }
- (BOOL)pollingAfterMiss { return _pollingAfterMiss; }
- (NSString *)lastClassifiedRole { return _lastClassifiedRole; }
- (pid_t)observedPID { return _registration.pid; }
- (BaldurOskObserverStats)observerStats { return [_observerAudit snapshot]; }
- (uint64_t)generation { return atomic_load(&_generation); }

- (void)injectFocusNotificationForGeneration:(uint64_t)generation {
    [self scheduleFocusNotificationForGeneration:generation];
}
#endif
@end

#if BALDUR_TEST_HARNESS
#include "tests/BaldurOskFocusFixture.h"

static int baldurRunAuditedFocusFixture(int argc, const char *const argv[]) {
    if (puts("BALDUR_FIXTURE_WS08") == EOF || fflush(stdout) != 0) return 2;
    return BaldurOskFocusFixtureMain(argc, argv);
}

int main(int argc, const char *argv[]) {
    return baldur_osk_fixture_main_entry(argc, argv, baldurRunAuditedFocusFixture);
}
#else
#import <CoreGraphics/CoreGraphics.h>
#import <CoreServices/CoreServices.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/hid/IOHIDManager.h>
#import <IOKit/hidsystem/ev_keymap.h>
#import <IOKit/pwr_mgt/IOPMLib.h>
#import <QuartzCore/QuartzCore.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <notify.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <util.h>

#import "../../xnu-kit/drivers/board/baldur/input/BaldurButtons/BaldurScreenSample.h"
#import "BaldurGlassCommon.h"
#import "BaldurTrackpadOverlay.h"
#import "BaldurLockScreen.h"
#import "BaldurOskSettings.h"
#import "BaldurControlCenter.h"
#import "touchkeys/BaldurKeys.h"
#import "touchkeys/BaldurKeyBoard.h"
#import "touchkeys/BaldurLock.h"
#import "touchkeys/BaldurLift.h"

// -----------------------------------------------------------------------------
// USB HID Modifier Constants (for BaldurHidKbd zero-TCC kernel HID injection)
// -----------------------------------------------------------------------------
enum {
    kModCtrl  = 0x01,
    kModShift = 0x02,
    kModAlt   = 0x04,
    kModCmd   = 0x08,
};

// Display & HiDPI helpers live in BaldurGlassCommon.h

// -----------------------------------------------------------------------------
// Zero-TCC Kernel HID Bridge (BaldurVkbdCtrlHID 0x1af4:0x4b42, UsagePage 0xFF00, Feature ID 7)
// -----------------------------------------------------------------------------
@interface BaldurHidKbd : NSObject
@property (nonatomic, readonly) BOOL connected;
@property (nonatomic, copy) void (^onConnectionChanged)(BOOL connected);
- (void)start;
- (void)sendMods:(uint8_t)mods key:(uint8_t)hid;
@end

@implementation BaldurHidKbd {
    IOHIDManagerRef _mgr;
    IOHIDDeviceRef _dev;
    BOOL _keyDown;
    uint64_t _tapSeq;
    int _logCount;
}

static void onDeviceMatched(void *ctx, IOReturn res, void *sender, IOHIDDeviceRef dev) {
    (void)res; (void)sender;
    [(__bridge BaldurHidKbd *)ctx attachDevice:dev];
}

static void onDeviceRemoved(void *ctx, IOReturn res, void *sender, IOHIDDeviceRef dev) {
    (void)res; (void)sender;
    [(__bridge BaldurHidKbd *)ctx detachDevice:dev];
}

- (BOOL)connected { return _dev != NULL; }

- (void)attachDevice:(IOHIDDeviceRef)dev {
    if (!dev || dev == _dev) return;
    if (_dev) {
        IOHIDDeviceClose(_dev, kIOHIDOptionsTypeNone);
        CFRelease(_dev);
        _dev = NULL;
    }
    CFRetain(dev);
    IOReturn rc = IOHIDDeviceOpen(dev, kIOHIDOptionsTypeNone);
    oskLog("BaldurHidKbd: attachDevice open rc=0x%x", (unsigned)rc);
    if (rc == kIOReturnSuccess || rc == kIOReturnExclusiveAccess) {
        _dev = dev;
        if (self.onConnectionChanged) self.onConnectionChanged(YES);
    } else {
        CFRelease(dev);
    }
}

- (void)detachDevice:(IOHIDDeviceRef)dev {
    if (dev != _dev) return;
    if (_dev) {
        IOHIDDeviceClose(_dev, kIOHIDOptionsTypeNone);
        CFRelease(_dev);
        _dev = NULL;
    }
    oskLog("BaldurHidKbd: detached");
    if (self.onConnectionChanged) self.onConnectionChanged(NO);
}

- (void)start {
    _mgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    if (!_mgr) {
        oskLog("BaldurHidKbd: IOHIDManagerCreate failed");
        return;
    }
    NSDictionary *match = @{
        @(kIOHIDVendorIDKey):  @(0x1AF4),
        @(kIOHIDProductIDKey): @(0x4B42),
    };
    IOHIDManagerSetDeviceMatching(_mgr, (__bridge CFDictionaryRef)match);
    IOHIDManagerRegisterDeviceMatchingCallback(_mgr, onDeviceMatched, (__bridge void *)self);
    IOHIDManagerRegisterDeviceRemovalCallback(_mgr, onDeviceRemoved, (__bridge void *)self);
    IOHIDManagerScheduleWithRunLoop(_mgr, CFRunLoopGetMain(), kCFRunLoopCommonModes);
    IOReturn orc = IOHIDManagerOpen(_mgr, kIOHIDOptionsTypeNone);
    oskLog("BaldurHidKbd: manager open rc=0x%x", (unsigned)orc);

    CFSetRef set = IOHIDManagerCopyDevices(_mgr);
    if (set) {
        CFIndex n = CFSetGetCount(set);
        oskLog("BaldurHidKbd: initial matched count=%ld", (long)n);
        if (n > 0) {
            IOHIDDeviceRef *devs = (IOHIDDeviceRef *)calloc((size_t)n, sizeof(IOHIDDeviceRef));
            if (devs) {
                CFSetGetValues(set, (const void **)devs);
                [self attachDevice:devs[0]];
                free(devs);
            }
        }
        CFRelease(set);
    } else {
        oskLog("BaldurHidKbd: initial matched set=NULL");
    }
}

- (IOReturn)writeReportMods:(uint8_t)mods key:(uint8_t)hid {
    if (!_dev) return kIOReturnNotAttached;
    uint8_t pkt[8] = { 7, mods, hid, 0, 0, 0, 0, 0 };
    IOReturn rc = IOHIDDeviceSetReport(_dev, kIOHIDReportTypeFeature, 7, pkt, sizeof(pkt));
    if (rc != kIOReturnSuccess) {
        rc = IOHIDDeviceSetReport(_dev, kIOHIDReportTypeFeature, 7, pkt + 1, sizeof(pkt) - 1);
    }
    return rc;
}

- (void)sendMods:(uint8_t)mods key:(uint8_t)hid {
    if (!_dev) {
        if (_logCount < 20) {
            _logCount++;
            oskLog("BaldurHidKbd: tap dropped (no device) mods=0x%02x hid=0x%02x", mods, hid);
        }
        return;
    }
    if (_keyDown) {
        (void)[self writeReportMods:0 key:0];
        _keyDown = NO;
    }
    IOReturn rc = [self writeReportMods:mods key:hid];
    if (_logCount < 25 || rc != kIOReturnSuccess) {
        _logCount++;
        oskLog("BaldurHidKbd: tap down mods=0x%02x hid=0x%02x rc=0x%x", mods, hid, (unsigned)rc);
    }
    _keyDown = YES;
    uint64_t seq = ++_tapSeq;
    __weak typeof(self) weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(20 * NSEC_PER_MSEC)),
                   dispatch_get_main_queue(), ^{
        BaldurHidKbd *s = weakSelf;
        if (!s || s->_tapSeq != seq || !s->_keyDown) return;
        (void)[s writeReportMods:0 key:0];
        s->_keyDown = NO;
    });
}
@end

// -----------------------------------------------------------------------------
// Liquid Glass Floating Pill Button (Summon Keyboard)
// -----------------------------------------------------------------------------
@interface BaldurGlassPillView : NSView
@property (nonatomic, copy) void (^onTap)(void);
@end

@implementation BaldurGlassPillView {
    NSPoint _startScreen, _winStart;
    BOOL _moved;
    NSTimeInterval _lastDirectTouchTime;
}
- (instancetype)initWithFrame:(NSRect)frame {
    self = [super initWithFrame:frame];
    if (self) {
        self.allowedTouchTypes = NSTouchTypeMaskDirect;
    }
    return self;
}
- (BOOL)isOpaque { return NO; }
- (BOOL)acceptsFirstMouse:(NSEvent *)e { (void)e; return YES; }
- (BOOL)mouseDownCanMoveWindow { return NO; }

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect r = NSInsetRect(self.bounds, 1.0, 1.0);
    NSBezierPath *p = [NSBezierPath bezierPathWithOvalInRect:r];
    [[NSColor colorWithWhite:1.0 alpha:0.24] setStroke];
    p.lineWidth = 1.0;
    [p stroke];

    NSImage *img = baldurSymbolImage(@"keyboard", 18.0, NSFontWeightMedium, [NSColor colorWithWhite:0.98 alpha:0.95]);
    if (img) {
        NSSize sz = img.size;
        NSRect dst = NSMakeRect(round((self.bounds.size.width - sz.width) * 0.5),
                                round((self.bounds.size.height - sz.height) * 0.5),
                                sz.width, sz.height);
        [img drawInRect:dst fromRect:NSZeroRect operation:NSCompositingOperationSourceOver fraction:1.0];
    }
}

- (void)touchesBeganWithEvent:(NSEvent *)event {
    _lastDirectTouchTime = [NSDate timeIntervalSinceReferenceDate];
    NSTouch *t = [[event touchesMatchingPhase:NSTouchPhaseBegan inView:self] anyObject];
    if (!t) return;
    NSPoint p = [t locationInView:self];
    _startScreen = [self.window convertPointToScreen:[self convertPoint:p toView:nil]];
    _winStart = self.window.frame.origin;
    _moved = NO;
}

- (void)touchesMovedWithEvent:(NSEvent *)event {
    _lastDirectTouchTime = [NSDate timeIntervalSinceReferenceDate];
    NSTouch *t = [[event touchesMatchingPhase:NSTouchPhaseMoved inView:self] anyObject];
    if (!t) return;
    NSPoint p = [t locationInView:self];
    NSPoint cur = [self.window convertPointToScreen:[self convertPoint:p toView:nil]];
    CGFloat dx = cur.x - _startScreen.x, dy = cur.y - _startScreen.y;
    if (fabs(dx) > 6.0 || fabs(dy) > 6.0) _moved = YES;
    if (_moved) [self.window setFrameOrigin:NSMakePoint(_winStart.x + dx, _winStart.y + dy)];
}

- (void)touchesEndedWithEvent:(NSEvent *)event {
    (void)event;
    _lastDirectTouchTime = [NSDate timeIntervalSinceReferenceDate];
    if (!_moved && self.onTap) self.onTap();
}

- (void)mouseDown:(NSEvent *)event {
    (void)event;
    if (([NSDate timeIntervalSinceReferenceDate] - _lastDirectTouchTime) < 0.18) return;
    _startScreen = [NSEvent mouseLocation];
    _winStart = self.window.frame.origin;
    _moved = NO;
}

- (void)mouseDragged:(NSEvent *)event {
    (void)event;
    if (([NSDate timeIntervalSinceReferenceDate] - _lastDirectTouchTime) < 0.18) return;
    NSPoint cur = [NSEvent mouseLocation];
    CGFloat dx = cur.x - _startScreen.x, dy = cur.y - _startScreen.y;
    if (fabs(dx) > 6.0 || fabs(dy) > 6.0) _moved = YES;
    if (_moved) [self.window setFrameOrigin:NSMakePoint(_winStart.x + dx, _winStart.y + dy)];
}

- (void)mouseUp:(NSEvent *)event {
    (void)event;
    if (([NSDate timeIntervalSinceReferenceDate] - _lastDirectTouchTime) < 0.18) return;
    if (!_moved && self.onTap) self.onTap();
}
@end

// -----------------------------------------------------------------------------
// Physical USB / Bluetooth External Keyboard Monitor (IOHIDManager)
// Excludes BaldurVirtualKbdHID (0x0627:0x0001), BaldurVkbdCtrlHID (0x1af4:0x4b42),
// BaldurButtonsHID (0x1af4:0x5042), styluses, and composite mouse macro endpoints.
// -----------------------------------------------------------------------------
@interface BaldurExtKbdMonitor : NSObject
@property (nonatomic, readonly) BOOL externalKeyboardConnected;
@property (nonatomic, readonly, copy) NSString *externalKeyboardName;
@property (nonatomic, copy) void (^onStateChanged)(BOOL connected, NSString *name);
- (void)start;
- (void)scheduleRescan;
@end

@implementation BaldurExtKbdMonitor {
    IOHIDManagerRef _mgr;
    BOOL _connected;
    NSString *_name;
    uint64_t _rescanGen;
}

- (BOOL)externalKeyboardConnected { return _connected; }
- (NSString *)externalKeyboardName { return _name; }

static uint32_t baldurHidUIntProp(IOHIDDeviceRef dev, CFStringRef key) {
    CFTypeRef v = IOHIDDeviceGetProperty(dev, key);
    if (!v || CFGetTypeID(v) != CFNumberGetTypeID()) return 0;
    int64_t n = 0;
    CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, &n);
    return (n > 0) ? (uint32_t)n : 0u;
}

static int baldurHidBootProtocol(IOHIDDeviceRef dev) {
    CFTypeRef v = IOHIDDeviceGetProperty(dev, CFSTR("BootProtocol"));
    if (v && CFGetTypeID(v) == CFNumberGetTypeID()) {
        int n = -1;
        if (CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, &n)) return n;
    }
    io_service_t svc = IOHIDDeviceGetService(dev);
    if (svc != IO_OBJECT_NULL) {
        CFTypeRef bp = IORegistryEntrySearchCFProperty(svc, kIOServicePlane, CFSTR("bInterfaceProtocol"),
                                                       kCFAllocatorDefault,
                                                       kIORegistryIterateRecursively | kIORegistryIterateParents);
        if (bp) {
            int n = -1;
            if (CFGetTypeID(bp) == CFNumberGetTypeID()) {
                CFNumberGetValue((CFNumberRef)bp, kCFNumberIntType, &n);
            }
            CFRelease(bp);
            return n;
        }
    }
    return -1;
}

static NSString *baldurHidStrProp(IOHIDDeviceRef dev, CFStringRef key) {
    CFTypeRef v = IOHIDDeviceGetProperty(dev, key);
    if (!v || CFGetTypeID(v) != CFStringGetTypeID()) return nil;
    return (__bridge NSString *)v;
}

static void onExtKbdMatched(void *ctx, IOReturn res, void *sender, IOHIDDeviceRef dev) {
    (void)res; (void)sender; (void)dev;
    [(__bridge BaldurExtKbdMonitor *)ctx scheduleRescan];
}

static void onExtKbdRemoved(void *ctx, IOReturn res, void *sender, IOHIDDeviceRef dev) {
    (void)res; (void)sender; (void)dev;
    [(__bridge BaldurExtKbdMonitor *)ctx scheduleRescan];
}

// 250ms coalesced debounce so composite gaming mice (e.g. MCHOSE A7 V2 Pro) finish
// registering both keyboard & mouse siblings on the same LocationID before classification.
- (void)scheduleRescan {
    uint64_t gen = ++_rescanGen;
    __weak typeof(self) weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(250 * NSEC_PER_MSEC)),
                   dispatch_get_main_queue(), ^{
        BaldurExtKbdMonitor *s = weakSelf;
        if (!s || s->_rescanGen != gen) return;
        [s rescan];
    });
}

- (void)rescan {
    if (!_mgr) return;
    CFSetRef set = IOHIDManagerCopyDevices(_mgr);
    NSMutableSet<NSNumber *> *mouseLocations = [NSMutableSet set];
    NSMutableArray *allDevs = [NSMutableArray array];

    if (set) {
        CFIndex n = CFSetGetCount(set);
        if (n > 0) {
            const void **vals = (const void **)calloc((size_t)n, sizeof(void *));
            if (vals) {
                CFSetGetValues(set, vals);
                for (CFIndex i = 0; i < n; ++i) {
                    IOHIDDeviceRef d = (IOHIDDeviceRef)vals[i];
                    [allDevs addObject:(__bridge id)d];
                    uint32_t up = baldurHidUIntProp(d, CFSTR(kIOHIDPrimaryUsagePageKey));
                    uint32_t us = baldurHidUIntProp(d, CFSTR(kIOHIDPrimaryUsageKey));
                    if (up == kBaldurHidPageGenericDesktop && us == kBaldurHidUsageMouse) {
                        uint32_t loc = baldurHidUIntProp(d, CFSTR(kIOHIDLocationIDKey));
                        if (loc != 0) [mouseLocations addObject:@(loc)];
                    }
                }
                free(vals);
            }
        }
        CFRelease(set);
    }

    BOOL found = NO;
    NSString *foundName = nil;
    for (id obj in allDevs) {
        IOHIDDeviceRef d = (__bridge IOHIDDeviceRef)obj;
        uint32_t up = baldurHidUIntProp(d, CFSTR(kIOHIDPrimaryUsagePageKey));
        uint32_t us = baldurHidUIntProp(d, CFSTR(kIOHIDPrimaryUsageKey));
        if (up != kBaldurHidPageGenericDesktop || us != kBaldurHidUsageKeyboard) continue;

        uint32_t loc = baldurHidUIntProp(d, CFSTR(kIOHIDLocationIDKey));
        NSString *transport = baldurHidStrProp(d, CFSTR(kIOHIDTransportKey));
        NSString *product   = baldurHidStrProp(d, CFSTR(kIOHIDProductKey));
        NSString *serial    = baldurHidStrProp(d, CFSTR(kIOHIDSerialNumberKey));

        BaldurHidKeyboardInfo info;
        memset(&info, 0, sizeof(info));
        info.vendorId = baldurHidUIntProp(d, CFSTR(kIOHIDVendorIDKey));
        info.productId = baldurHidUIntProp(d, CFSTR(kIOHIDProductIDKey));
        info.primaryUsagePage = up;
        info.primaryUsage = us;
        info.bootProtocol = baldurHidBootProtocol(d);
        info.hasMouseSiblingOnSameLocation = (loc != 0 && [mouseLocations containsObject:@(loc)]) ? true : false;
        info.transport = transport ? transport.UTF8String : NULL;
        info.product   = product   ? product.UTF8String   : NULL;
        info.serial    = serial    ? serial.UTF8String    : NULL;

        CFDataRef report = NULL;
        if (baldur_hid_should_read_keyboard_report(&info)) {
            CFTypeRef property = IOHIDDeviceGetProperty(d, CFSTR(kIOHIDReportDescriptorKey));
            if (property && CFGetTypeID(property) == CFDataGetTypeID()) report = (CFDataRef)property;
        }
        if (baldur_is_physical_external_keyboard_with_report(&info, report ? CFDataGetBytePtr(report) : NULL,
                                                             report ? (size_t)CFDataGetLength(report) : 0)) {
            found = YES;
            foundName = product.length ? product : @"External Keyboard";
            break;
        }
    }

    BOOL changed = (found != _connected) || (found && ![foundName isEqualToString:_name]);
    _connected = found;
    _name = found ? [foundName copy] : nil;
    if (changed) {
        oskLog("BaldurExtKbdMonitor: connected=%d name=%s", (int)_connected,
               _name ? _name.UTF8String : "none");
        if (self.onStateChanged) self.onStateChanged(_connected, _name);
    }
}

- (void)start {
    _mgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    if (!_mgr) return;
    NSArray *matching = @[
        @{ @(kIOHIDDeviceUsagePageKey): @(kBaldurHidPageGenericDesktop),
           @(kIOHIDDeviceUsageKey):     @(kBaldurHidUsageKeyboard) },
        @{ @(kIOHIDDeviceUsagePageKey): @(kBaldurHidPageGenericDesktop),
           @(kIOHIDDeviceUsageKey):     @(kBaldurHidUsageMouse) },
    ];
    IOHIDManagerSetDeviceMatchingMultiple(_mgr, (__bridge CFArrayRef)matching);
    IOHIDManagerRegisterDeviceMatchingCallback(_mgr, onExtKbdMatched, (__bridge void *)self);
    IOHIDManagerRegisterDeviceRemovalCallback(_mgr, onExtKbdRemoved, (__bridge void *)self);
    IOHIDManagerScheduleWithRunLoop(_mgr, CFRunLoopGetMain(), kCFRunLoopCommonModes);
    IOHIDManagerOpen(_mgr, kIOHIDOptionsTypeNone);
    [self rescan];
}
@end

// -----------------------------------------------------------------------------
// On-Demand Dynamic Volume Key Swap Event Tap (enabled ONLY at 180°/270° if
// BaldurButtons kernel property baldur-volume-swap is unsupported -> 0% idle CPU)
// -----------------------------------------------------------------------------
static const int64_t kBaldurVolSwapTag = 0x42414C44LL;

static CGEventRef baldurVolSwapTapCallback(CGEventTapProxy proxy, CGEventType type,
                                           CGEventRef event, void *refcon) {
    CFMachPortRef *tapSlot = (CFMachPortRef *)refcon;
    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
        if (tapSlot && *tapSlot) CGEventTapEnable(*tapSlot, true);
        return event;
    }
    if ((int)type != NX_SYSDEFINED || !event) return event;
    if (CGEventGetIntegerValueField(event, kCGEventSourceUserData) == kBaldurVolSwapTag) {
        return event;
    }
    @autoreleasepool {
        NSEvent *ne = [NSEvent eventWithCGEvent:event];
        if (!ne || ne.type != NSEventTypeSystemDefined || ne.subtype != 8) return event;
        NSInteger d1 = ne.data1;
        int keyCode = (int)((d1 & 0xFFFF0000) >> 16);
        int swappedCode = -1;
        if (keyCode == NX_KEYTYPE_SOUND_UP) swappedCode = NX_KEYTYPE_SOUND_DOWN;
        else if (keyCode == NX_KEYTYPE_SOUND_DOWN) swappedCode = NX_KEYTYPE_SOUND_UP;
        if (swappedCode < 0) return event;

        NSInteger newD1 = (d1 & 0x0000FFFF) | ((NSInteger)swappedCode << 16);
        NSEvent *rep = [NSEvent otherEventWithType:NSEventTypeSystemDefined
                                          location:ne.locationInWindow
                                     modifierFlags:ne.modifierFlags
                                         timestamp:ne.timestamp
                                      windowNumber:ne.windowNumber
                                           context:nil
                                           subtype:ne.subtype
                                             data1:newD1
                                             data2:ne.data2];
        CGEventRef cg = rep.CGEvent;
        if (cg) {
            CGEventRef copy = CGEventCreateCopy(cg);
            if (copy) {
                CGEventSetIntegerValueField(copy, kCGEventSourceUserData, kBaldurVolSwapTag);
                CGEventTapPostEvent(proxy, copy);
                CFRelease(copy);
                return NULL;
            }
        }
    }
    return event;
}

// -----------------------------------------------------------------------------
// OPPO-Style Capsule Rotation HUD
// -----------------------------------------------------------------------------
// OPPO Pad Mini Liquid Glass Rotation HUD Capsule (330x62, 40x40 white circle + blue symbol)
@interface BaldurRotHudView : NSView
@property (nonatomic, copy) NSString *symbolName;
@property (nonatomic, copy) NSString *titleText;
@property (nonatomic, copy) NSString *subtitleText;
@end

@implementation BaldurRotHudView
- (BOOL)isFlipped { return YES; }
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = self.bounds;
    baldurDrawGlassCard(b, b.size.height * 0.5, 0.56, 0.28);

    // Crisp 40x40 white circular badge with iOS blue SF Symbol
    CGFloat badgeD = 40.0;
    NSRect badgeR = NSMakeRect(12.0, round((b.size.height - badgeD) * 0.5), badgeD, badgeD);
    NSBezierPath *bp = [NSBezierPath bezierPathWithOvalInRect:badgeR];
    [[NSColor whiteColor] setFill];
    [bp fill];

    NSImage *icon = baldurSymbolImage(_symbolName ?: @"rectangle.portrait.rotate", 18.0, NSFontWeightSemibold,
                                      baldurAccentBlue());
    if (icon) {
        NSSize isz = icon.size;
        [icon drawInRect:NSMakeRect(round(NSMidX(badgeR) - isz.width * 0.5),
                                    round(NSMidY(badgeR) - isz.height * 0.5),
                                    isz.width, isz.height)
                fromRect:NSZeroRect operation:NSCompositingOperationSourceOver fraction:1.0 respectFlipped:YES hints:nil];
    }

    CGFloat tx = NSMaxX(badgeR) + 12.0;
    NSDictionary *ta = @{
        NSFontAttributeName: [NSFont systemFontOfSize:14.0 weight:NSFontWeightSemibold],
        NSForegroundColorAttributeName: [NSColor whiteColor],
    };
    NSDictionary *sa = @{
        NSFontAttributeName: [NSFont systemFontOfSize:11.5 weight:NSFontWeightRegular],
        NSForegroundColorAttributeName: [NSColor colorWithWhite:1.0 alpha:0.80],
    };
    [_titleText ?: @"" drawAtPoint:NSMakePoint(tx, 12.0) withAttributes:ta];
    [_subtitleText ?: @"" drawAtPoint:NSMakePoint(tx, 33.0) withAttributes:sa];
}
@end

// -----------------------------------------------------------------------------
// App Controller (Liquid Glass Control Center + OSK + Lock Screen + HUD)
// -----------------------------------------------------------------------------
@interface BaldurOskApp : NSObject <NSApplicationDelegate, BaldurControlCenterDelegate>
- (BOOL)isSystemScreenLocked;
- (BOOL)sendHidMods:(uint8_t)mods key:(uint8_t)usage;
- (BOOL)autoPopupEnabled;
- (void)toggleAutoPopupFromKeyboard;
- (void)ccOpenOskSettings;
@end

static BaldurOskApp * __weak gBaldurOskApp = nil;

// -----------------------------------------------------------------------------
// TouchKeys Engine Integration Bridge (Pinyin / 9-Key / 26-Key / Offline Voice)
// -----------------------------------------------------------------------------
NSString *baldurVoiceModelFolder(void) {
    NSFileManager *fm = [NSFileManager defaultManager];
    NSArray<NSString *> *candidates = @[
        [@"~/Library/Application Support/org.baldur.osk/voice" stringByExpandingTildeInPath],
        @"/Library/Application Support/org.baldur.osk/voice",
        @"/Applications/TouchKeys.app/Contents/Resources",
    ];
    for (NSString *dir in candidates) {
        NSString *model = [dir stringByAppendingPathComponent:@"model.int8.onnx"];
        NSString *tokens = [dir stringByAppendingPathComponent:@"tokens.txt"];
        if ([fm isReadableFileAtPath:model] && [fm isReadableFileAtPath:tokens]) {
            return dir;
        }
    }
    return nil;
}

bool baldurVoiceModelAvailable(void) {
    return baldurVoiceModelFolder() != nil;
}

void baldurPromptInstallVoiceModel(void) {
    dispatch_async(dispatch_get_main_queue(), ^{
        [NSApp activateIgnoringOtherApps:YES];
        NSAlert *alert = [[NSAlert alloc] init];
        alert.messageText = @"未检测到离线语音模型";
        alert.informativeText = @"TouchKeys 已内置 sherpa-onnx 离线语音引擎。运行以下命令下载约 228 MB 的 SenseVoice 多语种语音模型后，即可自动启用「按住说」离线语音输入：\n\n/opt/baldur/bin/baldur-voice-model install";
        [alert addButtonWithTitle:@"打开终端并下载"];
        [alert addButtonWithTitle:@"复制命令"];
        [alert addButtonWithTitle:@"取消"];
        alert.window.level = NSPopUpMenuWindowLevel + 4;
        NSModalResponse resp = [alert runModal];
        if (resp == NSAlertFirstButtonReturn) {
            NSTask *t = [[NSTask alloc] init];
            t.executableURL = [NSURL fileURLWithPath:@"/usr/bin/osascript"];
            t.arguments = @[
                @"-e",
                @"tell application \"Terminal\" to do script \"/opt/baldur/bin/baldur-voice-model install\"",
                @"-e",
                @"tell application \"Terminal\" to activate",
            ];
            [t launchAndReturnError:nil];
        } else if (resp == NSAlertSecondButtonReturn) {
            NSPasteboard *pb = [NSPasteboard generalPasteboard];
            [pb clearContents];
            [pb setString:@"/opt/baldur/bin/baldur-voice-model install" forType:NSPasteboardTypeString];
        }
    });
}

void baldurOpenOskSettings(void) {
    dispatch_async(dispatch_get_main_queue(), ^{
        BaldurOskApp *app = gBaldurOskApp;
        if (app) [app ccOpenOskSettings];
    });
}

bool baldurLocked(void) {
    if (getuid() == 0) return true;
    BaldurOskApp *app = gBaldurOskApp;
    return app && [app isSystemScreenLocked];
}

bool baldurLockRaise(NSWindow *w, bool up) {
    if (!up || !w || getuid() == 0) return false;
    BaldurOskApp *app = gBaldurOskApp;
    if (!app || ![app isSystemScreenLocked]) return false;
    w.level = (NSWindowLevel)(CGShieldingWindowLevel() + 1);
    return baldurShowAboveLockScreen(@[ w ]) ? true : false;
}

bool baldurLockKey(uint16_t code, unsigned mods) {
    BaldurOskApp *app = gBaldurOskApp;
    if (!app) return false;
    const uint32_t usage = baldur_lock_usage(code);
    if (!usage) return false;
    uint8_t hidMods = 0;
    if (mods & (1u << OskShift))   hidMods |= kModShift;
    if (mods & (1u << OskControl)) hidMods |= kModCtrl;
    if (mods & (1u << OskOption))  hidMods |= kModAlt;
    if (mods & (1u << OskCommand)) hidMods |= kModCmd;
    return [app sendHidMods:hidMods key:(uint8_t)usage] ? true : false;
}

bool baldurLiftReady(struct BaldurLiftReady *r) { (void)r; return false; }
void baldurLiftPrepare(void (*l)(const char *, ...), void (*f)(const uint8_t *, long)) { (void)l; (void)f; }
bool baldurLiftOpen(void) { return false; }
bool baldurLiftGive(struct BaldurLiftMessage m, const void *p) { (void)m; (void)p; return false; }
void baldurLiftDown(void) {}
void baldurLiftClose(void) {}

bool juniorCanPost(void) {
    return CGPreflightPostEventAccess() ? true : false;
}

BOOL juniorInsertTrialVoice(NSString *text) {
    (void)text;
    return NO;
}

void juniorPost(CGEventRef ev) {
    if (!ev) return;
    CFRetain(ev);
    dispatch_async(dispatch_get_main_queue(), ^{
        if (CGPreflightPostEventAccess()) {
            CGEventPost(kCGHIDEventTap, ev);
        }
        CFRelease(ev);
    });
}

bool juniorAutoPopupEnabled(void) {
    BaldurOskApp *app = gBaldurOskApp;
    return app ? ([app autoPopupEnabled] ? true : false) : true;
}

void juniorToggleAutoPopup(void) {
    BaldurOskApp *app = gBaldurOskApp;
    if (app) [app toggleAutoPopupFromKeyboard];
}

// With the screen off by the power key, the tablet sleeps after this long.
static const NSTimeInterval kScreenOffSleepSec = 300.0;

@implementation BaldurOskApp {
    BaldurHidKbd *_hid;
    BaldurExtKbdMonitor *_extKbdMonitor;
    BaldurUnlockStore *_unlockStore;
    BaldurLockScreenController *_lockScreen;
    BaldurUnlockSetupController *_unlockSetup;
    BaldurOskSettingsController *_oskSettings;
    BaldurControlCenterController *_controlCenter;
    BaldurTrackpadOverlayController *_trackpadOverlay;

    NSPanel *_pillPanel;
    NSVisualEffectView *_pillGlass;

    BaldurOskFocusController *_focusController;
    id _focusActivationObserver;
    id _focusTerminationObserver;

    NSPanel *_rotHudPanel;
    NSVisualEffectView *_rotHudGlass;
    BaldurRotHudView *_rotHudView;
    NSTimer *_rotHudTimer;

    NSWindow *_rotFadeWin;
    NSStatusItem *_statusItem;

    BOOL _visible;
    BOOL _docked;
    BOOL _trackpadMode;
    BOOL _rotLocked;
    BOOL _autoPopupEnabled;
    BOOL _hideOskOnExternalKbd;
    BOOL _dynamicVolumeKeys;
    BOOL _rotationFadeAnim;
    BOOL _displayAsleep;
    BOOL _systemScreenLocked;
    BaldurNativeKeyboardMode _nativeKeyboardMode;
    NSTimeInterval _nativeLockAwakeSince;
    NSTimeInterval _lastUnlockTime;
    BaldurNativeScreenLockState _nativeScreenLockState;
    BOOL _nativeScreenLockImmediate;
    dispatch_queue_t _screenLockQueue;
    uint64_t _directWakeSequence;
    uint32_t _sleepPowerDowns;
    BOOL _directWakeArmed;
    BOOL _directWakeInFront;
    CADisplayLink *_lockDisplayLink;
    __weak BaldurLockWindow *_drawingLock;
    CFTimeInterval _lockTarget;
    uint32_t _drawingSerial;
    BOOL _sessionInactive;
    atomic_uint _launchedSleep;
    uint64_t _screenLockSyncSeq;
    int _lastRotDeg;
    int _targetScalePct;
    int _targetRefreshHz;
    BOOL _applyingDisplayMode;

    double _trackingSpeed;
    double _scrollSpeed;
    BOOL _naturalScroll;
    BOOL _tapToClick;
    BOOL _twoFingerRightClick;
    BOOL _tapDrag;

    BaldurPowerKeyState _powerKey;      // last hardware sample
    BOOL _screenOff;                    // outstanding power-key screen-off interval
    BaldurScreenOffSleep _screenOffSleep;
    dispatch_block_t _pendingDisplaySleep;
    NSString *_lastSleepBlocker;
    id<NSObject> _screenOffActivity;
    io_service_t _buttonsSvc;
    BOOL _kernelVolSwapActive;
    CFMachPortRef _volSwapTap;
    CFRunLoopSourceRef _volSwapTapSrc;
}

- (BOOL)readRotationLockedPref {
    CFPropertyListRef v = CFPreferencesCopyAppValue(CFSTR("Locked"), CFSTR("org.baldur.sm8750-rotated"));
    BOOL locked = NO;
    if (v) {
        if (CFGetTypeID(v) == CFBooleanGetTypeID()) locked = CFBooleanGetValue((CFBooleanRef)v);
        else if (CFGetTypeID(v) == CFNumberGetTypeID()) {
            int n = 0;
            CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, &n);
            locked = (n != 0);
        }
        CFRelease(v);
    }
    return locked;
}

- (void)writeRotationLockedPref:(BOOL)locked {
    _rotLocked = locked;
    CFPreferencesSetAppValue(CFSTR("Locked"), locked ? kCFBooleanTrue : kCFBooleanFalse, CFSTR("org.baldur.sm8750-rotated"));
    CFPreferencesAppSynchronize(CFSTR("org.baldur.sm8750-rotated"));
    notify_post("org.baldur.sm8750-rotated.prefs");
    [self refreshControlCenter];
}

- (void)updateStatusBarIcon {
    if (!_statusItem.button) return;
    NSString *sym = _trackpadMode ? @"rectangle.and.hand.point.up.left.filled" : @"hand.point.up.left.fill";
    NSImage *icon = baldurSymbolImage(sym, 14.0, NSFontWeightMedium, nil);
    if (icon) {
        icon.template = YES;
        _statusItem.button.image = icon;
    } else {
        _statusItem.button.title = @"\xE2\x8C\xA8";
    }
}

static void baldurReadBypassChargeState(int *outLimitPct, BOOL *outHeld, BOOL *outExternalPower) {
    if (outLimitPct) *outLimitPct = 0;
    if (outHeld) *outHeld = NO;
    if (outExternalPower) *outExternalPower = NO;
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("BaldurPower"));
    if (svc) {
        CFTypeRef limRef = IORegistryEntryCreateCFProperty(svc, CFSTR("ChargeLimitPercent"), kCFAllocatorDefault, 0);
        if (limRef) {
            if (CFGetTypeID(limRef) == CFNumberGetTypeID()) {
                int32_t v = 0;
                if (CFNumberGetValue((CFNumberRef)limRef, kCFNumberSInt32Type, &v) && outLimitPct) {
                    *outLimitPct = (int)v;
                }
            }
            CFRelease(limRef);
        }
        CFTypeRef heldRef = IORegistryEntryCreateCFProperty(svc, CFSTR("ChargeLimitHeld"), kCFAllocatorDefault, 0);
        if (heldRef) {
            if (CFGetTypeID(heldRef) == CFBooleanGetTypeID() && outHeld) {
                *outHeld = CFBooleanGetValue((CFBooleanRef)heldRef) ? YES : NO;
            }
            CFRelease(heldRef);
        }
        IOObjectRelease(svc);
    }
    if (outExternalPower) {
        io_service_t batt = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleSmartBattery"));
        if (batt) {
            BOOL ext = NO;
            CFTypeRef rawRef = IORegistryEntryCreateCFProperty(batt, CFSTR("AppleRawExternalConnected"), kCFAllocatorDefault, 0);
            if (rawRef) {
                if (CFGetTypeID(rawRef) == CFBooleanGetTypeID()) {
                    ext = CFBooleanGetValue((CFBooleanRef)rawRef) ? YES : NO;
                }
                CFRelease(rawRef);
            } else {
                CFTypeRef extRef = IORegistryEntryCreateCFProperty(batt, CFSTR("ExternalConnected"), kCFAllocatorDefault, 0);
                if (extRef) {
                    if (CFGetTypeID(extRef) == CFBooleanGetTypeID()) {
                        ext = CFBooleanGetValue((CFBooleanRef)extRef) ? YES : NO;
                    }
                    CFRelease(extRef);
                }
            }
            *outExternalPower = ext;
            IOObjectRelease(batt);
        }
    }
}

static BOOL baldurIsExternalPowerConnected(void) {
    BOOL ext = NO;
    baldurReadBypassChargeState(NULL, NULL, &ext);
    if (ext) return YES;
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("BaldurPower"));
    if (svc) {
        CFTypeRef onlineRef = IORegistryEntryCreateCFProperty(svc, CFSTR("ExternalOnline"), kCFAllocatorDefault, 0);
        if (onlineRef) {
            if (CFGetTypeID(onlineRef) == CFNumberGetTypeID()) {
                int32_t v = 0;
                if (CFNumberGetValue((CFNumberRef)onlineRef, kCFNumberSInt32Type, &v) && v != 0) ext = YES;
            } else if (CFGetTypeID(onlineRef) == CFBooleanGetTypeID()) {
                ext = CFBooleanGetValue((CFBooleanRef)onlineRef) ? YES : NO;
            }
            CFRelease(onlineRef);
        }
        IOObjectRelease(svc);
    }
    return ext;
}

static BOOL baldurApplyBypassChargeLimit(int pct) {
    if (pct != 0 && (pct < 55 || pct > 100)) return NO;
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("BaldurPower"));
    if (!svc) return NO;
    int32_t v = (int32_t)pct;
    CFNumberRef num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &v);
    if (!num) { IOObjectRelease(svc); return NO; }
    kern_return_t kr = IORegistryEntrySetCFProperty(svc, CFSTR("baldur-charge-limit"), num);
    CFRelease(num);
    IOObjectRelease(svc);
    return kr == KERN_SUCCESS;
}

- (BaldurControlCenterState *)snapshotControlCenterState {
    BaldurControlCenterState *st = [[BaldurControlCenterState alloc] init];
    st.trackpadMode = _trackpadMode;
    st.oskVisible = _visible;
    st.oskDocked = _docked;
    st.autoPopupEnabled = _autoPopupEnabled;
    st.hideOskOnExternalKbd = _hideOskOnExternalKbd;
    st.externalKbdConnected = _extKbdMonitor.externalKeyboardConnected;
    st.externalKbdName = _extKbdMonitor.externalKeyboardName;

    st.unlockEnabled = _unlockStore.enabled;
    st.unlockConfigured = _unlockStore.hasConfiguredUnlock;
    st.unlockSubtitle = [_unlockStore summarySubtitle];

    st.trackingSpeed = _trackingSpeed;
    st.scrollSpeed = _scrollSpeed;
    st.naturalScroll = _naturalScroll;
    st.tapToClick = _tapToClick;
    st.twoFingerRightClick = _twoFingerRightClick;
    st.tapDrag = _tapDrag;

    st.rotationLocked = _rotLocked;
    st.currentRotDeg = _lastRotDeg;
    st.dynamicVolumeKeys = _dynamicVolumeKeys;
    st.rotationFadeAnim = _rotationFadeAnim;

    st.currentRefreshHz = (int)llround(baldurCurrentRefreshRateHz());
    st.supportedRefreshRates = baldurSupportedRefreshRates();
    st.currentScalePct = _targetScalePct;
    int bpLim = 0;
    BOOL bpHeld = NO;
    BOOL bpExt = NO;
    baldurReadBypassChargeState(&bpLim, &bpHeld, &bpExt);
    st.bypassLimitPct = bpLim;
    st.bypassChargeHeld = bpHeld;
    st.bypassExternalPower = bpExt;
    return st;
}

- (void)refreshControlCenter {
    if (_controlCenter.visible) {
        [_controlCenter refreshState:[self snapshotControlCenterState]];
    }
}

- (void)statusBarClicked:(id)sender {
    (void)sender;
    if (_lockScreen.locked) return;
    _rotLocked = [self readRotationLockedPref];
    _lastRotDeg = baldurCurrentDisplayRotationDeg();
    [_controlCenter toggleFromStatusItem:_statusItem withState:[self snapshotControlCenterState]];
}

// -----------------------------------------------------------------------------
// Dynamic Volume Keys Alignment (0/90 -> normal, 180/270 -> swapped)
// Tries kernel BaldurButtons property first, falls back to on-demand CGEventTap.
// -----------------------------------------------------------------------------
- (void)disableVolumeSwapTap {
    if (_volSwapTap) {
        CGEventTapEnable(_volSwapTap, false);
        if (_volSwapTapSrc) {
            CFRunLoopRemoveSource(CFRunLoopGetMain(), _volSwapTapSrc, kCFRunLoopCommonModes);
            CFRelease(_volSwapTapSrc);
            _volSwapTapSrc = NULL;
        }
        CFMachPortInvalidate(_volSwapTap);
        CFRelease(_volSwapTap);
        _volSwapTap = NULL;
    }
}

- (void)enableVolumeSwapTap {
    if (_volSwapTap) {
        CGEventTapEnable(_volSwapTap, true);
        return;
    }
    CGEventMask mask = CGEventMaskBit(NX_SYSDEFINED);
    _volSwapTap = CGEventTapCreate(kCGHIDEventTap, kCGHeadInsertEventTap, kCGEventTapOptionDefault,
                                   mask, baldurVolSwapTapCallback, &_volSwapTap);
    if (_volSwapTap) {
        _volSwapTapSrc = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, _volSwapTap, 0);
        if (_volSwapTapSrc) {
            CFRunLoopAddSource(CFRunLoopGetMain(), _volSwapTapSrc, kCFRunLoopCommonModes);
            CGEventTapEnable(_volSwapTap, true);
            oskLog("baldur-osk: Dynamic Volume Key CGEventTap enabled (rot=%d)", _lastRotDeg);
        }
    }
}

- (void)syncDynamicVolumeKeys {
    if (getuid() == 0) return;
    BOOL wantSwap = baldur_should_swap_volume_keys(_lastRotDeg, _dynamicVolumeKeys ? true : false) ? YES : NO;

    if (!_buttonsSvc) {
        _buttonsSvc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("BaldurButtons"));
    }
    _kernelVolSwapActive = NO;
    if (_buttonsSvc) {
        NSNumber *val = @(wantSwap ? 1 : 0);
        IOReturn rc = IORegistryEntrySetCFProperty(_buttonsSvc, CFSTR("baldur-volume-swap"), (__bridge CFNumberRef)val);
        if (rc == kIOReturnSuccess) {
            _kernelVolSwapActive = YES;
        }
    }

    if (_kernelVolSwapActive || !wantSwap) {
        [self disableVolumeSwapTap];
    } else {
        [self enableVolumeSwapTap];
    }
    oskLog("baldur-osk: syncDynamicVolumeKeys rot=%d dyn=%d wantSwap=%d kernel=%d tap=%d",
           _lastRotDeg, (int)_dynamicVolumeKeys, (int)wantSwap, (int)_kernelVolSwapActive, (int)(_volSwapTap != NULL));
}

// -----------------------------------------------------------------------------
// Liquid Glass Rotation HUD (bottom-center capsule, 0% idle CPU when closed)
// -----------------------------------------------------------------------------
- (void)showRotationHud:(NSString *)title subtitle:(NSString *)subtitle symbol:(NSString *)symbol {
    if (getuid() == 0 || _lockScreen.locked) return;
    if (!_rotHudPanel) {
        NSVisualEffectView *rg = nil;
        _rotHudPanel = baldurMakeGlassPanel(NSMakeRect(0, 0, 330, 62), 31.0, NO, &rg);
        _rotHudGlass = rg;
        _rotHudPanel.level = NSPopUpMenuWindowLevel + 2;
        _rotHudView = [[BaldurRotHudView alloc] initWithFrame:rg.bounds];
        _rotHudView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [rg addSubview:_rotHudView];
    }
    _rotHudView.symbolName = symbol;
    _rotHudView.titleText = title;
    _rotHudView.subtitleText = subtitle;
    [_rotHudView setNeedsDisplay:YES];

    NSScreen *scr = [NSScreen mainScreen] ?: NSScreen.screens.firstObject;
    NSRect vf = scr ? scr.visibleFrame : NSMakeRect(0, 0, 952, 1520);
    CGFloat w = MIN(336.0, vf.size.width - 28.0), h = 62.0;
    // Bottom-center pill above Dock matching OPPO Pad Mini Liquid Glass HUD
    [_rotHudPanel setFrame:NSMakeRect(round(vf.origin.x + (vf.size.width - w) * 0.5),
                                      round(vf.origin.y + 42.0), w, h)
                   display:YES];
    _rotHudGlass.state = NSVisualEffectStateActive;
    _rotHudPanel.alphaValue = 0.0;
    [_rotHudPanel orderFrontRegardless];
    [NSAnimationContext runAnimationGroup:^(NSAnimationContext *ctx) {
        ctx.duration = 0.16;
        self->_rotHudPanel.animator.alphaValue = 1.0;
    } completionHandler:nil];

    [_rotHudTimer invalidate];
    __weak typeof(self) weakSelf = self;
    _rotHudTimer = [NSTimer scheduledTimerWithTimeInterval:1.8 repeats:NO block:^(NSTimer *t) {
        (void)t;
        BaldurOskApp *s = weakSelf;
        if (!s || !s->_rotHudPanel) return;
        [NSAnimationContext runAnimationGroup:^(NSAnimationContext *ctx) {
            ctx.duration = 0.24;
            s->_rotHudPanel.animator.alphaValue = 0.0;
        } completionHandler:^{
            if (s->_rotHudPanel.alphaValue < 0.05) {
                s->_rotHudGlass.state = NSVisualEffectStateInactive;
                [s->_rotHudPanel orderOut:nil];
            }
        }];
    }];
}

// Transient dark fade veil during manual screen rotation (NO NSVisualEffectView, destroyed after ~380ms)
- (void)performRotationToDeg:(int)deg {
    if (deg != 0 && deg != 90 && deg != 180 && deg != 270) return;
    [self writeRotationLockedPref:YES];

    void (^launchRotate)(void) = ^{
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            NSTask *t = [[NSTask alloc] init];
            t.executableURL = [NSURL fileURLWithPath:@"/opt/baldur/libexec/sm8750-rotated"];
            t.arguments = @[ @"--set", [NSString stringWithFormat:@"%d", deg], @"--touch" ];
            [t launchAndReturnError:nil];
        });
    };

    if (!_rotationFadeAnim) {
        launchRotate();
        return;
    }

    NSScreen *scr = [NSScreen mainScreen] ?: NSScreen.screens.firstObject;
    NSRect frame = scr ? scr.frame : NSMakeRect(0, 0, 952, 1520);
    if (!_rotFadeWin) {
        _rotFadeWin = [[NSWindow alloc] initWithContentRect:frame
                                                  styleMask:NSWindowStyleMaskBorderless
                                                    backing:NSBackingStoreBuffered
                                                      defer:NO];
        _rotFadeWin.opaque = NO;
        _rotFadeWin.backgroundColor = [NSColor colorWithWhite:0.02 alpha:0.90];
        _rotFadeWin.ignoresMouseEvents = YES;
        _rotFadeWin.hasShadow = NO;
        _rotFadeWin.level = CGShieldingWindowLevel() + 1;
        _rotFadeWin.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces
                                       | NSWindowCollectionBehaviorFullScreenAuxiliary;
    } else {
        [_rotFadeWin setFrame:frame display:YES];
    }

    _rotFadeWin.alphaValue = 0.0;
    [_rotFadeWin orderFrontRegardless];
    __weak typeof(self) weakSelf = self;
    [NSAnimationContext runAnimationGroup:^(NSAnimationContext *ctx) {
        ctx.duration = 0.10;
        self->_rotFadeWin.animator.alphaValue = 1.0;
    } completionHandler:^{
        launchRotate();
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(260 * NSEC_PER_MSEC)),
                       dispatch_get_main_queue(), ^{
            BaldurOskApp *s = weakSelf;
            if (!s || !s->_rotFadeWin) return;
            NSScreen *ns = [NSScreen mainScreen] ?: NSScreen.screens.firstObject;
            if (ns) [s->_rotFadeWin setFrame:ns.frame display:YES];
            [NSAnimationContext runAnimationGroup:^(NSAnimationContext *ctx2) {
                ctx2.duration = 0.18;
                s->_rotFadeWin.animator.alphaValue = 0.0;
            } completionHandler:^{
                [s->_rotFadeWin orderOut:nil];
                s->_rotFadeWin = nil;
            }];
        });
    }];
}

// -----------------------------------------------------------------------------
// Native macOS Screen Lock Query & PTY-Backed sysadminctl Helpers
// -----------------------------------------------------------------------------
static BaldurNativeScreenLockState baldurQueryNativeScreenLockStatus(uid_t targetUid,
                                                                     BOOL useLaunchctlAsUser,
                                                                     bool *isImmediateOut,
                                                                     char *restoreTokenOut,
                                                                     size_t restoreCap) {
    if (isImmediateOut) *isImmediateOut = false;
    if (restoreTokenOut && restoreCap > 0) restoreTokenOut[0] = '\0';

    int fds[2];
    if (pipe(fds) != 0) return kBaldurNativeScreenLockUnknown;

    char uidStr[32];
    snprintf(uidStr, sizeof(uidStr), "%u", (unsigned)targetUid);

    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return kBaldurNativeScreenLockUnknown;
    }
    if (pid == 0) {
        close(fds[0]);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            if (devnull > 2) close(devnull);
        }
        dup2(fds[1], STDOUT_FILENO);
        dup2(fds[1], STDERR_FILENO);
        if (fds[1] > 2) close(fds[1]);
        if (useLaunchctlAsUser) {
            char *const argv[] = {
                (char *)"launchctl", (char *)"asuser", uidStr,
                (char *)"/usr/sbin/sysadminctl", (char *)"-screenLock", (char *)"status", NULL
            };
            execv("/bin/launchctl", argv);
        } else {
            char *const argv[] = {
                (char *)"sysadminctl", (char *)"-screenLock", (char *)"status", NULL
            };
            execv("/usr/sbin/sysadminctl", argv);
        }
        _exit(127);
    }

    close(fds[1]);
    int fl = fcntl(fds[0], F_GETFL, 0);
    if (fl >= 0) fcntl(fds[0], F_SETFL, fl | O_NONBLOCK);

    char outBuf[1024];
    size_t outLen = 0;
    NSTimeInterval deadline = [NSDate timeIntervalSinceReferenceDate] + 5.0;
    for (;;) {
        NSTimeInterval rem = deadline - [NSDate timeIntervalSinceReferenceDate];
        if (rem <= 0.0) {
            kill(pid, SIGKILL);
            break;
        }
        struct pollfd pfd = { .fd = fds[0], .events = POLLIN | POLLHUP };
        int prc = poll(&pfd, 1, (int)MIN(250.0, rem * 1000.0));
        if (prc > 0) {
            char tmp[256];
            ssize_t n = read(fds[0], tmp, sizeof(tmp));
            if (n > 0) {
                size_t copy = (size_t)n;
                if (outLen + copy >= sizeof(outBuf) - 1) copy = (sizeof(outBuf) - 1) - outLen;
                if (copy > 0) {
                    memcpy(outBuf + outLen, tmp, copy);
                    outLen += copy;
                }
            } else if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
                break;
            }
        }
    }
    outBuf[outLen] = '\0';
    close(fds[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}

    return baldur_parse_screenlock_status(outBuf, isImmediateOut, restoreTokenOut, restoreCap);
}

// Run `sysadminctl -screenLock <mode> -password -` over a real PTY so the password is never
// exposed in process argv. Verifies the resulting state via `sysadminctl -screenLock status`.
static BOOL baldurRunSysadminctlScreenLockWithPassword(uid_t targetUid,
                                                       BOOL useLaunchctlAsUser,
                                                       const char *modeArg,
                                                       const char *password) {
    bool isSeconds = false;
    if (!baldur_validate_screenlock_mode_arg(modeArg, &isSeconds) || !password || !password[0]) {
        return NO;
    }

    char uidStr[32];
    snprintf(uidStr, sizeof(uidStr), "%u", (unsigned)targetUid);

    int masterFd = -1;
    pid_t pid = forkpty(&masterFd, NULL, NULL, NULL);
    if (pid < 0) return NO;
    if (pid == 0) {
        struct termios tio;
        if (tcgetattr(STDIN_FILENO, &tio) == 0) {
            tio.c_lflag &= ~(tcflag_t)ECHO;
            tcsetattr(STDIN_FILENO, TCSANOW, &tio);
        }
        char *argv[12];
        int ac = 0;
        if (useLaunchctlAsUser) {
            argv[ac++] = (char *)"launchctl";
            argv[ac++] = (char *)"asuser";
            argv[ac++] = uidStr;
            argv[ac++] = (char *)"/usr/sbin/sysadminctl";
        } else {
            argv[ac++] = (char *)"sysadminctl";
        }
        argv[ac++] = (char *)"-screenLock";
        argv[ac++] = (char *)modeArg;
        if (isSeconds) argv[ac++] = (char *)"seconds";
        argv[ac++] = (char *)"-password";
        argv[ac++] = (char *)"-";
        argv[ac] = NULL;
        execv(useLaunchctlAsUser ? "/bin/launchctl" : "/usr/sbin/sysadminctl", argv);
        _exit(127);
    }

    int fl = fcntl(masterFd, F_GETFL, 0);
    if (fl >= 0) fcntl(masterFd, F_SETFL, fl | O_NONBLOCK);

    char outBuf[1024];
    size_t outLen = 0;
    BOOL sentPw = NO;
    NSTimeInterval startTs = [NSDate timeIntervalSinceReferenceDate];
    NSTimeInterval deadline = startTs + 8.0;

    for (;;) {
        NSTimeInterval now = [NSDate timeIntervalSinceReferenceDate];
        if (now >= deadline) {
            kill(pid, SIGKILL);
            break;
        }
        struct pollfd pfd = { .fd = masterFd, .events = POLLIN | POLLHUP };
        int prc = poll(&pfd, 1, 100);
        if (prc > 0) {
            char tmp[256];
            ssize_t n = read(masterFd, tmp, sizeof(tmp));
            if (n > 0) {
                size_t copy = (size_t)n;
                if (outLen + copy >= sizeof(outBuf) - 1) copy = (sizeof(outBuf) - 1) - outLen;
                if (copy > 0) {
                    memcpy(outBuf + outLen, tmp, copy);
                    outLen += copy;
                    outBuf[outLen] = '\0';
                }
            } else if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
                break;
            }
        }
        if (!sentPw) {
            BOOL sawPrompt = (outLen > 0) &&
                (baldur_str_contains_ci(outBuf, "password") || strchr(outBuf, ':') != NULL);
            if (sawPrompt || (now - startTs) >= 0.45) {
                if (sawPrompt) usleep(30000);
                size_t plen = strlen(password);
                size_t off = 0;
                while (off < plen) {
                    ssize_t w = write(masterFd, password + off, plen - off);
                    if (w > 0) off += (size_t)w;
                    else if (w < 0 && (errno == EAGAIN || errno == EINTR)) usleep(5000);
                    else break;
                }
                const char nl = '\n';
                (void)write(masterFd, &nl, 1);
                sentPw = YES;
            }
        }
        int status = 0;
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) break;
    }

    close(masterFd);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}

    bool immAfter = false;
    BaldurNativeScreenLockState after = baldurQueryNativeScreenLockStatus(
        targetUid, useLaunchctlAsUser, &immAfter, NULL, 0);
    if (strcmp(modeArg, "off") == 0) {
        return after == kBaldurNativeScreenLockOff;
    }
    return after == kBaldurNativeScreenLockOn;
}

- (void)requestRootPowerAction:(NSString *)cmd {
    oskLog("baldur-osk: requesting root power action=%s", cmd.UTF8String);
    [cmd writeToFile:@"/tmp/baldur-power-req" atomically:YES encoding:NSUTF8StringEncoding error:nil];
}

- (BaldurTouchLockAction)updateTouchLockForEvent:(BaldurLockEvent)event {
    BaldurLockArbitrationInput in;
    memset(&in, 0, sizeof(in));
    in.touchUnlockEnabled = _unlockStore.enabled ? true : false;
    in.touchUnlockConfigured = _unlockStore.hasConfiguredUnlock ? true : false;
    in.lockOnWake = _unlockStore.lockOnWake ? true : false;
    in.touchLockPending = _lockScreen.locked;
    in.nativeSystemScreenLocked = _systemScreenLocked ||
        (event != kBaldurSessionUnlocked && baldurIsSystemScreenLocked());
    // A passwordless native transition can precede the sleep notification.
    // Keep a real challenge underneath it even when loginwindow got there first.
    if (event == kBaldurDisplaySleep && [self useButtonLock]) in.nativeSystemScreenLocked = false;
    in.nativeScreenLockImmediateOnSleep =
        (_nativeScreenLockState == kBaldurNativeScreenLockOn && _nativeScreenLockImmediate) ? true : false;
    in.justUnlocked = _lastUnlockTime > 0.0 && NSProcessInfo.processInfo.systemUptime - _lastUnlockTime < 3.0;

    if (event == kBaldurDisplaySleep && in.touchLockPending) [_lockScreen resetPendingInput];
    BaldurTouchLockAction action = baldur_touch_lock_action(&in, event);
    if (action == kBaldurTouchLockArm) [self ccTriggerLockNow];
    if (action == kBaldurTouchLockRestore) [_lockScreen restoreAfterWake];
    return action;
}

- (void)writeUserScreensaverPasswordPref:(BOOL)askForPassword {
    NSNumber *askVal = askForPassword ? @(1) : @(0);
    CFPreferencesSetValue(CFSTR("askForPassword"), (__bridge CFNumberRef)askVal,
                          CFSTR("com.apple.screensaver"), kCFPreferencesCurrentUser, kCFPreferencesCurrentHost);
    CFPreferencesSetValue(CFSTR("askForPassword"), (__bridge CFNumberRef)askVal,
                          CFSTR("com.apple.screensaver"), kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    if (!askForPassword) {
        CFPreferencesSetValue(CFSTR("idleTime"), (__bridge CFNumberRef)@(0),
                              CFSTR("com.apple.screensaver"), kCFPreferencesCurrentUser, kCFPreferencesCurrentHost);
    }
    CFPreferencesSynchronize(CFSTR("com.apple.screensaver"), kCFPreferencesCurrentUser, kCFPreferencesCurrentHost);
    CFPreferencesSynchronize(CFSTR("com.apple.screensaver"), kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
}

- (BOOL)wantsTouchLock {
    return baldur_touch_unlock_wants_native_screenlock_off(_unlockStore.enabled, _unlockStore.hasConfiguredUnlock,
                                                          _unlockStore.lockOnWake);
}

- (void)applyNativeScreenLock:(BaldurNativeScreenLockState)state immediate:(BOOL)immediate {
    BOOL changed = _nativeScreenLockState != state;
    _nativeScreenLockState = state;
    _nativeScreenLockImmediate = immediate;
    [self syncButtonLock];
    [_unlockSetup updateNativeScreenLockStatus:(state == kBaldurNativeScreenLockOn)];
    if (changed && _systemScreenLocked) [self updateLockScreenKeyboard];
}

- (void)recheckNativeScreenLockStatusWithSeq:(uint64_t)seq expectOff:(BOOL)expectOff retryAction:(NSString *)retryAction {
    if (!_screenLockQueue) _screenLockQueue = dispatch_queue_create("org.baldur.osk.screenlock", DISPATCH_QUEUE_SERIAL);
    __weak typeof(self) weakSelf = self;
    dispatch_async(_screenLockQueue, ^{
        bool imm = false;
        char tok[32];
        BaldurNativeScreenLockState st = baldurQueryNativeScreenLockStatus(getuid(), NO, &imm, tok, sizeof(tok));
        NSString *tokStr = (tok[0] != '\0') ? [NSString stringWithUTF8String:tok] : @"";
        dispatch_async(dispatch_get_main_queue(), ^{
            BaldurOskApp *s = weakSelf;
            if (!s || s->_screenLockSyncSeq != seq) return;
            [s applyNativeScreenLock:st immediate:imm];
            if (expectOff && st == kBaldurNativeScreenLockOff) {
                [[NSUserDefaults standardUserDefaults] setBool:YES forKey:@"BaldurManagedNativeScreenLockOff"];
                oskLog("baldur-osk: native screenLock confirmed OFF for Touch Unlock");
            } else if (!expectOff && st == kBaldurNativeScreenLockOn) {
                [[NSUserDefaults standardUserDefaults] setBool:NO forKey:@"BaldurManagedNativeScreenLockOff"];
                oskLog("baldur-osk: native screenLock confirmed restored ON (imm=%d tok=%s)", (int)imm, tokStr.UTF8String);
            } else if (retryAction.length > 0) {
                oskLog("baldur-osk: retrying root power action=%s (curState=%d)", retryAction.UTF8String, (int)st);
                [s requestRootPowerAction:retryAction];
            }
        });
    });
}

// Keep macOS native screenLock in sync with Touch Unlock so waking with PIN/Pattern configured
// goes straight to BaldurLockScreen instead of double-locking (macOS password -> PIN).
- (void)syncSystemScreenLockPolicy {
    if (getuid() == 0) return;
    if (!_screenLockQueue) _screenLockQueue = dispatch_queue_create("org.baldur.osk.screenlock", DISPATCH_QUEUE_SERIAL);

    BOOL wantOff = [self wantsTouchLock];
    if (!wantOff) [self syncButtonLock];
    uint64_t seq = ++_screenLockSyncSeq;
    NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
    BOOL managedOff = [ud boolForKey:@"BaldurManagedNativeScreenLockOff"];
    NSString *savedDelay = [ud stringForKey:@"BaldurSavedNativeScreenLockDelay"] ?: @"immediate";

    __weak typeof(self) weakSelf = self;
    dispatch_async(_screenLockQueue, ^{
        bool imm = false;
        char tok[32];
        BaldurNativeScreenLockState st = baldurQueryNativeScreenLockStatus(getuid(), NO, &imm, tok, sizeof(tok));
        NSString *tokStr = (tok[0] != '\0') ? [NSString stringWithUTF8String:tok] : @"immediate";
        dispatch_async(dispatch_get_main_queue(), ^{
            BaldurOskApp *s = weakSelf;
            if (!s || s->_screenLockSyncSeq != seq) return;
            [s applyNativeScreenLock:st immediate:imm];
            oskLog("baldur-osk: screenLock sync wantOff=%d curState=%d imm=%d tok=%s managedOff=%d",
                   (int)wantOff, (int)st, (int)imm, tokStr.UTF8String, (int)managedOff);

            if (wantOff) {
                [s writeUserScreensaverPasswordPref:NO];
                if (st == kBaldurNativeScreenLockOn) {
                    if (!managedOff) {
                        [[NSUserDefaults standardUserDefaults] setObject:tokStr forKey:@"BaldurSavedNativeScreenLockDelay"];
                    }
                    [s requestRootPowerAction:@"screenlock-off"];
                    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1200 * NSEC_PER_MSEC)),
                                   dispatch_get_main_queue(), ^{
                        [weakSelf recheckNativeScreenLockStatusWithSeq:seq expectOff:YES retryAction:@"screenlock-off"];
                    });
                    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2800 * NSEC_PER_MSEC)),
                                   dispatch_get_main_queue(), ^{
                        [weakSelf recheckNativeScreenLockStatusWithSeq:seq expectOff:YES retryAction:nil];
                    });
                }
            } else if (managedOff) {
                [s writeUserScreensaverPasswordPref:YES];
                NSString *restore = savedDelay;
                if (!baldur_validate_screenlock_mode_arg(restore.UTF8String, NULL) ||
                    [restore isEqualToString:@"off"]) {
                    restore = @"immediate";
                }
                [[NSUserDefaults standardUserDefaults] setBool:NO forKey:@"BaldurManagedNativeScreenLockOff"];
                if (st == kBaldurNativeScreenLockOff) {
                    NSString *cmd = [NSString stringWithFormat:@"screenlock-restore:%@", restore];
                    [s requestRootPowerAction:cmd];
                    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1400 * NSEC_PER_MSEC)),
                                   dispatch_get_main_queue(), ^{
                        [weakSelf recheckNativeScreenLockStatusWithSeq:seq expectOff:NO retryAction:nil];
                    });
                }
            }
        });
    });
}

- (void)promptDisableNativeScreenLock {
    __weak typeof(self) weakSelf = self;
    dispatch_async(dispatch_get_main_queue(), ^{
        BaldurOskApp *s = weakSelf;
        if (!s) return;
        [NSApp activateIgnoringOtherApps:YES];
        NSAlert *alert = [[NSAlert alloc] init];
        alert.messageText = @"关闭 macOS 原生息屏锁屏";
        alert.informativeText = @"启用 PIN / 手势触控解锁时，需关闭系统自带的息屏密码锁定，否则唤醒后会先要求输入系统密码。请输入当前账户的系统密码以一次性关闭：";
        NSSecureTextField *pwField = [[NSSecureTextField alloc] initWithFrame:NSMakeRect(0, 0, 260, 24)];
        pwField.placeholderString = @"macOS 登录密码";
        alert.accessoryView = pwField;
        [alert addButtonWithTitle:@"关闭系统锁屏"];
        [alert addButtonWithTitle:@"打开系统设置"];
        [alert addButtonWithTitle:@"取消"];
        alert.window.level = NSPopUpMenuWindowLevel + 4;
        [alert layout];
        [alert.window setInitialFirstResponder:pwField];

        NSModalResponse resp = [alert runModal];
        if (resp == NSAlertSecondButtonReturn) {
            NSURL *u = [NSURL URLWithString:@"x-apple.systempreferences:com.apple.Lock-Screen-Settings.extension"];
            if (u) [[NSWorkspace sharedWorkspace] openURL:u];
            return;
        }
        if (resp != NSAlertFirstButtonReturn) return;

        NSString *pw = pwField.stringValue ?: @"";
        pwField.stringValue = @"";
        if (!pw.length) return;

        if (!s->_screenLockQueue) s->_screenLockQueue = dispatch_queue_create("org.baldur.osk.screenlock", DISPATCH_QUEUE_SERIAL);
        uint64_t seq = ++s->_screenLockSyncSeq;
        dispatch_async(s->_screenLockQueue, ^{
            NSString *errMsg = nil;
            BOOL ok = NO;
            if (baldurVerifySystemPasswordSync(pw, &errMsg)) {
                char buf[256];
                if ([pw getCString:buf maxLength:sizeof(buf) encoding:NSUTF8StringEncoding]) {
                    ok = baldurRunSysadminctlScreenLockWithPassword(getuid(), NO, "off", buf);
                    baldur_secure_zero(buf, sizeof(buf));
                }
                if (!ok) errMsg = @"无法修改系统锁屏设置，请前往系统设置→锁定屏幕改为「从不」";
            }
            dispatch_async(dispatch_get_main_queue(), ^{
                BaldurOskApp *s2 = weakSelf;
                if (!s2) return;
                if (ok) {
                    [s2 writeUserScreensaverPasswordPref:NO];
                    [[NSUserDefaults standardUserDefaults] setBool:YES forKey:@"BaldurManagedNativeScreenLockOff"];
                    if (s2->_screenLockSyncSeq == seq) {
                        [s2 applyNativeScreenLock:kBaldurNativeScreenLockOff immediate:NO];
                    }
                    [s2 showRotationHud:@"已关闭系统原生息屏锁屏"
                               subtitle:@"唤醒后将直接进入 PIN / 手势触控解锁"
                                 symbol:@"lock.shield.fill"];
                } else {
                    [s2 showRotationHud:@"关闭系统锁屏失败"
                               subtitle:(errMsg ?: @"系统密码不正确")
                                 symbol:@"exclamationmark.triangle.fill"];
                }
            });
        });
    });
}

- (void)wakeDisplayIfAsleep {
    if (_displayAsleep || CGDisplayIsAsleep(baldurBuiltinDisplay())) {
        oskLog("baldur-osk: short power press while display asleep -> caffeinate -u -t 1");
        [self runDisplayTool:@"/usr/bin/caffeinate" arguments:@[ @"-u", @"-t", @"1" ]];
    }
}

// -----------------------------------------------------------------------------
// Trackpad & Gesture Preferences Sync (macOS global defaults + Virtual Trackpad)
// -----------------------------------------------------------------------------
- (void)syncTrackpadPrefsToSystem {
    CFPreferencesSetValue(CFSTR("com.apple.trackpad.scaling"),
                          (__bridge CFNumberRef)@(_trackingSpeed),
                          kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesCurrentHost);
    CFPreferencesSetValue(CFSTR("com.apple.trackpad.scrolling"),
                          (__bridge CFNumberRef)@(_scrollSpeed),
                          kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesCurrentHost);
    CFPreferencesSetValue(CFSTR("com.apple.swipescrolldirection"),
                          _naturalScroll ? kCFBooleanTrue : kCFBooleanFalse,
                          kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesCurrentHost);
    CFPreferencesSynchronize(kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesCurrentHost);

    CFPreferencesSetAppValue(CFSTR("Clicking"), _tapToClick ? kCFBooleanTrue : kCFBooleanFalse,
                             CFSTR("com.apple.AppleMultitouchTrackpad"));
    CFPreferencesSetAppValue(CFSTR("TrackpadRightClick"), _twoFingerRightClick ? kCFBooleanTrue : kCFBooleanFalse,
                             CFSTR("com.apple.AppleMultitouchTrackpad"));
    CFPreferencesSetAppValue(CFSTR("Dragging"), _tapDrag ? kCFBooleanTrue : kCFBooleanFalse,
                             CFSTR("com.apple.AppleMultitouchTrackpad"));
    CFPreferencesAppSynchronize(CFSTR("com.apple.AppleMultitouchTrackpad"));

    NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
    [ud setDouble:_trackingSpeed forKey:@"BaldurTrackpadSpeed"];
    [ud setDouble:_scrollSpeed forKey:@"BaldurTrackpadScrollSpeed"];
    [ud setBool:_naturalScroll forKey:@"BaldurNaturalScroll"];
    [ud setBool:_tapToClick forKey:@"BaldurTapToClick"];
    [ud setBool:_twoFingerRightClick forKey:@"BaldurTwoFingerRight"];
    [ud setBool:_tapDrag forKey:@"BaldurTapDrag"];

    _trackpadOverlay.trackingGain = _trackingSpeed;
    _trackpadOverlay.scrollGain = _scrollSpeed;
    _trackpadOverlay.naturalScroll = _naturalScroll;
    _trackpadOverlay.tapToClick = _tapToClick;
    _trackpadOverlay.twoFingerRightClick = _twoFingerRightClick;
    _trackpadOverlay.tapDrag = _tapDrag;
    [_trackpadOverlay syncSettings];
}

// -----------------------------------------------------------------------------
// BaldurControlCenterDelegate Implementation
// -----------------------------------------------------------------------------
- (void)ccSelectDirectTouch:(BOOL)directTouch {
    _trackpadMode = !directTouch;
    [[NSUserDefaults standardUserDefaults] setBool:_trackpadMode forKey:@"BaldurTrackpadMode"];
    if (_trackpadMode) [_trackpadOverlay show];
    else [_trackpadOverlay hide];
    [self updateStatusBarIcon];
    [self refreshControlCenter];
    [self showRotationHud:(_trackpadMode ? @"已切换至虚拟触控板" : @"已切换至直触模式")
                 subtitle:(_trackpadMode ? @"单指移动指针 · 双指滚动与右键" : @"原生多点直触已启用")
                   symbol:(_trackpadMode ? @"rectangle.and.hand.point.up.left.filled" : @"hand.point.up.left.fill")];
}

- (void)ccToggleKeyboardManual {
    [_controlCenter hide];
    if (_visible) {
        [self userDismissKeyboard];
    } else {
        [_focusController manualShow];
    }
}

- (void)ccToggleKeyboardDockMode {
    [self toggleDockMode:nil];
    [self refreshControlCenter];
}

- (void)ccToggleAutoPopup {
    _autoPopupEnabled = !_autoPopupEnabled;
    [[NSUserDefaults standardUserDefaults] setBool:_autoPopupEnabled forKey:@"BaldurOskAutoPopup"];
    [self refreshFocusPolicy];
    [self refreshControlCenter];
    [_oskSettings refreshState];
}

- (void)ccOpenOskSettings {
    if (getuid() == 0 || _lockScreen.locked || _systemScreenLocked) return;
    [_controlCenter hide];
    [_oskSettings show];
}

- (void)ccToggleHideOskOnExternalKbd {
    _hideOskOnExternalKbd = !_hideOskOnExternalKbd;
    [[NSUserDefaults standardUserDefaults] setBool:_hideOskOnExternalKbd forKey:@"BaldurHideOskOnExtKbd"];
    [self applyExternalKeyboardPolicy:NO];
    [self refreshControlCenter];
    [_oskSettings refreshState];
}

- (void)ccToggleUnlockEnabled {
    if (!_unlockStore.hasConfiguredUnlock) {
        [self ccOpenUnlockSetup];
        return;
    }
    _unlockStore.enabled = !_unlockStore.enabled;
    [_unlockStore save];
    [self syncSystemScreenLockPolicy];
    [self refreshControlCenter];
}

- (void)ccTriggerLockNow {
    [_controlCenter hide];
    [_unlockSetup close];
    [_oskSettings close];
    if (_visible) [self hideKeyboard];
    if (_pillPanel.isVisible) {
        _pillGlass.state = NSVisualEffectStateInactive;
        [_pillPanel orderOut:nil];
    }
    if (_trackpadOverlay.visible) [_trackpadOverlay hide];
    [_lockScreen lockNow];
}

- (void)ccOpenUnlockSetup {
    [_controlCenter hide];
    [_unlockSetup show];
}

- (void)ccSetTrackingSpeed:(double)speed {
    _trackingSpeed = MAX(0.40, MIN(2.20, speed));
    [self syncTrackpadPrefsToSystem];
}

- (void)ccSetScrollSpeed:(double)speed {
    _scrollSpeed = MAX(0.30, MIN(2.00, speed));
    [self syncTrackpadPrefsToSystem];
}

- (void)ccToggleNaturalScroll {
    _naturalScroll = !_naturalScroll;
    [self syncTrackpadPrefsToSystem];
    [self refreshControlCenter];
}

- (void)ccToggleTapToClick {
    _tapToClick = !_tapToClick;
    [self syncTrackpadPrefsToSystem];
    [self refreshControlCenter];
}

- (void)ccToggleTwoFingerRightClick {
    _twoFingerRightClick = !_twoFingerRightClick;
    [self syncTrackpadPrefsToSystem];
    [self refreshControlCenter];
}

- (void)ccToggleTapDrag {
    _tapDrag = !_tapDrag;
    [self syncTrackpadPrefsToSystem];
    [self refreshControlCenter];
}

- (void)ccSetRotationLocked:(BOOL)locked {
    if (_rotLocked == locked) return;
    [self writeRotationLockedPref:locked];
    if (locked) {
        [self showRotationHud:@"方向已锁定"
                     subtitle:@"重力感应自动旋屏已暂停"
                       symbol:@"lock.rotation"];
    } else {
        [self showRotationHud:@"自动旋转已开启"
                     subtitle:(_dynamicVolumeKeys ? @"自动旋转开启，触控与音量已对齐" : @"6 轴 IMU 四向自动旋屏已恢复")
                       symbol:@"rectangle.landscape.rotate"];
    }
}

- (void)ccRotateToDeg:(int)deg {
    [_controlCenter hide];
    [self performRotationToDeg:deg];
}

- (void)ccToggleDynamicVolumeKeys {
    _dynamicVolumeKeys = !_dynamicVolumeKeys;
    [[NSUserDefaults standardUserDefaults] setBool:_dynamicVolumeKeys forKey:@"BaldurDynamicVolumeKeysV2"];
    [self syncDynamicVolumeKeys];
    [self refreshControlCenter];
    [self showRotationHud:(_dynamicVolumeKeys ? @"动态音量键已开启" : @"动态音量键已关闭")
                 subtitle:(_dynamicVolumeKeys ? @"Vol+ / Vol- 将随屏幕方向自动对齐" : @"音量键保持硬件原始方向")
                   symbol:@"speaker.wave.2.fill"];
}

- (void)ccToggleRotationFadeAnim {
    _rotationFadeAnim = !_rotationFadeAnim;
    [[NSUserDefaults standardUserDefaults] setBool:_rotationFadeAnim forKey:@"BaldurRotationFadeAnim"];
    [self refreshControlCenter];
}

- (void)ccSelectRefreshRateHz:(int)hz {
    if (hz < 30 || hz > 240) return;
    _targetRefreshHz = hz;
    [[NSUserDefaults standardUserDefaults] setInteger:hz forKey:@"BaldurRefreshHzV1"];
    _applyingDisplayMode = YES;
    BOOL ok = baldurApplyRefreshRateHz(hz, _targetScalePct);
    __weak typeof(self) weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(300 * NSEC_PER_MSEC)),
                   dispatch_get_main_queue(), ^{
        BaldurOskApp *s = weakSelf;
        if (!s) return;
        s->_applyingDisplayMode = NO;
        [s->_controlCenter reposition];
        [s refreshControlCenter];
        if (ok) {
            [s showRotationHud:[NSString stringWithFormat:@"刷新率已切换至 %d Hz", hz]
                      subtitle:@"显示刷新率与系统设置已同步"
                        symbol:@"display"];
        }
    });
}

- (void)ccSelectScalePercent:(int)pct {
    if (pct < 100 || pct > 250) return;
    _targetScalePct = pct;
    [[NSUserDefaults standardUserDefaults] setInteger:pct forKey:@"BaldurScalePercentV2"];
    _applyingDisplayMode = YES;
    baldurApplyDisplayScaleAndRate(pct, (double)_targetRefreshHz);
    __weak typeof(self) weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(400 * NSEC_PER_MSEC)),
                   dispatch_get_main_queue(), ^{
        BaldurOskApp *s = weakSelf;
        if (!s) return;
        s->_applyingDisplayMode = NO;
        [s positionPanels];
        [s refreshControlCenter];
    });
}

- (void)ccSelectBypassLimitPct:(int)pct {
    if (pct != 0 && (pct < 55 || pct > 100)) return;
    BOOL ok = baldurApplyBypassChargeLimit(pct);
    if (ok) {
        [[NSUserDefaults standardUserDefaults] setInteger:pct forKey:@"BaldurBypassLimitPctV1"];
        [self refreshControlCenter];
        if (pct == 0) {
            [self showRotationHud:@"旁路供电已关闭"
                         subtitle:@"恢复正常充电至 100%"
                           symbol:@"battery.100.bolt"];
        } else {
            [self showRotationHud:[NSString stringWithFormat:@"旁路供电上限已设为 %d%%", pct]
                         subtitle:@"达到上限后自动切换为适配器直供"
                           symbol:@"bolt.shield.fill"];
        }
        __weak typeof(self) weakSelf = self;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1600 * NSEC_PER_MSEC)),
                       dispatch_get_main_queue(), ^{
            BaldurOskApp *s = weakSelf;
            if (s) [s refreshControlCenter];
        });
    } else {
        [self showRotationHud:@"旁路供电设置失败"
                     subtitle:@"请确认已升级至 v0.2.9 及以上内核"
                       symbol:@"exclamationmark.triangle.fill"];
    }
}

static OSStatus baldurSendLoginWindowRestartEvent(void) {
    const char *bundleId = "com.apple.loginwindow";
    AEAddressDesc targetDesc;
    OSStatus err = AECreateDesc(typeApplicationBundleID, bundleId, (Size)strlen(bundleId), &targetDesc);
    if (err != noErr) return err;
    AppleEvent event;
    err = AECreateAppleEvent(kCoreEventClass, kAERestart, &targetDesc, kAutoGenerateReturnID, kAnyTransactionID, &event);
    AEDisposeDesc(&targetDesc);
    if (err != noErr) return err;
    err = AESendMessage(&event, NULL, kAENoReply | kAECanInteract, 1000);
    AEDisposeDesc(&event);
    return err;
}

- (void)triggerGuaranteedDirectReboot {
    OSStatus aeErr = baldurSendLoginWindowRestartEvent();
    oskLog("baldur-osk: direct reboot requested (loginwindow kAERestart rc=%d)", (int)aeErr);
    // Guarantee reboot via uid=0 firstboot root helper (/tmp/baldur-reboot-now -> /bin/sync && /sbin/reboot)
    // if loginwindow does not complete restart (1.5s grace on AE ok, 0.35s on AE error/TCC block).
    int64_t delayMs = (aeErr == noErr) ? 1500 : 350;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delayMs * NSEC_PER_MSEC),
                   dispatch_get_main_queue(), ^{
        oskLog("baldur-osk: firing root reboot fallback (/tmp/baldur-reboot-now)");
        [@"reboot-now\n" writeToFile:@"/tmp/baldur-reboot-now" atomically:YES encoding:NSUTF8StringEncoding error:nil];
        [@"reboot-now\n" writeToFile:@"/tmp/baldur-power-req" atomically:YES encoding:NSUTF8StringEncoding error:nil];
    });
}

static BOOL baldurRestartMenuEnabled(void) {
    io_service_t disk = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NativeRamBlock"));
    if (!disk) return NO;
    CFTypeRef state = IORegistryEntryCreateCFProperty(disk, CFSTR("baldur-restart-menu"), kCFAllocatorDefault, 0);
    IOObjectRelease(disk);
    BOOL enabled = state && CFEqual(state, CFSTR("enabled"));
    if (state) CFRelease(state);
    return enabled;
}

- (void)ccRequestRestartToAndroid {
    [_controlCenter hide];
    // Defer modal alert to next main-queue turn so touch/mouse event handling & popover teardown finish cleanly.
    __weak typeof(self) weakSelf = self;
    dispatch_async(dispatch_get_main_queue(), ^{
        BaldurOskApp *s = weakSelf;
        if (!s) return;
        [NSApp activateIgnoringOtherApps:YES];
        NSAlert *alert = [[NSAlert alloc] init];
        alert.messageText = @"重启到安卓系统？";
        alert.informativeText = @"将立即重启并进入安卓系统（槽位 A）。请先保存当前工作。";
        [alert addButtonWithTitle:@"立即重启"];
        [alert addButtonWithTitle:@"取消"];
        alert.alertStyle = NSAlertStyleWarning;
        [alert layout];
        alert.window.level = NSPopUpMenuWindowLevel + 4;
        if ([alert runModal] == NSAlertFirstButtonReturn) {
            [s showRotationHud:@"正在重启到安卓…"
                      subtitle:@"正在切换到安卓系统（槽位 A）"
                        symbol:@"arrow.triangle.2.circlepath.circle"];
            if (baldurRestartMenuEnabled()) {
                [s requestRootPowerAction:@"force-slot-a-reboot"];
            } else {
                [s triggerGuaranteedDirectReboot];
            }
        }
    });
}

// -----------------------------------------------------------------------------
// External Keyboard Auto-Hide Policy
// -----------------------------------------------------------------------------
- (BOOL)shouldSuppressAutoOskForExternalKeyboard {
    if (getuid() == 0 || _systemScreenLocked) return NO;
    return _hideOskOnExternalKbd && _extKbdMonitor.externalKeyboardConnected;
}

- (BOOL)isSystemScreenLocked {
    return _systemScreenLocked;
}

- (BOOL)sendHidMods:(uint8_t)mods key:(uint8_t)usage {
    if (!_hid || !_hid.connected) return NO;
    [_hid sendMods:mods key:usage];
    return YES;
}

- (BOOL)autoPopupEnabled {
    return _autoPopupEnabled;
}

- (void)toggleAutoPopupFromKeyboard {
    [self ccToggleAutoPopup];
}

- (void)handleSystemScreenLockChanged:(BOOL)locked source:(const char *)src {
    if (locked == _systemScreenLocked) {
        if (locked) [self updateLockScreenKeyboard];
        return;
    }
    _systemScreenLocked = locked;
    oskLog("baldur-osk: systemScreenLocked=%d source=%s", (int)locked, src ? src : "?");
    if (locked) {
        // Keep any armed touch lock behind the native UI. Display sleep alone
        // can trigger this notification even when no password will be required.
        [_lockScreen resetPendingInput];
        if (_trackpadOverlay.visible) [_trackpadOverlay hide];
        [_controlCenter hide];
        [_unlockSetup close];
        [_oskSettings close];
    }
    [self updateLockScreenKeyboard];
    if (locked && _nativeKeyboardMode == kBaldurNativeKeyboardHidden)
        oskLog("baldur-osk: touch lock pending, native keyboard hidden");
}

- (void)updateLockScreenKeyboard {
    if (_systemScreenLocked) {
        BaldurNativeKeyboardMode mode = baldur_native_keyboard_mode(
            _lockScreen.locked, _nativeScreenLockState, !_screenOff && !_displayAsleep,
            NSProcessInfo.processInfo.systemUptime, &_nativeLockAwakeSince);
        if (mode == kBaldurNativeKeyboardHidden) {
            _nativeKeyboardMode = mode;
            if (_visible || baldurKeysShown() || _pillPanel.isVisible) [self hideKeyboard];
            [self refreshFocusPolicy];
            return;
        }
        if (mode == _nativeKeyboardMode) {
            if (mode == kBaldurNativeKeyboardAuto && !_visible && !_screenOff && !_displayAsleep) [self showKeyboard];
            return;
        }
        _nativeKeyboardMode = mode;
        // Fresh lock-screen panels. In automatic mode show keys even if an external USB
        // keyboard was attached before sleep (never strand user at an un-typeable password screen!)
        baldurKeysRecreatePanel();
        [self buildPanels];
        _pillPanel.level = (NSWindowLevel)(CGShieldingWindowLevel() + 1);
        _visible = (mode == kBaldurNativeKeyboardAuto) && !_screenOff && !_displayAsleep;
        [self positionPanels];
        if (_visible) [self showKeyboard];
        [self refreshControlCenter];
    } else {
        _nativeLockAwakeSince = 0;
        _nativeKeyboardMode = kBaldurNativeKeyboardHidden;
        if (!_lockScreen.locked) _lastUnlockTime = NSProcessInfo.processInfo.systemUptime;
        [self updateTouchLockForEvent:kBaldurSessionUnlocked];
        baldurKeysRecreatePanel();
        [self buildPanels];
        _visible = NO;
        [self positionPanels];
        if (_trackpadMode && !_lockScreen.locked) [_trackpadOverlay show];
        [_extKbdMonitor scheduleRescan];
        [self applyExternalKeyboardPolicy:NO];
    }
    [self refreshFocusPolicy];
}

- (void)onDistScreenIsLocked:(NSNotification *)n {
    (void)n;
    [self handleSystemScreenLockChanged:YES source:"dist_screenIsLocked"];
}

- (void)onDistScreenIsUnlocked:(NSNotification *)n {
    (void)n;
    [self handleSystemScreenLockChanged:NO source:"dist_screenIsUnlocked"];
}

- (void)applyExternalKeyboardPolicy:(BOOL)showHud {
    if (getuid() == 0) return;
    [self refreshFocusPolicy];
    if ([self shouldSuppressAutoOskForExternalKeyboard]) {
        if (_pillPanel.isVisible) {
            _pillGlass.state = NSVisualEffectStateInactive;
            [_pillPanel orderOut:nil];
        }
        if (showHud) {
            NSString *kname = _extKbdMonitor.externalKeyboardName ?: @"外接物理键盘";
            [self showRotationHud:@"外接键盘已连接"
                         subtitle:[NSString stringWithFormat:@"%@ · 虚拟键盘已自动隐藏", kname]
                           symbol:@"keyboard"];
        }
    } else {
        if (!_visible && !_displayAsleep && !_screenOff && ![self touchLockOwnsScreen]) {
            _pillGlass.state = NSVisualEffectStateActive;
            [_pillPanel orderFrontRegardless];
        }
    }
    [self refreshControlCenter];
}

// -----------------------------------------------------------------------------
// Accessibility text focus and lock state fallback
// -----------------------------------------------------------------------------
- (BaldurOskFocusPolicy)focusPolicy {
    return (BaldurOskFocusPolicy){
        .displayAsleep = _screenOff || _displayAsleep,
        .systemLocked = _systemScreenLocked,
        .touchLocked = _lockScreen.locked,
        .autoEnabled = _autoPopupEnabled,
        .externalKeyboard = [self shouldSuppressAutoOskForExternalKeyboard],
        .secureInput = baldurIsSecureEventInputEnabled(),
        .visible = _visible,
    };
}

- (void)refreshFocusPolicy {
    [_focusController updatePolicy:[self focusPolicy]];
}

- (void)updateTextFocusOwner {
    [self refreshFocusPolicy];
    [_focusController updateOwnerPID:NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier];
}

- (void)pollTextFocus {
    if (getuid() == 0 || _screenOff || _displayAsleep) return;

    // Distributed notifications usually lead. The timer also covers delayed notifications.
    BOOL sysLocked = baldurIsSystemScreenLocked();
    [self handleSystemScreenLockChanged:sysLocked source:"cg_session_poll"];
    [_focusController tick];
    [_focusController updateOwnerPID:NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier];
}

// Keep the real touch window out of the desktop's zoom animation. The
// dedicated space normally sits below loginwindow (300). Only a confirmed
// passwordless physical wake can put it above the native wallpaper, still
// below notifications and the OSK (400). Never move a third-party window.
static BOOL baldurTouchWakeSpace(BaldurLockWindow *window, BOOL front) {
    typedef int (*ConnectionFn)(void);
    typedef int (*CreateFn)(int, int, int);
    typedef int (*LevelFn)(int, int, int);
    typedef void (*ShowFn)(int, CFArrayRef);
    typedef void (*AttachFn)(int, int, CFArrayRef, int);
    static int cid, space;
    static LevelFn level;
    static AttachFn attach;
    if (!window) return !space || level(cid, space, 299) == 0;
    if (window.windowNumber <= 0) return NO;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *sl = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
        if (!sl) return;
        ConnectionFn connection = (ConnectionFn)dlsym(sl, "SLSMainConnectionID");
        CreateFn create = (CreateFn)dlsym(sl, "SLSSpaceCreate");
        level = (LevelFn)dlsym(sl, "SLSSpaceSetAbsoluteLevel");
        ShowFn show = (ShowFn)dlsym(sl, "SLSShowSpaces");
        attach = (AttachFn)dlsym(sl, "SLSSpaceAddWindowsAndRemoveFromSpaces");
        if (!connection || !create || !level || !show || !attach) return;
        cid = connection();
        int created = cid ? create(cid, 1, 0) : 0;
        if (!created || level(cid, created, 299) != 0) return;
        show(cid, (__bridge CFArrayRef)@[ @(created) ]);
        space = created;
    });
    if (!space || level(cid, space, front ? 301 : 299) != 0) return NO;
    attach(cid, space, (__bridge CFArrayRef)@[ @(window.windowNumber) ], 7);
    return YES;
}

- (BOOL)readPowerDowns:(uint32_t *)value {
    if (!_buttonsSvc) return NO;
    NSString *diag = CFBridgingRelease(IORegistryEntryCreateCFProperty(
        _buttonsSvc, CFSTR("baldur-buttons-live"), kCFAllocatorDefault, 0));
    unsigned count;
    if (![diag isKindOfClass:NSString.class] ||
        sscanf(diag.UTF8String, "edges=%*u (pwr=%u", &count) != 1) return NO;
    *value = count;
    return YES;
}

- (void)endDirectWake {
    ++_directWakeSequence;
    _directWakeArmed = NO;
    if (_directWakeInFront && baldurTouchWakeSpace(nil, NO)) {
        _directWakeInFront = NO;
        oskLog("baldur-osk: touch window back below native lock");
    }
}

- (void)prepareDirectWake {
    [self endDirectWake];
    if (!_screenLockQueue || ![self wantsTouchLock]) return;
    BaldurLockWindow *window = [_lockScreen pendingTouchWindow];
    BOOL sampled = window && [self readPowerDowns:&_sleepPowerDowns];
    // Registration, keyboard and direct wake must agree on the latest policy.
    uint64_t sequence = _directWakeSequence, policy = _screenLockSyncSeq;
    __weak typeof(self) weakSelf = self;
    __weak BaldurLockWindow *original = window;
    dispatch_async(_screenLockQueue, ^{
        bool immediate = false;
        BaldurNativeScreenLockState state = baldurQueryNativeScreenLockStatus(getuid(), NO, &immediate, NULL, 0);
        dispatch_async(dispatch_get_main_queue(), ^{
            BaldurOskApp *s = weakSelf;
            if (!s || s->_sessionInactive || policy != s->_screenLockSyncSeq) return;
            [s applyNativeScreenLock:state immediate:immediate];
            if (sequence != s->_directWakeSequence || !s->_displayAsleep) return;
            s->_directWakeArmed = sampled && state == kBaldurNativeScreenLockOff && original &&
                [s->_lockScreen pendingTouchWindow] == original;
        });
    });
}

- (void)presentTouchWindowForPowerWake {
    if (!_directWakeArmed) return;
    _directWakeArmed = NO;
    uint32_t current;
    BaldurLockWindow *window = [_lockScreen pendingTouchWindow];
    if (![self readPowerDowns:&current] || !baldur_direct_touch_wake(
            true, _sleepPowerDowns, current, _displayAsleep && CGDisplayIsAsleep(baldurBuiltinDisplay()),
            window != nil, _systemScreenLocked, _nativeScreenLockState)) return;
    NSDictionary *session = CFBridgingRelease(CGSessionCopyCurrentDictionary());
    if (![session[@"CGSSessionScreenIsLocked"] boolValue] ||
        ![session[(__bridge NSString *)kCGSessionOnConsoleKey] boolValue] ||
        [session[(__bridge NSString *)kCGSessionUserIDKey] unsignedIntValue] != getuid() ||
        NSScreen.screens.count != 1 || !CGDisplayIsBuiltin(CGMainDisplayID())) return;
    if (!baldurTouchWakeSpace(window, YES)) return;
    _directWakeInFront = YES;
    oskLog("baldur-osk: direct power wake, present existing touch window");
    // The window is already visible. This deadline only restores the space's
    // priority, so neither input nor drawing waits for the native animation.
    uint64_t sequence = ++_directWakeSequence;
    __weak typeof(self) weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 800 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        BaldurOskApp *s = weakSelf;
        if (s && s->_directWakeSequence == sequence) [s endDirectWake];
    });
}

// -----------------------------------------------------------------------------
// Power Button (volume keys and their indicator are left to macOS)
// -----------------------------------------------------------------------------
- (void)cancelLockFrame {
    [_lockDisplayLink invalidate];
    _lockDisplayLink = nil;
}

- (BOOL)useButtonLock {
    return !_sessionInactive && _nativeScreenLockState == kBaldurNativeScreenLockOff &&
        NSScreen.screens.count == 1 && CGDisplayIsBuiltin(CGMainDisplayID()) &&
        [self wantsTouchLock];
}

- (void)syncButtonLock {
    if (!_buttonsSvc || getuid() == 0) return;
    BOOL active = [self useButtonLock];
    if (!active) [self cancelLockFrame];
    IOReturn rc = IORegistryEntrySetCFProperty(_buttonsSvc, CFSTR("baldur-screen-lock"),
                                              (__bridge CFNumberRef)@(active ? 1 : 0));
    if (rc != kIOReturnSuccess) oskLog("baldur-osk: screen lock registration failed (%#x)", rc);
}

- (BOOL)readScreenSample:(BaldurScreenSample *)sample {
    NSData *data = CFBridgingRelease(IORegistryEntryCreateCFProperty(
        _buttonsSvc, CFSTR("baldur-screen-sample"), kCFAllocatorDefault, 0));
    if (![data isKindOfClass:NSData.class] || data.length != sizeof(*sample)) return NO;
    [data getBytes:sample length:sizeof(*sample)];
    return YES;
}

- (void)acknowledgeLock:(uint32_t)serial {
    [self cancelLockFrame];
    IORegistryEntrySetCFProperty(_buttonsSvc, CFSTR("baldur-screen-ready"), (__bridge CFNumberRef)@(serial));
}

- (void)lockFrame:(CADisplayLink *)link {
    if (link != _lockDisplayLink) return;
    BaldurLockWindow *window = _drawingLock;
    if (!window || window != _lockScreen.challengeWindow || _drawingSerial != _powerKey.offSerial ||
        _displayAsleep || _sessionInactive) { [self cancelLockFrame]; return; }
    // The first callback can describe the frame preceding the flush.
    if (!_lockTarget) _lockTarget = link.targetTimestamp;
    if (link.timestamp < _lockTarget || !window.isVisible || !window.opaque || window.alphaValue != 1 ||
        !window.screen || !NSEqualRects(window.frame, window.screen.frame) ||
        !(window.occlusionState & NSWindowOcclusionStateVisible)) return;
    [self acknowledgeLock:_drawingSerial];
}

- (void)prepareLockFrame:(uint32_t)serial {
    if (!serial || _displayAsleep) { [self cancelLockFrame]; return; }
    if (baldurIsSystemScreenLocked()) { [self acknowledgeLock:serial]; return; }
    BaldurLockWindow *window = _lockScreen.challengeWindow;
    if (!window || (_lockDisplayLink && _drawingLock == window && serial == _drawingSerial)) return;
    [self cancelLockFrame];
    [_lockScreen restoreAfterWake];
    [window displayIfNeeded];
    [CATransaction flush];
    _drawingLock = window;
    _drawingSerial = serial;
    _lockTarget = 0;
    _lockDisplayLink = [window displayLinkWithTarget:self selector:@selector(lockFrame:)];
    [_lockDisplayLink addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
}

- (void)pollHardwareButtons {
    if (!_buttonsSvc) {
        _buttonsSvc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("BaldurButtons"));
        if (!_buttonsSvc) return;
        [self syncDynamicVolumeKeys];
        [self syncButtonLock];
    }
    BaldurScreenSample sample;
    if (_sessionInactive || ![self readScreenSample:&sample]) return;
    BaldurPowerKeyAction action = baldur_power_key_sample(&_powerKey, sample.presses, sample.requestedOff,
                                                          _screenOff, sample.offSerial, sample.pendingOn);
    if (action == kBaldurPowerKeyLockAndWake) {
        [self endDirectWake];
        [self updateTouchLockForEvent:kBaldurDisplaySleep];
        action = kBaldurPowerKeyTurnOn;
    }
    if (action == kBaldurPowerKeyTurnOn || action == kBaldurPowerKeyWakeIfAsleep)
        [self presentTouchWindowForPowerWake];
    if (action == kBaldurPowerKeyTurnOff) {
        [self endDirectWake];
        _screenOff = YES;
        [self refreshFocusPolicy];
        if (_visible || baldurKeysShown() || _pillPanel.isVisible) [self hideKeyboard];
        [self screenTurnedOff];
    } else if (action == kBaldurPowerKeyTurnOn) {
        [self finishScreenOff];
        // A quick second press may precede display sleep. If WindowServer
        // has already woken from sleep, don't turn a banner into user activity.
        if (!_displayAsleep || CGDisplayIsAsleep(baldurBuiltinDisplay()))
            [self runDisplayTool:@"/usr/bin/caffeinate" arguments:@[ @"-u", @"-t", @"1" ]];
        [self pollTextFocus];
        if (!_displayAsleep) [self positionPanels];
    } else if (action == kBaldurPowerKeyWakeIfAsleep) {
        [self wakeDisplayIfAsleep];
    }
    [self prepareLockFrame:sample.lockRequest];
    if (_screenOff && baldur_screen_off_sleep_due(&_screenOffSleep, NSProcessInfo.processInfo.systemUptime))
        [self sleepIfIdle];
}

- (dispatch_block_t)runDisplayTool:(NSString *)path arguments:(NSArray<NSString *> *)arguments {
    // One queue, in order: the last press wins.
    static dispatch_queue_t queue;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{ queue = dispatch_queue_create("org.baldur.osk.display", DISPATCH_QUEUE_SERIAL); });
    uint32_t serial = [path isEqualToString:@"/usr/bin/pmset"] ? _powerKey.offSerial : 0;
    dispatch_block_t request = dispatch_block_create(0, ^{
        NSTask *t = [[NSTask alloc] init];
        t.executableURL = [NSURL fileURLWithPath:path];
        t.arguments = arguments;
        if (![t launchAndReturnError:nil]) { atomic_store(&self->_launchedSleep, 0); return; }
        if (serial) atomic_store(&self->_launchedSleep, serial);
        [t waitUntilExit];
        // Once the ordered wake finishes on a lit display, a later idle
        // sleep no longer belongs to the superseded display command.
        if (t.terminationStatus != 0 || (!serial && !CGDisplayIsAsleep(baldurBuiltinDisplay())))
            atomic_store(&self->_launchedSleep, 0);
    });
    dispatch_async(queue, request);
    return request;
}

- (void)cancelPendingDisplaySleep {
    // A previous caffeinate can keep pmset queued past the main-thread check.
    if (_pendingDisplaySleep) dispatch_block_cancel(_pendingDisplaySleep);
    _pendingDisplaySleep = nil;
}

- (void)screenTurnedOff {
    [self cancelPendingDisplaySleep];
    oskLog("baldur-osk: screen off by the power key");
    if (_systemScreenLocked) [self updateLockScreenKeyboard];
    if (!_screenOffActivity) {   // the timers of this background process must not be throttled while nothing is on screen
        _screenOffActivity = [[NSProcessInfo processInfo] beginActivityWithOptions:NSActivityUserInitiatedAllowingIdleSystemSleep
                                                                            reason:@"follow the power key"];
    }
    baldur_schedule_screen_off_sleep(&_screenOffSleep, NSProcessInfo.processInfo.systemUptime, kScreenOffSleepSec);
    uint64_t generation = _screenOffSleep.generation;
    BOOL lock = [self updateTouchLockForEvent:kBaldurDisplaySleep] == kBaldurTouchLockArm;
    // Give WindowServer time to present a newly armed lock before requesting display sleep.
    __weak typeof(self) weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)((lock ? 250 : 0) * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
        BaldurOskApp *s = weakSelf;
        if (!s || !baldur_display_request_current(&s->_screenOffSleep, generation,
                                                   s->_screenOff, s->_displayAsleep)) return;
        BaldurScreenSample sample;
        if (![s readScreenSample:&sample] || !sample.requestedOff || sample.offSerial != s->_powerKey.offSerial) return;
        s->_pendingDisplaySleep = [s runDisplayTool:@"/usr/bin/pmset" arguments:@[ @"displaysleepnow" ]];
    });
}

- (void)finishScreenOff {
    _screenOff = NO;
    oskLog("baldur-osk: screen on");
    [self cancelPendingDisplaySleep];
    baldur_cancel_screen_off_sleep(&_screenOffSleep);
    _lastSleepBlocker = nil;
    if (_screenOffActivity) {
        [[NSProcessInfo processInfo] endActivity:_screenOffActivity];
        _screenOffActivity = nil;
    }
}

// The name of a process that asked the system to stay awake, nil when there is none. powerd's own assertion for a lit display does
// not count: the screen is off.
- (NSString *)systemSleepBlocker {
    CFDictionaryRef byProcess = NULL;
    if (IOPMCopyAssertionsByProcess(&byProcess) != kIOReturnSuccess || !byProcess) return nil;
    NSDictionary<NSNumber *, NSArray<NSDictionary *> *> *all = CFBridgingRelease(byProcess);
    NSSet *types = [NSSet setWithObjects:@"PreventUserIdleSystemSleep", @"PreventSystemSleep", @"NoIdleSleepAssertion", nil];
    for (NSNumber *pid in all) {
        for (NSDictionary *a in all[pid]) {
            NSString *type = a[@"AssertType"];
            NSString *name = a[@"Process Name"] ?: @"?";
            if (!type || ![types containsObject:type] || [name isEqualToString:@"powerd"]) continue;
            NSNumber *level = a[@"AssertLevel"];
            if (level && level.intValue == 0) continue;
            return [NSString stringWithFormat:@"%@(%@) %@", name, pid, a[@"AssertName"] ?: type];
        }
    }
    return nil;
}

- (void)sleepIfIdle {
    static NSString *const kExtPowerBlocker = @"external-power";
    const BOOL extPower = baldurIsExternalPowerConnected();
    NSString *blocker = extPower ? nil : [self systemSleepBlocker];
    const BOOL wasExt = [_lastSleepBlocker isEqualToString:kExtPowerBlocker];
    const BaldurScreenOffSleepAction act = baldur_screen_off_sleep_action(extPower, blocker != nil, wasExt);
    const double now = NSProcessInfo.processInfo.systemUptime;
    if (act == kBaldurScreenOffDeferExternalPower) {
        if (!wasExt) oskLog("baldur-osk: staying awake with the screen off: external power connected");
        _lastSleepBlocker = kExtPowerBlocker;
        baldur_schedule_screen_off_sleep(&_screenOffSleep, now, 30.0);
        return;
    }
    if (act == kBaldurScreenOffDeferBlocker) {
        if (![blocker isEqualToString:_lastSleepBlocker]) oskLog("baldur-osk: staying awake with the screen off: %s", blocker.UTF8String);
        _lastSleepBlocker = blocker;
        baldur_schedule_screen_off_sleep(&_screenOffSleep, now, 30.0);
        return;
    }
    if (act == kBaldurScreenOffResetIdleTimer) {
        oskLog("baldur-osk: external power removed while screen off -> arming %ds idle sleep timer", (int)kScreenOffSleepSec);
        _lastSleepBlocker = nil;
        baldur_schedule_screen_off_sleep(&_screenOffSleep, now, kScreenOffSleepSec);
        return;
    }
    // Retry a refused sleep in five minutes. A successful sleep cancels this
    // retry in NSWorkspaceWillSleepNotification.
    _lastSleepBlocker = nil;
    baldur_schedule_screen_off_sleep(&_screenOffSleep, now, kScreenOffSleepSec);
    io_connect_t pm = IOPMFindPowerManagement(MACH_PORT_NULL);
    IOReturn rc = pm ? IOPMSleepSystem(pm) : kIOReturnNotFound;
    if (pm) IOServiceClose(pm);
    oskLog("baldur-osk: screen off for a while -> system sleep (%#x)", rc);
}

- (void)savePrefs {
    NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
    [ud setBool:_docked forKey:@"BaldurOskDocked"];
}

- (void)positionPanels {
    NSScreen *scr = [NSScreen mainScreen] ?: NSScreen.screens.firstObject;
    NSRect vf = scr ? scr.visibleFrame : NSMakeRect(0, 0, 952, 1520);

    CGFloat pw = 46.0, ph = 46.0;
    [_pillPanel setFrame:NSMakeRect(NSMaxX(vf) - pw - 16.0, vf.origin.y + 22.0, pw, ph) display:YES];

    if ([self touchLockOwnsScreen]) {
        _visible = NO;
        if (baldurKeysShown()) baldurKeysHide();
        _pillGlass.state = NSVisualEffectStateInactive;
        [_pillPanel orderOut:nil];
        [_lockScreen relayoutForScreenChange];
    } else if (_displayAsleep || _screenOff) {
        _visible = NO;
        if (baldurKeysShown()) baldurKeysHide();
        _pillGlass.state = NSVisualEffectStateInactive;
        [_pillPanel orderOut:nil];
    } else if (_visible) {
        if (!baldurKeysShown()) baldurKeysShow(CGPointZero, false);
        _pillGlass.state = NSVisualEffectStateInactive;
        [_pillPanel orderOut:nil];
    } else if ([self shouldSuppressAutoOskForExternalKeyboard]) {
        if (baldurKeysShown()) baldurKeysHide();
        _pillGlass.state = NSVisualEffectStateInactive;
        [_pillPanel orderOut:nil];
    } else {
        if (baldurKeysShown()) baldurKeysHide();
        _pillGlass.state = NSVisualEffectStateActive;
        [_pillPanel orderFrontRegardless];
    }

    [self raisePanelsAboveLockScreen];
    if (_trackpadOverlay.visible) [_trackpadOverlay reposition];
    [_controlCenter reposition];
}

- (void)toggleDockMode:(id)sender {
    (void)sender;
    _docked = !_docked;
    if (_docked && baldurKeysNine()) {
        baldurKeysLayout(baldurKeysChinese(), false);
    }
    baldurKeysFloat(!_docked);
    [self savePrefs];
    [self refreshControlCenter];
}

- (void)showKeyboard {
    if (_displayAsleep || _screenOff || [self touchLockOwnsScreen]) return;
    _visible = YES;
    _pillGlass.state = NSVisualEffectStateInactive;
    [_pillPanel orderOut:nil];
    baldurKeysShow(CGPointZero, false);
    [self raisePanelsAboveLockScreen];
    [self refreshControlCenter];
}

- (void)hideKeyboard {
    _visible = NO;
    baldurKeysHide();
    if (!_displayAsleep && !_screenOff && ![self touchLockOwnsScreen] &&
        ![self shouldSuppressAutoOskForExternalKeyboard]) {
        _pillGlass.state = NSVisualEffectStateActive;
        [_pillPanel orderFrontRegardless];
    } else {
        _pillGlass.state = NSVisualEffectStateInactive;
        [_pillPanel orderOut:nil];
    }
    [self raisePanelsAboveLockScreen];
    [self refreshControlCenter];
}

- (void)userDismissKeyboard {
    if (_focusController) [_focusController dismiss];
    else [self hideKeyboard];
}

- (void)onTouchKeysChanged {
    _docked = !baldurKeysFloating() && !baldurKeysNine();
    [self savePrefs];
    [self refreshControlCenter];
    [_oskSettings refreshState];
}

// The floating summon pill. The native lock screen gets a fresh one (handleSystemScreenLockChanged):
// a window moved into the space above the lock screen has no documented way back into the desktop's.
- (void)buildPanels {
    [_pillPanel orderOut:nil];
    __weak typeof(self) weakSelf = self;
    NSVisualEffectView *pillGlass = nil;
    _pillPanel = baldurMakeGlassPanel(NSMakeRect(560, 22, 46, 46), 23.0, NO, &pillGlass);
    _pillGlass = pillGlass;
    BaldurGlassPillView *pill = [[BaldurGlassPillView alloc] initWithFrame:pillGlass.bounds];
    pill.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    pill.onTap = ^{
        BaldurOskApp *s = weakSelf;
        if (!s) return;
        if (s->_focusController) [s->_focusController manualShow];
        else [s showKeyboard];
    };
    [pillGlass addSubview:pill];
}

// Lock screen: into the space above it once the windows exist in the window server. Without SkyLight's space the raised level is all
// there is (enough on the login window, not on the lock screen).
- (void)raisePanelsAboveLockScreen {
    if (_nativeKeyboardMode == kBaldurNativeKeyboardHidden) return;
    if (getuid() == 0 || !_systemScreenLocked) return;
    if (_pillPanel) {
        BOOL ok = baldurShowAboveLockScreen(@[ _pillPanel ]);
        if (!ok) oskLog("baldur-osk: no space above the lock screen (SkyLight)");
    }
}

// Suppress both the keyboard and its summon button during a passwordless transition.
- (BOOL)touchLockOwnsScreen {
    return _lockScreen.locked && (!_systemScreenLocked || _nativeKeyboardMode == kBaldurNativeKeyboardHidden);
}

- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    (void)notification;
    gBaldurOskApp = self;
    NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
    _docked = [ud boolForKey:@"BaldurOskDocked"];

    _autoPopupEnabled = ([ud objectForKey:@"BaldurOskAutoPopup"] == nil) ? YES : [ud boolForKey:@"BaldurOskAutoPopup"];
    _hideOskOnExternalKbd = ([ud objectForKey:@"BaldurHideOskOnExtKbd"] == nil) ? YES : [ud boolForKey:@"BaldurHideOskOnExtKbd"];
    // Default OFF so physical Vol+ is always Volume Up and Vol- is always Volume Down in all orientations.
    _dynamicVolumeKeys = ([ud objectForKey:@"BaldurDynamicVolumeKeysV2"] == nil) ? NO : [ud boolForKey:@"BaldurDynamicVolumeKeysV2"];
    _rotationFadeAnim = ([ud objectForKey:@"BaldurRotationFadeAnim"] == nil) ? YES : [ud boolForKey:@"BaldurRotationFadeAnim"];
    _trackpadMode = [ud boolForKey:@"BaldurTrackpadMode"];

    _trackingSpeed = ([ud objectForKey:@"BaldurTrackpadSpeed"] == nil) ? 1.10 : [ud doubleForKey:@"BaldurTrackpadSpeed"];
    _scrollSpeed   = ([ud objectForKey:@"BaldurTrackpadScrollSpeed"] == nil) ? 1.00 : [ud doubleForKey:@"BaldurTrackpadScrollSpeed"];
    _naturalScroll = ([ud objectForKey:@"BaldurNaturalScroll"] == nil) ? YES : [ud boolForKey:@"BaldurNaturalScroll"];
    _tapToClick    = ([ud objectForKey:@"BaldurTapToClick"] == nil) ? YES : [ud boolForKey:@"BaldurTapToClick"];
    _twoFingerRightClick = ([ud objectForKey:@"BaldurTwoFingerRight"] == nil) ? YES : [ud boolForKey:@"BaldurTwoFingerRight"];
    _tapDrag       = ([ud objectForKey:@"BaldurTapDrag"] == nil) ? YES : [ud boolForKey:@"BaldurTapDrag"];

    NSInteger savedPct = [ud integerForKey:@"BaldurScalePercentV2"];
    if (savedPct < 100 || savedPct > 250) {
        savedPct = 200;
        [ud setInteger:savedPct forKey:@"BaldurScalePercentV2"];
    }
    _targetScalePct = (int)savedPct;

    NSInteger savedHz = [ud integerForKey:@"BaldurRefreshHzV1"];
    if (savedHz < 30 || savedHz > 240) {
        savedHz = (NSInteger)llround(baldurCurrentRefreshRateHz());
        if (savedHz < 30 || savedHz > 240) savedHz = 165;
    }
    _targetRefreshHz = (int)savedHz;

    __weak typeof(self) weakSelf = self;
    if (getuid() != 0) {
        NSInteger savedBypass = [ud integerForKey:@"BaldurBypassLimitPctV1"];
        if (savedBypass >= 55 && savedBypass <= 100) {
            BOOL ok = baldurApplyBypassChargeLimit((int)savedBypass);
            oskLog("baldur-osk: restored bypass charge limit=%ld%% ok=%d", (long)savedBypass, (int)ok);
        }
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(800 * NSEC_PER_MSEC)),
                       dispatch_get_main_queue(), ^{
            BaldurOskApp *s = weakSelf;
            if (!s) return;
            s->_applyingDisplayMode = YES;
            baldurApplyDisplayScaleAndRate(s->_targetScalePct, (double)s->_targetRefreshHz);
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(400 * NSEC_PER_MSEC)),
                           dispatch_get_main_queue(), ^{
                BaldurOskApp *s2 = weakSelf;
                if (!s2) return;
                s2->_applyingDisplayMode = NO;
                [s2 positionPanels];
            });
        });
    }

    _hid = [[BaldurHidKbd alloc] init];
    oskLog("baldur-osk: launching pid=%d uid=%u voiceModel=%d", (int)getpid(), (unsigned)getuid(), (int)baldurVoiceModelAvailable());

    baldurKeysPrepare(^{
        BaldurOskApp *s = weakSelf;
        if (s) [s userDismissKeyboard];
    }, ^{
        BaldurOskApp *s = weakSelf;
        if (s) [s onTouchKeysChanged];
    });
    _docked = !baldurKeysFloating() && !baldurKeysNine();

    [self buildPanels];
    [_hid start];

    // Fast, minimal LoginWindow (uid=0) path: show TouchKeys English OSK above LoginWindow immediately!
    if (getuid() == 0) {
        _visible = YES;
        [self positionPanels];
        [self showKeyboard];
        [[NSNotificationCenter defaultCenter] addObserverForName:NSApplicationDidChangeScreenParametersNotification
                                                          object:nil
                                                           queue:[NSOperationQueue mainQueue]
                                                      usingBlock:^(NSNotification *n) {
            (void)n;
            [weakSelf positionPanels];
        }];
        oskLog("baldur-osk: LoginWindow uid=0 ready (TouchKeys)");
        return;
    }

    _focusController = [[BaldurOskFocusController alloc] initWithActionHandler:^(BaldurOskAction action) {
        BaldurOskApp *s = weakSelf;
        if (action == kBaldurOskShow) [s showKeyboard];
        else if (action == kBaldurOskHide) [s hideKeyboard];
    }];
    _focusController.policyProvider = ^BaldurOskFocusPolicy{
        BaldurOskApp *s = weakSelf;
        return s ? [s focusPolicy] : (BaldurOskFocusPolicy){0};
    };
    _focusController.onTrustChanged = ^(BOOL trusted) {
        oskLog("baldur-osk: AXIsProcessTrusted=%d", (int)trusted);
    };

    _nativeScreenLockState = kBaldurNativeScreenLockUnknown;
    _unlockStore = [[BaldurUnlockStore alloc] init];
    _lockScreen = [[BaldurLockScreenController alloc] initWithStore:_unlockStore];
    _lockScreen.onLockStateChanged = ^(BOOL locked) {
        BaldurOskApp *s = weakSelf;
        if (!s) return;
        [s endDirectWake];
        if (locked && [s useButtonLock])
            baldurTouchWakeSpace([s->_lockScreen pendingTouchWindow], NO);
        if (!locked) s->_lastUnlockTime = NSProcessInfo.processInfo.systemUptime;
        if (!locked && s->_lockDisplayLink) [s acknowledgeLock:s->_drawingSerial];
        if (!locked && !s->_systemScreenLocked) {
            atomic_store(&s->_launchedSleep, 0);
            [s positionPanels];
            if (s->_trackpadMode) [s->_trackpadOverlay show];
        }
        [s refreshFocusPolicy];
    };
    _unlockSetup = [[BaldurUnlockSetupController alloc] initWithStore:_unlockStore];
    _unlockSetup.onConfigChanged = ^{
        BaldurOskApp *s = weakSelf;
        if (!s) return;
        [s syncSystemScreenLockPolicy];
        [s refreshControlCenter];
    };
    _unlockSetup.onTestLockRequested = ^{ [weakSelf ccTriggerLockNow]; };
    _unlockSetup.onDisableNativeScreenLockRequested = ^{ [weakSelf promptDisableNativeScreenLock]; };
    [self syncSystemScreenLockPolicy];

    _oskSettings = [[BaldurOskSettingsController alloc] init];
    _oskSettings.queryAutoPopup = ^BOOL {
        BaldurOskApp *s = weakSelf;
        return s ? s->_autoPopupEnabled : YES;
    };
    _oskSettings.onSetAutoPopup = ^(BOOL enabled) {
        BaldurOskApp *s = weakSelf;
        if (!s || s->_autoPopupEnabled == enabled) return;
        [s ccToggleAutoPopup];
    };
    _oskSettings.queryHideOnExternalKbd = ^BOOL {
        BaldurOskApp *s = weakSelf;
        return s ? s->_hideOskOnExternalKbd : YES;
    };
    _oskSettings.onSetHideOnExternalKbd = ^(BOOL enabled) {
        BaldurOskApp *s = weakSelf;
        if (!s || s->_hideOskOnExternalKbd == enabled) return;
        [s ccToggleHideOskOnExternalKbd];
    };
    _oskSettings.onLayoutOrModeChanged = ^{
        BaldurOskApp *s = weakSelf;
        if (!s) return;
        s->_docked = !baldurKeysFloating() && !baldurKeysNine();
        [s savePrefs];
        [s refreshControlCenter];
    };
    _oskSettings.onShowKeyboardTest = ^{
        BaldurOskApp *s = weakSelf;
        if (!s) return;
        if (s->_focusController) [s->_focusController manualShow];
        else [s showKeyboard];
    };
    _oskSettings.onRequestGrantMicTcc = ^{
        BaldurOskApp *s = weakSelf;
        if (s) [s requestRootPowerAction:@"grant-mic-tcc"];
    };

    _trackpadOverlay = [[BaldurTrackpadOverlayController alloc] init];
    _trackpadOverlay.onClosed = ^{
        BaldurOskApp *s = weakSelf;
        if (!s) return;
        s->_trackpadMode = NO;
        [[NSUserDefaults standardUserDefaults] setBool:NO forKey:@"BaldurTrackpadMode"];
        [s updateStatusBarIcon];
        [s refreshControlCenter];
    };

    _controlCenter = [[BaldurControlCenterController alloc] init];
    _controlCenter.delegate = self;

    _rotLocked = [self readRotationLockedPref];
    _statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    if (_statusItem.button) {
        _statusItem.button.target = self;
        _statusItem.button.action = @selector(statusBarClicked:);
        [_statusItem.button sendActionOn:(NSEventMaskLeftMouseDown | NSEventMaskRightMouseDown)];
        [self updateStatusBarIcon];
    }

    _extKbdMonitor = [[BaldurExtKbdMonitor alloc] init];
    _extKbdMonitor.onStateChanged = ^(BOOL connected, NSString *name) {
        (void)connected; (void)name;
        [weakSelf applyExternalKeyboardPolicy:YES];
    };
    [_extKbdMonitor start];

    [self syncTrackpadPrefsToSystem];
    if (_trackpadMode) [_trackpadOverlay show];

    // DeliverImmediately so distnoted never delays com.apple.screenIsLocked until user interacts
    NSDistributedNotificationCenter *dnc = [NSDistributedNotificationCenter defaultCenter];
    [dnc addObserver:self
            selector:@selector(onDistScreenIsLocked:)
                name:@"com.apple.screenIsLocked"
              object:nil
  suspensionBehavior:NSNotificationSuspensionBehaviorDeliverImmediately];
    [dnc addObserver:self
            selector:@selector(onDistScreenIsUnlocked:)
                name:@"com.apple.screenIsUnlocked"
              object:nil
  suspensionBehavior:NSNotificationSuspensionBehaviorDeliverImmediately];

    _lastRotDeg = baldurCurrentDisplayRotationDeg();
    [self syncDynamicVolumeKeys];

    [[NSNotificationCenter defaultCenter] addObserverForName:NSApplicationDidChangeScreenParametersNotification
                                                      object:nil
                                                       queue:[NSOperationQueue mainQueue]
                                                  usingBlock:^(NSNotification *n) {
        (void)n;
        BaldurOskApp *s = weakSelf;
        if (!s) return;
        [s syncButtonLock];
        int curDeg = baldurCurrentDisplayRotationDeg();
        BOOL rotChanged = (curDeg != s->_lastRotDeg);
        s->_lastRotDeg = curDeg;

        if (rotChanged) {
            [s syncDynamicVolumeKeys];
        } else if (!s->_applyingDisplayMode) {
            // User may have changed refresh rate directly in System Settings -> Displays
            int liveHz = (int)llround(baldurCurrentRefreshRateHz());
            if (liveHz >= 30 && liveHz <= 240 && liveHz != s->_targetRefreshHz) {
                s->_targetRefreshHz = liveHz;
                [[NSUserDefaults standardUserDefaults] setInteger:liveHz forKey:@"BaldurRefreshHzV1"];
                oskLog("baldur-osk: synced user System Settings refresh rate -> %d Hz", liveHz);
            }
        }

        if (!s->_applyingDisplayMode && rotChanged) {
            s->_applyingDisplayMode = YES;
            baldurApplyDisplayScaleAndRate(s->_targetScalePct, (double)s->_targetRefreshHz);
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(80 * NSEC_PER_MSEC)),
                           dispatch_get_main_queue(), ^{
                s->_applyingDisplayMode = NO;
                [s positionPanels];
                [s refreshControlCenter];
                NSString *name = (curDeg == 0) ? @"竖屏 (0°)"
                               : (curDeg == 90) ? @"横屏 (90°)"
                               : (curDeg == 180) ? @"倒置竖屏 (180°)"
                               : @"横屏 (270°)";
                NSString *sub = s->_rotLocked
                    ? (s->_dynamicVolumeKeys ? @"方向已锁定，触控与音量已对齐" : @"方向已锁定，触控已对齐")
                    : (s->_dynamicVolumeKeys ? @"自动旋转开启，触控与音量已对齐" : @"自动旋转开启，触控已对齐");
                NSString *sym = (curDeg == 90 || curDeg == 270)
                    ? @"rectangle.landscape.rotate"
                    : @"rectangle.portrait.rotate";
                [s showRotationHud:[NSString stringWithFormat:@"已旋转至 %@", name] subtitle:sub symbol:sym];
            });
        } else {
            [s positionPanels];
            [s refreshControlCenter];
        }
    }];

    _visible = NO;
    [self positionPanels];
    [self hideKeyboard];
    [self applyExternalKeyboardPolicy:NO];

    NSNotificationCenter *wnc = [[NSWorkspace sharedWorkspace] notificationCenter];
    for (NSString *name in @[NSWorkspaceSessionDidResignActiveNotification, NSWorkspaceSessionDidBecomeActiveNotification])
        [wnc addObserverForName:name object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *n) {
            BaldurOskApp *s = weakSelf;
            if (!s) return;
            s->_sessionInactive = [n.name isEqualToString:NSWorkspaceSessionDidResignActiveNotification];
            atomic_store(&s->_launchedSleep, 0);
            s->_displayAsleep = CGDisplayIsAsleep(baldurBuiltinDisplay());
            [s syncButtonLock];
            [s endDirectWake];
            if (s->_screenOff) [s finishScreenOff];
            s->_powerKey = (BaldurPowerKeyState){0};
            if (!s->_sessionInactive) [s pollHardwareButtons];
        }];
    _focusActivationObserver = [wnc addObserverForName:NSWorkspaceDidActivateApplicationNotification
                                                object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *n) {
        (void)n;
        juniorCancelVoice();
        [weakSelf updateTextFocusOwner];
    }];
    _focusTerminationObserver = [wnc addObserverForName:NSWorkspaceDidTerminateApplicationNotification
                                                 object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *n) {
        (void)n;
        [weakSelf updateTextFocusOwner];
    }];
    void (^onSleepEvent)(NSNotification *) = ^(NSNotification *n) {
        BaldurOskApp *s = weakSelf;
        if (!s || s->_sessionInactive) return;
        // The first button poll after resume can precede both the wake
        // notification and BaldurButtons clearing its screen-off property.
        if ([n.name isEqualToString:NSWorkspaceWillSleepNotification]) {
            atomic_store(&s->_launchedSleep, 0);
            if (s->_screenOffSleep.checkAt > 0)
                oskLog("baldur-osk: system will sleep, cancelled screen-off deadline");
            baldur_cancel_screen_off_sleep(&s->_screenOffSleep);
            s->_lastSleepBlocker = nil;
        }
        [s cancelPendingDisplaySleep];
        s->_displayAsleep = YES;
        [s cancelLockFrame];
        juniorCancelVoice();
        [s refreshFocusPolicy];
        if (s->_visible || baldurKeysShown() || s->_pillPanel.isVisible) [s hideKeyboard];
        oskLog("baldur-osk: sleep event=%s", n.name.UTF8String);
        if (s->_systemScreenLocked) [s updateLockScreenKeyboard];
        // Keep the touch challenge ready behind the native lock screen.
        [s updateTouchLockForEvent:kBaldurDisplaySleep];
        // pmset can return before WindowServer has gone to sleep.
        uint32_t launched = atomic_exchange(&s->_launchedSleep, 0);
        BaldurScreenSample sample;
        if (launched && !s->_screenOff && [s readScreenSample:&sample] && sample.offSerial == launched &&
            !sample.requestedOff && CGDisplayIsAsleep(baldurBuiltinDisplay())) [s wakeDisplayIfAsleep];
        if ([n.name isEqualToString:NSWorkspaceScreensDidSleepNotification]) [s prepareDirectWake];
        else [s endDirectWake];
    };
    void (^onWakeEvent)(NSNotification *) = ^(NSNotification *n) {
        BaldurOskApp *s = weakSelf;
        if (!s || s->_sessionInactive) return;
        s->_displayAsleep = NO;
        atomic_store(&s->_launchedSleep, 0);
        s->_directWakeArmed = NO;
        if (s->_screenOff) {
            // A display wake already fulfils the pending request. Retire it
            // before polling, so a genuinely new press still wins.
            if ([n.name isEqualToString:NSWorkspaceScreensDidWakeNotification])
                [s finishScreenOff];
            [s pollHardwareButtons];
        }
        oskLog("baldur-osk: wake event=%s screenOff=%d", n.name.UTF8String, (int)s->_screenOff);
        if (baldurIsSystemScreenLocked()) {
            [s handleSystemScreenLockChanged:YES source:"wake_locked"];
        } else {
            [s updateTouchLockForEvent:kBaldurDisplayWake];
        }
        [s positionPanels];
        [s pollTextFocus];
        // Re-verify external USB keyboard presence after S2idle wake
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1000 * NSEC_PER_MSEC)),
                       dispatch_get_main_queue(), ^{
            BaldurOskApp *s2 = weakSelf;
            if (!s2) return;
            [s2->_extKbdMonitor scheduleRescan];
            if (!s2->_displayAsleep && !s2->_screenOff && baldurIsSystemScreenLocked()) {
                [s2 handleSystemScreenLockChanged:YES source:"post_wake_locked"];
            }
        });
    };
    [wnc addObserverForName:NSWorkspaceWillSleepNotification object:nil queue:[NSOperationQueue mainQueue] usingBlock:onSleepEvent];
    [wnc addObserverForName:NSWorkspaceScreensDidSleepNotification object:nil queue:[NSOperationQueue mainQueue] usingBlock:onSleepEvent];
    [wnc addObserverForName:NSWorkspaceDidWakeNotification object:nil queue:[NSOperationQueue mainQueue] usingBlock:onWakeEvent];
    [wnc addObserverForName:NSWorkspaceScreensDidWakeNotification object:nil queue:[NSOperationQueue mainQueue] usingBlock:onWakeEvent];

    [self pollHardwareButtons];
    [NSTimer scheduledTimerWithTimeInterval:0.15 repeats:YES block:^(NSTimer *t) {
        (void)t;
        [weakSelf pollHardwareButtons];
    }];
    [NSTimer scheduledTimerWithTimeInterval:0.40 repeats:YES block:^(NSTimer *t) {
        (void)t;
        [weakSelf pollTextFocus];
    }];
    [self pollTextFocus];
}

- (void)applicationWillTerminate:(NSNotification *)notification {
    (void)notification;
    _sessionInactive = YES;
    [self syncButtonLock];
    [_focusController stop];
    NSNotificationCenter *wnc = NSWorkspace.sharedWorkspace.notificationCenter;
    if (_focusActivationObserver) [wnc removeObserver:_focusActivationObserver];
    if (_focusTerminationObserver) [wnc removeObserver:_focusTerminationObserver];
}
@end

// -----------------------------------------------------------------------------
// Root CLI Helper for NativeUfs CRC32-Verified Force-Slot-A (zero AppKit init)
// Usage (run as uid=0):
//   baldur-osk --force-slot-a    : invoke NativeUfs baldur-force-slot-a = 1, log status, sync()
//   baldur-osk --probe-slot-a    : invoke NativeUfs baldur-force-slot-a = 2 (read-only dry-run)
//   baldur-osk --reboot-android  : force-slot-a + sync() + /sbin/reboot
// -----------------------------------------------------------------------------
static int baldurRunNativeUfsSlotA(int32_t op, const char *modeName) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NativeUfs"));
    if (svc == IO_OBJECT_NULL) {
        fprintf(stderr, "baldur-osk %s: NativeUfs IOService not found\n", modeName);
        oskLog("baldur-osk %s: NativeUfs IOService not found", modeName);
        return 2;
    }

    CFNumberRef num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &op);
    IOReturn rc = kIOReturnNoMemory;
    if (num) {
        rc = IORegistryEntrySetCFProperty(svc, CFSTR("baldur-force-slot-a"), num);
        CFRelease(num);
    }

    char statusBuf[512];
    snprintf(statusBuf, sizeof(statusBuf), "<unavailable>");
    CFTypeRef st = IORegistryEntryCreateCFProperty(svc, CFSTR("baldur-slot-a-status"), kCFAllocatorDefault, 0);
    if (st) {
        if (CFGetTypeID(st) == CFStringGetTypeID()) {
            CFStringGetCString((CFStringRef)st, statusBuf, sizeof(statusBuf), kCFStringEncodingUTF8);
        }
        CFRelease(st);
    }
    IOObjectRelease(svc);

    printf("baldur-osk %s: rc=0x%x status=%s\n", modeName, (unsigned)rc, statusBuf);
    fflush(stdout);
    oskLog("baldur-osk %s: rc=0x%x status=%s", modeName, (unsigned)rc, statusBuf);

    if (op == 1) sync();
    return (rc == kIOReturnSuccess) ? 0 : 1;
}

// -----------------------------------------------------------------------------
// Root CLI Helper for Native macOS ScreenLock Sync (--root-screenlock <mode>)
// Invoked by com.baldur.power-helper (uid=0) when Touch Unlock is enabled/disabled.
// Resolves active console user's verifiable credential from root-only /private/etc/kcpassword
// (or default "baldur" password if unchanged), feeds it over a PTY to `sysadminctl -password -`
// (never in argv), and wipes all secret buffers immediately.
// -----------------------------------------------------------------------------
static BOOL baldurResolveConsoleUser(uid_t *uidOut, char *nameOut, size_t nameCap) {
    struct stat cst;
    if (stat("/dev/console", &cst) == 0 && cst.st_uid >= 501) {
        struct passwd *pw = getpwuid(cst.st_uid);
        if (pw && pw->pw_name && pw->pw_name[0]) {
            if (uidOut) *uidOut = pw->pw_uid;
            if (nameOut && nameCap > 0) strlcpy(nameOut, pw->pw_name, nameCap);
            return YES;
        }
    }
    NSDictionary *lw = [NSDictionary dictionaryWithContentsOfFile:@"/Library/Preferences/com.apple.loginwindow.plist"];
    NSString *autoUser = [lw[@"autoLoginUser"] isKindOfClass:[NSString class]] ? lw[@"autoLoginUser"] : nil;
    if (autoUser.length > 0) {
        struct passwd *pw = getpwnam(autoUser.UTF8String);
        if (pw && pw->pw_uid >= 501) {
            if (uidOut) *uidOut = pw->pw_uid;
            if (nameOut && nameCap > 0) strlcpy(nameOut, pw->pw_name, nameCap);
            return YES;
        }
    }
    struct passwd *defPw = getpwnam("baldur");
    if (defPw && defPw->pw_uid >= 501) {
        if (uidOut) *uidOut = defPw->pw_uid;
        if (nameOut && nameCap > 0) strlcpy(nameOut, defPw->pw_name, nameCap);
        return YES;
    }
    return NO;
}

static BOOL baldurReadKcPassword(char *out, size_t outCap) {
    if (!out || outCap < 2) return NO;
    struct stat st;
    if (lstat("/private/etc/kcpassword", &st) != 0) return NO;
    if (!S_ISREG(st.st_mode) || st.st_uid != 0 || st.st_size <= 0 || st.st_size > 1024) return NO;
    int fd = open("/private/etc/kcpassword", O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return NO;
    uint8_t enc[1024];
    ssize_t n = read(fd, enc, (size_t)st.st_size);
    close(fd);
    BOOL ok = (n > 0) && baldur_kcpassword_decode(enc, (size_t)n, out, outCap);
    baldur_secure_zero(enc, sizeof(enc));
    return ok;
}

static int baldurRunRootScreenLock(const char *modeArg) {
    if (getuid() != 0) {
        fprintf(stderr, "baldur-osk --root-screenlock: root required\n");
        return 2;
    }
    if (!baldur_validate_screenlock_mode_arg(modeArg, NULL)) {
        fprintf(stderr, "baldur-osk --root-screenlock: invalid mode '%s'\n", modeArg ? modeArg : "(null)");
        return 2;
    }
    uid_t uid = 0;
    char user[128] = {0};
    if (!baldurResolveConsoleUser(&uid, user, sizeof(user))) {
        oskLog("baldur-osk --root-screenlock: could not resolve console user");
        return 3;
    }

    bool immBefore = false;
    BaldurNativeScreenLockState before = baldurQueryNativeScreenLockStatus(uid, YES, &immBefore, NULL, 0);
    if (strcmp(modeArg, "off") == 0 && before == kBaldurNativeScreenLockOff) {
        oskLog("baldur-osk --root-screenlock: already off for uid=%u (%s)", (unsigned)uid, user);
        return 0;
    }

    NSString *userNs = [NSString stringWithUTF8String:user];
    char pwBuf[256];
    memset(pwBuf, 0, sizeof(pwBuf));
    BOOL haveCred = NO;

    if (baldurReadKcPassword(pwBuf, sizeof(pwBuf))) {
        NSString *cand = [NSString stringWithUTF8String:pwBuf];
        if (cand.length > 0 && baldurVerifySystemPasswordForUserSync(userNs, cand, NULL)) {
            haveCred = YES;
        } else {
            baldur_secure_zero(pwBuf, sizeof(pwBuf));
        }
    }
    if (!haveCred && strcmp(user, "baldur") == 0) {
        if (baldurVerifySystemPasswordForUserSync(userNs, @"baldur", NULL)) {
            strlcpy(pwBuf, "baldur", sizeof(pwBuf));
            haveCred = YES;
        }
    }
    if (!haveCred) {
        oskLog("baldur-osk --root-screenlock %s: no verifiable credential for uid=%u (%s)",
               modeArg, (unsigned)uid, user);
        return 4;
    }

    BOOL ok = baldurRunSysadminctlScreenLockWithPassword(uid, YES, modeArg, pwBuf);
    baldur_secure_zero(pwBuf, sizeof(pwBuf));
    oskLog("baldur-osk --root-screenlock %s uid=%u (%s) ok=%d", modeArg, (unsigned)uid, user, (int)ok);
    return ok ? 0 : 1;
}

int main(int argc, const char *argv[]) {
    if (argc >= 2 && argv[1]) {
        if (strcmp(argv[1], "--force-slot-a") == 0) {
            return baldurRunNativeUfsSlotA(1, "--force-slot-a");
        }
        if (strcmp(argv[1], "--probe-slot-a") == 0) {
            return baldurRunNativeUfsSlotA(2, "--probe-slot-a");
        }
        if (strcmp(argv[1], "--reboot-android") == 0) {
            int rc = baldurRunNativeUfsSlotA(1, "--reboot-android");
            if (rc) return rc;
            sync();
            execl("/sbin/reboot", "reboot", (char *)NULL);
            return 1;
        }
        if (strcmp(argv[1], "--root-screenlock") == 0 && argc >= 3 && argv[2]) {
            @autoreleasepool {
                return baldurRunRootScreenLock(argv[2]);
            }
        }
    }
    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyAccessory];
        BaldurOskApp *delegate = [[BaldurOskApp alloc] init];
        app.delegate = delegate;
        [app run];
    }
    return 0;
}
#endif // BALDUR_TEST_HARNESS
