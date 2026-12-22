// SPDX-License-Identifier: BSD-2-Clause-Patent
// baldur-osk: iPadOS-style Floating & Docked Liquid Glass Virtual Keyboard
// for Lenovo Legion Tab Y700 5th Gen (TB-323FU / baldur) running native macOS 27.3.
//
// Features (inspired by OPPO Pad Mini OPDTouchControl Keyboard):
//   - Native macOS behind-window Liquid Glass blur (NSVisualEffectView + specular rim + sheen)
//   - Compact Floating Mode (bottom-right, draggable anywhere) <-> Full-Width Docked Mode (one tap)
//   - Top terminal & quick-action bar: Cmd, Dock/Float, fn (Esc/Tab/Arrows/F-keys), ^C, ^D, ^L, ^R, Esc, Home, End
//   - iPadOS Key Flicks: swipe down on any letter key to type its top-left number/symbol (1-0, @#$&*()'"+-/!?)
//   - 100% native Apple SF Symbols (zero emoji/box glyphs), bright iOS blue Return & mode accent
//   - Zero-TCC HID key injection via BaldurVirtualKbdHID (0x1af4:0x4b42, Feature Report ID 7)
//   - Menu bar status item with Show/Hide, Floating/Docked, and Global HiDPI Scale (100%-250%, default 200%)

#import <ApplicationServices/ApplicationServices.h>
#import <Cocoa/Cocoa.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreServices/CoreServices.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/hid/IOHIDManager.h>
#import <QuartzCore/QuartzCore.h>
#include <math.h>
#include <notify.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>

static void oskLog(const char *fmt, ...) {
    char path[64];
    snprintf(path, sizeof(path), "/tmp/baldur-osk-%u.log", (unsigned)getuid());
    FILE *fp = fopen(path, "a");
    if (!fp) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(fp, fmt, ap);
    fprintf(fp, "\n");
    va_end(ap);
    fclose(fp);
}

// Strictly Non-Activating Panel (NEVER steals key focus from password sheets / text fields!)
@interface BaldurNonActivatingPanel : NSPanel
@end
@implementation BaldurNonActivatingPanel {
    int _evtLogCount;
}
- (BOOL)canBecomeKeyWindow { return NO; }
- (BOOL)canBecomeMainWindow { return NO; }
- (void)sendEvent:(NSEvent *)event {
    NSEventType t = event.type;
    if (_evtLogCount < 30 &&
        (t == NSEventTypeDirectTouch || t == NSEventTypeLeftMouseDown || t == NSEventTypeLeftMouseUp ||
         t == NSEventTypeGesture || t == NSEventTypeBeginGesture || t == NSEventTypeEndGesture)) {
        _evtLogCount++;
        oskLog("PanelEvt #%d type=%lu pt=(%.1f,%.1f)", _evtLogCount, (unsigned long)t,
               event.locationInWindow.x, event.locationInWindow.y);
    }
    [super sendEvent:event];
}
@end

// -----------------------------------------------------------------------------
// USB HID Modifier & Key Constants
// -----------------------------------------------------------------------------
enum {
    kModCtrl  = 0x01,
    kModShift = 0x02,
    kModAlt   = 0x04,
    kModCmd   = 0x08,
};

enum {
    kActNone = 0,
    kActShift,
    kActCtrl,
    kActAlt,
    kActCmd,
    kActFn,
    kActDockToggle,
    kActLayerCycle,
    kActLayerABC,
    kActLayer123,
    kActLayerSym,
    kActGlobe,
    kActDismiss,
};

enum {
    kStyleStd = 0,
    kStyleFunc = 1,
    kStyleAccent = 2,
    kStyleTopBar = 3,
    kStyleSpace = 4,
};

typedef struct {
    const char *label;      // Main text label (if sfSymbol == NULL)
    const char *sfSymbol;   // Native SF Symbol name (preferred over text when non-NULL)
    const char *flickLabel; // Top-left secondary flick label (e.g. "1", "@", "%")
    uint8_t hid;
    uint8_t mods;
    uint8_t flickHid;
    uint8_t flickMods;
    uint8_t action;
    float weight;
    uint8_t style;
    uint8_t repeatable;
} KeySpec;

// -----------------------------------------------------------------------------
// Global HiDPI Display Scale Helper (100%-250%, default 200% on 1904x3040 panel)
// -----------------------------------------------------------------------------
static CGDirectDisplayID baldurBuiltinDisplay(void) {
    CGDirectDisplayID ids[8];
    uint32_t count = 0;
    if (CGGetActiveDisplayList(8, ids, &count) != kCGErrorSuccess || count == 0) {
        return CGMainDisplayID();
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (CGDisplayIsBuiltin(ids[i])) return ids[i];
    }
    return ids[0];
}

