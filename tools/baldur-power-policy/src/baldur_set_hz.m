// baldur-set-hz.m — Switch built-in display refresh rate while preserving current HiDPI logical & pixel resolution.
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

static CGDirectDisplayID builtinDisplay(void) {
    CGDirectDisplayID displays[8];
    uint32_t count = 0;
    if (CGGetOnlineDisplayList(8, displays, &count) == kCGErrorSuccess) {
        for (uint32_t i = 0; i < count; i++) {
            if (CGDisplayIsBuiltin(displays[i])) return displays[i];
        }
    }
    return CGMainDisplayID();
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        CGDirectDisplayID d = builtinDisplay();
        if (!d) { fprintf(stderr, "No display\n"); return 1; }
        CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
        if (!cur) { fprintf(stderr, "No current mode\n"); return 1; }
        size_t cw = CGDisplayModeGetWidth(cur), ch = CGDisplayModeGetHeight(cur);
        size_t cpw = CGDisplayModeGetPixelWidth(cur), cph = CGDisplayModeGetPixelHeight(cur);
        double curHz = CGDisplayModeGetRefreshRate(cur);
        CGDisplayModeRelease(cur);

        if (argc < 2) {
            printf("CURRENT %zux%zu (px %zux%zu) @ %.1fHz\n", cw, ch, cpw, cph, curHz);
            return 0;
        }
        int targetHz = atoi(argv[1]);
        if (targetHz < 30 || targetHz > 240) {
            fprintf(stderr, "Usage: baldur-set-hz [60|90|120|165]\n");
            return 2;
        }
        if (fabs(curHz - (double)targetHz) < 0.5) {
            printf("ALREADY %.1fHz (%zux%zu px %zux%zu)\n", curHz, cw, ch, cpw, cph);
            return 0;
        }

        NSDictionary *opts = @{ (__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes: @YES };
        CFArrayRef modes = CGDisplayCopyAllDisplayModes(d, (__bridge CFDictionaryRef)opts);
        if (!modes) { fprintf(stderr, "No modes\n"); return 1; }

        CGDisplayModeRef best = NULL;
        double bestDiff = 1e9;
        CFIndex n = CFArrayGetCount(modes);
        for (CFIndex i = 0; i < n; i++) {
            CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
            if (CGDisplayModeGetWidth(m) != cw || CGDisplayModeGetHeight(m) != ch) continue;
            if (CGDisplayModeGetPixelWidth(m) != cpw || CGDisplayModeGetPixelHeight(m) != cph) continue;
            double hz = CGDisplayModeGetRefreshRate(m);
            double diff = fabs(hz - (double)targetHz);
            if (diff < bestDiff) { bestDiff = diff; best = m; }
        }
        if (!best || bestDiff > 2.0) {
            fprintf(stderr, "No matching %dHz mode for %zux%zu (px %zux%zu)\n", targetHz, cw, ch, cpw, cph);
            CFRelease(modes);
            return 3;
        }

        CGDisplayConfigRef cfg = NULL;
        BOOL ok = NO;
        if (CGBeginDisplayConfiguration(&cfg) == kCGErrorSuccess && cfg) {
            CGConfigureDisplayWithDisplayMode(cfg, d, best, NULL);
            ok = (CGCompleteDisplayConfiguration(cfg, kCGConfigurePermanently) == kCGErrorSuccess);
        }
        double newHz = CGDisplayModeGetRefreshRate(best);
        CFRelease(modes);
        if (!ok) { fprintf(stderr, "Failed to apply mode\n"); return 4; }
        printf("SET %zux%zu (px %zux%zu) @ %.1fHz -> %.1fHz\n", cw, ch, cpw, cph, curHz, newHz);
        return 0;
    }
}
