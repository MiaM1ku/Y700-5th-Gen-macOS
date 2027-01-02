// SPDX-License-Identifier: BSD-2-Clause-Patent
// baldur-power-daemon.m — Native zero-fork root daemon for Y700 Gen 5 macOS power policy:
//   1. 3-tier AC thermal-adaptive turbo / Battery Quiet / Manual LPM via direct IOKit + sysctlbyname.
//   2. Wi-Fi PS-poll enforcement (machdep.sm8750_wifi_ps=1) + awdl0 down via BSD ioctl (0 subprocesses).
//   3. Optional BaldurPower battery charge limit (CHARGE_LIMIT_PCT) and hot-AC bypass charging
//      (AC_HOT_INPUT_SUSPEND_MC) via IORegistryEntrySetCFProperty.
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/ps/IOPSKeys.h>
#import <IOKit/ps/IOPowerSources.h>
#include <ctype.h>
#include <net/if.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "power_policy.h"

extern char **environ;

static volatile sig_atomic_t gStop = 0;

static void handleSignal(int sig) {
    (void)sig;
    gStop = 1;
}

static bool queryExternalPower(void) {
    io_service_t batt = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleSmartBattery"));
    if (batt) {
        bool ext = false;
        bool got = false;
        CFTypeRef ref = IORegistryEntryCreateCFProperty(batt, CFSTR("ExternalConnected"), kCFAllocatorDefault, 0);
        if (ref) {
            if (CFGetTypeID(ref) == CFBooleanGetTypeID()) {
                ext = CFBooleanGetValue((CFBooleanRef)ref) ? true : false;
                got = true;
            }
            CFRelease(ref);
        }
        IOObjectRelease(batt);
        if (got) return ext;
    }
    CFTypeRef info = IOPSCopyPowerSourcesInfo();
    if (!info) return false;
    CFStringRef type = IOPSGetProvidingPowerSourceType(info);
    bool onAc = (type && CFEqual(type, CFSTR(kIOPSACPowerValue)));
    CFRelease(info);
    return onAc;
}

static int querySystemLoadMw(void) {
    io_service_t batt = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleSmartBattery"));
    if (!batt) return 0;
    int loadMw = 0;
    CFTypeRef ref = IORegistryEntryCreateCFProperty(batt, CFSTR("PowerTelemetryData"), kCFAllocatorDefault, 0);
    if (ref && CFGetTypeID(ref) == CFDictionaryGetTypeID()) {
        CFTypeRef val = CFDictionaryGetValue((CFDictionaryRef)ref, CFSTR("SystemLoad"));
        if (val && CFGetTypeID(val) == CFNumberGetTypeID()) {
            int64_t tmp = 0;
            if (CFNumberGetValue((CFNumberRef)val, kCFNumberSInt64Type, &tmp) && tmp > 0 && tmp < 100000) {
                loadMw = (int)tmp;
            }
        }
    }
    if (ref) CFRelease(ref);
    IOObjectRelease(batt);
    return loadMw;
}

static bool queryLowPowerMode(void) {
    if (@available(macOS 12.0, *)) {
        return [[NSProcessInfo processInfo] isLowPowerModeEnabled] ? true : false;
    }
    return false;
}

static int querySkinMilliC(void) {
    io_service_t therm = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("Sm8750Thermal"));
    if (!therm) return 0;
    int skin = 0;
    CFTypeRef ref = IORegistryEntryCreateCFProperty(therm, CFSTR("skin-mC"), kCFAllocatorDefault, 0);
    if (ref) {
        if (CFGetTypeID(ref) == CFNumberGetTypeID()) {
            int32_t v = 0;
            if (CFNumberGetValue((CFNumberRef)ref, kCFNumberSInt32Type, &v) && v > 0) {
                skin = (int)v;
            }
        }
        CFRelease(ref);
    }
    IOObjectRelease(therm);
    return skin;
}

static bool readSysctlInt(const char *name, int *outVal) {
    int v = 0;
    size_t sz = sizeof(v);
    if (sysctlbyname(name, &v, &sz, NULL, 0) != 0) return false;
    if (outVal) *outVal = v;
    return true;
}

static bool writeSysctlInt(const char *name, int val) {
    return sysctlbyname(name, NULL, NULL, &val, sizeof(val)) == 0;
}

static bool setBaldurPowerProperty(CFStringRef key, int32_t val) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("BaldurPower"));
    if (!svc) return false;
    CFNumberRef num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &val);
    if (!num) {
        IOObjectRelease(svc);
        return false;
    }
    kern_return_t kr = IORegistryEntrySetCFProperty(svc, key, num);
    CFRelease(num);
    IOObjectRelease(svc);
    return kr == KERN_SUCCESS;
}