static BOOL baldurApplyDisplayScalePercent(int pct) {
    if (pct < 100 || pct > 250) return NO;
    CGDirectDisplayID d = baldurBuiltinDisplay();
    if (!d) return NO;
    CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
    if (!cur) return NO;
    size_t cw = CGDisplayModeGetWidth(cur), ch = CGDisplayModeGetHeight(cur);
    BOOL landscape = (cw > ch);
    CGDisplayModeRelease(cur);

    double shortTarget = 1904.0 * 100.0 / (double)pct;
    double longTarget  = 3040.0 * 100.0 / (double)pct;
    double tw = landscape ? longTarget : shortTarget;
    double th = landscape ? shortTarget : longTarget;

    NSDictionary *opts = @{ (__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes: @YES };
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(d, (__bridge CFDictionaryRef)opts);
    if (!modes) return NO;

    CGDisplayModeRef best = NULL;
    double bestDiff = 1e9;
    BOOL wantNative1x = (pct <= 105);
    CFIndex cnt = CFArrayGetCount(modes);
    for (CFIndex i = 0; i < cnt; ++i) {
        CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        size_t w = CGDisplayModeGetWidth(m), h = CGDisplayModeGetHeight(m);
        size_t pw = CGDisplayModeGetPixelWidth(m);
        if (wantNative1x) {
            if (pw != w) continue;
        } else {
            if (pw < w * 2) continue;
        }
        if ((landscape && w <= h) || (!landscape && h <= w)) continue;
        double diff = fabs((double)w - tw) + fabs((double)h - th);
        if (diff < bestDiff) {
            bestDiff = diff;
            best = m;
        }
    }
    BOOL ok = NO;
    if (best && bestDiff < 40.0) {
        size_t bw = CGDisplayModeGetWidth(best), bh = CGDisplayModeGetHeight(best);
        if (bw == cw && bh == ch) {
            ok = YES;
        } else {
            CGDisplayConfigRef cfg = NULL;
            if (CGBeginDisplayConfiguration(&cfg) == kCGErrorSuccess && cfg) {
                CGConfigureDisplayWithDisplayMode(cfg, d, best, NULL);
                ok = (CGCompleteDisplayConfiguration(cfg, kCGConfigurePermanently) == kCGErrorSuccess);
            }
        }
    }
    CFRelease(modes);
    return ok;
}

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
            IOHIDDeviceRef devs[4];
            CFSetGetValues(set, (const void **)devs);
            [self attachDevice:devs[0]];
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
// OPPO Pad Mini / iPadOS Liquid Glass Key Layouts
// -----------------------------------------------------------------------------

// Top Utility Bar (Normal: Cmd, Dock/Float, fn, ^C, ^D, ^L, ^R, Esc, Home, End)
static const KeySpec kTopBarMain[] = {
    {NULL,   "command",          NULL, 0,    0,        0, 0, kActCmd,        1.00f, kStyleTopBar, 0},
    {NULL,   "rectangle.bottomthird.inset.filled", NULL, 0, 0, 0, 0, kActDockToggle, 1.05f, kStyleAccent, 0},
    {"fn",   NULL,               NULL, 0,    0,        0, 0, kActFn,         0.95f, kStyleTopBar, 0},
    {"^C",   NULL,               NULL, 0x06, kModCtrl, 0, 0, 0,              0.95f, kStyleTopBar, 0},
    {"^D",   NULL,               NULL, 0x07, kModCtrl, 0, 0, 0,              0.95f, kStyleTopBar, 0},
    {"^L",   NULL,               NULL, 0x0F, kModCtrl, 0, 0, 0,              0.95f, kStyleTopBar, 0},
    {"^R",   NULL,               NULL, 0x15, kModCtrl, 0, 0, 0,              0.95f, kStyleTopBar, 0},
    {NULL,   "escape",           NULL, 0x29, 0,        0, 0, 0,              0.95f, kStyleTopBar, 0},
    {"Home", NULL,               NULL, 0x4A, 0,        0, 0, 0,              1.18f, kStyleTopBar, 0},
    {"End",  NULL,               NULL, 0x4D, 0,        0, 0, 0,              1.02f, kStyleTopBar, 0},
};

// Top Utility Bar when "fn" is active (Cmd, Dock/Float, fn, Tab, Ctrl, Opt, Up, Down, PgUp, PgDn)
static const KeySpec kTopBarFn[] = {
    {NULL,   "command",          NULL, 0,    0,        0, 0, kActCmd,        1.00f, kStyleTopBar, 0},
    {NULL,   "rectangle.bottomthird.inset.filled", NULL, 0, 0, 0, 0, kActDockToggle, 1.05f, kStyleAccent, 0},
    {"fn",   NULL,               NULL, 0,    0,        0, 0, kActFn,         0.95f, kStyleTopBar, 0},
    {"Tab",  NULL,               NULL, 0x2B, 0,        0, 0, 0,              1.05f, kStyleTopBar, 0},
    {"Ctrl", NULL,               NULL, 0,    0,        0, 0, kActCtrl,       1.05f, kStyleTopBar, 0},
    {NULL,   "option",           NULL, 0,    0,        0, 0, kActAlt,        0.95f, kStyleTopBar, 0},
    {NULL,   "arrow.up",         NULL, 0x52, 0,        0, 0, 0,              0.95f, kStyleTopBar, 1},
    {NULL,   "arrow.down",       NULL, 0x51, 0,        0, 0, 0,              0.95f, kStyleTopBar, 1},
    {"PgUp", NULL,               NULL, 0x4B, 0,        0, 0, 0,              1.05f, kStyleTopBar, 0},
    {"PgDn", NULL,               NULL, 0x4E, 0,        0, 0, 0,              1.05f, kStyleTopBar, 0},
};

// ABC Layer with iPadOS Flick-Down Secondary Numbers & Symbols
static const KeySpec kAbcRow1[] = {
    {"q", NULL, "1", 0x14, 0, 0x1E, 0,        0, 1.00f, kStyleStd,  0},
    {"w", NULL, "2", 0x1A, 0, 0x1F, 0,        0, 1.00f, kStyleStd,  0},
    {"e", NULL, "3", 0x08, 0, 0x20, 0,        0, 1.00f, kStyleStd,  0},
    {"r", NULL, "4", 0x15, 0, 0x21, 0,        0, 1.00f, kStyleStd,  0},
    {"t", NULL, "5", 0x17, 0, 0x22, 0,        0, 1.00f, kStyleStd,  0},
    {"y", NULL, "6", 0x1C, 0, 0x23, 0,        0, 1.00f, kStyleStd,  0},
    {"u", NULL, "7", 0x18, 0, 0x24, 0,        0, 1.00f, kStyleStd,  0},
    {"i", NULL, "8", 0x0C, 0, 0x25, 0,        0, 1.00f, kStyleStd,  0},
    {"o", NULL, "9", 0x12, 0, 0x26, 0,        0, 1.00f, kStyleStd,  0},
    {"p", NULL, "0", 0x13, 0, 0x27, 0,        0, 1.00f, kStyleStd,  0},
    {NULL, "delete.left", NULL, 0x2A, 0, 0, 0, 0, 1.15f, kStyleFunc, 1},
};

static const KeySpec kAbcRow2[] = {
    {"a", NULL, "@",  0x04, 0, 0x1F, kModShift, 0, 1.00f, kStyleStd,    0},
    {"s", NULL, "#",  0x16, 0, 0x20, kModShift, 0, 1.00f, kStyleStd,    0},
    {"d", NULL, "$",  0x07, 0, 0x21, kModShift, 0, 1.00f, kStyleStd,    0},
    {"f", NULL, "&",  0x09, 0, 0x24, kModShift, 0, 1.00f, kStyleStd,    0},
    {"g", NULL, "*",  0x0A, 0, 0x25, kModShift, 0, 1.00f, kStyleStd,    0},
    {"h", NULL, "(",  0x0B, 0, 0x26, kModShift, 0, 1.00f, kStyleStd,    0},
    {"j", NULL, ")",  0x0D, 0, 0x27, kModShift, 0, 1.00f, kStyleStd,    0},
    {"k", NULL, "'",  0x0E, 0, 0x34, 0,         0, 1.00f, kStyleStd,    0},
    {"l", NULL, "\"", 0x0F, 0, 0x34, kModShift, 0, 1.00f, kStyleStd,    0},
    {NULL, "return.left", NULL, 0x28, 0, 0, 0,  0, 1.65f, kStyleAccent, 0},
};

static const KeySpec kAbcRow3[] = {
    {NULL, "shift", NULL, 0, 0, 0, 0, kActShift, 1.35f, kStyleFunc, 0},
    {"z", NULL, "%",  0x1D, 0, 0x22, kModShift, 0, 1.00f, kStyleStd, 0},
    {"x", NULL, "-",  0x1B, 0, 0x2D, 0,         0, 1.00f, kStyleStd, 0},
    {"c", NULL, "+",  0x06, 0, 0x2E, kModShift, 0, 1.00f, kStyleStd, 0},
    {"v", NULL, "=",  0x19, 0, 0x2E, 0,         0, 1.00f, kStyleStd, 0},
    {"b", NULL, "/",  0x05, 0, 0x38, 0,         0, 1.00f, kStyleStd, 0},
    {"n", NULL, "!",  0x11, 0, 0x1E, kModShift, 0, 1.00f, kStyleStd, 0},
    {"m", NULL, "?",  0x10, 0, 0x38, kModShift, 0, 1.00f, kStyleStd, 0},
    {",", NULL, ";",  0x36, 0, 0x33, 0,         0, 0.90f, kStyleStd, 0},
    {".", NULL, ":",  0x37, 0, 0x33, kModShift, 0, 0.90f, kStyleStd, 0},
};

static const KeySpec kAbcRow4[] = {
    {".?123", NULL, NULL, 0,    0, 0, 0, kActLayer123, 1.35f, kStyleFunc,  0},
    {NULL, "globe", NULL, 0,    0, 0, 0, kActGlobe,    1.00f, kStyleFunc,  0},
    {NULL, "command", NULL, 0,  0, 0, 0, kActCmd,      1.00f, kStyleFunc,  0},
    {"ABC", NULL, NULL,   0x2C, 0, 0, 0, 0,            4.10f, kStyleSpace, 0},
    {NULL, "arrow.left",  NULL, 0x50, 0, 0, 0, 0,      1.00f, kStyleFunc,  1},
    {NULL, "arrow.right", NULL, 0x4F, 0, 0, 0, 0,      1.00f, kStyleFunc,  1},
    {NULL, "keyboard.chevron.compact.down", NULL, 0, 0, 0, 0, kActDismiss, 1.20f, kStyleFunc, 0},
};

// 123 Numbers & Punctuation Layer
static const KeySpec kNumRow1[] = {
    {"1", NULL, NULL, 0x1E, 0, 0, 0, 0, 1.00f, kStyleStd,  0},
    {"2", NULL, NULL, 0x1F, 0, 0, 0, 0, 1.00f, kStyleStd,  0},
    {"3", NULL, NULL, 0x20, 0, 0, 0, 0, 1.00f, kStyleStd,  0},
    {"4", NULL, NULL, 0x21, 0, 0, 0, 0, 1.00f, kStyleStd,  0},
    {"5", NULL, NULL, 0x22, 0, 0, 0, 0, 1.00f, kStyleStd,  0},
    {"6", NULL, NULL, 0x23, 0, 0, 0, 0, 1.00f, kStyleStd,  0},
    {"7", NULL, NULL, 0x24, 0, 0, 0, 0, 1.00f, kStyleStd,  0},
    {"8", NULL, NULL, 0x25, 0, 0, 0, 0, 1.00f, kStyleStd,  0},
    {"9", NULL, NULL, 0x26, 0, 0, 0, 0, 1.00f, kStyleStd,  0},
    {"0", NULL, NULL, 0x27, 0, 0, 0, 0, 1.00f, kStyleStd,  0},
    {NULL, "delete.left", NULL, 0x2A, 0, 0, 0, 0, 1.15f, kStyleFunc, 1},
};

static const KeySpec kNumRow2[] = {
    {"-",  NULL, NULL, 0x2D, 0,         0, 0, 0, 1.00f, kStyleStd,    0},
    {"/",  NULL, NULL, 0x38, 0,         0, 0, 0, 1.00f, kStyleStd,    0},
    {":",  NULL, NULL, 0x33, kModShift, 0, 0, 0, 1.00f, kStyleStd,    0},
    {";",  NULL, NULL, 0x33, 0,         0, 0, 0, 1.00f, kStyleStd,    0},
    {"(",  NULL, NULL, 0x26, kModShift, 0, 0, 0, 1.00f, kStyleStd,    0},
    {")",  NULL, NULL, 0x27, kModShift, 0, 0, 0, 1.00f, kStyleStd,    0},
    {"$",  NULL, NULL, 0x21, kModShift, 0, 0, 0, 1.00f, kStyleStd,    0},
    {"&",  NULL, NULL, 0x24, kModShift, 0, 0, 0, 1.00f, kStyleStd,    0},
    {"@",  NULL, NULL, 0x1F, kModShift, 0, 0, 0, 1.00f, kStyleStd,    0},
    {NULL, "return.left", NULL, 0x28, 0, 0, 0, 0, 1.65f, kStyleAccent, 0},
};

static const KeySpec kNumRow3[] = {
    {"#+=", NULL, NULL, 0,    0,         0, 0, kActLayerSym, 1.35f, kStyleFunc, 0},
    {".",   NULL, NULL, 0x37, 0,         0, 0, 0,            1.00f, kStyleStd,  0},
    {",",   NULL, NULL, 0x36, 0,         0, 0, 0,            1.00f, kStyleStd,  0},
    {"?",   NULL, NULL, 0x38, kModShift, 0, 0, 0,            1.00f, kStyleStd,  0},
    {"!",   NULL, NULL, 0x1E, kModShift, 0, 0, 0,            1.00f, kStyleStd,  0},
    {"'",   NULL, NULL, 0x34, 0,         0, 0, 0,            1.00f, kStyleStd,  0},
    {"\"",  NULL, NULL, 0x34, kModShift, 0, 0, 0,            1.00f, kStyleStd,  0},
    {"_",   NULL, NULL, 0x2D, kModShift, 0, 0, 0,            1.00f, kStyleStd,  0},
    {"=",   NULL, NULL, 0x2E, 0,         0, 0, 0,            0.90f, kStyleStd,  0},
    {"+",   NULL, NULL, 0x2E, kModShift, 0, 0, 0,            0.90f, kStyleStd,  0},
};

static const KeySpec kNumRow4[] = {
    {"ABC", NULL, NULL,  0,    0, 0, 0, kActLayerABC, 1.35f, kStyleFunc,  0},
    {NULL, "globe", NULL, 0,   0, 0, 0, kActGlobe,    1.00f, kStyleFunc,  0},
    {NULL, "command", NULL, 0, 0, 0, 0, kActCmd,      1.00f, kStyleFunc,  0},
    {"123", NULL, NULL,  0x2C, 0, 0, 0, 0,            4.10f, kStyleSpace, 0},
    {NULL, "arrow.left",  NULL, 0x50, 0, 0, 0, 0,     1.00f, kStyleFunc,  1},
    {NULL, "arrow.right", NULL, 0x4F, 0, 0, 0, 0,     1.00f, kStyleFunc,  1},
    {NULL, "keyboard.chevron.compact.down", NULL, 0, 0, 0, 0, kActDismiss, 1.20f, kStyleFunc, 0},
};

// #+= Symbols Layer
static const KeySpec kSymRow1[] = {
    {"[", NULL, NULL, 0x2F, 0,         0, 0, 0, 1.00f, kStyleStd,  0},
    {"]", NULL, NULL, 0x30, 0,         0, 0, 0, 1.00f, kStyleStd,  0},
    {"{", NULL, NULL, 0x2F, kModShift, 0, 0, 0, 1.00f, kStyleStd,  0},
    {"}", NULL, NULL, 0x30, kModShift, 0, 0, 0, 1.00f, kStyleStd,  0},
    {"#", NULL, NULL, 0x20, kModShift, 0, 0, 0, 1.00f, kStyleStd,  0},
    {"%", NULL, NULL, 0x22, kModShift, 0, 0, 0, 1.00f, kStyleStd,  0},
    {"^", NULL, NULL, 0x23, kModShift, 0, 0, 0, 1.00f, kStyleStd,  0},
    {"*", NULL, NULL, 0x25, kModShift, 0, 0, 0, 1.00f, kStyleStd,  0},
    {"+", NULL, NULL, 0x2E, kModShift, 0, 0, 0, 1.00f, kStyleStd,  0},
    {"=", NULL, NULL, 0x2E, 0,         0, 0, 0, 1.00f, kStyleStd,  0},
    {NULL, "delete.left", NULL, 0x2A, 0, 0, 0, 0, 1.15f, kStyleFunc, 1},
};

static const KeySpec kSymRow2[] = {
    {"_",  NULL, NULL, 0x2D, kModShift, 0, 0, 0, 1.00f, kStyleStd,    0},
    {"\\", NULL, NULL, 0x31, 0,         0, 0, 0, 1.00f, kStyleStd,    0},
    {"|",  NULL, NULL, 0x31, kModShift, 0, 0, 0, 1.00f, kStyleStd,    0},
    {"~",  NULL, NULL, 0x35, kModShift, 0, 0, 0, 1.00f, kStyleStd,    0},
    {"<",  NULL, NULL, 0x36, kModShift, 0, 0, 0, 1.00f, kStyleStd,    0},
    {">",  NULL, NULL, 0x37, kModShift, 0, 0, 0, 1.00f, kStyleStd,    0},
    {"`",  NULL, NULL, 0x35, 0,         0, 0, 0, 1.00f, kStyleStd,    0},
    {"/",  NULL, NULL, 0x38, 0,         0, 0, 0, 1.00f, kStyleStd,    0},
    {"?",  NULL, NULL, 0x38, kModShift, 0, 0, 0, 1.00f, kStyleStd,    0},
    {NULL, "return.left", NULL, 0x28, 0, 0, 0, 0, 1.65f, kStyleAccent, 0},
};

static const KeySpec kSymRow3[] = {
    {"123", NULL, NULL, 0,    0,         0, 0, kActLayer123, 1.35f, kStyleFunc, 0},
    {".",   NULL, NULL, 0x37, 0,         0, 0, 0,            1.00f, kStyleStd,  0},
    {",",   NULL, NULL, 0x36, 0,         0, 0, 0,            1.00f, kStyleStd,  0},
    {";",   NULL, NULL, 0x33, 0,         0, 0, 0,            1.00f, kStyleStd,  0},
    {":",   NULL, NULL, 0x33, kModShift, 0, 0, 0,            1.00f, kStyleStd,  0},
    {"(",   NULL, NULL, 0x26, kModShift, 0, 0, 0,            1.00f, kStyleStd,  0},
    {")",   NULL, NULL, 0x27, kModShift, 0, 0, 0,            1.00f, kStyleStd,  0},
    {"\"",  NULL, NULL, 0x34, kModShift, 0, 0, 0,            1.00f, kStyleStd,  0},
    {"'",   NULL, NULL, 0x34, 0,         0, 0, 0,            0.90f, kStyleStd,  0},
    {"!",   NULL, NULL, 0x1E, kModShift, 0, 0, 0,            0.90f, kStyleStd,  0},
};

typedef struct {
    const KeySpec *keys;
    int count;
    float sideInset;
} RowSpec;

typedef struct {
    NSRect rect;
    KeySpec spec;
} DrawnKey;

// -----------------------------------------------------------------------------
// Native SF Symbol Helper
// -----------------------------------------------------------------------------
static NSImage *baldurSymbolImage(NSString *name, CGFloat ptSize, NSFontWeight weight, NSColor *tint) {
    NSImage *img = [NSImage imageWithSystemSymbolName:name accessibilityDescription:nil];
    if (!img) return nil;
    NSImageSymbolConfiguration *cfg = [NSImageSymbolConfiguration configurationWithPointSize:ptSize weight:weight];
    img = [img imageWithSymbolConfiguration:cfg];
    if (!tint) return img;
    NSImage *tinted = [[NSImage alloc] initWithSize:img.size];
    [tinted lockFocus];
    [img drawAtPoint:NSZeroPoint fromRect:NSZeroRect operation:NSCompositingOperationSourceOver fraction:1.0];
    [tint set];
    NSRectFillUsingOperation(NSMakeRect(0, 0, img.size.width, img.size.height), NSCompositingOperationSourceAtop);
    [tinted unlockFocus];
    return tinted;
}

// -----------------------------------------------------------------------------
// Liquid Glass Keyboard Keyplane View (NSView over NSVisualEffectView)
// -----------------------------------------------------------------------------
// Direct-Touch NSGestureRecognizer (macOS 27.3 AppKit routes direct touches inside
// non-activating panels reliably through NSGestureRecognizer with allowedTouchTypes = Direct!)
@class BaldurGlassKeyView;
@interface BaldurDirectTouchGR : NSGestureRecognizer
@property (nonatomic, weak) BaldurGlassKeyView *keyView;
- (instancetype)initWithKeyView:(BaldurGlassKeyView *)kv;
@end

@interface BaldurGlassKeyView : NSView
@property (nonatomic, strong) BaldurHidKbd *hid;
@property (nonatomic, assign) BOOL dockedMode;
@property (nonatomic, copy) void (^onHideRequested)(void);
@property (nonatomic, copy) void (^onToggleDockMode)(void);
@property (nonatomic, copy) void (^onUserResized)(NSSize newSize);
- (void)handleDirectTouchEvent:(NSEvent *)event phase:(NSTouchPhase)phase;
- (BOOL)hasActiveDirectContact;
@end

@implementation BaldurDirectTouchGR
- (instancetype)initWithKeyView:(BaldurGlassKeyView *)kv {
    self = [super initWithTarget:nil action:nil];
    if (self) {
        _keyView = kv;
        self.allowedTouchTypes = NSTouchTypeMaskDirect;
        self.delaysPrimaryMouseButtonEvents = NO;
    }
    return self;
}
- (void)touchesBeganWithEvent:(NSEvent *)event {
    [self.keyView handleDirectTouchEvent:event phase:NSTouchPhaseBegan];
    if (self.state == NSGestureRecognizerStatePossible) self.state = NSGestureRecognizerStateBegan;
    else if (self.state == NSGestureRecognizerStateBegan || self.state == NSGestureRecognizerStateChanged) self.state = NSGestureRecognizerStateChanged;
}
- (void)touchesMovedWithEvent:(NSEvent *)event {
    [self.keyView handleDirectTouchEvent:event phase:NSTouchPhaseMoved];
    if (self.state == NSGestureRecognizerStateBegan || self.state == NSGestureRecognizerStateChanged) self.state = NSGestureRecognizerStateChanged;
}
- (void)touchesEndedWithEvent:(NSEvent *)event {
    [self.keyView handleDirectTouchEvent:event phase:NSTouchPhaseEnded];
    if (![self.keyView hasActiveDirectContact]) self.state = NSGestureRecognizerStateEnded;
}
- (void)touchesCancelledWithEvent:(NSEvent *)event {
    [self.keyView handleDirectTouchEvent:event phase:NSTouchPhaseCancelled];
    if (![self.keyView hasActiveDirectContact]) self.state = NSGestureRecognizerStateCancelled;
}
@end

@implementation BaldurGlassKeyView {
    int _layer;          // 0=ABC, 1=123, 2=#+=
    int _shiftState;     // 0=off, 1=one-shot, 2=caps
    BOOL _ctrlOn, _altOn, _cmdOn, _fnOn;
    NSTimeInterval _lastShiftTap;

    DrawnKey _keys[64];
    int _keyCount;
    NSRect _grabberRect;
    NSRect _resizeGripRect;

    int _pressedIdx;
    BOOL _flickEngaged;
    NSPoint _downViewPt;
    NSTimer *_repeatTimer;

    BOOL _draggingWin;
    BOOL _resizingWin;
    NSPoint _dragStartScreen;
    NSRect _dragStartFrame;
    id _activeTouchId;
    NSTimeInterval _lastDirectTouchTime;
    int _inputLogCount;
}

- (instancetype)initWithFrame:(NSRect)frame {
    self = [super initWithFrame:frame];
    if (self) {
        _pressedIdx = -1;
        self.wantsLayer = YES;
        self.layer.backgroundColor = [NSColor clearColor].CGColor;
        self.allowedTouchTypes = NSTouchTypeMaskDirect;
        [self addGestureRecognizer:[[BaldurDirectTouchGR alloc] initWithKeyView:self]];
    }
    return self;
}

- (BOOL)isFlipped { return YES; }
- (BOOL)isOpaque { return NO; }
- (BOOL)acceptsFirstMouse:(NSEvent *)event { (void)event; return YES; }
- (BOOL)acceptsFirstResponder { return NO; }
- (BOOL)mouseDownCanMoveWindow { return NO; }
- (BOOL)hasActiveDirectContact { return _activeTouchId != nil; }

- (void)buildLayout {
    _keyCount = 0;
    NSRect b = self.bounds;
    CGFloat padX = self.dockedMode ? 10.0 : 8.0;
    CGFloat padTop = 7.0;
    CGFloat grabH = self.dockedMode ? 4.0 : 12.0;
    CGFloat gapX = self.dockedMode ? 6.0 : 4.5;
    CGFloat gapY = self.dockedMode ? 6.5 : 5.0;

    RowSpec rows[5];
    if (_fnOn) {
        rows[0] = (RowSpec){ kTopBarFn, (int)(sizeof(kTopBarFn)/sizeof(KeySpec)), 0.0f };
    } else {
        rows[0] = (RowSpec){ kTopBarMain, (int)(sizeof(kTopBarMain)/sizeof(KeySpec)), 0.0f };
    }
    if (_layer == 0) {
        rows[1] = (RowSpec){ kAbcRow1, (int)(sizeof(kAbcRow1)/sizeof(KeySpec)), 0.0f };
        rows[2] = (RowSpec){ kAbcRow2, (int)(sizeof(kAbcRow2)/sizeof(KeySpec)), self.dockedMode ? 12.0f : 5.0f };
        rows[3] = (RowSpec){ kAbcRow3, (int)(sizeof(kAbcRow3)/sizeof(KeySpec)), 0.0f };
        rows[4] = (RowSpec){ kAbcRow4, (int)(sizeof(kAbcRow4)/sizeof(KeySpec)), 0.0f };
    } else if (_layer == 1) {
        rows[1] = (RowSpec){ kNumRow1, (int)(sizeof(kNumRow1)/sizeof(KeySpec)), 0.0f };
        rows[2] = (RowSpec){ kNumRow2, (int)(sizeof(kNumRow2)/sizeof(KeySpec)), self.dockedMode ? 12.0f : 5.0f };
        rows[3] = (RowSpec){ kNumRow3, (int)(sizeof(kNumRow3)/sizeof(KeySpec)), 0.0f };
        rows[4] = (RowSpec){ kNumRow4, (int)(sizeof(kNumRow4)/sizeof(KeySpec)), 0.0f };
    } else {
        rows[1] = (RowSpec){ kSymRow1, (int)(sizeof(kSymRow1)/sizeof(KeySpec)), 0.0f };
        rows[2] = (RowSpec){ kSymRow2, (int)(sizeof(kSymRow2)/sizeof(KeySpec)), self.dockedMode ? 12.0f : 5.0f };
        rows[3] = (RowSpec){ kSymRow3, (int)(sizeof(kSymRow3)/sizeof(KeySpec)), 0.0f };
        rows[4] = (RowSpec){ kNumRow4, (int)(sizeof(kNumRow4)/sizeof(KeySpec)), 0.0f };
    }

    CGFloat availH = b.size.height - padTop - grabH - gapY * 4.0;
    CGFloat topBarH = round(MAX(22.0, availH * 0.145));
    CGFloat mainRowH = floor((availH - topBarH) / 4.0);
    CGFloat y = padTop;

    for (int r = 0; r < 5; ++r) {
        CGFloat rowH = (r == 0) ? topBarH : mainRowH;
        float totalW = 0.0f;
        for (int i = 0; i < rows[r].count; ++i) totalW += rows[r].keys[i].weight;
        CGFloat innerX = padX + rows[r].sideInset;
        CGFloat innerW = b.size.width - 2.0 * padX - rows[r].sideInset;
        CGFloat usableW = innerW - gapX * (rows[r].count - 1);
        CGFloat x = innerX;
        for (int i = 0; i < rows[r].count && _keyCount < 64; ++i) {
            CGFloat kw = usableW * (rows[r].keys[i].weight / totalW);
            _keys[_keyCount].rect = NSMakeRect(x, y, kw, rowH);
            _keys[_keyCount].spec = rows[r].keys[i];
            _keyCount++;
            x += kw + gapX;
        }
        y += rowH + gapY;
    }

    // Bottom drag grabber capsule (floating mode) + subtle bottom-right resize grip
    _grabberRect = NSMakeRect(b.size.width * 0.5 - 32.0, b.size.height - 9.0, 64.0, 4.0);
    _resizeGripRect = NSMakeRect(b.size.width - 18.0, b.size.height - 18.0, 18.0, 18.0);
}

- (BOOL)isKeyActive:(const KeySpec *)sp {
    switch (sp->action) {
        case kActShift: return _shiftState > 0;
        case kActCtrl:  return _ctrlOn;
        case kActAlt:   return _altOn;
        case kActCmd:   return _cmdOn;
        case kActFn:    return _fnOn;
        default:        return NO;
    }
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    [self buildLayout];
    NSRect b = self.bounds;

    // Rich dark glass card backing + subtle Liquid Glass top specular sheen + crisp inner hairline border
    NSBezierPath *outer = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(b, 0.5, 0.5)
                                                          xRadius:18.0 yRadius:18.0];
    [[NSColor colorWithSRGBRed:0.10 green:0.11 blue:0.14 alpha:0.86] setFill];
    [outer fill];
    NSGradient *sheen = [[NSGradient alloc]
        initWithStartingColor:[NSColor colorWithWhite:1.0 alpha:0.13]
                  endingColor:[NSColor colorWithWhite:1.0 alpha:0.0]];
    [NSGraphicsContext saveGraphicsState];
    [outer addClip];
    [sheen drawInRect:NSMakeRect(0, 0, b.size.width, 32.0) angle:90.0];
    [NSGraphicsContext restoreGraphicsState];

    [[NSColor colorWithWhite:1.0 alpha:0.24] setStroke];
    outer.lineWidth = 1.0;
    [outer stroke];

    CGFloat scale = MAX(0.75, MIN(1.35, b.size.height / 238.0));

    for (int i = 0; i < _keyCount; ++i) {
        NSRect kr = _keys[i].rect;
        const KeySpec *sp = &_keys[i].spec;
        BOOL pressed = (i == _pressedIdx);
        BOOL active = [self isKeyActive:sp];
        BOOL flicking = (pressed && _flickEngaged && sp->flickLabel != NULL);

        CGFloat corner = (sp->style == kStyleTopBar) ? 6.5 : 7.5;
        NSColor *fill = nil;
        NSColor *stroke = nil;
        NSColor *fg = [NSColor colorWithWhite:0.98 alpha:0.96];

        if (sp->style == kStyleAccent) {
            // Bright iOS/iPadOS blue Return & Floating/Docked mode button
            fill = pressed
                ? [NSColor colorWithSRGBRed:0.26 green:0.65 blue:1.00 alpha:0.98]
                : [NSColor colorWithSRGBRed:0.04 green:0.52 blue:1.00 alpha:0.92];
            stroke = [NSColor colorWithWhite:1.0 alpha:0.28];
            fg = [NSColor whiteColor];
        } else if (active) {
            fill = [NSColor colorWithSRGBRed:0.08 green:0.52 blue:1.00 alpha:0.78];
            stroke = [NSColor colorWithWhite:1.0 alpha:0.35];
            fg = [NSColor whiteColor];
        } else if (sp->style == kStyleTopBar) {
            fill = pressed
                ? [NSColor colorWithWhite:1.0 alpha:0.34]
                : [NSColor colorWithWhite:1.0 alpha:0.10];
            stroke = [NSColor colorWithWhite:1.0 alpha:0.12];
            fg = [NSColor colorWithWhite:0.96 alpha:0.92];
        } else if (sp->style == kStyleFunc) {
            fill = pressed
                ? [NSColor colorWithWhite:1.0 alpha:0.34]
                : [NSColor colorWithWhite:0.08 alpha:0.26];
            stroke = [NSColor colorWithWhite:1.0 alpha:0.12];
            fg = [NSColor colorWithWhite:0.96 alpha:0.94];
        } else if (sp->style == kStyleSpace) {
            fill = pressed
                ? [NSColor colorWithWhite:1.0 alpha:0.36]
                : [NSColor colorWithWhite:1.0 alpha:0.16];
            stroke = [NSColor colorWithWhite:1.0 alpha:0.18];
            fg = [NSColor colorWithWhite:0.95 alpha:0.86];
        } else {
            // Standard glass keycap
            fill = pressed
                ? [NSColor colorWithWhite:1.0 alpha:0.42]
                : [NSColor colorWithWhite:1.0 alpha:0.20];
            stroke = [NSColor colorWithWhite:1.0 alpha:0.16];
        }

        // Subtle bottom keycap bevel shadow
        NSBezierPath *shadowP = [NSBezierPath bezierPathWithRoundedRect:NSMakeRect(kr.origin.x, kr.origin.y + 1.0, kr.size.width, kr.size.height)
                                                                xRadius:corner yRadius:corner];
        [[NSColor colorWithWhite:0.0 alpha:0.28] setFill];
        [shadowP fill];

        NSBezierPath *kp = [NSBezierPath bezierPathWithRoundedRect:kr xRadius:corner yRadius:corner];
        [fill setFill];
        [kp fill];
        [stroke setStroke];
        kp.lineWidth = 0.6;
        [kp stroke];

        // Draw top-left secondary flick hint (e.g. 1..0, @#$&*()'"+-/!?)
        if (sp->flickLabel) {
            NSString *fl = [NSString stringWithUTF8String:sp->flickLabel];
            CGFloat flSize = flicking ? round(16.0 * scale) : round(9.5 * scale);
            NSFont *flFont = [NSFont systemFontOfSize:flSize weight:(flicking ? NSFontWeightSemibold : NSFontWeightRegular)];
            NSColor *flColor = flicking
                ? [NSColor whiteColor]
                : [NSColor colorWithWhite:0.92 alpha:0.54];
            NSDictionary *fa = @{ NSFontAttributeName: flFont, NSForegroundColorAttributeName: flColor };
            NSSize fsz = [fl sizeWithAttributes:fa];
            if (flicking) {
                [fl drawAtPoint:NSMakePoint(kr.origin.x + (kr.size.width - fsz.width) * 0.5,
                                            kr.origin.y + (kr.size.height - fsz.height) * 0.5)
                 withAttributes:fa];
                continue;
            } else {
                [fl drawAtPoint:NSMakePoint(kr.origin.x + 3.5, kr.origin.y + 1.5) withAttributes:fa];
            }
        }

        // Native SF Symbol or Crisp Text Label
        const char *symName = sp->sfSymbol;
        if (sp->action == kActShift) {
            if (_shiftState == 2) symName = "capslock.fill";
            else if (_shiftState == 1) symName = "shift.fill";
            else symName = "shift";
        } else if (sp->action == kActDockToggle) {
            symName = self.dockedMode ? "pip" : "rectangle.bottomthird.inset.filled";
        }

        if (symName) {
            CGFloat symPt = (sp->style == kStyleTopBar) ? round(11.5 * scale) : round(14.5 * scale);
            NSImage *img = baldurSymbolImage([NSString stringWithUTF8String:symName], symPt, NSFontWeightMedium, fg);
            if (img) {
                NSSize isz = img.size;
                NSRect dst = NSMakeRect(round(kr.origin.x + (kr.size.width - isz.width) * 0.5),
                                        round(kr.origin.y + (kr.size.height - isz.height) * 0.5),
                                        isz.width, isz.height);
                [img drawInRect:dst fromRect:NSZeroRect operation:NSCompositingOperationSourceOver fraction:1.0 respectFlipped:YES hints:nil];
                continue;
            }
        }

        if (sp->label) {
            NSString *txt = [NSString stringWithUTF8String:sp->label];
            if (_layer == 0 && _shiftState > 0 && txt.length == 1) {
                unichar ch = [txt characterAtIndex:0];
                if (ch >= 'a' && ch <= 'z') txt = [txt uppercaseString];
            }
            if (sp->style == kStyleSpace) {
                txt = (_layer == 0) ? @"ABC" : (_layer == 1 ? @"123" : @"#+=");
            }
            CGFloat pt = (sp->style == kStyleTopBar)
                ? round(10.5 * scale)
                : ((txt.length > 1) ? round(11.5 * scale) : round(15.5 * scale));
            NSFont *font = [NSFont systemFontOfSize:pt
                                             weight:(sp->style == kStyleStd ? NSFontWeightRegular : NSFontWeightMedium)];
            NSDictionary *attrs = @{ NSFontAttributeName: font, NSForegroundColorAttributeName: fg };
            NSSize tsz = [txt sizeWithAttributes:attrs];
            CGFloat yOff = (sp->flickLabel != NULL) ? 3.5 * scale : 0.0;
            [txt drawAtPoint:NSMakePoint(kr.origin.x + (kr.size.width - tsz.width) * 0.5,
                                         kr.origin.y + (kr.size.height - tsz.height) * 0.5 + yOff)
              withAttributes:attrs];
        }
    }

    // Bottom iPadOS grabber pill in floating mode + subtle HID connection status dot
    if (!self.dockedMode) {
        NSBezierPath *gp = [NSBezierPath bezierPathWithRoundedRect:_grabberRect xRadius:2.0 yRadius:2.0];
        [[NSColor colorWithWhite:1.0 alpha:0.35] setFill];
        [gp fill];
    }
    NSRect dotR = NSMakeRect(10.0, b.size.height - 9.0, 5.0, 5.0);
    NSColor *dotC = self.hid.connected
        ? [NSColor colorWithSRGBRed:0.20 green:0.84 blue:0.42 alpha:0.85]
        : [NSColor colorWithSRGBRed:0.95 green:0.28 blue:0.24 alpha:0.85];
    [dotC setFill];
    [[NSBezierPath bezierPathWithOvalInRect:dotR] fill];
}

