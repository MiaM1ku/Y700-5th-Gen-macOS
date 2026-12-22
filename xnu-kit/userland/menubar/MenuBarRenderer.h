// SPDX-License-Identifier: BSD-2-Clause-Patent
// Retina offscreen CGImage renderer for the BaldurStatus menu bar item.
#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import "StatusPrefs.h"
#import "SystemMetrics.h"

NS_ASSUME_NONNULL_BEGIN

@interface BaldurMenuBarRenderer : NSObject

- (instancetype)init;

// Computes a deduplication key for the current bar state; if unchanged from
// lastSignature (along with appearance and backing scale), callers can skip
// regenerating the menu bar image.
- (NSString *)signatureForPrefs:(BaldurStatusPrefs)prefs
                            cpu:(BaldurCpuSample)cpu
                         memory:(BaldurMemSample)mem
                        network:(BaldurNetSample)net
                          power:(BaldurPowerSample)power;

// Rasterizes the menu bar content directly to a Retina CGImageRef for the given
// NSAppearance and backing scale factor, returning the logical width in points.
- (nullable CGImageRef)createBarCGImageForPrefs:(BaldurStatusPrefs)prefs
                                            cpu:(BaldurCpuSample)cpu
                                         memory:(BaldurMemSample)mem
                                        network:(BaldurNetSample)net
                                          power:(BaldurPowerSample)power
                                     appearance:(nullable NSAppearance *)appearance
                                          scale:(CGFloat)scale
                                       outWidth:(CGFloat *)outWidth CF_RETURNS_RETAINED;

@end

NS_ASSUME_NONNULL_END
