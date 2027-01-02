// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native host regression test. No target applications, Aqua session or TCC grant required.
// xcrun clang -fobjc-arc -Wall -Wextra -Werror -framework Cocoa -framework ApplicationServices \
//   -framework CoreGraphics tools/baldur-osk/tests/baldur_osk_focus_test.m -o "$D/osk-focus-test"
#import <ApplicationServices/ApplicationServices.h>
#import <Cocoa/Cocoa.h>
#include <assert.h>
#include <stdatomic.h>

static CFStringRef role;
static Boolean enabled, editable;
static AXError editabilityError;
static unsigned reads, ancestorReads;
static BOOL testAXTrusted;
static atomic_int registrations;
static NSMutableDictionary<NSValue *, NSNumber *> *transportRegistrations;
static int failedRetirements;
static atomic_int pausedRegistrationChange;
static atomic_bool registrationChangeEntered;
static dispatch_semaphore_t registrationChangeGate;
static atomic_int nextAddError;
static atomic_int nextRemovalError;
static atomic_bool focusReadUnavailable;
static AXError enabledReadError;
static atomic_bool pauseFocusRead;
static atomic_bool focusReadEntered;
static dispatch_semaphore_t focusReadGate;
static AXUIElementRef alternateFocus;
static BOOL overrideAlternateFocusPID;
static pid_t alternateFocusOwner;
static AXUIElementRef systemWideQuery;
static AXUIElementRef systemWideFocus;

// Keep focus ownership local to this test. No access to the user's frontmost app.
@interface BaldurTestWorkspace : NSObject
@property (nonatomic) pid_t processIdentifier;
@end

@implementation BaldurTestWorkspace
+ (instancetype)sharedWorkspace {
    static BaldurTestWorkspace *workspace;
    if (!workspace) workspace = [BaldurTestWorkspace new];
    return workspace;
}
- (NSRunningApplication *)frontmostApplication { return (id)self; }
- (NSString *)bundleIdentifier { return @"org.baldur.osk.test"; }
@end

static AXError createTestObserver(pid_t pid, AXObserverCallback callback, AXObserverRef *observer) {
    assert(pid > 0 && callback);
    CFRunLoopSourceContext context = {0};
    *observer = (AXObserverRef)CFRunLoopSourceCreate(NULL, 0, &context);
    return kAXErrorSuccess;
}

static AXError changeRegistration(int delta, AXObserverRef observer, AXUIElementRef app, CFStringRef name) {
    assert(observer && app && CFEqual(name, kAXFocusedUIElementChangedNotification));
    if (atomic_load(&pausedRegistrationChange) == delta) {
        dispatch_semaphore_t gate = registrationChangeGate;
        atomic_store(&registrationChangeEntered, true);
        assert(dispatch_semaphore_wait(gate, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)) == 0);
    }
    pid_t pid = 0;
    assert(AXUIElementGetPid(app, &pid) == kAXErrorSuccess && pid > 0);
    @synchronized (BaldurTestWorkspace.class) {
        if (!transportRegistrations) transportRegistrations = [NSMutableDictionary new];
        NSValue *identity = [NSValue valueWithPointer:observer];
        if (delta > 0) {
            assert(!transportRegistrations[identity]);
            AXError error = atomic_exchange(&nextAddError, kAXErrorSuccess);
            if (error != kAXErrorSuccess) return error;
            transportRegistrations[identity] = @(pid);
        } else {
            assert(transportRegistrations[identity].intValue == pid);
            AXError error = atomic_exchange(&nextRemovalError, kAXErrorSuccess);
            if (error != kAXErrorSuccess) {
                ++failedRetirements;
                return error;
            }
            [transportRegistrations removeObjectForKey:identity];
        }
        int previous = atomic_fetch_add(&registrations, delta);
        assert(previous == failedRetirements + (delta == 1 ? 0 : 1));
        assert(transportRegistrations.count == (NSUInteger)(previous + delta));
    }
    return kAXErrorSuccess;
}

static AXError copyTestAttribute(AXUIElementRef element, CFStringRef key, CFTypeRef *value) {
    ++reads;
    *value = NULL;
    if (CFEqual(key, kAXFocusedUIElementAttribute)) {
        if (atomic_load(&focusReadUnavailable)) return kAXErrorCannotComplete;
        if (systemWideQuery) {
            if (element != systemWideQuery || !systemWideFocus) return kAXErrorNoValue;
            *value = CFRetain(systemWideFocus);
        } else {
            // AX application proxies for the same PID compare equal across inspections.
            *value = CFRetain(alternateFocus ? alternateFocus : element);
        }
        if (atomic_exchange(&pauseFocusRead, false)) {
            dispatch_semaphore_t gate = focusReadGate;
            atomic_store(&focusReadEntered, true);
            assert(dispatch_semaphore_wait(gate, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)) == 0);
        }
    } else if (CFEqual(key, kAXRoleAttribute)) {
        *value = CFRetain(role);
    } else if (CFEqual(key, kAXEnabledAttribute)) {
        if (enabledReadError != kAXErrorSuccess) return enabledReadError;
        *value = CFRetain(enabled ? kCFBooleanTrue : kCFBooleanFalse);
    } else if (CFEqual(key, CFSTR("AXEditableAncestor"))) {
        ++ancestorReads;
        *value = CFRetain(element);
    } else {
        return kAXErrorAttributeUnsupported;
    }
    return kAXErrorSuccess;
}

static AXError getTestElementPID(AXUIElementRef element, pid_t *pid) {
    if (!overrideAlternateFocusPID || element != alternateFocus) return AXUIElementGetPid(element, pid);
    *pid = alternateFocusOwner;
    return kAXErrorSuccess;
}

static AXUIElementRef createTestSystemWide(void) {
    return systemWideQuery ? (AXUIElementRef)CFRetain(systemWideQuery) : AXUIElementCreateSystemWide();
}

static AXError testAttributeSettable(AXUIElementRef element, CFStringRef key, Boolean *settable) {
    (void)element;
    ++reads;
    *settable = editable && CFEqual(key, kAXSelectedTextAttribute);
    return editabilityError;
}

// Substitute the workspace and AX transport only in this translation unit. Keep
// the production scheduling, registration, identity checks and transitions intact.
#define BALDUR_TEST_HARNESS 1
#define NSWorkspace BaldurTestWorkspace
#define AXUIElementCopyAttributeValue copyTestAttribute
#define AXUIElementCreateSystemWide createTestSystemWide
#define AXUIElementGetPid getTestElementPID
#define AXUIElementIsAttributeSettable testAttributeSettable
#define AXIsProcessTrusted() testAXTrusted
#define AXObserverCreate createTestObserver
#define AXObserverGetRunLoopSource(observer) ((CFRunLoopSourceRef)(observer))
#define AXObserverAddNotification(obs, app, name, ctx) changeRegistration(1, obs, app, name)
#define AXObserverRemoveNotification(obs, app, name) changeRegistration(-1, obs, app, name)
#define main baldurFixtureEntry
#include "../baldur-osk.m"
#undef main

@interface BaldurOskFocusController (NativeFocusTest)
- (void)inspectOwner:(pid_t)pid bundleID:(NSString *)bundleID generation:(uint64_t)generation;
@end

@interface BaldurTestCountingFocusController : BaldurOskFocusController
@property (nonatomic) unsigned inspectionStarts;
@property (nonatomic, copy) void (^onInspectionStart)(BaldurTestCountingFocusController *);
@end

