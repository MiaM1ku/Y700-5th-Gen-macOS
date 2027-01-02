// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for tools/baldur-power-policy/src/hz_policy.h.
#include <assert.h>
#include <stdio.h>

#include "../src/hz_policy.h"

static void testDefaultsAndBasicModes(void) {
  BaldurHzPolicyConfig cfg;
  baldurHzPolicyDefaults(&cfg);
  assert(cfg.acHz == 165);
  assert(cfg.batQuietHz == 120);
  assert(cfg.lpmHz == 120);
  assert(cfg.idleHzEnable);
  assert(cfg.idleVblHz == 1);
  assert(cfg.idleOnAc);
  assert(cfg.asleepPollMs == 10000u);

  // AC active (hidIdleSec < timeout) -> 165 Hz
  BaldurHzInput in = {true, false, false, false, 1.0, false};
  BaldurHzDecision d = baldurHzPolicyDecide(&cfg, &in);
  assert(d.targetHz == 165);
  assert(!d.isIdleDropped);
  assert(d.kernelIdleVblHz == 0);

  // AC idle >= 5 s with no media -> 60 Hz + 1 Hz kernel VBL throttle
  in.hidIdleSec = 12.0;
  d = baldurHzPolicyDecide(&cfg, &in);
  assert(d.targetHz == 60);
  assert(d.isIdleDropped);
  assert(d.kernelIdleVblHz == 1);

  // AC idle >= 5 s WITH media playing -> stays 165 Hz, VBL throttle off
  in.mediaActive = true;
  d = baldurHzPolicyDecide(&cfg, &in);
  assert(d.targetHz == 165);
  assert(!d.isIdleDropped);
  assert(d.kernelIdleVblHz == 0);

  // Battery quiet (active input) -> 120 Hz
  in.externalPower = false;
  in.mediaActive = false;
  in.hidIdleSec = 1.0;
  d = baldurHzPolicyDecide(&cfg, &in);
  assert(d.targetHz == 120);
  assert(!d.isIdleDropped);

  // Manual LPM on AC (active input) -> LPM_HZ (120 Hz)
  in.externalPower = true;
  in.lowPowerMode = true;
  d = baldurHzPolicyDecide(&cfg, &in);
  assert(d.targetHz == 120);
  assert(!d.isIdleDropped);
}

static void testSleepAndManualPauseSuppression(void) {
  BaldurHzPolicyConfig cfg;
  baldurHzPolicyDefaults(&cfg);
  cfg.idleHzEnable = true;

  // Display asleep -> never switch modes and back off poll to 10 s
  BaldurHzInput in = {false, false, true, false, 60.0, false};
  BaldurHzDecision d = baldurHzPolicyDecide(&cfg, &in);
  assert(d.targetHz == 0);
  assert(!d.isIdleDropped);
  assert(d.nextSleepMs == 10000u);

  // Manual pause -> do not touch display
  in.displayAsleep = false;
  in.manualPaused = true;
  d = baldurHzPolicyDecide(&cfg, &in);
  assert(d.targetHz == 0);
  assert(!d.isIdleDropped);
  assert(d.nextSleepMs == 2000u);
}

static void testOptInIdleRefreshDropAndFastWake(void) {
  BaldurHzPolicyConfig cfg;
  baldurHzPolicyDefaults(&cfg);
  assert(baldurHzPolicyApplyKV(&cfg, "IDLE_HZ_ENABLE", "1"));
  assert(baldurHzPolicyApplyKV(&cfg, "IDLE_HZ", "60"));
  assert(baldurHzPolicyApplyKV(&cfg, "IDLE_HZ_TIMEOUT_SEC", "5"));
  assert(baldurHzPolicyApplyKV(&cfg, "IDLE_WAKE_POLL_MS", "250"));

  // Battery, active input (0.5 s idle): stays 120 Hz, sleeps normal 2000 ms
  BaldurHzInput in = {false, false, false, false, 0.5, false};
  BaldurHzDecision d = baldurHzPolicyDecide(&cfg, &in);
  assert(d.targetHz == 120);
  assert(!d.isIdleDropped);
  assert(d.nextSleepMs == 2000u);

  // Battery, 4.25 s idle (0.75 s remaining): schedules wakeup right at timeout (750 ms)
  in.hidIdleSec = 4.25;
  d = baldurHzPolicyDecide(&cfg, &in);
  assert(d.targetHz == 120);
  assert(!d.isIdleDropped);
  assert(d.nextSleepMs == 750u);

  // Battery, >= 5.0 s idle: drops to 60 Hz and uses fast 250 ms wake poll
  in.hidIdleSec = 5.0;
  d = baldurHzPolicyDecide(&cfg, &in);
  assert(d.targetHz == 60);
  assert(d.isIdleDropped);
  assert(d.nextSleepMs == 250u);

  // Touch/pointer event arrives (0.05 s idle): snaps back to 120 Hz immediately
  in.hidIdleSec = 0.05;
  d = baldurHzPolicyDecide(&cfg, &in);
  assert(d.targetHz == 120);
  assert(!d.isIdleDropped);

  // On AC with IDLE_HZ_ON_AC=0: stays 165 Hz even after 30 s idle
  assert(baldurHzPolicyApplyKV(&cfg, "IDLE_HZ_ON_AC", "0"));
  in.externalPower = true;
  in.hidIdleSec = 30.0;
  d = baldurHzPolicyDecide(&cfg, &in);
  assert(d.targetHz == 165);
  assert(!d.isIdleDropped);

  // On AC with IDLE_HZ_ON_AC=1: drops to 60 Hz
  assert(baldurHzPolicyApplyKV(&cfg, "IDLE_HZ_ON_AC", "1"));
  d = baldurHzPolicyDecide(&cfg, &in);
  assert(d.targetHz == 60);
  assert(d.isIdleDropped);
  assert(d.nextSleepMs == 250u);

  // Unavailable HID idle (< 0): safely stays at base Hz
  in.hidIdleSec = -1.0;
  d = baldurHzPolicyDecide(&cfg, &in);
  assert(d.targetHz == 165);
  assert(!d.isIdleDropped);
}

static void testConfigClamping(void) {
  BaldurHzPolicyConfig cfg;
  baldurHzPolicyDefaults(&cfg);
  assert(baldurHzPolicyApplyKV(&cfg, "AC_HZ", "999"));
  assert(cfg.acHz == 240);
  assert(baldurHzPolicyApplyKV(&cfg, "IDLE_HZ", "5"));
  assert(cfg.idleHz == 30);
  assert(baldurHzPolicyApplyKV(&cfg, "IDLE_HZ_TIMEOUT_SEC", "0.1"));
  assert(cfg.idleTimeoutSec == 1.0);
  assert(baldurHzPolicyApplyKV(&cfg, "ASLEEP_POLL_SEC", "1"));
  assert(cfg.asleepPollMs == 2000u);
  assert(!baldurHzPolicyApplyKV(&cfg, "UNKNOWN_KEY", "123"));
}

int main(void) {
  testDefaultsAndBasicModes();
  testSleepAndManualPauseSuppression();
  testOptInIdleRefreshDropAndFastWake();
  testConfigClamping();
  printf("test_hz_policy: ALL PASS\n");
  return 0;
}