static void runPmsetArgs(char *const argv[]) {
    pid_t pid = 0;
    if (posix_spawn(&pid, "/usr/bin/pmset", NULL, NULL, argv, environ) == 0 && pid > 0) {
        int status = 0;
        (void)waitpid(pid, &status, 0);
    }
}

static void maintainWifiPowerSaveAndAwdl(void) {
    int curPs = -1;
    if (readSysctlInt("machdep.sm8750_wifi_ps", &curPs) && curPs != 1) {
        (void)writeSysctlInt("machdep.sm8750_wifi_ps", 1);
    }
    if (access("/tmp/allow_awdl", F_OK) == 0) return;

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return;
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strlcpy(ifr.ifr_name, "awdl0", sizeof(ifr.ifr_name));
    if (ioctl(fd, SIOCGIFFLAGS, &ifr) == 0 && (ifr.ifr_flags & IFF_UP)) {
        ifr.ifr_flags &= (short)~IFF_UP;
        (void)ioctl(fd, SIOCSIFFLAGS, &ifr);
    }
    close(fd);
}

static void trimLine(char *s) {
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r' || isspace((unsigned char)s[len - 1]))) {
        s[--len] = '\0';
    }
}

static void loadConfigFile(const char *path, BaldurPowerConfig *cfg, time_t *lastMtime) {
    struct stat st;
    if (stat(path, &st) != 0) {
        if (*lastMtime != 0) {
            baldurPowerPolicyDefaults(cfg);
            *lastMtime = 0;
        }
        return;
    }
    if (st.st_mtime == *lastMtime) return;

    FILE *fp = fopen(path, "r");
    if (!fp) return;
    baldurPowerPolicyDefaults(cfg);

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
        char *hash = strchr(val, '#');
        if (hash) *hash = '\0';
        trimLine(val);
        size_t vlen = strlen(val);
        if (vlen >= 2 && ((val[0] == '"' && val[vlen - 1] == '"') || (val[0] == '\'' && val[vlen - 1] == '\''))) {
            val[vlen - 1] = '\0';
            val++;
        }
        baldurPowerPolicyApplyKV(cfg, key, val);
    }
    fclose(fp);
    *lastMtime = st.st_mtime;
}

static void formatNow(char *buf, size_t sz) {
    time_t now = time(NULL);
    struct tm tmNow;
    if (localtime_r(&now, &tmNow)) {
        strftime(buf, sz, "%Y-%m-%d %H:%M:%S", &tmNow);
    } else {
        strlcpy(buf, "unknown", sz);
    }
}

static void sleepInterruptibleSec(unsigned sec) {
    struct timespec req;
    req.tv_sec = (time_t)sec;
    req.tv_nsec = 0;
    nanosleep(&req, NULL);
}