@implementation BaldurTestCountingFocusController
- (void)inspectOwner:(pid_t)pid bundleID:(NSString *)bundleID generation:(uint64_t)generation {
    ++_inspectionStarts;
    [super inspectOwner:pid bundleID:bundleID generation:generation];
    void (^started)(BaldurTestCountingFocusController *) = self.onInspectionStart;
    self.onInspectionStart = nil;
    if (started) started(self);
}
@end

static void testFocusClassification(void) {
    AXUIElementRef element = AXUIElementCreateApplication(getpid());
    assert(element);
    BOOL (^current)(void) = ^BOOL{ return YES; };
    role = kAXButtonRole;
    enabled = true;
    assert(baldurClassifyFocus(element, nil, current, NULL) == kBaldurOskFocusNonText);
    assert(ancestorReads == 0);
    editable = true;
    assert(baldurClassifyFocus(element, nil, current, NULL) == kBaldurOskFocusText);
    editable = false;
    role = kAXGroupRole;
    assert(baldurClassifyFocus(element, nil, current, NULL) == kBaldurOskFocusText);
    assert(ancestorReads == 1);
    editabilityError = kAXErrorCannotComplete;
    assert(baldurClassifyFocus(element, nil, current, NULL) == kBaldurOskFocusUnavailable);
    assert(ancestorReads == 1);
    editabilityError = kAXErrorSuccess;
    role = kAXTextFieldRole;
    assert(baldurClassifyFocus(element, nil, current, NULL) == kBaldurOskFocusText);
    enabled = false;
    assert(baldurClassifyFocus(element, nil, current, NULL) == kBaldurOskFocusNonText);
    unsigned before = reads;
    assert(baldurClassifyFocus(element, nil, ^BOOL{ return NO; }, NULL) == kBaldurOskFocusUnavailable);
    assert(reads == before);
    CFRelease(element);

    assert(baldurAXFocusSearchResult(kAXErrorNoValue, kAXErrorNoValue) == kBaldurOskFocusNonText);
    assert(baldurAXFocusSearchResult(kAXErrorNoValue, kAXErrorCannotComplete) == kBaldurOskFocusUnavailable);
    assert(baldurAXFocusSearchResult(kAXErrorAPIDisabled, kAXErrorNoValue) == kBaldurOskFocusUnavailable);
}

static void waitForObserverWork(BaldurOskFocusController *controller);

static void testControllerWithoutAX(void) {
    __block BaldurOskFocusPolicy policy = {.autoEnabled = YES};
    __block unsigned actions = 0;
    BaldurOskFocusController *controller = [[BaldurOskFocusController alloc]
        initWithActionHandler:^(BaldurOskAction action) {
            ++actions;
            policy.visible = action == kBaldurOskShow;
        }];
    controller.policyProvider = ^BaldurOskFocusPolicy{ return policy; };
    unsigned before = reads;
    BaldurTestWorkspace.sharedWorkspace.processIdentifier = 1234;
    [controller updatePolicy:policy];
    [controller updateOwnerPID:1234];
    [controller tick];
    assert(!controller.focusWorkPending && controller.observedPID == 0);
    policy.secureInput = YES;
    [controller tick];
    assert(policy.visible && actions == 1);
    [controller tick];
    assert(policy.visible && actions == 1);
    policy.secureInput = NO;
    [controller tick];
    assert(!policy.visible && actions == 2);
    policy.systemLocked = YES;
    [controller updatePolicy:policy];
    assert(policy.visible && actions == 3);
    policy.displayAsleep = YES;
    [controller tick];
    assert(!policy.visible && actions == 4);
    policy.displayAsleep = NO;
    [controller tick];
    assert(policy.visible && actions == 5);
    policy.systemLocked = NO;
    policy.externalKeyboard = YES;
    [controller tick];
    assert(!policy.visible && actions == 6);
    [controller manualShow];
    [controller tick];
    assert(policy.visible && actions == 7);
    [controller dismiss];
    assert(!policy.visible && actions == 8);
    policy.externalKeyboard = NO;
    [controller updatePolicy:policy];
    [controller manualShow];
    [controller dismiss];
    assert(!policy.visible && actions == 10 && !controller.focusWorkPending &&
           controller.observedPID == 0 && reads == before && controller.focusQueryCount == 0);

    // Becoming trusted permits a new field to show after the untrusted dismissal.
    testAXTrusted = YES;
    enabled = true;
    role = kAXTextFieldRole;
    [controller tick];
    waitForObserverWork(controller);
    assert(policy.visible && actions == 11 && controller.focusQueryCount == 1 && controller.observedPID == 1234);
    [controller stop];
    waitForObserverWork(controller);
    [controller manualShow];
    assert(policy.visible && actions == 11 && controller.focusQueryCount == 1);
    testAXTrusted = NO;
}

static void testChargingWakeWithPendingTouchLock(void) {
    __block BaldurOskFocusPolicy policy = {
        .displayAsleep = YES, .systemLocked = YES, .touchLocked = YES,
        .autoEnabled = YES, .secureInput = YES,
    };
    __block unsigned shows = 0;
    BaldurOskFocusController *controller = [[BaldurOskFocusController alloc]
        initWithActionHandler:^(BaldurOskAction action) {
            if (action == kBaldurOskShow) ++shows;
            policy.visible = action == kBaldurOskShow;
        }];
    controller.policyProvider = ^BaldurOskFocusPolicy{ return policy; };
    [controller updatePolicy:policy];
    double since = 0;
    for (int wake = 0; wake < 2; ++wake) {
        policy.displayAsleep = NO;
        for (int tick = 0; tick <= 10; ++tick) {
            BaldurNativeKeyboardMode mode = baldur_native_keyboard_mode(
                true, kBaldurNativeScreenLockOff, true, 10.0 + wake * 8 + tick * 0.4, &since);
            assert(mode == (tick < 3 ? kBaldurNativeKeyboardHidden : kBaldurNativeKeyboardManual));
            [controller tick];
            assert(!policy.visible && shows == 0);
        }
        policy.displayAsleep = YES;
        [controller tick];
        assert(baldur_native_keyboard_mode(true, kBaldurNativeScreenLockOff, false, 0, &since)
               == kBaldurNativeKeyboardHidden);
    }
    // A deliberate tap still opens the keyboard, and dismissing it sticks.
    policy.displayAsleep = NO;
    [controller manualShow];
    [controller tick];
    assert(policy.visible && shows == 1);
    [controller dismiss];
    [controller tick];
    assert(!policy.visible && shows == 1);
    // The native password path can explicitly show keys even if a PIN is pending.
    policy.visible = YES;
    [controller tick];
    assert(policy.visible && shows == 1);
    policy.systemLocked = NO;
    [controller tick];
    assert(!policy.visible && shows == 1);
    policy.touchLocked = NO;
    policy.systemLocked = YES;
    [controller tick];
    assert(policy.visible && shows == 2 && controller.focusQueryCount == 0);
    [controller stop];
}

static void waitForWork(BOOL (^done)(void)) {
    CFAbsoluteTime deadline = CFAbsoluteTimeGetCurrent() + 3;
    while (!done() && CFAbsoluteTimeGetCurrent() < deadline) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false);
    }
    assert(done());
}

