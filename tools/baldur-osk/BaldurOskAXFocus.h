// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#import <Cocoa/Cocoa.h>

#include "BaldurOskCore.h"

typedef struct {
    BOOL displayAsleep;
    BOOL systemLocked;
    BOOL touchLocked;
    BOOL autoEnabled;
    BOOL externalKeyboard;
    BOOL secureInput;
    BOOL visible;
    BOOL nativeLockManualOnly;
} BaldurOskFocusPolicy;

#if BALDUR_TEST_HARNESS
typedef struct {
    NSUInteger active;
    pid_t activePID;
    NSUInteger peak;
    NSUInteger pending;
    NSUInteger adds;
    NSUInteger addFailures;
    int lastAddError;
    NSUInteger removals;
    NSUInteger removalFailures;
    int lastRemovalError;
} BaldurOskObserverStats;
#endif

// All entry points and the synchronous action handler run on the main thread.
@interface BaldurOskFocusController : NSObject
- (instancetype)initWithActionHandler:(void (^)(BaldurOskAction action))handler;
@property (nonatomic, copy) BaldurOskFocusPolicy (^policyProvider)(void);
@property (nonatomic, copy) void (^onTrustChanged)(BOOL trusted);
- (void)updatePolicy:(BaldurOskFocusPolicy)policy;
- (void)updateOwnerPID:(pid_t)pid;
- (void)tick;
- (void)manualShow;
- (void)dismiss;
- (void)stop;

#if BALDUR_TEST_HARNESS
@property (nonatomic) BOOL forcePolling;
@property (nonatomic) BOOL forceUnsupportedNotifications;
@property (nonatomic) BOOL simulateAXUnavailable;
@property (nonatomic) BOOL dropFocusNotifications;
@property (nonatomic, readonly) uint64_t focusQueryCount;
@property (nonatomic, readonly) uint64_t classifierCount;
@property (nonatomic, readonly) uint64_t acceptedInspectionCount;
@property (nonatomic, readonly) uint64_t unavailableInspectionCount;
@property (nonatomic, readonly) uint64_t nativeNotificationCount;
@property (nonatomic, readonly) BOOL focusWorkPending;
@property (nonatomic, readonly) BOOL pollingAfterMiss;
@property (nonatomic, readonly) NSString *lastClassifiedRole;
@property (nonatomic, readonly) pid_t observedPID;
@property (nonatomic, readonly) BaldurOskObserverStats observerStats;
@property (nonatomic, readonly) uint64_t generation;
- (void)injectFocusNotificationForGeneration:(uint64_t)generation;
#endif
@end
