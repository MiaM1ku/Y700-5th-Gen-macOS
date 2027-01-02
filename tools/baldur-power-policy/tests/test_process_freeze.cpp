// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for tools/baldur-power-policy/src/process_freeze.h.
#include <assert.h>
#include <stdio.h>

#include "../src/process_freeze.h"

int main(void) {
  // Protected processes and root daemons must NEVER be frozen.
  assert(!baldurShouldFreezeProcess(1, 500, 0, "launchd", false));
  assert(!baldurShouldFreezeProcess(500, 500, 501, "MyApp", false));
  assert(!baldurShouldFreezeProcess(200, 500, 0, "rootdaemon", false));
  assert(!baldurShouldFreezeProcess(175, 500, 501, "WindowServer", false));
  assert(!baldurShouldFreezeProcess(1571, 500, 501, "baldur-osk", false));
  assert(!baldurShouldFreezeProcess(4383, 500, 501, "deskflow-core", false));
  assert(!baldurShouldFreezeProcess(900, 500, 501, "sshd-session", false));

  // Audio playback blocks freezing user apps.
  assert(!baldurShouldFreezeProcess(1234, 500, 501, "Safari", true));

  // Regular third-party user apps are eligible for safe SIGSTOP freeze during standby.
  assert(baldurShouldFreezeProcess(1234, 500, 501, "Safari", false));
  assert(baldurShouldFreezeProcess(1235, 500, 501, "WeChat", false));

  // Frozen PID tracker deduplicates and clears cleanly.
  BaldurFrozenList list = {{0}, 0};
  assert(baldurFrozenListAdd(&list, 1234));
  assert(!baldurFrozenListAdd(&list, 1234));
  assert(baldurFrozenListAdd(&list, 1235));
  assert(list.count == 2);
  baldurFrozenListClear(&list);
  assert(list.count == 0);

  // 10-minute deep sleep & AC/Battery split policy (bypasses Deskflow assertions when idle >= 600s).
  BaldurDeepSleepDecision d = baldurEvaluateStandbyAndDeepSleep(true, false, false, false, 600, 600);
  assert(d.shouldFreezeStandby && d.shouldTriggerDeepSleep && d.wifiSleepOffPolicy == 3 && !d.acTcpKeepAlive);

  // Active media playback blocks forced deep sleep and standby freezing.
  d = baldurEvaluateStandbyAndDeepSleep(true, false, false, true, 900, 600);
  assert(!d.shouldFreezeStandby && !d.shouldTriggerDeepSleep);

  // Under 10 minutes idle does not trigger deep sleep.
  d = baldurEvaluateStandbyAndDeepSleep(false, true, false, false, 599, 600);
  assert(!d.shouldFreezeStandby && !d.shouldTriggerDeepSleep && d.wifiSleepOffPolicy == 3 && d.acTcpKeepAlive);

  // Manual pause disables both freeze and forced deep sleep.
  d = baldurEvaluateStandbyAndDeepSleep(true, true, true, false, 900, 600);
  assert(!d.shouldFreezeStandby && !d.shouldTriggerDeepSleep);

  printf("test_process_freeze: all passed\n");
  return 0;
}