static void pauseRegistrationChange(int delta) {
    registrationChangeGate = dispatch_semaphore_create(0);
    atomic_store(&registrationChangeEntered, false);
    atomic_store(&pausedRegistrationChange, delta);
}

static void resumeRegistrationChange(void) {
    atomic_store(&pausedRegistrationChange, 0);
    dispatch_semaphore_signal(registrationChangeGate);
}

static void pauseNextFocusRead(void) {
    focusReadGate = dispatch_semaphore_create(0);
    atomic_store(&focusReadEntered, false);
    atomic_store(&pauseFocusRead, true);
}

static void waitForPausedFocusRead(void) {
    waitForWork(^BOOL{ return atomic_load(&focusReadEntered); });
}

static void resumeFocusRead(void) {
    dispatch_semaphore_signal(focusReadGate);
}

static BaldurOskFocusController *prepareObserverLifecycleTest(void) {
    assert(atomic_load(&registrations) == 0);
    testAXTrusted = YES;
    enabled = true;
    role = kAXButtonRole;
    BaldurOskFocusController *controller = [[BaldurOskFocusController alloc] initWithActionHandler:nil];
    [controller updatePolicy:(BaldurOskFocusPolicy){.autoEnabled = YES}];
    return controller;
}

static void moveObserverOwner(BaldurOskFocusController *controller, pid_t pid) {
    BaldurTestWorkspace.sharedWorkspace.processIdentifier = pid;
    [controller updateOwnerPID:pid];
}

static void waitForObserverWork(BaldurOskFocusController *controller) {
    waitForWork(^BOOL{ return !controller.focusWorkPending && controller.observerStats.pending == 0; });
}

static void notifyAndWaitForInspection(BaldurOskFocusController *controller, uint64_t expectedQueries) {
    uint64_t accepted = controller.acceptedInspectionCount;
    uint64_t queries = controller.focusQueryCount;
    [controller injectFocusNotificationForGeneration:controller.generation];
    waitForWork(^BOOL{ return controller.acceptedInspectionCount == accepted + 1; });
    assert(controller.focusQueryCount == queries + expectedQueries);
}

static void testObserverRetirementWaits(void) {
    BaldurOskFocusController *controller = prepareObserverLifecycleTest();
    moveObserverOwner(controller, 1234);
    waitForObserverWork(controller);
    assert(BaldurFixtureObserverMatches(controller.observerStats, 1234));

    pauseRegistrationChange(-1);
    moveObserverOwner(controller, 2345);
    waitForWork(^BOOL{ return atomic_load(&registrationChangeEntered); });
    BaldurOskObserverStats stats = controller.observerStats;
    assert(controller.observedPID == 0 && stats.pending > 0);
    assert(stats.active == 1 && stats.activePID == 1234 && stats.removals == 0);
    assert(atomic_load(&registrations) == 1);
    resumeRegistrationChange();
    waitForObserverWork(controller);
    stats = controller.observerStats;
    assert(BaldurFixtureObserverMatches(stats, 2345));
    assert(stats.adds == 2 && stats.removals == 1 && stats.peak == 1);

    pauseRegistrationChange(-1);
    [controller stop];
    waitForWork(^BOOL{ return atomic_load(&registrationChangeEntered); });
    stats = controller.observerStats;
    assert(controller.observedPID == 0 && stats.pending == 1 && stats.activePID == 2345);
    resumeRegistrationChange();
    waitForObserverWork(controller);
    stats = controller.observerStats;
    assert(BaldurFixtureObserverMatches(stats, 0) && stats.adds == stats.removals);
    assert(atomic_load(&registrations) == 0);
}

static void testObserverAddFailurePolls(void) {
    BaldurOskFocusController *controller = prepareObserverLifecycleTest();
    atomic_store(&nextAddError, kAXErrorNotificationUnsupported);
    moveObserverOwner(controller, 1234);
    waitForObserverWork(controller);
    BaldurOskObserverStats stats = controller.observerStats;
    assert(controller.observedPID == 0 && stats.active == 0 && stats.adds == 0 && stats.peak == 0);
    assert(stats.addFailures == 1 && stats.lastAddError == kAXErrorNotificationUnsupported);
    assert(atomic_load(&registrations) == 0 && controller.focusQueryCount == 1);
    role = kAXTextFieldRole;
    [controller tick];
    waitForObserverWork(controller);
    assert(controller.focusQueryCount == 2 && [controller.lastClassifiedRole isEqualToString:@"AXTextField"]);
    [controller stop];
    waitForObserverWork(controller);
    stats = controller.observerStats;
    assert(stats.addFailures == 1 && stats.removals == 0 && stats.active == 0 && stats.pending == 0);
}

static void testObserverRemovalFailureIsReported(void) {
    BaldurOskFocusController *controller = prepareObserverLifecycleTest();
    moveObserverOwner(controller, 1234);
    waitForObserverWork(controller);
    atomic_store(&nextRemovalError, kAXErrorCannotComplete);
    moveObserverOwner(controller, 2345);
    waitForObserverWork(controller);
    BaldurOskObserverStats stats = controller.observerStats;
    assert(controller.observedPID == 2345 && !BaldurFixtureObserverMatches(stats, 2345));
    assert(stats.active == 2 && stats.peak == 2 && stats.adds == 2 && stats.removals == 0);
    assert(stats.removalFailures == 1 && stats.lastRemovalError == kAXErrorCannotComplete);
    assert(atomic_load(&registrations) == 2);

    [controller stop];
    waitForObserverWork(controller);
    stats = controller.observerStats;
    assert(controller.observedPID == 0 && !BaldurFixtureObserverMatches(stats, 0));
    assert(stats.active == 1 && stats.activePID == 1234 && stats.removals == 1 && stats.removalFailures == 1);
    assert(atomic_load(&registrations) == 1);
    // Clear the deliberately failed transport entry for the next controller.
    @synchronized (BaldurTestWorkspace.class) {
        assert(failedRetirements == 1 && transportRegistrations.count == 1);
        failedRetirements = 0;
        [transportRegistrations removeAllObjects];
        atomic_store(&registrations, 0);
    }
}

static void testStaleObserverAddIsRetired(void) {
    BaldurOskFocusController *controller = prepareObserverLifecycleTest();
    pauseRegistrationChange(1);
    moveObserverOwner(controller, 1234);
    waitForWork(^BOOL{ return atomic_load(&registrationChangeEntered); });
    BaldurOskObserverStats stats = controller.observerStats;
    assert(stats.pending == 1 && stats.adds == 0);
    moveObserverOwner(controller, 2345);
    resumeRegistrationChange();
    waitForObserverWork(controller);
    stats = controller.observerStats;
    assert(BaldurFixtureObserverMatches(stats, 2345) && controller.observedPID == 2345);
    assert(stats.adds == 2 && stats.removals == 1 && stats.peak == 1);

    [controller stop];
    waitForObserverWork(controller);
    stats = controller.observerStats;
    assert(BaldurFixtureObserverMatches(stats, 0) && stats.adds == stats.removals);
    assert(atomic_load(&registrations) == 0);
}

static void tickThroughValidation(BaldurOskFocusController *controller) {
    uint64_t before = controller.focusQueryCount;
    assert(!controller.focusWorkPending);
    for (unsigned tick = 1; tick < 8; ++tick) {
        [controller tick];
        assert(!controller.focusWorkPending && controller.focusQueryCount == before);
    }
    [controller tick];
    assert(controller.focusWorkPending);
    waitForWork(^BOOL{ return !controller.focusWorkPending; });
    assert(controller.focusQueryCount == before + 1);
}

