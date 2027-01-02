// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C99/C++ refresh-rate and idle-backoff policy for baldur-set-hz --daemon.
// Shared between tools/baldur-power-policy/src/baldur_set_hz.m and host unit tests.
#pragma once

#include <math.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct BaldurHzPolicyConfig {
  int acHz;
  int batQuietHz;
  int lpmHz;
  bool idleHzEnable;
  int idleHz;
  int idleVblHz;       // Kernel NativeGopDisplay idle VBL cadence (0=off, 1..60, default 1 Hz)
  double idleTimeoutSec;
  bool idleOnAc;
  unsigned pollMs;
  unsigned idleWakePollMs;
  unsigned asleepPollMs;
} BaldurHzPolicyConfig;

typedef struct BaldurHzInput {
  bool externalPower;
  bool lowPowerMode;
  bool displayAsleep;
  bool manualPaused;
  double hidIdleSec; // < 0 if unavailable
  bool mediaActive;  // Any audio output or hardware video decode/encode active
} BaldurHzInput;

typedef struct BaldurHzDecision {
  int targetHz;        // 0 = leave current refresh rate untouched
  unsigned nextSleepMs;
  bool isIdleDropped;
  int kernelIdleVblHz; // Written to machdep.native_gop_display_idle_vbl_hz
  bool kernelMediaActive; // Written to machdep.native_gop_display_media_active
} BaldurHzDecision;

static inline int baldurClampInt(int v, int lo, int hi) {
  return v < lo ? lo : (v > hi ? hi : v);
}

static inline unsigned baldurClampUint(unsigned v, unsigned lo, unsigned hi) {
  return v < lo ? lo : (v > hi ? hi : v);
}

static inline double baldurClampDouble(double v, double lo, double hi) {
  if (isnan(v)) return lo;
  return v < lo ? lo : (v > hi ? hi : v);
}

static inline void baldurHzPolicyDefaults(BaldurHzPolicyConfig *cfg) {
  cfg->acHz = 165;
  cfg->batQuietHz = 120;
  cfg->lpmHz = 120;
  cfg->idleHzEnable = true;
  cfg->idleHz = 60;
  cfg->idleVblHz = 1;
  cfg->idleTimeoutSec = 5.0;
  cfg->idleOnAc = true;
  cfg->pollMs = 2000u;
  cfg->idleWakePollMs = 250u;
  cfg->asleepPollMs = 10000u;
}

static inline bool baldurHzPolicyApplyKV(BaldurHzPolicyConfig *cfg,
                                         const char *key,
                                         const char *val) {
  if (!cfg || !key || !val || !*key || !*val) return false;
  if (strcmp(key, "AC_HZ") == 0) {
    cfg->acHz = baldurClampInt(atoi(val), 30, 240);
    return true;
  }
  if (strcmp(key, "BAT_QUIET_HZ") == 0) {
    cfg->batQuietHz = baldurClampInt(atoi(val), 30, 240);
    return true;
  }
  if (strcmp(key, "LPM_HZ") == 0) {
    cfg->lpmHz = baldurClampInt(atoi(val), 30, 240);
    return true;
  }
  if (strcmp(key, "IDLE_HZ_ENABLE") == 0) {
    cfg->idleHzEnable = (atoi(val) != 0);
    return true;
  }
  if (strcmp(key, "IDLE_HZ") == 0) {
    cfg->idleHz = baldurClampInt(atoi(val), 30, 240);
    return true;
  }
  if (strcmp(key, "IDLE_VBL_HZ") == 0) {
    cfg->idleVblHz = baldurClampInt(atoi(val), 0, 60);
    return true;
  }
  if (strcmp(key, "IDLE_HZ_TIMEOUT_SEC") == 0) {
    cfg->idleTimeoutSec = baldurClampDouble(atof(val), 1.0, 300.0);
    return true;
  }
  if (strcmp(key, "IDLE_HZ_ON_AC") == 0) {
    cfg->idleOnAc = (atoi(val) != 0);
    return true;
  }
  if (strcmp(key, "POLL_INTERVAL") == 0) {
    const int sec = baldurClampInt(atoi(val), 1, 60);
    cfg->pollMs = (unsigned)sec * 1000u;
    return true;
  }
  if (strcmp(key, "IDLE_WAKE_POLL_MS") == 0) {
    cfg->idleWakePollMs = baldurClampUint((unsigned)atoi(val), 50u, 2000u);
    return true;
  }
  if (strcmp(key, "ASLEEP_POLL_SEC") == 0) {
    const int sec = baldurClampInt(atoi(val), 2, 120);
    cfg->asleepPollMs = (unsigned)sec * 1000u;
    return true;
  }
  return false;
}

static inline BaldurHzDecision baldurHzPolicyDecide(const BaldurHzPolicyConfig *cfg,
                                                    const BaldurHzInput *in) {
  BaldurHzDecision d = {0, 2000u, false, 0, false};
  if (!cfg || !in) return d;

  const unsigned pollMs = baldurClampUint(cfg->pollMs, 250u, 60000u);
  const unsigned wakeMs = baldurClampUint(cfg->idleWakePollMs, 50u, pollMs);
  const unsigned asleepMs = baldurClampUint(cfg->asleepPollMs, pollMs, 120000u);

  d.kernelMediaActive = in->mediaActive;
  if (in->manualPaused) {
    d.targetHz = 0;
    d.nextSleepMs = pollMs;
    d.kernelIdleVblHz = 0;
    return d;
  }
  if (in->displayAsleep) {
    d.targetHz = 0;
    d.nextSleepMs = asleepMs;
    d.kernelIdleVblHz = 0;
    return d;
  }

  const int baseHz = in->lowPowerMode
                         ? baldurClampInt(cfg->lpmHz, 30, 240)
                         : (in->externalPower ? baldurClampInt(cfg->acHz, 30, 240)
                                              : baldurClampInt(cfg->batQuietHz, 30, 240));
  const int idleHz = baldurClampInt(cfg->idleHz, 30, 240);
  const int idleVblHz = baldurClampInt(cfg->idleVblHz, 0, 60);
  const bool idleAllowed = cfg->idleHzEnable && !in->mediaActive &&
                           (!in->externalPower || cfg->idleOnAc) &&
                           (idleHz < baseHz) && (in->hidIdleSec >= 0.0);

  if (!idleAllowed) {
    d.targetHz = baseHz;
    d.nextSleepMs = pollMs;
    d.kernelIdleVblHz = 0;
    return d;
  }

  const double timeoutSec = baldurClampDouble(cfg->idleTimeoutSec, 1.0, 300.0);
  if (in->hidIdleSec >= timeoutSec) {
    d.targetHz = idleHz;
    d.isIdleDropped = true;
    d.kernelIdleVblHz = idleVblHz;
    d.nextSleepMs = wakeMs;
    return d;
  }

  d.targetHz = baseHz;
  d.isIdleDropped = false;
  d.kernelIdleVblHz = 0;
  const double remainMs = ceil((timeoutSec - in->hidIdleSec) * 1000.0);
  if (remainMs <= (double)wakeMs) {
    d.nextSleepMs = wakeMs;
  } else if (remainMs < (double)pollMs) {
    d.nextSleepMs = (unsigned)remainMs;
  } else {
    d.nextSleepMs = pollMs;
  }
  return d;
}

#ifdef __cplusplus
}
#endif
