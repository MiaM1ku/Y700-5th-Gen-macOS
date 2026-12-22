// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only OS presence checks, BaldurBootMailbox one-shot request writes, and
// loginwindow kAERestart for BaldurStatus (shared by menu actions and --switch).
#import <Foundation/Foundation.h>

BOOL baldurHaveLinux(void);
BOOL baldurHaveAndroid(void);
NSString * _Nullable baldurPendingNext(void);

// target: "linux", "ubuntu", "android", or "none".
// When restart is YES and target is not "none", sends kAERestart to loginwindow.
BOOL baldurPerformSwitch(NSString * _Nonnull target, BOOL restart, NSString * _Nullable * _Nullable errorOut);