static void testObserverScheduling(void) {
    testAXTrusted = YES;
    enabled = true;
    role = kAXTextFieldRole;
    __block BaldurOskFocusPolicy policy = {.autoEnabled = YES};
    BaldurOskFocusController *controller = [[BaldurOskFocusController alloc]
        initWithActionHandler:^(BaldurOskAction action) { policy.visible = action == kBaldurOskShow; }];
    controller.policyProvider = ^BaldurOskFocusPolicy{ return policy; };
    BOOL (^idle)(void) = ^BOOL{ return !controller.focusWorkPending; };
    [controller updatePolicy:policy];
    BaldurTestWorkspace.sharedWorkspace.processIdentifier = 1234;
    [controller updateOwnerPID:1234];
    waitForWork(idle);
    assert(controller.observedPID == 1234 && policy.visible && controller.focusQueryCount == 1);

    [controller dismiss];
    waitForWork(idle);
    assert(controller.focusQueryCount == 2 && !policy.visible);
    uint64_t generation = controller.generation;
    for (int i = 0; i < 4; ++i) [controller injectFocusNotificationForGeneration:generation];
    waitForWork(idle);
    assert(controller.focusQueryCount == 3 && !policy.visible);

    // A notification delivered just after a validation cancels polling fallback.
    role = kAXButtonRole;
    tickThroughValidation(controller);
    assert(!policy.visible && !controller.pollingAfterMiss);
    [controller injectFocusNotificationForGeneration:generation];
    [controller tick];
    waitForWork(idle);
    assert(controller.focusQueryCount == 5 && !controller.pollingAfterMiss);

    role = kAXTextFieldRole;
    [controller injectFocusNotificationForGeneration:generation];
    waitForWork(idle);
    assert(policy.visible && !controller.pollingAfterMiss);
    uint64_t before = controller.focusQueryCount;
    for (unsigned tick = 1; tick <= 750; ++tick) {
        [controller tick];
        assert(controller.focusWorkPending == (tick % 8 == 0));
        waitForWork(idle);
    }
    assert(controller.focusQueryCount == before + 93 && !controller.pollingAfterMiss);
    assert((controller.focusQueryCount - before) * 5 <= 750);

    [controller dismiss];
    waitForWork(idle);
    before = controller.focusQueryCount;
    controller.simulateAXUnavailable = YES;
    [controller injectFocusNotificationForGeneration:generation];
    waitForWork(^BOOL{ return controller.unavailableInspectionCount == 1; });
    controller.simulateAXUnavailable = NO;
    [controller tick];
    waitForWork(idle);
    assert(!policy.visible && controller.focusQueryCount == before + 1 && !controller.pollingAfterMiss);

    uint64_t classified = controller.classifierCount;
    [controller injectFocusNotificationForGeneration:generation];
    BaldurTestWorkspace.sharedWorkspace.processIdentifier = 2345;
    [controller updateOwnerPID:2345];
    [controller injectFocusNotificationForGeneration:generation];
    waitForWork(idle);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.050, false);
    assert(controller.observedPID == 2345 && controller.classifierCount == classified + 1 && policy.visible);
    assert(atomic_load(&registrations) == 1);

    controller.forceUnsupportedNotifications = YES;
    waitForWork(idle);
    assert(controller.observedPID == 0 && atomic_load(&registrations) == 0);
    before = controller.focusQueryCount;
    role = kAXButtonRole;
    for (int i = 0; i < 6; ++i) {
        [controller tick];
        waitForWork(idle);
    }
    assert(!policy.visible && controller.focusQueryCount == before + 6);
    controller.forceUnsupportedNotifications = NO;
    waitForWork(idle);
    assert(controller.observedPID == 2345 && atomic_load(&registrations) == 1);
    [controller stop];
    waitForWork(^BOOL{ return atomic_load(&registrations) == 0; });
}

static void testPendingFocusDismissal(void) {
    testAXTrusted = YES;
    enabled = true;
    role = kAXTextFieldRole;
    __block BaldurOskFocusPolicy policy = {.autoEnabled = YES};
    __block unsigned showRequests = 0;
    BaldurTestCountingFocusController *controller = [[BaldurTestCountingFocusController alloc]
        initWithActionHandler:^(BaldurOskAction action) {
            policy.visible = action == kBaldurOskShow;
            if (policy.visible) ++showRequests;
        }];
    controller.policyProvider = ^BaldurOskFocusPolicy{ return policy; };
    BOOL (^idle)(void) = ^BOOL{ return !controller.focusWorkPending; };
    void (^notify)(void) = ^{ [controller injectFocusNotificationForGeneration:controller.generation]; };
    [controller updatePolicy:policy];
    BaldurTestWorkspace.sharedWorkspace.processIdentifier = 1234;
    [controller updateOwnerPID:1234];
    waitForWork(idle);
    assert(policy.visible);

    AXUIElementRef fieldB = AXUIElementCreateApplication(3456);
    AXUIElementRef fieldC = AXUIElementCreateApplication(4567);
    assert(fieldB && fieldC);
    overrideAlternateFocusPID = YES;
    alternateFocusOwner = 1234;
    for (unsigned trial = 0; trial < 4; ++trial) {
        unsigned before = showRequests;
        alternateFocus = fieldB;
        BOOL duringAX = trial == 1;
        BOOL simulateUnavailable = trial == 2;
        BOOL failRead = trial == 3;
        if (duringAX) {
            controller.onInspectionStart = ^(BaldurTestCountingFocusController *running) { [running dismiss]; };
        }
        if (simulateUnavailable) controller.simulateAXUnavailable = YES;
        if (failRead) atomic_store(&focusReadUnavailable, true);
        uint64_t unavailable = controller.unavailableInspectionCount;
        uint64_t classifiers = controller.classifierCount;
        uint64_t queries = controller.focusQueryCount;
        notify();
        if (!duringAX) [controller dismiss];
        if (simulateUnavailable || failRead) {
            waitForWork(^BOOL{ return controller.unavailableInspectionCount == unavailable + 1; });
            assert(!policy.visible && controller.classifierCount == classifiers &&
                   controller.focusQueryCount == queries + (failRead ? 1 : 0));
            controller.simulateAXUnavailable = NO;
            atomic_store(&focusReadUnavailable, false);
            [controller tick];
        }
        waitForWork(idle);
        assert(!policy.visible);
        notify(); // A redundant notification for B keeps its dismissal.
        waitForWork(idle);
        assert(!policy.visible && showRequests == before);

        alternateFocus = fieldC;
        notify();
        waitForWork(idle);
        assert(policy.visible && showRequests == before + 1);
        alternateFocus = NULL;
        notify();
        waitForWork(idle);
        assert(policy.visible);
    }

    // If a refresh times out while A is still focused, a new notification for
    // A must preserve a dismissal made before the retry.
    uint64_t beforeFailure = controller.unavailableInspectionCount;
    atomic_store(&focusReadUnavailable, true);
    notify();
    waitForWork(^BOOL{ return controller.unavailableInspectionCount == beforeFailure + 1; });
    [controller dismiss];
    waitForWork(^BOOL{ return controller.unavailableInspectionCount == beforeFailure + 2; });
    atomic_store(&focusReadUnavailable, false);
    notify();
    waitForWork(idle);
    assert(!policy.visible);
    alternateFocus = fieldC;
    notify();
    waitForWork(idle);
    assert(policy.visible);

    // The first query returns A and the superseding event reports B.
    // The discarded reply cannot consume or transfer the dismissal to B.
    uint64_t accepted = controller.acceptedInspectionCount;
    unsigned starts = controller.inspectionStarts;
    alternateFocus = NULL;
    pauseNextFocusRead();
    notify();
    waitForPausedFocusRead();
    [controller dismiss];
    alternateFocus = fieldB;
    notify();
    resumeFocusRead();
    waitForWork(idle);
    assert(policy.visible && controller.acceptedInspectionCount == accepted + 1 &&
           controller.inspectionStarts == starts + 2);

    role = kAXButtonRole;
    notify();
    [controller dismiss];
    waitForWork(idle);
    assert(!policy.visible);
    role = kAXTextFieldRole;
    notify();
    waitForWork(idle);
    assert(policy.visible);

    alternateFocus = fieldC;
    notify();
    [controller dismiss];
    [controller manualShow];
    waitForWork(idle);
    assert(policy.visible);
    policy.touchLocked = YES;
    [controller updatePolicy:policy];
    assert(!policy.visible);
    policy.touchLocked = NO;
    [controller updatePolicy:policy];
    waitForWork(idle);
    assert(policy.visible);

    // A polling app can change fields without ever scheduling a notification.
    controller.forceUnsupportedNotifications = YES;
    waitForWork(idle);
    unsigned beforePoll = showRequests;
    alternateFocus = NULL;
    controller.onInspectionStart = ^(BaldurTestCountingFocusController *running) { [running dismiss]; };
    [controller tick];
    waitForWork(idle);
    [controller tick];
    waitForWork(idle);
    assert(!policy.visible && showRequests == beforePoll);
    alternateFocus = fieldC;
    [controller tick];
    waitForWork(idle);
    assert(policy.visible && showRequests == beforePoll + 1);
    controller.forceUnsupportedNotifications = NO;
    waitForWork(idle);

    uint64_t oldGeneration = controller.generation;
    alternateFocus = fieldB;
    notify();
    [controller dismiss];
    BaldurTestWorkspace.sharedWorkspace.processIdentifier = 2345;
    [controller updateOwnerPID:2345];
    alternateFocus = NULL;
    [controller injectFocusNotificationForGeneration:oldGeneration];
    waitForWork(idle);
    assert(policy.visible && controller.observedPID == 2345);
    [controller stop];
    waitForWork(^BOOL{ return atomic_load(&registrations) == 0; });
    overrideAlternateFocusPID = NO;
    CFRelease(fieldB);
    CFRelease(fieldC);
}