- (void)stopRepeat {
    [_repeatTimer invalidate];
    _repeatTimer = nil;
}

- (void)emitKeySpec:(const KeySpec *)sp useFlick:(BOOL)useFlick {
    if (sp->action != kActNone) {
        switch (sp->action) {
            case kActShift: {
                NSTimeInterval now = [NSDate timeIntervalSinceReferenceDate];
                if (_shiftState == 1 && (now - _lastShiftTap) < 0.35) _shiftState = 2;
                else if (_shiftState == 0) _shiftState = 1;
                else _shiftState = 0;
                _lastShiftTap = now;
                [self setNeedsDisplay:YES];
                return;
            }
            case kActCtrl:  _ctrlOn = !_ctrlOn; [self setNeedsDisplay:YES]; return;
            case kActAlt:   _altOn  = !_altOn;  [self setNeedsDisplay:YES]; return;
            case kActCmd:   _cmdOn  = !_cmdOn;  [self setNeedsDisplay:YES]; return;
            case kActFn:    _fnOn   = !_fnOn;   [self setNeedsDisplay:YES]; return;
            case kActLayerABC: _layer = 0; [self setNeedsDisplay:YES]; return;
            case kActLayer123: _layer = 1; [self setNeedsDisplay:YES]; return;
            case kActLayerSym: _layer = 2; [self setNeedsDisplay:YES]; return;
            case kActDockToggle:
                if (self.onToggleDockMode) self.onToggleDockMode();
                return;
            case kActGlobe:
                // Switch macOS input source via Ctrl+Space
                [self.hid sendMods:kModCtrl key:0x2C];
                return;
            case kActDismiss:
                if (self.onHideRequested) self.onHideRequested();
                return;
            default:
                return;
        }
    }

    uint8_t hid = (useFlick && sp->flickHid) ? sp->flickHid : sp->hid;
    uint8_t mods = (useFlick && sp->flickHid) ? sp->flickMods : sp->mods;
    if (!useFlick && _shiftState > 0) mods |= kModShift;
    if (_ctrlOn) mods |= kModCtrl;
    if (_altOn)  mods |= kModAlt;
    if (_cmdOn)  mods |= kModCmd;

    [self.hid sendMods:mods key:hid];

    BOOL changed = NO;
    if (_shiftState == 1) { _shiftState = 0; changed = YES; }
    if (_ctrlOn) { _ctrlOn = NO; changed = YES; }
    if (_altOn)  { _altOn  = NO; changed = YES; }
    if (_cmdOn)  { _cmdOn  = NO; changed = YES; }
    if (changed) [self setNeedsDisplay:YES];
}

