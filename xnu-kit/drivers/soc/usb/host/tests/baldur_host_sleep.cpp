// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for BaldurHostSleep (SM8850 standalone USB host S2idle teardown/restore state machine).
#include "BaldurHostSleep.h"
#include <cassert>
#include <cstdio>

using namespace sm8750usbhost;

int main()
{
  int tok1 = 1, tok2 = 2, tok3 = 3;

  // 1. Normal boot -> sleep -> duplicate WillSleep -> wake -> second cycle.
  {
    BaldurHostSleep pm;
    assert(pm.state == HostPmState::idle);
    assert(pm.beginStart());
    assert(pm.state == HostPmState::starting);
    assert(pm.finishStart(true) == nullptr);
    assert(pm.state == HostPmState::running);
    assert(pm.nextStep() == HostPmStep::poll);

    auto a1 = pm.onWillSleep(&tok1);
    assert(a1.needAck && a1.kickWorker && a1.staleRef == nullptr);
    assert(pm.nextStep() == HostPmStep::teardown);
    assert(pm.state == HostPmState::sleeping);

    void *ack1 = pm.finishTeardown(true, 120, true);
    assert(ack1 == &tok1);
    assert(pm.state == HostPmState::asleep);
    assert(pm.sleeps == 1 && pm.teardownOk == 1 && pm.teardownFail == 0);
    assert(pm.lastDownMs == 120);

    // IOServicePM sends tellChangeDown (kIOMessageSystemWillSleep) a second time: must ack immediately.
    auto a2 = pm.onWillSleep(&tok2);
    assert(!a2.needAck && !a2.kickWorker && a2.staleRef == nullptr);
    assert(pm.nextStep() == HostPmStep::park);

    // System wakes (kIOMessageSystemHasPoweredOn).
    auto w1 = pm.onWake();
    assert(!w1.needAck && w1.kickWorker && w1.staleRef == nullptr);
    assert(pm.nextStep() == HostPmStep::restore);
    assert(pm.state == HostPmState::waking);

    void *ackW = pm.finishRestore(true, 450, false);
    assert(ackW == nullptr);
    assert(pm.state == HostPmState::running);
    assert(pm.wakes == 1 && pm.restoreOk == 1 && pm.restoreFail == 0 && !pm.lastSmmuRestored);
    assert(pm.lastUpMs == 450);
    assert(pm.nextStep() == HostPmStep::poll);

    // Second sleep/wake cycle with SMMU restoration flag.
    auto a3 = pm.onWillSleep(&tok3);
    assert(a3.needAck && a3.kickWorker);
    assert(pm.nextStep() == HostPmStep::teardown);
    assert(pm.finishTeardown(true, 95, true) == &tok3);
    auto w2 = pm.onWake();
    assert(w2.kickWorker);
    assert(pm.nextStep() == HostPmStep::restore);
    assert(pm.finishRestore(true, 610, true) == nullptr);
    assert(pm.sleeps == 2 && pm.wakes == 2 && pm.restoreOk == 2 && pm.lastSmmuRestored);
  }

  // 2. Sleep arrives during boot delay (state == idle): ack immediately, block beginStart until wake.
  {
    BaldurHostSleep pm;
    auto a = pm.onWillSleep(&tok1);
    assert(!a.needAck && a.kickWorker && a.staleRef == nullptr);
    assert(!pm.beginStart());
    auto w = pm.onWake();
    assert(w.kickWorker && w.staleRef == nullptr);
    assert(pm.beginStart());
    assert(pm.finishStart(true) == nullptr);
    assert(pm.state == HostPmState::running);
  }

  // 3. Sleep arrives during initial bring-up (state == starting): deferred ack until teardown completes.
  {
    BaldurHostSleep pm;
    assert(pm.beginStart());
    auto a = pm.onWillSleep(&tok1);
    assert(a.needAck && a.kickWorker && a.staleRef == nullptr);
    assert(pm.finishStart(true) == nullptr); // ref kept for immediate teardown
    assert(pm.nextStep() == HostPmStep::teardown);
    assert(pm.finishTeardown(true, 80, true) == &tok1);
    assert(pm.state == HostPmState::asleep);
  }

  // 4. Sleep cancelled (kIOMessageSystemWillNotSleep) before worker starts teardown.
  {
    BaldurHostSleep pm;
    assert(pm.beginStart());
    pm.finishStart(true);
    auto a = pm.onWillSleep(&tok1);
    assert(a.needAck);
    auto w = pm.onWake();
    assert(w.staleRef == &tok1 && w.kickWorker);
    assert(pm.nextStep() == HostPmStep::poll);
    assert(pm.sleeps == 0 && pm.wakes == 0);
  }

  // 5. Sleep cancelled mid-teardown: staleRef acked in onWake, finishTeardown -> asleep -> immediate restore.
  {
    BaldurHostSleep pm;
    assert(pm.beginStart());
    pm.finishStart(true);
    auto a = pm.onWillSleep(&tok1);
    assert(a.needAck);
    assert(pm.nextStep() == HostPmStep::teardown);
    auto w = pm.onWake();
    assert(w.staleRef == &tok1 && w.kickWorker);
    assert(pm.finishTeardown(true, 110, true) == nullptr); // already acked
    assert(pm.state == HostPmState::asleep);
    assert(pm.nextStep() == HostPmStep::restore);
    assert(pm.finishRestore(true, 320, false) == nullptr);
    assert(pm.state == HostPmState::running);
  }

  // 6. Sleep arrives mid-restore: ref held until teardown runs immediately after restore finishes.
  {
    BaldurHostSleep pm;
    assert(pm.beginStart());
    pm.finishStart(true);
    pm.onWillSleep(&tok1);
    assert(pm.nextStep() == HostPmStep::teardown);
    assert(pm.finishTeardown(true, 100, true) == &tok1);
    pm.onWake();
    assert(pm.nextStep() == HostPmStep::restore);
    auto a2 = pm.onWillSleep(&tok2);
    assert(a2.needAck && a2.staleRef == nullptr);
    assert(pm.finishRestore(true, 400, false) == nullptr);
    assert(pm.nextStep() == HostPmStep::teardown);
    assert(pm.finishTeardown(true, 90, true) == &tok2);
    assert(pm.state == HostPmState::asleep);
  }

  // 7. Restore fails while sleepWanted arrives mid-restore: transitions straight to asleep and acks ref.
  {
    BaldurHostSleep pm;
    assert(pm.beginStart());
    pm.finishStart(true);
    pm.onWillSleep(&tok1);
    assert(pm.nextStep() == HostPmStep::teardown);
    assert(pm.finishTeardown(true, 100, true) == &tok1);
    pm.onWake();
    assert(pm.nextStep() == HostPmStep::restore);
    auto a2 = pm.onWillSleep(&tok2);
    assert(a2.needAck);
    assert(pm.finishRestore(false, 200, false) == &tok2);
    assert(pm.state == HostPmState::asleep);
  }

  // 8. Restore failure bounded retries (kMaxWakeRetries = 2), then park until next sleep/wake.
  {
    BaldurHostSleep pm;
    assert(pm.beginStart());
    pm.finishStart(true);
    pm.onWillSleep(&tok1);
    assert(pm.nextStep() == HostPmStep::teardown);
    assert(pm.finishTeardown(true, 50, true) == &tok1);
    pm.onWake();
    assert(pm.nextStep() == HostPmStep::restore);
    assert(pm.finishRestore(false, 100, false) == nullptr);
    assert(pm.state == HostPmState::retry && pm.retriesLeft == 2);
    assert(pm.nextStep() == HostPmStep::retryWait);
    assert(pm.beginRetry());
    assert(pm.retriesLeft == 1 && pm.state == HostPmState::waking);
    assert(pm.finishRestore(false, 100, false) == nullptr);
    assert(pm.nextStep() == HostPmStep::retryWait);
    assert(pm.beginRetry());
    assert(pm.retriesLeft == 0);
    assert(pm.finishRestore(false, 100, false) == nullptr);
    assert(pm.nextStep() == HostPmStep::park);
    assert(!pm.beginRetry());

    // Subsequent sleep/wake resets retry budget and succeeds.
    auto a2 = pm.onWillSleep(&tok2);
    assert(!a2.needAck && pm.state == HostPmState::asleep);
    pm.onWake();
    assert(pm.nextStep() == HostPmStep::restore);
    assert(pm.retriesLeft == 2);
    assert(pm.finishRestore(true, 300, false) == nullptr);
    assert(pm.state == HostPmState::running);
  }

  // 9. Teardown timeout with nub still attached: acks sleep anyway (never hangs), stays stuck until nub clears.
  {
    BaldurHostSleep pm;
    assert(pm.beginStart());
    pm.finishStart(true);
    pm.onWillSleep(&tok1);
    assert(pm.nextStep() == HostPmStep::teardown);
    assert(pm.finishTeardown(false, 5000, false) == &tok1);
    assert(pm.state == HostPmState::stuck && pm.teardownFail == 1);
    pm.onWake();
    assert(pm.nextStep() == HostPmStep::park); // refuses to double-attach
    assert(pm.resolveStuck(true));
    assert(pm.state == HostPmState::asleep);
    assert(pm.nextStep() == HostPmStep::restore);
  }

  std::printf("baldur-host-sleep: ok\n");
  return 0;
}