static void testFocusTransportProvenance(void) {
    testAXTrusted = YES;
    enabled = true;
    role = kAXTextFieldRole;
    pid_t ownerPID = getpid() == 1234 ? 1235 : 1234;
    pid_t remotePID = getpid() == 3456 ? 3457 : 3456;
    AXUIElementRef fieldA = AXUIElementCreateApplication(remotePID);
    AXUIElementRef fieldAAgain = AXUIElementCreateApplication(remotePID);
    AXUIElementRef fieldB = AXUIElementCreateApplication(4567);
    AXUIElementRef oskElement = AXUIElementCreateApplication(getpid());
    AXUIElementRef owner = AXUIElementCreateApplication(ownerPID);
    assert(fieldA && fieldAAgain && fieldB && oskElement && owner);
    assert(fieldA != fieldAAgain && CFEqual(fieldA, fieldAAgain) && !CFEqual(fieldA, fieldB));
    alternateFocus = fieldA;
    pid_t focusPID = 0;
    assert(AXUIElementGetPid(fieldA, &focusPID) == kAXErrorSuccess &&
           focusPID == remotePID && focusPID != ownerPID && focusPID != getpid());

    __block BaldurOskFocusPolicy policy = {.autoEnabled = YES};
    __block unsigned showRequests = 0;
    BaldurOskFocusController *controller = [[BaldurOskFocusController alloc]
        initWithActionHandler:^(BaldurOskAction action) {
            policy.visible = action == kBaldurOskShow;
            if (policy.visible) ++showRequests;
        }];
    controller.policyProvider = ^BaldurOskFocusPolicy{ return policy; };
    [controller updatePolicy:policy];
    moveObserverOwner(controller, ownerPID);
    waitForObserverWork(controller);
    assert(policy.visible && showRequests == 1 && controller.focusQueryCount == 1 &&
           controller.classifierCount == 1 && BaldurFixtureObserverMatches(controller.observerStats, ownerPID));

    [controller dismiss];
    waitForObserverWork(controller);
    assert(!policy.visible && controller.focusQueryCount == 2);
    alternateFocus = fieldAAgain;
    notifyAndWaitForInspection(controller, 1);
    assert(!policy.visible && showRequests == 1 && controller.classifierCount == 3);

    alternateFocus = oskElement;
    notifyAndWaitForInspection(controller, 1);
    assert(!policy.visible && controller.unavailableInspectionCount == 1 && controller.classifierCount == 3);
    alternateFocus = fieldB;
    overrideAlternateFocusPID = YES;
    alternateFocusOwner = 0;
    notifyAndWaitForInspection(controller, 1);
    assert(!policy.visible && controller.unavailableInspectionCount == 2 && controller.classifierCount == 3);

    // A different element from the same renderer clears the previous dismissal.
    alternateFocusOwner = remotePID;
    notifyAndWaitForInspection(controller, 1);
    assert(policy.visible && showRequests == 2 && controller.classifierCount == 4);
    [controller dismiss];
    waitForObserverWork(controller);
    assert(!policy.visible && controller.focusQueryCount == 7 && controller.classifierCount == 5);

    alternateFocus = NULL;
    overrideAlternateFocusPID = NO;
    systemWideQuery = AXUIElementCreateSystemWide();
    assert(systemWideQuery);
    systemWideFocus = fieldA;
    notifyAndWaitForInspection(controller, 2);
    assert(!policy.visible && controller.unavailableInspectionCount == 3 && controller.classifierCount == 5);
    systemWideFocus = owner;
    notifyAndWaitForInspection(controller, 2);
    assert(policy.visible && showRequests == 3 && controller.classifierCount == 6 &&
           BaldurFixtureObserverMatches(controller.observerStats, ownerPID));

    [controller stop];
    waitForObserverWork(controller);
    CFRelease(systemWideQuery);
    systemWideQuery = NULL;
    systemWideFocus = NULL;
    CFRelease(owner);
    CFRelease(oskElement);
    CFRelease(fieldB);
    CFRelease(fieldAAgain);
    CFRelease(fieldA);
}