- (int)hitTestKey:(NSPoint)p {
    for (int i = 0; i < _keyCount; ++i) {
        if (NSPointInRect(p, _keys[i].rect)) return i;
    }
    return -1;
}

- (NSPoint)screenPointForViewPoint:(NSPoint)p {
    NSPoint winPt = [self convertPoint:p toView:nil];
    return [self.window convertPointToScreen:winPt];
}

- (void)handlePressAtPoint:(NSPoint)p screenPoint:(NSPoint)scrPt source:(const char *)src {
    [self buildLayout];
    _downViewPt = p;
    _flickEngaged = NO;

    if (_inputLogCount < 25) {
        _inputLogCount++;
        oskLog("BaldurKeyView: press[%s] pt=(%.1f,%.1f) bounds=(%.0fx%.0f)",
               src, p.x, p.y, self.bounds.size.width, self.bounds.size.height);
    }

    // Bottom-right corner drag resize (floating mode)
    if (!self.dockedMode && NSPointInRect(p, _resizeGripRect)) {
        _resizingWin = YES;
        _dragStartScreen = scrPt;
        _dragStartFrame = self.window.frame;
        return;
    }

    // Bottom grabber bar drag to move floating keyboard
    if (!self.dockedMode && p.y >= self.bounds.size.height - 16.0) {
        _draggingWin = YES;
        _dragStartScreen = scrPt;
        _dragStartFrame = self.window.frame;
        return;
    }

    int idx = [self hitTestKey:p];
    if (idx < 0) {
        if (!self.dockedMode) {
            _draggingWin = YES;
            _dragStartScreen = scrPt;
            _dragStartFrame = self.window.frame;
        }
        return;
    }

    _pressedIdx = idx;
    [self setNeedsDisplay:YES];

    const KeySpec sp = _keys[idx].spec;
    // Repeatable keys (Backspace, Arrows) fire immediately & repeat while held
    if (sp.repeatable) {
        [self emitKeySpec:&sp useFlick:NO];
        [self stopRepeat];
        __weak typeof(self) weakSelf = self;
        _repeatTimer = [NSTimer scheduledTimerWithTimeInterval:0.32 repeats:NO block:^(NSTimer *t) {
            (void)t;
            BaldurGlassKeyView *s = weakSelf;
            if (!s || s->_pressedIdx != idx) return;
            s->_repeatTimer = [NSTimer scheduledTimerWithTimeInterval:0.07 repeats:YES block:^(NSTimer *t2) {
                (void)t2;
                BaldurGlassKeyView *s2 = weakSelf;
                if (!s2 || s2->_pressedIdx != idx) { [t2 invalidate]; return; }
                [s2 emitKeySpec:&sp useFlick:NO];
            }];
        }];
    }
}

