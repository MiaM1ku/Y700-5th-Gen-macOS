// SPDX-License-Identifier: BSD-2-Clause-Patent
// Safe standby/deep-sleep non-essential process freezing (SIGSTOP/SIGCONT) with protected whitelist
// and 10-minute idle deep-sleep policy for baldur-power-daemon.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BALDUR_FREEZE_MAX_PIDS 256u
#define BALDUR_DEEP_SLEEP_IDLE_SEC 600u

typedef struct BaldurFrozenList {
  int32_t pids[BALDUR_FREEZE_MAX_PIDS];
  size_t count;
} BaldurFrozenList;

static inline bool baldurIsProtectedProcessName(const char *name) {
  if (!name || !*name) return true;
  static const char *const kProtected[] = {
      "kernel_task",        "launchd",           "WindowServer",
      "loginwindow",        "sshd",              "sshd-session",
      "powerd",             "coreaudiod",        "notifyd",
      "logd",               "opendirectoryd",    "cfprefsd",
      "SystemUIServer",     "Dock",              "Finder",
      "ControlCenter",      "NotificationCenter","UserEventAgent",
      "baldur-power-daemon","baldur-set-hz",     "baldur-osk",
      "baldur-pen-bridge",  "sm8750-rotated",    "sm8750-wifi-supplicant",
      "StatusTrio",         "clip_bridge",       "gesture_receiver",
      "deskflow-core",      "bash",              "zsh",
      "sh",
  };
  for (size_t i = 0; i < sizeof(kProtected) / sizeof(kProtected[0]); ++i) {
    if (strcmp(name, kProtected[i]) == 0) return true;
  }
  return false;
}

static inline bool baldurShouldFreezeProcess(int32_t pid,
                                             int32_t selfPid,
                                             uint32_t uid,
                                             const char *name,
                                             bool audioPlaying) {
  if (pid <= 1 || pid == selfPid) return false;
  // Only freeze regular user sessions (uid >= 501); never touch root/system daemons.
  if (uid < 501u) return false;
  if (audioPlaying) return false;
  if (baldurIsProtectedProcessName(name)) return false;
  return true;
}

static inline bool baldurFrozenListAdd(BaldurFrozenList *list, int32_t pid) {
  if (!list || pid <= 1) return false;
  for (size_t i = 0; i < list->count; ++i) {
    if (list->pids[i] == pid) return false;
  }
  if (list->count >= BALDUR_FREEZE_MAX_PIDS) return false;
  list->pids[list->count++] = pid;
  return true;
}

static inline void baldurFrozenListClear(BaldurFrozenList *list) {
  if (!list) return;
  list->count = 0;
}

typedef struct BaldurDeepSleepDecision {
  bool shouldFreezeStandby;
  bool shouldTriggerDeepSleep;
  int wifiSleepOffPolicy; // 3 = auto (AC keep-on / Battery off+rejoin)
  bool acTcpKeepAlive;
} BaldurDeepSleepDecision;

static inline BaldurDeepSleepDecision baldurEvaluateStandbyAndDeepSleep(
    bool displayAsleep,
    bool externalPower,
    bool manualPaused,
    bool mediaActive,
    uint32_t idleSec,
    uint32_t deepSleepIdleSec) {
  BaldurDeepSleepDecision d = {false, false, 3, true};
  if (manualPaused) return d;
  const uint32_t threshold = deepSleepIdleSec ? deepSleepIdleSec : BALDUR_DEEP_SLEEP_IDLE_SEC;
  // Freeze non-essential user processes whenever display is asleep (standby) or before battery deep sleep.
  d.shouldFreezeStandby = displayAsleep && !mediaActive;
  // Actively trigger pmset sleepnow past 10 min idle (ignoring Deskflow/background sleep assertions)
  // unless media playback is active.
  d.shouldTriggerDeepSleep = !mediaActive && (idleSec >= threshold);
  d.wifiSleepOffPolicy = 3; // Auto: AC keeps Wi-Fi on for push; Battery powers off PCIe0+WCN7860.
  d.acTcpKeepAlive = externalPower;
  return d;
}

#ifdef __cplusplus
}
#endif