static void testPartialFocusDismissalWhilePolling(void) {
    testAXTrusted = YES;
    enabled = true;
    role = kAXTextFieldRole;
    pid_t ownerPID = getpid() == 1234 ? 1235 : 1234;
    alternateFocusOwner = getpid() == 3456 ? 3457 : 3456;
    overrideAlternateFocusPID = YES;
    // Different proxy identities model fields within the same remote renderer.
    AXUIElementRef fieldA = AXUIElementCreateApplication(alternateFocusOwner);
    AXUIElementRef fieldAAgain = AXUIElementCreateApplication(alternateFocusOwner);
    AXUIElementRef fieldB = AXUIElementCreateApplication(4567);
    AXUIElementRef fieldBAgain = AXUIElementCreateApplication(4567);
    assert(fieldA && fieldAAgain && fieldB && fieldBAgain);
    assert(fieldA != fieldAAgain && CFEqual(fieldA, fieldAAgain) && !CFEqual(fieldA, fieldB));
    assert(fieldB != fieldBAgain && CFEqual(fieldB, fieldBAgain));

    const struct {
        AXUIElementRef atDismissal;
        AXUIElementRef atRecovery;
        BOOL remainsDismissed;
    } trials[] = {
        {fieldA, fieldB, NO},      // A's partial result cannot suppress distinct B.
        {fieldA, fieldAAgain, YES},
        {fieldB, fieldAAgain, NO}, // A was visible, but B had focus at dismissal.
        {fieldB, fieldBAgain, YES},
    };
    for (unsigned trial = 0; trial < sizeof(trials) / sizeof(trials[0]); ++trial) {
        __block BaldurOskFocusPolicy policy = {.autoEnabled = YES};
        __block unsigned showRequests = 0;
        BaldurOskFocusController *controller = [[BaldurOskFocusController alloc]
            initWithActionHandler:^(BaldurOskAction action) {
                policy.visible = action == kBaldurOskShow;
                if (policy.visible) ++showRequests;
            }];
        controller.policyProvider = ^BaldurOskFocusPolicy{ return policy; };
        alternateFocus = fieldA;
        atomic_store(&nextAddError, kAXErrorNotificationUnsupported);
        [controller updatePolicy:policy];
        moveObserverOwner(controller, ownerPID);
        waitForObserverWork(controller);
        assert(policy.visible && showRequests == 1 && controller.observedPID == 0 &&
               controller.observerStats.lastAddError == kAXErrorNotificationUnsupported &&
               controller.focusQueryCount == 1 && controller.classifierCount == 1);

        alternateFocus = trials[trial].atDismissal;
        enabledReadError = kAXErrorCannotComplete;
        [controller dismiss];
        assert(!policy.visible);
        waitForObserverWork(controller);
        assert(!policy.visible && showRequests == 1 && controller.unavailableInspectionCount == 1 &&
               controller.focusQueryCount == 2 && controller.classifierCount == 2);
        [controller tick];
        waitForObserverWork(controller);
        assert(!policy.visible && showRequests == 1 && controller.unavailableInspectionCount == 2 &&
               controller.focusQueryCount == 3 && controller.classifierCount == 3);

        enabledReadError = kAXErrorSuccess;
        alternateFocus = trials[trial].atRecovery;
        unsigned expectedShows = trials[trial].remainsDismissed ? 1 : 2;
        for (unsigned poll = 0; poll < 2; ++poll) {
            [controller tick];
            waitForObserverWork(controller);
            assert(controller.focusQueryCount == 4 + poll && controller.unavailableInspectionCount == 2);
            assert(policy.visible == !trials[trial].remainsDismissed && showRequests == expectedShows);
        }
        [controller stop];
        waitForObserverWork(controller);
    }

    alternateFocus = NULL;
    overrideAlternateFocusPID = NO;
    CFRelease(fieldBAgain);
    CFRelease(fieldB);
    CFRelease(fieldAAgain);
    CFRelease(fieldA);
}

static void testSilentFocusDismissal(void) {
    testAXTrusted = YES;
    enabled = true;
    role = kAXTextFieldRole;
    AXUIElementRef fieldB = AXUIElementCreateApplication(3456);
    AXUIElementRef fieldBAgain = AXUIElementCreateApplication(3456);
    AXUIElementRef fieldC = AXUIElementCreateApplication(4567);
    assert(fieldB && fieldBAgain && fieldC && fieldB != fieldBAgain && CFEqual(fieldB, fieldBAgain));
    overrideAlternateFocusPID = YES;
    alternateFocusOwner = 1234;

    for (unsigned trial = 0; trial < 3; ++trial) {
        BOOL readInFlight = trial == 1;
        BOOL failClassification = trial == 2;
        __block BaldurOskFocusPolicy policy = {.autoEnabled = YES};
        __block unsigned showRequests = 0;
        BaldurOskFocusController *controller = [[BaldurOskFocusController alloc]
            initWithActionHandler:^(BaldurOskAction action) {
                policy.visible = action == kBaldurOskShow;
                if (policy.visible) ++showRequests;
            }];
        controller.policyProvider = ^BaldurOskFocusPolicy{ return policy; };
        [controller updatePolicy:policy];
        moveObserverOwner(controller, 1234);
        waitForObserverWork(controller);
        assert(policy.visible && controller.observedPID == 1234 &&
               controller.focusQueryCount == 1 && controller.acceptedInspectionCount == 1);

        if (readInFlight) {
            pauseNextFocusRead();
            for (unsigned tick = 0; tick < 8; ++tick) [controller tick];
            waitForPausedFocusRead();
            assert(controller.focusQueryCount == 2 && controller.acceptedInspectionCount == 1);
        }
        // The observer sends no notification when focus moves from A to B.
        alternateFocus = fieldB;
        if (failClassification) enabledReadError = kAXErrorCannotComplete;
        [controller dismiss];
        assert(!policy.visible && controller.focusWorkPending);
        if (readInFlight) resumeFocusRead();
        uint64_t queries = readInFlight ? 3 : 2;
        uint64_t accepted = 2;
        if (failClassification) {
            waitForWork(^BOOL{ return controller.unavailableInspectionCount == 1; });
            assert(!policy.visible && showRequests == 1 && controller.focusWorkPending &&
                   controller.focusQueryCount == queries && controller.classifierCount == 2);
            enabledReadError = kAXErrorSuccess;
            alternateFocus = fieldBAgain;
            [controller tick];
            ++queries;
            ++accepted;
        }
        waitForObserverWork(controller);
        assert(!policy.visible && showRequests == 1 && controller.focusQueryCount == queries &&
               controller.acceptedInspectionCount == accepted);

        [controller tick];
        waitForObserverWork(controller);
        assert(!policy.visible && showRequests == 1 && controller.focusQueryCount == queries + 1 &&
               controller.pollingAfterMiss);
        alternateFocus = fieldC;
        [controller tick];
        waitForObserverWork(controller);
        assert(policy.visible && showRequests == 2 && controller.focusQueryCount == queries + 2);

        [controller stop];
        waitForObserverWork(controller);
        alternateFocus = NULL;
    }

    overrideAlternateFocusPID = NO;
    CFRelease(fieldB);
    CFRelease(fieldBAgain);
    CFRelease(fieldC);
}

