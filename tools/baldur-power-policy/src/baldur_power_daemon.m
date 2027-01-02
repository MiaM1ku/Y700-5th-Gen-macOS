// SPDX-License-Identifier: BSD-2-Clause-Patent
// baldur-power-daemon.m — Native zero-fork root daemon for Y700 Gen 5 macOS power policy:
//   1. 3-tier AC thermal-adaptive turbo / Battery Quiet / Manual LPM via direct IOKit + sysctlbyname.
//   2. Wi-Fi PS-poll enforcement (machdep.sm8750_wifi_ps=1) + awdl0 down via BSD ioctl (0 subprocesses).
//   3. Optional BaldurPower battery charge limit (CHARGE_LIMIT_PCT) and hot-AC bypass charging
//      (AC_HOT_INPUT_SUSPEND_MC) via IORegistryEntrySetCFProperty.
#import <CoreAudio/CoreAudio.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/ps/IOPSKeys.h>
#import <IOKit/ps/IOPowerSources.h>
#include <ctype.h>
#include <libproc.h>
#include <net/if.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/proc_info.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "power_policy.h"
#include "process_freeze.h"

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

static uint32_t queryHidIdleSecIokit(void) {
    io_service_t hid = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOHIDSystem"));
    if (!hid) return 0u;
    uint32_t idleSec = 0u;
    CFTypeRef ref = IORegistryEntryCreateCFProperty(hid, CFSTR("HIDIdleTime"), kCFAllocatorDefault, 0);
    if (ref) {
        int64_t ns = 0;
        if (CFGetTypeID(ref) == CFNumberGetTypeID() &&
            CFNumberGetValue((CFNumberRef)ref, kCFNumberSInt64Type, &ns) && ns > 0) {
            idleSec = (uint32_t)(ns / 1000000000LL);
        } else if (CFGetTypeID(ref) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)ref) == (CFIndex)sizeof(int64_t)) {
            CFDataGetBytes((CFDataRef)ref, CFRangeMake(0, sizeof(int64_t)), (UInt8 *)&ns);
            if (ns > 0) idleSec = (uint32_t)(ns / 1000000000LL);
        }
        CFRelease(ref);
    }
    IOObjectRelease(hid);
    return idleSec;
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

static bool queryDisplayStandby(void) {
    io_service_t btn = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("BaldurButtons"));
    if (btn) {
        bool off = false;
        CFTypeRef ref = IORegistryEntryCreateCFProperty(btn, CFSTR("baldur-screen-off"), kCFAllocatorDefault, 0);
        if (ref && CFGetTypeID(ref) == CFBooleanGetTypeID()) {
            off = CFBooleanGetValue((CFBooleanRef)ref) ? true : false;
        }
        if (ref) CFRelease(ref);
        IOObjectRelease(btn);
        if (off) return true;
    }
    return false;
}

static void freezeNonEssentialUserProcs(BaldurFrozenList *frozen) {
    int n = proc_listallpids(NULL, 0);
    if (n <= 0) return;
    size_t cap = (size_t)n + 64u;
    pid_t *pids = (pid_t *)calloc(cap, sizeof(pid_t));
    if (!pids) return;
    int got = proc_listallpids(pids, (int)(cap * sizeof(pid_t)));
    const int32_t selfPid = (int32_t)getpid();
    for (int i = 0; i < got; ++i) {
        struct proc_bsdinfo info;
        if (proc_pidinfo(pids[i], PROC_PIDTBSDINFO, 0, &info, sizeof(info)) != (int)sizeof(info)) continue;
        if (!baldurShouldFreezeProcess((int32_t)pids[i], selfPid, info.pbi_uid, info.pbi_comm, false)) continue;
        if (kill(pids[i], SIGSTOP) == 0) {
            (void)baldurFrozenListAdd(frozen, (int32_t)pids[i]);
        }
    }
    free(pids);
}

static void thawFrozenUserProcs(BaldurFrozenList *frozen) {
    for (size_t i = 0; i < frozen->count; ++i) {
        if (frozen->pids[i] > 1) (void)kill((pid_t)frozen->pids[i], SIGCONT);
    }
    baldurFrozenListClear(frozen);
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
    int lastWifiExtHint = -1;
    bool standbyFrozen = false;
    time_t lastDeepSleepReq = 0;
    BaldurFrozenList frozenList = {{0}, 0};
    (void)writeSysctlInt("machdep.sm8750_wifi_sleepoff_policy", 3);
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

                if (dec.applyPolicy && dec.mode != lastMode) {
                    (void)writeSysctlInt("kern.baldur_cpu.thermal_profile", dec.thermalProfile);
                    (void)writeSysctlInt("kern.baldur_cpu.cap0_khz", dec.cap0Khz);
                    (void)writeSysctlInt("kern.baldur_cpu.cap1_khz", dec.cap1Khz);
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

                const int extHint = ext ? 1 : 0;
                if (extHint != lastWifiExtHint) {
                    (void)writeSysctlInt("machdep.sm8750_wifi_external_power", extHint);
                    lastWifiExtHint = extHint;
                }
                const bool displayOff = queryDisplayStandby();
                const bool audioPlaying = queryAudioPlaying();
                const uint32_t hidIdleSec = queryHidIdleSecIokit();
                const BaldurDeepSleepDecision ds =
                    baldurEvaluateStandbyAndDeepSleep(displayOff, ext, false, audioPlaying, hidIdleSec,
                                                      BALDUR_DEEP_SLEEP_IDLE_SEC);
                if (ds.shouldFreezeStandby && !standbyFrozen) {
                    freezeNonEssentialUserProcs(&frozenList);
                    standbyFrozen = true;
                } else if (!ds.shouldFreezeStandby && standbyFrozen && !ds.shouldTriggerDeepSleep) {
                    thawFrozenUserProcs(&frozenList);
                    standbyFrozen = false;
                }
                if (ds.shouldTriggerDeepSleep) {
                    const time_t nowSec = time(NULL);
                    if (nowSec - lastDeepSleepReq >= 60) {
                        if (!ext && !standbyFrozen) {
                            freezeNonEssentialUserProcs(&frozenList);
                            standbyFrozen = true;
                        }
                        formatNow(ts, sizeof(ts));
                        printf("%s deep-sleep: idle=%us EXT=%s -> pmset sleepnow (bypassing user assertions)\n",
                               ts, hidIdleSec, ext ? "Yes" : "No");
                        char *const sleepArgs[] = {"pmset", "sleepnow", NULL};
                        runPmsetArgs(sleepArgs);
                        lastDeepSleepReq = nowSec;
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
    if (standbyFrozen) {
        thawFrozenUserProcs(&frozenList);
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
