// SPDX-License-Identifier: BSD-2-Clause-Patent
// baldur-set-hz.m — Switch built-in display refresh rate while preserving current HiDPI
// logical & pixel resolution, and optionally run as a zero-fork native LaunchAgent daemon
// (--daemon) with display-sleep backoff and opt-in HID-idle adaptive refresh rate.
#import <CoreAudio/CoreAudio.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/ps/IOPowerSources.h>
#import <IOKit/ps/IOPSKeys.h>
#include <ctype.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#include "hz_policy.h"

static volatile sig_atomic_t gStopRequested = 0;

static void handleSignal(int sig) {
    (void)sig;
    gStopRequested = 1;
}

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

static bool queryExternalPower(void) {
    CFTypeRef info = IOPSCopyPowerSourcesInfo();
    if (!info) return false;
    CFStringRef type = IOPSGetProvidingPowerSourceType(info);
    bool onAc = (type && CFEqual(type, CFSTR(kIOPSACPowerValue)));
    CFRelease(info);
    return onAc;
}

static bool queryLowPowerMode(void) {
    if (@available(macOS 12.0, *)) {
        return [[NSProcessInfo processInfo] isLowPowerModeEnabled] ? true : false;
    }
    return false;
}

static double queryHidIdleSeconds(void) {
    CFTimeInterval idle = CGEventSourceSecondsSinceLastEventType(
        kCGEventSourceStateCombinedSessionState, kCGAnyInputEventType);
    if (!isfinite(idle) || idle < 0.0) return -1.0;
    return (double)idle;
}

static bool queryAudioPlaying(void) {
    AudioObjectPropertyAddress addr = {
        kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    AudioDeviceID dev = kAudioObjectUnknown;
    UInt32 size = sizeof(dev);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL, &size, &dev) != noErr ||
        dev == kAudioObjectUnknown) {
        return false;
    }
    AudioObjectPropertyAddress runAddr = {
        kAudioDevicePropertyDeviceIsRunningSomewhere,
        kAudioObjectPropertyScopeOutput,
        kAudioObjectPropertyElementMain
    };
    UInt32 running = 0;
    size = sizeof(running);
    if (AudioObjectGetPropertyData(dev, &runAddr, 0, NULL, &size, &running) != noErr) {
        return false;
    }
    return running != 0;
}

static void writeKernelIntSysctl(const char *name, int val) {
    (void)sysctlbyname(name, NULL, NULL, &val, sizeof(val));
}

static void trimLine(char *s) {
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r' || isspace((unsigned char)s[len - 1]))) {
        s[--len] = '\0';
    }
}

static void loadConfigFile(const char *path, BaldurHzPolicyConfig *cfg, time_t *lastMtime) {
    struct stat st;
    if (stat(path, &st) != 0) {
        if (*lastMtime != 0) {
            baldurHzPolicyDefaults(cfg);
            *lastMtime = 0;
        }
        return;
    }
    if (st.st_mtime == *lastMtime) return;

    FILE *fp = fopen(path, "r");
    if (!fp) return;
    baldurHzPolicyDefaults(cfg);

    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        char *p = line;
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p == '\0' || *p == '#') continue;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = p;
        char *val = eq + 1;
        trimLine(key);
        while (*val && isspace((unsigned char)*val)) val++;
        // Strip inline comments and optional surrounding quotes.
        char *hash = strchr(val, '#');
        if (hash) *hash = '\0';
        trimLine(val);
        size_t vlen = strlen(val);
        if (vlen >= 2 && ((val[0] == '"' && val[vlen - 1] == '"') || (val[0] == '\'' && val[vlen - 1] == '\''))) {
            val[vlen - 1] = '\0';
            val++;
        }
        baldurHzPolicyApplyKV(cfg, key, val);
    }
    fclose(fp);
    *lastMtime = st.st_mtime;
}