static void testObserverRetirementDuringDismissal(void) {
    testAXTrusted = YES;
    enabled = true;
    role = kAXTextFieldRole;
    AXUIElementRef fieldB = AXUIElementCreateApplication(3456);
    AXUIElementRef fieldC = AXUIElementCreateApplication(4567);
    assert(fieldB && fieldC);
    overrideAlternateFocusPID = YES;
    alternateFocusOwner = 1234;
    __block BaldurOskFocusPolicy policy = {.autoEnabled = YES};
    __block unsigned showRequests = 0;
    BaldurOskFocusController *controller = [[BaldurOskFocusController alloc]
        initWithActionHandler:^(BaldurOskAction action) {
            policy.visible = action == kBaldurOskShow;
            if (policy.visible) ++showRequests;
        }];
    controller.policyProvider = ^BaldurOskFocusPolicy{ return policy; };
    [controller updatePolicy:policy];
    moveObserverOwner(controller, 1234);
    waitForObserverWork(controller);
    assert(policy.visible && showRequests == 1 && controller.focusQueryCount == 1);

    [controller dismiss];
    waitForObserverWork(controller);
    assert(!policy.visible && controller.focusQueryCount == 2);
    policy.externalKeyboard = YES;
    [controller updatePolicy:policy];
    waitForObserverWork(controller);
    assert(BaldurFixtureObserverMatches(controller.observerStats, 0) && controller.focusQueryCount == 2);
    policy.externalKeyboard = NO;
    [controller updatePolicy:policy];
    waitForObserverWork(controller);
    assert(!policy.visible && showRequests == 1 && controller.focusQueryCount == 3);

    [controller manualShow];
    assert(policy.visible && showRequests == 2);
    AXObserverRef retiredObserver;
    @synchronized (BaldurTestWorkspace.class) {
        NSValue *identity = transportRegistrations.allKeys.firstObject;
        assert(transportRegistrations.count == 1 && transportRegistrations[identity].intValue == 1234);
        retiredObserver = (AXObserverRef)CFRetain(identity.pointerValue);
    }
    uint64_t generation = controller.generation;
    uint64_t accepted = controller.acceptedInspectionCount;
    uint64_t callbacks = controller.nativeNotificationCount;
    pauseNextFocusRead();
    alternateFocus = fieldB;
    [controller dismiss];
    waitForPausedFocusRead();
    assert(!policy.visible && controller.focusQueryCount == 4);

    policy.externalKeyboard = YES;
    [controller updatePolicy:policy];
    assert(controller.generation != generation && controller.observedPID == 0);
    alternateFocus = fieldC;
    [controller injectFocusNotificationForGeneration:generation];
    resumeFocusRead();
    waitForObserverWork(controller);
    assert(!policy.visible && showRequests == 2 && controller.focusQueryCount == 4 &&
           controller.acceptedInspectionCount == accepted && BaldurFixtureObserverMatches(controller.observerStats, 0));

    policy.externalKeyboard = NO;
    [controller updatePolicy:policy];
    waitForObserverWork(controller);
    BaldurOskObserverStats stats = controller.observerStats;
    assert(BaldurFixtureObserverMatches(stats, 1234) && stats.adds == 3 && stats.removals == 2 && stats.peak == 1);
    assert(policy.visible && showRequests == 3 && controller.focusQueryCount == 5 &&
           controller.acceptedInspectionCount == accepted + 1);
    baldurOskFocusNotification(retiredObserver, NULL, kAXFocusedUIElementChangedNotification,
                              (__bridge void *)controller);
    assert(!controller.focusWorkPending && controller.nativeNotificationCount == callbacks &&
           controller.focusQueryCount == 5);

    [controller stop];
    waitForObserverWork(controller);
    alternateFocus = NULL;
    overrideAlternateFocusPID = NO;
    CFRelease(retiredObserver);
    CFRelease(fieldB);
    CFRelease(fieldC);
}

static void testSilentObserverDelivery(void) {
    testAXTrusted = YES;
    enabled = true;
    role = kAXButtonRole;
    __block BaldurOskFocusPolicy policy = {.autoEnabled = YES};
    BaldurOskFocusController *controller = [[BaldurOskFocusController alloc]
        initWithActionHandler:^(BaldurOskAction action) { policy.visible = action == kBaldurOskShow; }];
    controller.policyProvider = ^BaldurOskFocusPolicy{ return policy; };
    BOOL (^idle)(void) = ^BOOL{ return !controller.focusWorkPending; };
    [controller updatePolicy:policy];
    BaldurTestWorkspace.sharedWorkspace.processIdentifier = 1234;
    [controller updateOwnerPID:1234];
    waitForWork(idle);
    assert(controller.observedPID == 1234 && !policy.visible && controller.focusQueryCount == 1);

    role = kAXTextFieldRole;
    tickThroughValidation(controller);
    assert(policy.visible && !controller.pollingAfterMiss);
    role = kAXButtonRole;
    [controller tick];
    waitForWork(idle);
    assert(!policy.visible && controller.pollingAfterMiss && controller.focusQueryCount == 3);
    role = kAXTextFieldRole;
    [controller tick];
    waitForWork(idle);
    assert(policy.visible && controller.focusQueryCount == 4);

    BaldurTestWorkspace.sharedWorkspace.processIdentifier = 2345;
    [controller updateOwnerPID:2345];
    waitForWork(idle);
    assert(controller.observedPID == 2345 && policy.visible && !controller.pollingAfterMiss);
    [controller dismiss];
    waitForWork(idle);
    tickThroughValidation(controller);
    assert(!policy.visible && !controller.pollingAfterMiss);
    alternateFocus = AXUIElementCreateApplication(3456);
    assert(alternateFocus);
    overrideAlternateFocusPID = YES;
    alternateFocusOwner = 2345;
    tickThroughValidation(controller);
    assert(policy.visible && !controller.pollingAfterMiss);
    [controller tick];
    waitForWork(idle);
    assert(controller.pollingAfterMiss && controller.observedPID == 2345);

    // A known-silent app also needs to recover from AX errors on the next tick.
    uint64_t failedQueries = controller.focusQueryCount;
    uint64_t unavailable = controller.unavailableInspectionCount;
    atomic_store(&focusReadUnavailable, true);
    for (unsigned tick = 1; tick <= 3; ++tick) {
        [controller tick];
        waitForWork(^BOOL{ return controller.unavailableInspectionCount == unavailable + tick; });
        assert(policy.visible && controller.focusQueryCount == failedQueries + tick);
    }
    atomic_store(&focusReadUnavailable, false);
    role = kAXButtonRole;
    [controller tick];
    waitForWork(idle);
    assert(!policy.visible && controller.focusQueryCount == failedQueries + 4);
    role = kAXTextFieldRole;
    [controller tick];
    waitForWork(idle);
    assert(policy.visible);

    uint64_t generation = controller.generation;
    uint64_t before = controller.focusQueryCount;
    [controller injectFocusNotificationForGeneration:generation];
    policy.externalKeyboard = YES;
    [controller updatePolicy:policy];
    assert(controller.generation != generation && controller.observedPID == 0 && !policy.visible);
    for (unsigned tick = 0; tick < 16; ++tick) [controller tick];
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.050, false);
    assert(idle() && controller.focusQueryCount == before && atomic_load(&registrations) == 0);

    policy.externalKeyboard = NO;
    [controller updatePolicy:policy];
    waitForWork(idle);
    assert(policy.visible && controller.pollingAfterMiss && controller.observedPID == 2345);
    assert(controller.focusQueryCount == before + 1);

    // The fallback must stop immediately on the secure-input edge, even when
    // the observer had already switched to one inspection per tick.
    before = controller.focusQueryCount;
    policy.secureInput = YES;
    [controller tick];
    [controller dismiss];
    for (unsigned tick = 0; tick < 16; ++tick) {
        [controller injectFocusNotificationForGeneration:controller.generation];
        [controller tick];
    }
    assert(!policy.visible && idle() && controller.observedPID == 0 && controller.focusQueryCount == before);
    policy.secureInput = NO;
    [controller tick];
    waitForWork(idle);
    assert(!policy.visible && controller.observedPID == 2345 && controller.focusQueryCount == before + 1);
    [controller stop];
    waitForWork(^BOOL{ return atomic_load(&registrations) == 0; });
    CFRelease(alternateFocus);
    alternateFocus = NULL;
    overrideAlternateFocusPID = NO;
}