- (void)handleMoveAtPoint:(NSPoint)p screenPoint:(NSPoint)scrPt {
    if (_resizingWin) {
        CGFloat dx = scrPt.x - _dragStartScreen.x;
        CGFloat dy = _dragStartScreen.y - scrPt.y;
        NSScreen *scr = [NSScreen mainScreen];
        NSRect vf = scr ? scr.visibleFrame : NSMakeRect(0, 0, 952, 1520);
        CGFloat newW = round(MAX(340.0, MIN(vf.size.width - 16.0, _dragStartFrame.size.width + dx)));
        CGFloat newH = round(MAX(205.0, MIN(400.0, _dragStartFrame.size.height + dy)));
        CGFloat newY = NSMaxY(_dragStartFrame) - newH;
        [self.window setFrame:NSMakeRect(_dragStartFrame.origin.x, newY, newW, newH) display:YES];
        if (self.onUserResized) self.onUserResized(NSMakeSize(newW, newH));
        return;
    }
    if (_draggingWin) {
        CGFloat dx = scrPt.x - _dragStartScreen.x;
        CGFloat dy = scrPt.y - _dragStartScreen.y;
        [self.window setFrameOrigin:NSMakePoint(_dragStartFrame.origin.x + dx, _dragStartFrame.origin.y + dy)];
        return;
    }

    if (_pressedIdx >= 0 && _pressedIdx < _keyCount) {
        CGFloat dy = p.y - _downViewPt.y;
        CGFloat dx = fabs(p.x - _downViewPt.x);
        const KeySpec *sp = &_keys[_pressedIdx].spec;

        // iPadOS Key Flick: downward swipe >= 13pt triggers top-left secondary glyph!
        if (sp->flickLabel != NULL) {
            BOOL wantFlick = (dy >= 13.0 && dy > dx * 1.1);
            if (wantFlick != _flickEngaged) {
                _flickEngaged = wantFlick;
                [self setNeedsDisplay:YES];
            }
        } else if (!self.dockedMode && sp->style == kStyleTopBar && (dx > 12.0 || fabs(dy) > 12.0)) {
            _pressedIdx = -1;
            [self stopRepeat];
            _draggingWin = YES;
            _dragStartScreen = scrPt;
            _dragStartFrame = self.window.frame;
            [self setNeedsDisplay:YES];
        }
    }
}

- (void)handleRelease {
    [self stopRepeat];
    if (_resizingWin) { _resizingWin = NO; return; }
    if (_draggingWin) { _draggingWin = NO; return; }

    if (_pressedIdx >= 0 && _pressedIdx < _keyCount) {
        const KeySpec sp = _keys[_pressedIdx].spec;
        BOOL useFlick = _flickEngaged;
        _pressedIdx = -1;
        _flickEngaged = NO;
        [self setNeedsDisplay:YES];
        if (!sp.repeatable) {
            [self emitKeySpec:&sp useFlick:useFlick];
        }
    }
}

// Direct-Touch handler invoked by BaldurDirectTouchGR (with coalesced fast-tap recovery!)
- (void)handleDirectTouchEvent:(NSEvent *)event phase:(NSTouchPhase)phase {
    _lastDirectTouchTime = [NSDate timeIntervalSinceReferenceDate];
    NSSet<NSTouch *> *touches = [event touchesMatchingPhase:phase inView:self];
    NSTouch *t = [touches anyObject];
    if (!t) return;
    NSPoint p = [t locationInView:self];
    NSPoint scrPt = [self screenPointForViewPoint:p];

    if (phase == NSTouchPhaseBegan) {
        _activeTouchId = t.identity;
        [self handlePressAtPoint:p screenPoint:scrPt source:"directGR"];
    } else if (phase == NSTouchPhaseMoved) {
        if (!_activeTouchId) {
            _activeTouchId = t.identity;
            [self handlePressAtPoint:p screenPoint:scrPt source:"directGR-move"];
        }
        if ([t.identity isEqual:_activeTouchId]) {
            [self handleMoveAtPoint:p screenPoint:scrPt];
        }
    } else if (phase == NSTouchPhaseEnded) {
        // Recover very fast taps where AppKit coalesced .began + .ended into one .ended event
        if (!_activeTouchId && _pressedIdx < 0 && !_draggingWin && !_resizingWin) {
            [self handlePressAtPoint:p screenPoint:scrPt source:"directGR-end"];
        }
        if (!_activeTouchId || [t.identity isEqual:_activeTouchId]) {
            _activeTouchId = nil;
            [self handleRelease];
        }
    } else if (phase == NSTouchPhaseCancelled) {
        _activeTouchId = nil;
        [self stopRepeat];
        _resizingWin = NO;
        _draggingWin = NO;
        _pressedIdx = -1;
        _flickEngaged = NO;
        [self setNeedsDisplay:YES];
    }
}

// Mouse fallback (deduplicated against direct touch within 180 ms)
- (void)mouseDown:(NSEvent *)event {
    if (([NSDate timeIntervalSinceReferenceDate] - _lastDirectTouchTime) < 0.18) return;
    NSPoint p = [self convertPoint:event.locationInWindow fromView:nil];
    [self handlePressAtPoint:p screenPoint:[NSEvent mouseLocation] source:"mouse"];
}

- (void)mouseDragged:(NSEvent *)event {
    if (([NSDate timeIntervalSinceReferenceDate] - _lastDirectTouchTime) < 0.18) return;
    NSPoint p = [self convertPoint:event.locationInWindow fromView:nil];
    [self handleMoveAtPoint:p screenPoint:[NSEvent mouseLocation]];
}

- (void)mouseUp:(NSEvent *)event {
    (void)event;
    if (([NSDate timeIntervalSinceReferenceDate] - _lastDirectTouchTime) < 0.18) return;
    [self handleRelease];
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
// Liquid Glass Volume OSD & Rotation HUD
// -----------------------------------------------------------------------------
@interface BaldurVolOsdView : NSView
@property (nonatomic, assign) int levelPct;
@property (nonatomic, copy) NSString *subtitle;
@end

@implementation BaldurVolOsdView
- (BOOL)isFlipped { return YES; }
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = self.bounds;
    NSBezierPath *bg = [NSBezierPath bezierPathWithRoundedRect:b xRadius:16.0 yRadius:16.0];
    [[NSColor colorWithSRGBRed:0.10 green:0.11 blue:0.14 alpha:0.90] setFill];
    [bg fill];
    [[NSColor colorWithWhite:1.0 alpha:0.20] setStroke];
    bg.lineWidth = 1.0;
    [bg stroke];

    NSString *sym = (_levelPct <= 0) ? @"speaker.slash.fill" : (_levelPct < 40 ? @"speaker.wave.1.fill" : @"speaker.wave.3.fill");
    NSImage *icon = baldurSymbolImage(sym, 20.0, NSFontWeightMedium, [NSColor whiteColor]);
    if (icon) {
        NSSize isz = icon.size;
        [icon drawInRect:NSMakeRect(16.0, round((b.size.height - isz.height) * 0.5) - 6.0, isz.width, isz.height)];
    }

    CGFloat barX = 48.0, barW = b.size.width - 64.0, barY = 20.0, barH = 8.0;
    NSBezierPath *track = [NSBezierPath bezierPathWithRoundedRect:NSMakeRect(barX, barY, barW, barH) xRadius:4.0 yRadius:4.0];
    [[NSColor colorWithWhite:1.0 alpha:0.22] setFill];
    [track fill];

    CGFloat fillW = barW * MAX(0.0, MIN(1.0, (CGFloat)_levelPct / 100.0));
    if (fillW > 1.0) {
        NSBezierPath *fill = [NSBezierPath bezierPathWithRoundedRect:NSMakeRect(barX, barY, fillW, barH) xRadius:4.0 yRadius:4.0];
        [[NSColor colorWithSRGBRed:0.24 green:0.64 blue:1.00 alpha:0.96] setFill];
        [fill fill];
    }

    NSString *sub = _subtitle ?: [NSString stringWithFormat:@"音量 %d%%", _levelPct];
    NSDictionary *sa = @{
        NSFontAttributeName: [NSFont systemFontOfSize:11.0 weight:NSFontWeightMedium],
        NSForegroundColorAttributeName: [NSColor colorWithWhite:1.0 alpha:0.82],
    };
    [sub drawAtPoint:NSMakePoint(barX, barY + barH + 6.0) withAttributes:sa];
}
@end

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
    NSBezierPath *bg = [NSBezierPath bezierPathWithRoundedRect:b xRadius:18.0 yRadius:18.0];
    [[NSColor colorWithSRGBRed:0.10 green:0.11 blue:0.14 alpha:0.90] setFill];
    [bg fill];
    [[NSColor colorWithWhite:1.0 alpha:0.22] setStroke];
    bg.lineWidth = 1.0;
    [bg stroke];

    NSImage *icon = baldurSymbolImage(_symbolName ?: @"rectangle.landscape.rotate", 22.0, NSFontWeightMedium,
                                      [NSColor colorWithSRGBRed:0.35 green:0.72 blue:1.00 alpha:1.0]);
    CGFloat tx = 18.0;
    if (icon) {
        NSSize isz = icon.size;
        [icon drawInRect:NSMakeRect(16.0, round((b.size.height - isz.height) * 0.5), isz.width, isz.height)];
        tx = 16.0 + isz.width + 12.0;
    }
    NSDictionary *ta = @{
        NSFontAttributeName: [NSFont systemFontOfSize:13.5 weight:NSFontWeightSemibold],
        NSForegroundColorAttributeName: [NSColor whiteColor],
    };
    NSDictionary *sa = @{
        NSFontAttributeName: [NSFont systemFontOfSize:11.0 weight:NSFontWeightRegular],
        NSForegroundColorAttributeName: [NSColor colorWithWhite:1.0 alpha:0.74],
    };
    [_titleText ?: @"" drawAtPoint:NSMakePoint(tx, 12.0) withAttributes:ta];
    [_subtitleText ?: @"" drawAtPoint:NSMakePoint(tx, 31.0) withAttributes:sa];
}
@end