static int applyRefreshRate(CGDirectDisplayID d, int targetHz, bool verbose) {
    CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
    if (!cur) {
        if (verbose) fprintf(stderr, "No current mode\n");
        return 1;
    }
    size_t cw = CGDisplayModeGetWidth(cur), ch = CGDisplayModeGetHeight(cur);
    size_t cpw = CGDisplayModeGetPixelWidth(cur), cph = CGDisplayModeGetPixelHeight(cur);
    double curHz = CGDisplayModeGetRefreshRate(cur);
    CGDisplayModeRelease(cur);

    if (fabs(curHz - (double)targetHz) < 0.5) {
        if (verbose) printf("ALREADY %.1fHz (%zux%zu px %zux%zu)\n", curHz, cw, ch, cpw, cph);
        return 0;
    }

    NSDictionary *opts = @{ (__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes: @YES };
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(d, (__bridge CFDictionaryRef)opts);
    if (!modes) {
        if (verbose) fprintf(stderr, "No modes\n");
        return 1;
    }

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
        if (verbose) {
            fprintf(stderr, "No matching %dHz mode for %zux%zu (px %zux%zu)\n", targetHz, cw, ch, cpw, cph);
        }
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
    if (!ok) {
        if (verbose) fprintf(stderr, "Failed to apply mode\n");
        return 4;
    }
    if (verbose) {
        printf("SET %zux%zu (px %zux%zu) @ %.1fHz -> %.1fHz\n", cw, ch, cpw, cph, curHz, newHz);
    }
    return 0;
}

static void sleepInterruptibleMs(unsigned ms) {
    struct timespec req;
    req.tv_sec = (time_t)(ms / 1000u);
    req.tv_nsec = (long)((ms % 1000u) * 1000000u);
    nanosleep(&req, NULL);
}

static int runDaemon(const char *configPath) {
    signal(SIGTERM, handleSignal);
    signal(SIGINT, handleSignal);
    setvbuf(stdout, NULL, _IOLBF, 0);

    BaldurHzPolicyConfig cfg;
    baldurHzPolicyDefaults(&cfg);
    time_t lastMtime = 0;
    int lastAppliedHz = 0;
    int lastKernelIdleVblHz = -1;
    int lastKernelMedia = -1;

    while (!gStopRequested) {
        @autoreleasepool {
            loadConfigFile(configPath, &cfg, &lastMtime);
            CGDirectDisplayID d = builtinDisplay();

            BaldurHzInput in;
            in.manualPaused = (access("/tmp/baldur_power_manual", F_OK) == 0);
            in.displayAsleep = (!d || CGDisplayIsAsleep(d)) ? true : false;
            in.externalPower = false;
            in.lowPowerMode = false;
            in.mediaActive = false;
            in.hidIdleSec = -1.0;

            if (in.manualPaused) {
                // Invalidate cached Hz so removing /tmp/baldur_power_manual reliably re-applies auto Hz.
                lastAppliedHz = 0;
            } else if (!in.displayAsleep) {
                in.externalPower = queryExternalPower();
                in.lowPowerMode = queryLowPowerMode();
                if (cfg.idleHzEnable) {
                    in.mediaActive = queryAudioPlaying();
                    in.hidIdleSec = queryHidIdleSeconds();
                }
            }

            BaldurHzDecision dec = baldurHzPolicyDecide(&cfg, &in);
            const int wantMedia = dec.kernelMediaActive ? 1 : 0;
            if (wantMedia != lastKernelMedia) {
                writeKernelIntSysctl("machdep.native_gop_display_media_active", wantMedia);
                lastKernelMedia = wantMedia;
            }
            if (dec.kernelIdleVblHz != lastKernelIdleVblHz) {
                writeKernelIntSysctl("machdep.native_gop_display_idle_vbl_hz", dec.kernelIdleVblHz);
                lastKernelIdleVblHz = dec.kernelIdleVblHz;
            }
            if (dec.targetHz > 0 && dec.targetHz != lastAppliedHz && d) {
                if (applyRefreshRate(d, dec.targetHz, false) == 0) {
                    time_t now = time(NULL);
                    struct tm tmNow;
                    char ts[32] = "unknown";
                    if (localtime_r(&now, &tmNow)) {
                        strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tmNow);
                    }
                    printf("%s hz: %s -> %dHz (EXT=%s LPM=%u idle=%s)\n",
                           ts,
                           lastAppliedHz > 0 ? [[NSString stringWithFormat:@"%dHz", lastAppliedHz] UTF8String] : "INIT",
                           dec.targetHz,
                           in.externalPower ? "Yes" : "No",
                           in.lowPowerMode ? 1u : 0u,
                           dec.isIdleDropped ? "drop" : "active");
                    lastAppliedHz = dec.targetHz;
                }
            }
            sleepInterruptibleMs(dec.nextSleepMs);
        }
    }
    return 0;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc >= 2 && strcmp(argv[1], "--daemon") == 0) {
            const char *configPath = "/etc/baldur_power_policy.conf";
            for (int i = 2; i < argc; i++) {
                if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
                    configPath = argv[++i];
                }
            }
            return runDaemon(configPath);
        }

        CGDirectDisplayID d = builtinDisplay();
        if (!d) { fprintf(stderr, "No display\n"); return 1; }

        if (argc >= 2 && strcmp(argv[1], "--status") == 0) {
            CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
            double curHz = cur ? CGDisplayModeGetRefreshRate(cur) : 0.0;
            size_t cw = cur ? CGDisplayModeGetWidth(cur) : 0;
            size_t ch = cur ? CGDisplayModeGetHeight(cur) : 0;
            if (cur) CGDisplayModeRelease(cur);
            printf("STATE %s CURRENT %zux%zu @ %.1fHz IDLE %.2fs AC=%s LPM=%u\n",
                   CGDisplayIsAsleep(d) ? "ASLEEP" : "AWAKE",
                   cw, ch, curHz,
                   queryHidIdleSeconds(),
                   queryExternalPower() ? "Yes" : "No",
                   queryLowPowerMode() ? 1u : 0u);
            return 0;
        }

        if (argc < 2) {
            CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
            if (!cur) { fprintf(stderr, "No current mode\n"); return 1; }
            size_t cw = CGDisplayModeGetWidth(cur), ch = CGDisplayModeGetHeight(cur);
            size_t cpw = CGDisplayModeGetPixelWidth(cur), cph = CGDisplayModeGetPixelHeight(cur);
            double curHz = CGDisplayModeGetRefreshRate(cur);
            CGDisplayModeRelease(cur);
            printf("CURRENT %zux%zu (px %zux%zu) @ %.1fHz\n", cw, ch, cpw, cph, curHz);
            return 0;
        }

        int targetHz = atoi(argv[1]);
        if (targetHz < 30 || targetHz > 240) {
            fprintf(stderr, "Usage: baldur-set-hz [60|90|120|165 | --status | --daemon [--config PATH]]\n");
            return 2;
        }
        return applyRefreshRate(d, targetHz, true);
    }
}