static void tickUntilRetry(BaldurTestCountingFocusController *controller, unsigned delay) {
    unsigned starts = controller.inspectionStarts;
    uint64_t accepted = controller.acceptedInspectionCount;
    uint64_t queries = controller.focusQueryCount;
    assert(controller.focusWorkPending);
    for (unsigned tick = 1; tick < delay; ++tick) {
        [controller tick];
        assert(controller.inspectionStarts == starts);
    }
    [controller tick];
    assert(controller.inspectionStarts == starts + 1);
    waitForWork(^BOOL{ return controller.acceptedInspectionCount == accepted + 1; });
    assert(controller.focusQueryCount == queries + 1);
}

static void testObserverRetryBackoff(void) {
    testAXTrusted = YES;
    enabled = true;
    role = kAXTextFieldRole;
    atomic_store(&focusReadUnavailable, true);
    __block BaldurOskFocusPolicy policy = {.autoEnabled = YES};
    BaldurTestCountingFocusController *controller = [[BaldurTestCountingFocusController alloc]
        initWithActionHandler:^(BaldurOskAction action) { policy.visible = action == kBaldurOskShow; }];
    controller.policyProvider = ^BaldurOskFocusPolicy{ return policy; };
    [controller updatePolicy:policy];
    BaldurTestWorkspace.sharedWorkspace.processIdentifier = 2345;
    [controller updateOwnerPID:2345];
    waitForWork(^BOOL{ return controller.unavailableInspectionCount == 1; });
    assert(controller.observedPID == 2345 && !policy.visible && controller.focusQueryCount == 1);

    const unsigned delays[] = {1, 2, 4, 8, 8};
    for (unsigned i = 0; i < sizeof(delays) / sizeof(delays[0]); ++i) {
        tickUntilRetry(controller, delays[i]);
        assert(controller.unavailableInspectionCount == i + 2 && !policy.visible);
    }
    atomic_store(&focusReadUnavailable, false);
    tickUntilRetry(controller, 8);
    assert(policy.visible && !controller.focusWorkPending && controller.focusQueryCount == 7);
    for (unsigned i = 0; i < 8; ++i) tickThroughValidation(controller);
    assert(!controller.pollingAfterMiss && controller.inspectionStarts == 15 && controller.focusQueryCount == 15);

    atomic_store(&focusReadUnavailable, true);
    [controller injectFocusNotificationForGeneration:controller.generation];
    waitForWork(^BOOL{ return controller.unavailableInspectionCount == 7; });
    tickUntilRetry(controller, 1);
    tickUntilRetry(controller, 2);
    [controller injectFocusNotificationForGeneration:controller.generation];
    waitForWork(^BOOL{ return controller.unavailableInspectionCount == 10; });
    atomic_store(&focusReadUnavailable, false);
    tickUntilRetry(controller, 1);
    assert(policy.visible && !controller.focusWorkPending);
    [controller stop];
    waitForWork(^BOOL{ return atomic_load(&registrations) == 0; });
}

static void testFixtureKeyboardPolicy(void) {
    testAXTrusted = YES;
    enabled = true;
    role = kAXTextFieldRole;
    BaldurTestWorkspace.sharedWorkspace.processIdentifier = 1234;
    size_t count;
    const BaldurFixtureHID *cases = BaldurFixtureHIDCases(&count);
    assert(count == 11);
    for (size_t i = 0; i < count; ++i) {
        const BaldurFixtureHID *device = &cases[i];
        BOOL keyboard = baldur_is_physical_external_keyboard_with_report(&device->descriptor,
                                                                         device->report, device->length);
        assert(keyboard == device->keyboard);
        __block BaldurOskFocusPolicy policy = {.autoEnabled = YES, .externalKeyboard = keyboard};
        BaldurOskFocusController *controller = [[BaldurOskFocusController alloc]
            initWithActionHandler:^(BaldurOskAction action) { policy.visible = action == kBaldurOskShow; }];
        controller.policyProvider = ^BaldurOskFocusPolicy{ return policy; };
        [controller updatePolicy:policy];
        [controller updateOwnerPID:1234];
        waitForWork(^BOOL{ return !controller.focusWorkPending; });
        assert(policy.visible == !keyboard && controller.focusQueryCount == (keyboard ? 0u : 1u));
        if (keyboard) {
            [controller manualShow];
            [controller tick];
            assert(policy.visible && controller.focusQueryCount == 0);
        }
        [controller stop];
        waitForWork(^BOOL{ return atomic_load(&registrations) == 0; });
    }
}

@interface BaldurTestApplication : NSObject
@property (nonatomic) NSApplicationActivationPolicy currentPolicy;
@property (nonatomic) BOOL allowsPolicyChange;
@property (nonatomic) NSUInteger policyChangeAttempts;
@end

@implementation BaldurTestApplication
- (NSApplicationActivationPolicy)activationPolicy {
    return self.currentPolicy;
}

- (BOOL)setActivationPolicy:(NSApplicationActivationPolicy)policy {
    self.policyChangeAttempts++;
    if (!self.allowsPolicyChange) return NO;
    self.currentPolicy = policy;
    return YES;
}
@end

static void testFixtureActivationPolicy(void) {
    BaldurTestApplication *mock = [BaldurTestApplication new];
    NSApplication *application = (id)mock;

    mock.currentPolicy = NSApplicationActivationPolicyRegular;
    assert(BaldurFixtureEnsureActivationPolicy(application, NSApplicationActivationPolicyRegular));
    assert(mock.policyChangeAttempts == 0);

    mock.currentPolicy = NSApplicationActivationPolicyAccessory;
    assert(BaldurFixtureEnsureActivationPolicy(application, NSApplicationActivationPolicyAccessory));
    assert(mock.policyChangeAttempts == 0);

    mock.currentPolicy = NSApplicationActivationPolicyProhibited;
    assert(!BaldurFixtureEnsureActivationPolicy(application, NSApplicationActivationPolicyRegular));
    assert(mock.policyChangeAttempts == 1 && mock.currentPolicy == NSApplicationActivationPolicyProhibited);

    mock.allowsPolicyChange = YES;
    assert(BaldurFixtureEnsureActivationPolicy(application, NSApplicationActivationPolicyRegular));
    assert(mock.policyChangeAttempts == 2 && mock.currentPolicy == NSApplicationActivationPolicyRegular);
}

int main(void) {
    @autoreleasepool {
        testFocusClassification();
        testControllerWithoutAX();
        testChargingWakeWithPendingTouchLock();
        testObserverScheduling();
        testPendingFocusDismissal();
        testFocusTransportProvenance();
        testPartialFocusDismissalWhilePolling();
        testSilentFocusDismissal();
        testObserverRetirementDuringDismissal();
        testObserverRetirementWaits();
        testObserverAddFailurePolls();
        testObserverRemovalFailureIsReported();
        testStaleObserverAddIsRetired();
        testSilentObserverDelivery();
        testObserverRetryBackoff();
        testFixtureKeyboardPolicy();
        testFixtureActivationPolicy();
        puts("baldur_osk_focus_test: 17 test groups passed (11 HID fixtures)");
    }
    return 0;
}