// -----------------------------------------------------------------------------
// App Controller
// -----------------------------------------------------------------------------
@interface BaldurOskApp : NSObject <NSApplicationDelegate>
@end

@implementation BaldurOskApp {
    BaldurHidKbd *_hid;
    NSPanel *_kbdPanel;
    NSVisualEffectView *_kbdGlass;
    BaldurGlassKeyView *_kbdView;
    NSPanel *_pillPanel;
    dispatch_queue_t _axQueue;
    volatile int32_t _axBusy;
    NSPanel *_volPanel;
    BaldurVolOsdView *_volView;
    NSTimer *_volHideTimer;
    NSPanel *_rotHudPanel;
    BaldurRotHudView *_rotHudView;
    NSTimer *_rotHudTimer;
    NSStatusItem *_statusItem;
    NSMenuItem *_autoRotateItem;
    NSMenuItem *_autoPopupItem;
    BOOL _visible;
    BOOL _docked;
    BOOL _rotLocked;
    BOOL _autoPopupEnabled;
    BOOL _autoShown;
    BOOL _userDismissedThisFocus;
    int _nonTextTicks;
    NSString *_lastTextFocusSig;
    int _axTrustedLogged;
    BOOL _displayAsleep;
    NSTimeInterval _lastWakeTime;
    int _lastRotDeg;
    CGFloat _floatW, _floatH;
    int _targetScalePct;
    BOOL _applyingScale;
    uint32_t _lastPowerShort;
    BOOL _pwrInitDone;
    uint32_t _lastVolUp;
    uint32_t _lastVolDn;
    BOOL _volInitDone;
    int _volPct;
    io_service_t _buttonsSvc;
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
    [self updateAutoRotateMenuItem];
}

- (void)updateAutoRotateMenuItem {
    if (!_autoRotateItem) return;
    _autoRotateItem.title = _rotLocked ? @"自动旋转：已锁定（点击解锁）" : @"自动旋转：已开启（点击锁定方向）";
    _autoRotateItem.state = _rotLocked ? NSControlStateValueOff : NSControlStateValueOn;
}

- (void)showRotationHud:(NSString *)title subtitle:(NSString *)subtitle symbol:(NSString *)symbol {
    if (getuid() == 0) return;
    if (!_rotHudPanel) {
        NSVisualEffectView *rg = nil;
        _rotHudPanel = [self makeGlassPanel:NSMakeRect(0, 0, 310, 58) cornerRadius:18.0 glassOut:&rg];
        _rotHudPanel.level = NSPopUpMenuWindowLevel + 1;
        _rotHudView = [[BaldurRotHudView alloc] initWithFrame:rg.bounds];
        _rotHudView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [rg addSubview:_rotHudView];
    }
    _rotHudView.symbolName = symbol;
    _rotHudView.titleText = title;
    _rotHudView.subtitleText = subtitle;
    [_rotHudView setNeedsDisplay:YES];
    NSScreen *scr = [NSScreen mainScreen];
    NSRect vf = scr ? scr.visibleFrame : NSMakeRect(0, 0, 952, 1520);
    CGFloat w = 310.0, h = 58.0;
    [_rotHudPanel setFrame:NSMakeRect(round(vf.origin.x + (vf.size.width - w) * 0.5),
                                      round(NSMaxY(vf) - h - 42.0), w, h)
                   display:YES];
    _rotHudPanel.alphaValue = 0.0;
    [_rotHudPanel orderFrontRegardless];
    [NSAnimationContext runAnimationGroup:^(NSAnimationContext *ctx) {
        ctx.duration = 0.18;
        self->_rotHudPanel.animator.alphaValue = 1.0;
    } completionHandler:nil];
    [_rotHudTimer invalidate];
    __weak typeof(self) weakSelf = self;
    _rotHudTimer = [NSTimer scheduledTimerWithTimeInterval:1.8 repeats:NO block:^(NSTimer *t) {
        (void)t;
        BaldurOskApp *s = weakSelf;
        if (!s) return;
        [NSAnimationContext runAnimationGroup:^(NSAnimationContext *ctx) {
            ctx.duration = 0.25;
            s->_rotHudPanel.animator.alphaValue = 0.0;
        } completionHandler:^{
            if (s->_rotHudPanel.alphaValue < 0.05) [s->_rotHudPanel orderOut:nil];
        }];
    }];
}

- (void)toggleAutoRotate:(id)sender {
    (void)sender;
    BOOL nextLocked = !_rotLocked;
    [self writeRotationLockedPref:nextLocked];
    if (nextLocked) {
        [self showRotationHud:@"方向已锁定"
                     subtitle:@"重力感应自动旋屏已暂停"
                       symbol:@"lock.rotation"];
    } else {
        [self showRotationHud:@"自动旋转已开启"
                     subtitle:@"6 轴 IMU 四向自动旋屏已恢复"
                       symbol:@"rectangle.landscape.rotate"];
    }
}

- (void)manualRotateItem:(NSMenuItem *)sender {
    int deg = (int)sender.tag;
    if (deg != 0 && deg != 90 && deg != 180 && deg != 270) return;
    [self writeRotationLockedPref:YES];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSTask *t = [[NSTask alloc] init];
        t.executableURL = [NSURL fileURLWithPath:@"/opt/baldur/libexec/sm8750-rotated"];
        t.arguments = @[ @"--set", [NSString stringWithFormat:@"%d", deg], @"--touch" ];
        [t launchAndReturnError:nil];
    });
}

- (void)requestRootPowerAction:(NSString *)cmd {
    oskLog("baldur-osk: requesting root power action=%s", cmd.UTF8String);
    [cmd writeToFile:@"/tmp/baldur-power-req" atomically:YES encoding:NSUTF8StringEncoding error:nil];
}

- (void)restartToAndroid:(id)sender {
    (void)sender;
    [self requestRootPowerAction:@"reboot"];
}

- (void)wakeDisplayIfAsleep {
    if (_displayAsleep || CGDisplayIsAsleep(baldurBuiltinDisplay())) {
        oskLog("baldur-osk: short power press while display asleep -> caffeinate -u -t 1");
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            NSTask *t = [[NSTask alloc] init];
            t.executableURL = [NSURL fileURLWithPath:@"/usr/bin/caffeinate"];
            t.arguments = @[ @"-u", @"-t", @"1" ];
            [t launchAndReturnError:nil];
        });
    }
}

- (void)toggleAutoPopup:(id)sender {
    (void)sender;
    _autoPopupEnabled = !_autoPopupEnabled;
    [[NSUserDefaults standardUserDefaults] setBool:_autoPopupEnabled forKey:@"BaldurOskAutoPopup"];
    if (_autoPopupItem) _autoPopupItem.state = _autoPopupEnabled ? NSControlStateValueOn : NSControlStateValueOff;
    if (!_autoPopupEnabled && _autoShown) {
        _autoShown = NO;
        [self hideKeyboard];
    }
}