static int runDaemon(const char *configPath) {
    signal(SIGTERM, handleSignal);
    signal(SIGINT, handleSignal);
    setvbuf(stdout, NULL, _IOLBF, 0);

    BaldurPowerConfig cfg;
    baldurPowerPolicyDefaults(&cfg);
    time_t lastMtime = 0;

    bool havePrevExt = false;
    bool prevExt = false;
    BaldurPowerMode lastMode = BALDUR_MODE_UNKNOWN;
    int lastDisplaySleepMin = -1;
    int appliedChargeLimit = -1;
    bool hotInputSuspended = false;
    time_t lastWifiCheck = 0;

    while (!gStop) {
        @autoreleasepool {
            loadConfigFile(configPath, &cfg, &lastMtime);
            const time_t nowSec = time(NULL);
            if (lastWifiCheck == 0 || (nowSec - lastWifiCheck) >= (time_t)cfg.wifiFixSec) {
                maintainWifiPowerSaveAndAwdl();
                lastWifiCheck = nowSec;
            }

            const bool manualPaused = (access("/tmp/baldur_power_manual", F_OK) == 0);
            const bool ext = queryExternalPower();

            if (!manualPaused) {
                if (havePrevExt && !prevExt && ext) {
                    char *const args[] = {"pmset", "-c", "lowpowermode", "0", NULL};
                    runPmsetArgs(args);
                }
                havePrevExt = true;
                prevExt = ext;

                const bool lpm = queryLowPowerMode();
                const int skinMc = baldurPowerNeedsSkinSample(&cfg, ext, lpm) ? querySkinMilliC() : 0;

                BaldurPowerInput in;
                in.externalPower = ext;
                in.lowPowerMode = lpm;
                in.manualPaused = false;
                in.skinMc = skinMc;
                in.prevMode = lastMode;
                in.prevHotInputSuspended = hotInputSuspended;

                const BaldurPowerDecision dec = baldurPowerPolicyDecide(&cfg, &in);
                char ts[32];

                const int kernelPowerMode = ext ? 0 : (lpm ? 2 : 1);
                (void)writeSysctlInt("kern.baldur_cpu.power_mode", kernelPowerMode);
                if (!ext) {
                    const int loadMw = querySystemLoadMw();
                    if (loadMw > 0) (void)writeSysctlInt("kern.baldur_cpu.system_load_mw", loadMw);
                }

                if (dec.applyPolicy && dec.mode != lastMode) {
                    (void)writeSysctlInt("kern.baldur_cpu.thermal_profile", dec.thermalProfile);
                    (void)writeSysctlInt("kern.baldur_cpu.cap0_khz", ext ? 0 : dec.cap0Khz);
                    (void)writeSysctlInt("kern.baldur_cpu.cap1_khz", ext ? 0 : dec.cap1Khz);
                    if (ext) (void)writeSysctlInt("kern.baldur_cpu.gpu_cap_khz", 0);
                    if (dec.batDisplaySleepMin != lastDisplaySleepMin) {
                        char minBuf[16];
                        snprintf(minBuf, sizeof(minBuf), "%d", dec.batDisplaySleepMin);
                        char *const args[] = {"pmset", "-b", "displaysleep", minBuf, NULL};
                        runPmsetArgs(args);
                        lastDisplaySleepMin = dec.batDisplaySleepMin;
                    }
                    formatNow(ts, sizeof(ts));
                    printf("%s mode: %s -> %s (EXT=%s LPM=%u skin=%dmC)\n",
                           ts, baldurPowerModeName(lastMode), baldurPowerModeName(dec.mode),
                           ext ? "Yes" : "No", lpm ? 1u : 0u, skinMc);
                    lastMode = dec.mode;
                }

                // Optional charge-limit guard (only touches BaldurPower when configured > 0, or clearing prior set).
                if (cfg.chargeLimitPct != appliedChargeLimit && (cfg.chargeLimitPct > 0 || appliedChargeLimit > 0)) {
                    if (setBaldurPowerProperty(CFSTR("baldur-charge-limit"), (int32_t)cfg.chargeLimitPct)) {
                        formatNow(ts, sizeof(ts));
                        printf("%s charge-limit: %d%% -> %d%%\n",
                               ts, appliedChargeLimit < 0 ? 0 : appliedChargeLimit, cfg.chargeLimitPct);
                        appliedChargeLimit = cfg.chargeLimitPct;
                    }
                }

                // Optional hot-AC thermal bypass charging (only touches BaldurPower when configured or releasing).
                if (dec.wantInputSuspend != hotInputSuspended) {
                    if (setBaldurPowerProperty(CFSTR("baldur-input-suspend"), dec.wantInputSuspend ? 1 : 0)) {
                        formatNow(ts, sizeof(ts));
                        printf("%s hot-ac-input-suspend: %u -> %u (skin=%dmC)\n",
                               ts, hotInputSuspended ? 1u : 0u, dec.wantInputSuspend ? 1u : 0u, skinMc);
                        hotInputSuspended = dec.wantInputSuspend;
                    }
                }

                sleepInterruptibleSec(dec.nextSleepSec);
            } else {
                sleepInterruptibleSec(ext ? cfg.acPollSec : cfg.batPollSec);
            }
        }
    }

    if (hotInputSuspended) {
        (void)setBaldurPowerProperty(CFSTR("baldur-input-suspend"), 0);
    }
    return 0;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc >= 2 && strcmp(argv[1], "--status") == 0) {
            int prof = -1, cap0 = -1, cap1 = -1, wifiPs = -1;
            (void)readSysctlInt("kern.baldur_cpu.thermal_profile", &prof);
            (void)readSysctlInt("kern.baldur_cpu.cap0_khz", &cap0);
            (void)readSysctlInt("kern.baldur_cpu.cap1_khz", &cap1);
            (void)readSysctlInt("machdep.sm8750_wifi_ps", &wifiPs);
            printf("AC=%s LPM=%u SKIN=%dmC PROF=%d CAP=%d/%d WIFI_PS=%d MANUAL=%u\n",
                   queryExternalPower() ? "Yes" : "No",
                   queryLowPowerMode() ? 1u : 0u,
                   querySkinMilliC(),
                   prof, cap0, cap1, wifiPs,
                   access("/tmp/baldur_power_manual", F_OK) == 0 ? 1u : 0u);
            return 0;
        }
        const char *configPath = "/etc/baldur_power_policy.conf";
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
                configPath = argv[++i];
            } else if (strcmp(argv[i], "--daemon") == 0) {
                continue;
            }
        }
        return runDaemon(configPath);
    }
}