- (BOOL)inspectFocusedTextInput:(NSString * __autoreleasing *)sigOut {
    if (!AXIsProcessTrusted()) return NO;
    AXUIElementRef sys = AXUIElementCreateSystemWide();
    if (!sys) return NO;
    AXUIElementSetMessagingTimeout(sys, 0.15f);
    CFTypeRef focusedRef = NULL;
    AXError err = AXUIElementCopyAttributeValue(sys, kAXFocusedUIElementAttribute, &focusedRef);
    CFRelease(sys);
    if (err != kAXErrorSuccess || !focusedRef) return NO;
    AXUIElementRef el = (AXUIElementRef)focusedRef;
    AXUIElementSetMessagingTimeout(el, 0.15f);

    pid_t pid = 0;
    AXUIElementGetPid(el, &pid);
    if (pid == getpid()) {
        CFRelease(el);
        return NO;
    }

    CFTypeRef roleRef = NULL, subroleRef = NULL, enabledRef = NULL;
    AXUIElementCopyAttributeValue(el, kAXRoleAttribute, &roleRef);
    AXUIElementCopyAttributeValue(el, kAXSubroleAttribute, &subroleRef);
    AXUIElementCopyAttributeValue(el, kAXEnabledAttribute, &enabledRef);

    NSString *role = (roleRef && CFGetTypeID(roleRef) == CFStringGetTypeID()) ? (__bridge NSString *)roleRef : @"";
    NSString *subrole = (subroleRef && CFGetTypeID(subroleRef) == CFStringGetTypeID()) ? (__bridge NSString *)subroleRef : @"";
    BOOL enabled = YES;
    if (enabledRef && CFGetTypeID(enabledRef) == CFBooleanGetTypeID()) {
        enabled = CFBooleanGetValue((CFBooleanRef)enabledRef) ? YES : NO;
    }

    BOOL isText = NO;
    if (enabled) {
        if ([role isEqualToString:@"AXTextField"] ||
            [role isEqualToString:@"AXComboBox"] ||
            [role isEqualToString:@"AXSearchField"] ||
            [subrole isEqualToString:@"AXSearchField"] ||
            [subrole isEqualToString:@"AXSecureTextField"]) {
            isText = YES;
        } else if ([role isEqualToString:@"AXTextArea"]) {
            Boolean settable = false;
            if ((AXUIElementIsAttributeSettable(el, kAXValueAttribute, &settable) == kAXErrorSuccess && settable) ||
                (AXUIElementIsAttributeSettable(el, kAXSelectedTextAttribute, &settable) == kAXErrorSuccess && settable)) {
                isText = YES;
            } else {
                // Terminal / iTerm2 text areas accept keyboard input even when AXValue is non-settable
                CFTypeRef insRef = NULL;
                if (AXUIElementCopyAttributeValue(el, CFSTR("AXInsertionPointLineNumber"), &insRef) == kAXErrorSuccess && insRef) {
                    isText = YES;
                    CFRelease(insRef);
                } else {
                    NSRunningApplication *app = [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
                    NSString *bid = app.bundleIdentifier ?: @"";
                    if ([bid isEqualToString:@"com.apple.Terminal"] || [bid hasPrefix:@"com.googlecode.iterm"]) {
                        isText = YES;
                    }
                }
            }
        } else {
            // Web / Electron / Safari contentEditable inputs
            Boolean settable = false;
            if (AXUIElementIsAttributeSettable(el, kAXSelectedTextAttribute, &settable) == kAXErrorSuccess && settable) {
                isText = YES;
            } else {
                CFTypeRef edAnc = NULL;
                if (AXUIElementCopyAttributeValue(el, CFSTR("AXEditableAncestor"), &edAnc) == kAXErrorSuccess && edAnc) {
                    isText = YES;
                    CFRelease(edAnc);
                }
            }
        }
    }

    if (isText && sigOut) {
        CFTypeRef posRef = NULL;
        CGPoint pt = CGPointZero;
        if (AXUIElementCopyAttributeValue(el, kAXPositionAttribute, &posRef) == kAXErrorSuccess && posRef) {
            AXValueGetValue((AXValueRef)posRef, kAXValueTypeCGPoint, &pt);
            CFRelease(posRef);
        }
        *sigOut = [NSString stringWithFormat:@"%d:%@:%@:%.0f,%.0f", (int)pid, role, subrole, pt.x, pt.y];
    }

    if (roleRef) CFRelease(roleRef);
    if (subroleRef) CFRelease(subroleRef);
    if (enabledRef) CFRelease(enabledRef);
    CFRelease(el);
    return isText;
}

- (void)pollTextFocus {
    if (getuid() == 0 || _displayAsleep || !_autoPopupEnabled) return;
    if (!__sync_bool_compare_and_swap(&_axBusy, 0, 1)) return;
    if (!_axQueue) _axQueue = dispatch_queue_create("org.baldur.osk.ax", DISPATCH_QUEUE_SERIAL);
    __weak typeof(self) weakSelf = self;
    dispatch_async(_axQueue, ^{
        BaldurOskApp *s = weakSelf;
        if (!s) return;
        BOOL trusted = AXIsProcessTrusted() ? YES : NO;
        NSString *sig = nil;
        BOOL isText = trusted ? [s inspectFocusedTextInput:&sig] : NO;
        dispatch_async(dispatch_get_main_queue(), ^{
            __sync_lock_test_and_set(&s->_axBusy, 0);
            if (!s->_axTrustedLogged || (trusted && s->_axTrustedLogged == 1)) {
                s->_axTrustedLogged = trusted ? 2 : 1;
                oskLog("baldur-osk: AXIsProcessTrusted=%d", (int)trusted);
            }
            if (!trusted || s->_displayAsleep || !s->_autoPopupEnabled) return;
            if (isText) {
                s->_nonTextTicks = 0;
                BOOL focusChanged = (sig && (![s->_lastTextFocusSig isEqualToString:sig]));
                if (focusChanged) {
                    s->_lastTextFocusSig = sig;
                    s->_userDismissedThisFocus = NO;
                }
                if (!s->_visible && !s->_userDismissedThisFocus) {
                    s->_autoShown = YES;
                    oskLog("baldur-osk: auto-popup for %s", sig ? sig.UTF8String : "text");
                    [s showKeyboard];
                }
            } else {
                if (++s->_nonTextTicks >= 2) {
                    s->_lastTextFocusSig = nil;
                    s->_userDismissedThisFocus = NO;
                    if (s->_autoShown && s->_visible) {
                        s->_autoShown = NO;
                        [s hideKeyboard];
                    }
                }
            }
        });
    });
}

- (void)showVolumeOsd:(int)delta {
    _volPct = MAX(0, MIN(100, _volPct + delta * 6));
    // Also push to macOS CoreAudio if an output device (e.g. USB-C audio) is attached
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        NSTask *t = [[NSTask alloc] init];
        t.executableURL = [NSURL fileURLWithPath:@"/usr/bin/osascript"];
        t.arguments = @[ @"-e", [NSString stringWithFormat:@"set volume output volume %d", self->_volPct] ];
        [t launchAndReturnError:nil];
    });
    if (!_volPanel) {
        NSVisualEffectView *vg = nil;
        _volPanel = [self makeGlassPanel:NSMakeRect(0, 0, 240, 56) cornerRadius:16.0 glassOut:&vg];
        _volPanel.level = NSPopUpMenuWindowLevel + 1;
        _volView = [[BaldurVolOsdView alloc] initWithFrame:vg.bounds];
        _volView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [vg addSubview:_volView];
    }
    _volView.levelPct = _volPct;
    _volView.subtitle = [NSString stringWithFormat:@"音量 %d%%  (%s)", _volPct, delta > 0 ? "Vol+" : "Vol-"];
    [_volView setNeedsDisplay:YES];
    NSScreen *scr = [NSScreen mainScreen];
    NSRect vf = scr ? scr.visibleFrame : NSMakeRect(0, 0, 952, 1520);
    CGFloat w = 240.0, h = 56.0;
    [_volPanel setFrame:NSMakeRect(round(vf.origin.x + (vf.size.width - w) * 0.5),
                                   round(NSMaxY(vf) - h - 42.0), w, h)
                display:YES];
    [_volPanel orderFrontRegardless];
    [_volHideTimer invalidate];
    __weak typeof(self) weakSelf = self;
    _volHideTimer = [NSTimer scheduledTimerWithTimeInterval:1.6 repeats:NO block:^(NSTimer *t) {
        (void)t;
        BaldurOskApp *s = weakSelf;
        if (s) [s->_volPanel orderOut:nil];
    }];
}

- (void)pollHardwareButtons {
    if (!_buttonsSvc) {
        _buttonsSvc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("BaldurButtons"));
        if (!_buttonsSvc) return;
    }
    CFTypeRef prop = IORegistryEntryCreateCFProperty(_buttonsSvc, CFSTR("baldur-power-short"), kCFAllocatorDefault, 0);
    if (prop) {
        uint32_t val = 0;
        if (CFGetTypeID(prop) == CFNumberGetTypeID()) {
            CFNumberGetValue((CFNumberRef)prop, kCFNumberSInt32Type, &val);
        }
        CFRelease(prop);
        if (!_pwrInitDone) {
            _lastPowerShort = val;
            _pwrInitDone = YES;
        } else if (val > _lastPowerShort) {
            _lastPowerShort = val;
            [self wakeDisplayIfAsleep];
        }
    }
    CFTypeRef liveProp = IORegistryEntryCreateCFProperty(_buttonsSvc, CFSTR("baldur-buttons-live"), kCFAllocatorDefault, 0);
    if (liveProp) {
        if (CFGetTypeID(liveProp) == CFStringGetTypeID()) {
            char buf[256];
            if (CFStringGetCString((CFStringRef)liveProp, buf, sizeof(buf), kCFStringEncodingUTF8)) {
                unsigned vu = 0, vd = 0;
                const char *pu = strstr(buf, "vol+=");
                const char *pd = strstr(buf, "vol-=");
                if (pu && pd && sscanf(pu, "vol+=%u", &vu) == 1 && sscanf(pd, "vol-=%u", &vd) == 1) {
                    if (!_volInitDone) {
                        _lastVolUp = vu;
                        _lastVolDn = vd;
                        _volInitDone = YES;
                    } else {
                        if (vu > _lastVolUp) {
                            int diff = (int)(vu - _lastVolUp);
                            _lastVolUp = vu;
                            oskLog("baldur-osk: hardware vol+ (+%d)", diff);
                            [self showVolumeOsd:diff];
                        }
                        if (vd > _lastVolDn) {
                            int diff = (int)(vd - _lastVolDn);
                            _lastVolDn = vd;
                            oskLog("baldur-osk: hardware vol- (-%d)", diff);
                            [self showVolumeOsd:-diff];
                        }
                    }
                }
            }
        }
        CFRelease(liveProp);
    }
}

- (NSPanel *)makeGlassPanel:(NSRect)frame cornerRadius:(CGFloat)radius glassOut:(NSVisualEffectView **)glassOut {
    BaldurNonActivatingPanel *p = [[BaldurNonActivatingPanel alloc] initWithContentRect:frame
                                             styleMask:(NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel)
                                               backing:NSBackingStoreBuffered
                                                 defer:NO];
    p.floatingPanel = YES;
    p.becomesKeyOnlyIfNeeded = YES;
    p.hidesOnDeactivate = NO;
    p.movableByWindowBackground = NO;
    p.opaque = NO;
    p.backgroundColor = [NSColor clearColor];
    p.hasShadow = YES;
    p.canBecomeVisibleWithoutLogin = YES;
    p.level = (getuid() == 0) ? (CGShieldingWindowLevel() + 1) : NSPopUpMenuWindowLevel;
    p.appearance = [NSAppearance appearanceNamed:NSAppearanceNameVibrantDark];
    p.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces
                         | NSWindowCollectionBehaviorFullScreenAuxiliary;

    NSVisualEffectView *v = [[NSVisualEffectView alloc] initWithFrame:NSMakeRect(0, 0, frame.size.width, frame.size.height)];
    v.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    v.material = NSVisualEffectMaterialHUDWindow;
    v.blendingMode = NSVisualEffectBlendingModeBehindWindow;
    v.state = NSVisualEffectStateActive;
    v.wantsLayer = YES;
    v.layer.cornerRadius = radius;
    v.layer.cornerCurve = kCACornerCurveContinuous;
    v.layer.masksToBounds = YES;
    p.contentView = v;
    if (glassOut) *glassOut = v;
    return p;
}

- (void)savePrefs {
    NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
    [ud setDouble:_floatW forKey:@"BaldurOskFloatW"];
    [ud setDouble:_floatH forKey:@"BaldurOskFloatH"];
    [ud setBool:_docked forKey:@"BaldurOskDocked"];
}

- (void)positionPanels {
    NSScreen *scr = [NSScreen mainScreen];
    NSRect vf = scr ? scr.visibleFrame : NSMakeRect(0, 0, 952, 1520);
    CGFloat w, h, x, y;
    if (_docked) {
        w = round(MAX(420.0, vf.size.width - 24.0));
        h = round(MAX(240.0, MIN(310.0, vf.size.height * 0.30)));
        x = round(vf.origin.x + (vf.size.width - w) * 0.5);
        y = round(vf.origin.y + 12.0);
    } else {
        // OPPO Pad Mini floating mini placement: crisp compact glass card at bottom-right
        w = round(MAX(340.0, MIN(vf.size.width - 24.0, _floatW)));
        h = round(MAX(205.0, MIN(380.0, _floatH)));
        x = round(NSMaxX(vf) - w - 18.0);
        y = round(vf.origin.y + 78.0);
    }
    _kbdView.dockedMode = _docked;
    [_kbdPanel setFrame:NSMakeRect(x, y, w, h) display:YES];
    [_kbdView setNeedsDisplay:YES];

    CGFloat pw = 46.0, ph = 46.0;
    [_pillPanel setFrame:NSMakeRect(NSMaxX(vf) - pw - 16.0, vf.origin.y + 22.0, pw, ph) display:YES];
    if (_visible) [_kbdPanel orderFrontRegardless];
    else [_pillPanel orderFrontRegardless];
    oskLog("positionPanels: vf=(%.0f,%.0f %.0fx%.0f) kbd=(%.0f,%.0f %.0fx%.0f) vis=%d level=%ld",
           vf.origin.x, vf.origin.y, vf.size.width, vf.size.height, x, y, w, h,
           (int)_kbdPanel.isVisible, (long)_kbdPanel.level);
}

- (void)toggleDockMode:(id)sender {
    (void)sender;
    _docked = !_docked;
    [self savePrefs];
    [self positionPanels];
}

- (void)showKeyboard {
    _visible = YES;
    [_pillPanel orderOut:nil];
    _kbdPanel.alphaValue = 0.0;
    [_kbdPanel orderFrontRegardless];
    [NSAnimationContext runAnimationGroup:^(NSAnimationContext *ctx) {
        ctx.duration = 0.14;
        self->_kbdPanel.animator.alphaValue = 1.0;
    } completionHandler:nil];
}

- (void)hideKeyboard {
    _visible = NO;
    [_kbdPanel orderOut:nil];
    [_pillPanel orderFrontRegardless];
}

- (void)userDismissKeyboard {
    _autoShown = NO;
    if (_lastTextFocusSig) _userDismissedThisFocus = YES;
    [self hideKeyboard];
}

- (void)toggleKeyboard:(id)sender {
    (void)sender;
    if (_visible) [self userDismissKeyboard];
    else {
        _autoShown = NO;
        [self showKeyboard];
    }
}

- (void)recenterKeyboard:(id)sender {
    (void)sender;
    [self positionPanels];
    [self showKeyboard];
}

- (void)selectScaleItem:(NSMenuItem *)sender {
    int pct = (int)sender.tag;
    if (pct < 100 || pct > 250) return;
    _targetScalePct = pct;
    [[NSUserDefaults standardUserDefaults] setInteger:pct forKey:@"BaldurScalePercentV2"];
    _applyingScale = YES;
    baldurApplyDisplayScalePercent(pct);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(400 * NSEC_PER_MSEC)),
                   dispatch_get_main_queue(), ^{
        self->_applyingScale = NO;
        [self positionPanels];
    });
}

- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    (void)notification;
    NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
    _floatW = [ud doubleForKey:@"BaldurOskFloatW"];
    _floatH = [ud doubleForKey:@"BaldurOskFloatH"];
    if (_floatW < 340.0) _floatW = 416.0;
    if (_floatH < 205.0) _floatH = 238.0;
    _docked = [ud boolForKey:@"BaldurOskDocked"];

    NSInteger savedPct = [ud integerForKey:@"BaldurScalePercentV2"];
    if (savedPct < 100 || savedPct > 250) {
        savedPct = 200;
        [ud setInteger:savedPct forKey:@"BaldurScalePercentV2"];
    }
    _targetScalePct = (int)savedPct;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(800 * NSEC_PER_MSEC)),
                   dispatch_get_main_queue(), ^{
        self->_applyingScale = YES;
        baldurApplyDisplayScalePercent(self->_targetScalePct);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(400 * NSEC_PER_MSEC)),
                       dispatch_get_main_queue(), ^{
            self->_applyingScale = NO;
            [self positionPanels];
        });
    });

    _hid = [[BaldurHidKbd alloc] init];
    oskLog("baldur-osk: launching pid=%d uid=%u", (int)getpid(), (unsigned)getuid());
    NSVisualEffectView *glass = nil;
    _kbdPanel = [self makeGlassPanel:NSMakeRect(40, 80, _floatW, _floatH) cornerRadius:18.0 glassOut:&glass];
    _kbdGlass = glass;
    _kbdView = [[BaldurGlassKeyView alloc] initWithFrame:glass.bounds];
    _kbdView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    _kbdView.hid = _hid;
    __weak typeof(self) weakSelf = self;
    _hid.onConnectionChanged = ^(BOOL connected) {
        (void)connected;
        BaldurOskApp *s = weakSelf;
        if (s && s->_kbdView) [s->_kbdView setNeedsDisplay:YES];
    };
    _kbdView.onHideRequested = ^{ [weakSelf userDismissKeyboard]; };
    _kbdView.onToggleDockMode = ^{ [weakSelf toggleDockMode:nil]; };
    _kbdView.onUserResized = ^(NSSize sz) {
        BaldurOskApp *s = weakSelf;
        if (!s || s->_docked) return;
        s->_floatW = sz.width;
        s->_floatH = sz.height;
        [s savePrefs];
    };
    [glass addSubview:_kbdView];

    NSVisualEffectView *pillGlass = nil;
    _pillPanel = [self makeGlassPanel:NSMakeRect(560, 22, 46, 46) cornerRadius:23.0 glassOut:&pillGlass];
    BaldurGlassPillView *pill = [[BaldurGlassPillView alloc] initWithFrame:pillGlass.bounds];
    pill.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    pill.onTap = ^{
        BaldurOskApp *s = weakSelf;
        if (!s) return;
        s->_autoShown = NO;
        [s showKeyboard];
    };
    [pillGlass addSubview:pill];

    [_hid start];

    if (getuid() != 0) {
        _statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
        if (_statusItem.button) {
            NSImage *icon = baldurSymbolImage(@"keyboard", 14.0, NSFontWeightMedium, nil);
            if (icon) {
                icon.template = YES;
                _statusItem.button.image = icon;
            } else {
                _statusItem.button.title = @"\xE2\x8C\xA8";
            }
        }
        NSMenu *menu = [[NSMenu alloc] initWithTitle:@"Y700 Controls"];
        [menu addItemWithTitle:@"Show / Hide Keyboard" action:@selector(toggleKeyboard:) keyEquivalent:@""];
        [menu addItemWithTitle:@"Switch Floating / Docked" action:@selector(toggleDockMode:) keyEquivalent:@""];
        [menu addItemWithTitle:@"Reset Keyboard Position" action:@selector(recenterKeyboard:) keyEquivalent:@""];
        if ([ud objectForKey:@"BaldurOskAutoPopup"] == nil) _autoPopupEnabled = YES;
        else _autoPopupEnabled = [ud boolForKey:@"BaldurOskAutoPopup"];
        _autoPopupItem = [[NSMenuItem alloc] initWithTitle:@"自动弹出键盘（点击输入框）" action:@selector(toggleAutoPopup:) keyEquivalent:@""];
        _autoPopupItem.state = _autoPopupEnabled ? NSControlStateValueOn : NSControlStateValueOff;
        _autoPopupItem.target = self;
        [menu addItem:_autoPopupItem];
        [menu addItemWithTitle:@"重启到安卓 (Restart to Android)" action:@selector(restartToAndroid:) keyEquivalent:@""];
        [menu addItem:[NSMenuItem separatorItem]];
        _rotLocked = [self readRotationLockedPref];
        _autoRotateItem = [[NSMenuItem alloc] initWithTitle:@"" action:@selector(toggleAutoRotate:) keyEquivalent:@""];
        _autoRotateItem.target = self;
        [self updateAutoRotateMenuItem];
        [menu addItem:_autoRotateItem];
        NSMenu *rotSub = [[NSMenu alloc] initWithTitle:@"手动旋转"];
        const int rots[] = { 0, 90, 180, 270 };
        const char *rotLabels[] = { "竖屏 (0°)", "横屏左 (90°)", "倒置竖屏 (180°)", "横屏右 (270°)" };
        for (int i = 0; i < 4; ++i) {
            NSMenuItem *ri = [[NSMenuItem alloc] initWithTitle:[NSString stringWithUTF8String:rotLabels[i]]
                                                        action:@selector(manualRotateItem:)
                                                 keyEquivalent:@""];
            ri.tag = rots[i];
            ri.target = self;
            [rotSub addItem:ri];
        }
        NSMenuItem *rotParent = [[NSMenuItem alloc] initWithTitle:@"手动旋转方向（并锁定）" action:nil keyEquivalent:@""];
        rotParent.submenu = rotSub;
        [menu addItem:rotParent];
        [menu addItem:[NSMenuItem separatorItem]];
        NSMenuItem *scaleHeader = [[NSMenuItem alloc] initWithTitle:@"Global Scale (HiDPI)" action:nil keyEquivalent:@""];
        scaleHeader.enabled = NO;
        [menu addItem:scaleHeader];
        const int scales[] = { 100, 125, 150, 175, 200, 225, 250 };
        const char *scaleLabels[] = {
            "  100% (1904x3040 - Native)",
            "  125% (1523x2432)",
            "  150% (1269x2027)",
            "  175% (1088x1737)",
            "  200% (952x1520 - Recommended)",
            "  225% (846x1351)",
            "  250% (762x1216 - Larger)",
        };
        for (int i = 0; i < 7; ++i) {
            NSMenuItem *it = [[NSMenuItem alloc] initWithTitle:[NSString stringWithUTF8String:scaleLabels[i]]
                                                        action:@selector(selectScaleItem:)
                                                 keyEquivalent:@""];
            it.tag = scales[i];
            it.target = self;
            [menu addItem:it];
        }
        for (NSMenuItem *item in menu.itemArray) {
            if (item.action) item.target = self;
        }
        _statusItem.menu = menu;
    }

    _lastRotDeg = ((int)(CGDisplayRotation(baldurBuiltinDisplay()) + 0.5) % 360 + 360) % 360;
    [[NSNotificationCenter defaultCenter] addObserverForName:NSApplicationDidChangeScreenParametersNotification
                                                      object:nil
                                                       queue:[NSOperationQueue mainQueue]
                                                  usingBlock:^(NSNotification *n) {
        (void)n;
        BaldurOskApp *s = weakSelf;
        if (!s) return;
        int curDeg = ((int)(CGDisplayRotation(baldurBuiltinDisplay()) + 0.5) % 360 + 360) % 360;
        BOOL rotChanged = (curDeg != s->_lastRotDeg);
        s->_lastRotDeg = curDeg;
        if (!s->_applyingScale) {
            s->_applyingScale = YES;
            baldurApplyDisplayScalePercent(s->_targetScalePct);
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(80 * NSEC_PER_MSEC)),
                           dispatch_get_main_queue(), ^{
                s->_applyingScale = NO;
                [s positionPanels];
                if (rotChanged) {
                    NSString *name = (curDeg == 0) ? @"竖屏 (0°)" : (curDeg == 90) ? @"横屏 (90°)" : (curDeg == 180) ? @"倒置竖屏 (180°)" : @"横屏 (270°)";
                    NSString *sub = s->_rotLocked ? @"方向已锁定 · 触控已对齐" : @"自动旋转开启 · 触控已对齐";
                    NSString *sym = (curDeg == 90 || curDeg == 270) ? @"rectangle.landscape.rotate" : @"rectangle.portrait.rotate";
                    [s showRotationHud:[NSString stringWithFormat:@"已旋转至 %@", name] subtitle:sub symbol:sym];
                }
            });
        } else {
            [s positionPanels];
        }
    }];

    _volPct = 50;
    _visible = NO;
    [self positionPanels];
    if (getuid() == 0) {
        [self showKeyboard];
    } else {
        [self hideKeyboard];
    }

    if (getuid() != 0) {
        NSNotificationCenter *wnc = [[NSWorkspace sharedWorkspace] notificationCenter];
        [wnc addObserverForName:NSWorkspaceScreensDidSleepNotification object:nil queue:[NSOperationQueue mainQueue] usingBlock:^(NSNotification *n) {
            (void)n;
            BaldurOskApp *s = weakSelf;
            if (s) s->_displayAsleep = YES;
        }];
        [wnc addObserverForName:NSWorkspaceScreensDidWakeNotification object:nil queue:[NSOperationQueue mainQueue] usingBlock:^(NSNotification *n) {
            (void)n;
            BaldurOskApp *s = weakSelf;
            if (s) {
                s->_displayAsleep = NO;
                s->_lastWakeTime = [NSDate timeIntervalSinceReferenceDate];
            }
        }];
        [NSTimer scheduledTimerWithTimeInterval:0.15 repeats:YES block:^(NSTimer *t) {
            (void)t;
            [weakSelf pollHardwareButtons];
        }];
        [NSTimer scheduledTimerWithTimeInterval:0.40 repeats:YES block:^(NSTimer *t) {
            (void)t;
            [weakSelf pollTextFocus];
        }];
    }
}
@end

int main(int argc, const char *argv[]) {
    (void)argc; (void)argv;
    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyAccessory];
        BaldurOskApp *delegate = [[BaldurOskApp alloc] init];
        app.delegate = delegate;
        [app run];
    }
    return 0;
}
