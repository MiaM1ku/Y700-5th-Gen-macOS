// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for Task A3 USB-C host sleep/dwell/IRQ-drain/quiesce/idle stability fixes:
//   - BaldurHostSleep lateRetry, nubHeld ownership, beginLateStop / finishLateStop ACK preservation
//   - BaldurUsbDwell 15 s elapsed-time budget independent of kick frequency
//   - NubSource secondary interrupter deliver(source), inFlight/closed drain, stale nub rejection
//   - NubSource::quiesce() first-zero return semantics under concurrent rejected entrants
//   - baldurUsbEmptyIrq() exact TB323FU idle signature + baldur-usb-idle-opt=0 opt-out
#include "BaldurHostSleep.h"
#include "NubInterrupt.h"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <thread>

using namespace sm8750usbhost;

namespace {

struct MockTarget {};
struct MockNub {};

struct SecState {
  int calls[3] = {};
  int lastSource = -1;
};

void mockHandler(MockTarget *, void *ref, MockNub *, int source)
{
  auto *st = static_cast<SecState *>(ref);
  if (source >= 0 && source < 3) st->calls[source]++;
  st->lastSource = source;
}

using TestSource = NubSource<void (*)(MockTarget *, void *, MockNub *, int), MockTarget, MockNub>;

void testSleepNubOwnershipAndLateRetry()
{
  int tok1 = 1, tok2 = 2, tok3 = 3;

  // 1. Failed boot start with sleepWanted=true and nubHeld=true must stay stuck (never asleep) and ack sleep.
  {
    BaldurHostSleep pm;
    assert(pm.beginStart());
    const auto a = pm.onWillSleep(&tok1);
    assert(a.needAck);
    assert(pm.finishStart(/*ok=*/false, /*nubHeld=*/true) == &tok1);
    assert(pm.state == HostPmState::stuck);
    assert(!pm.beginLateStop());  // sleepWanted is still true

    // Wake arrives: stays parked in stuck until late nub termination runs beginLateStop/finishLateStop.
    pm.onWake();
    assert(pm.nextStep() == HostPmStep::park);
    assert(pm.beginLateStop());
    assert(pm.state == HostPmState::sleeping);
    assert(pm.finishLateStop(/*ok=*/true) == nullptr);
    assert(pm.state == HostPmState::asleep);
    assert(pm.nextStep() == HostPmStep::restore);
  }

  // 2. Failed wake restore with nubHeld=true sets lateRetry=true, preserves retriesLeft, and blocks restore until cleared.
  {
    BaldurHostSleep pm;
    assert(pm.beginStart());
    assert(pm.finishStart(true) == nullptr);
    pm.onWillSleep(&tok1);
    assert(pm.nextStep() == HostPmStep::teardown);
    assert(pm.finishTeardown(true, 80, true) == &tok1);
    pm.onWake();
    assert(pm.nextStep() == HostPmStep::restore);
    assert(pm.retriesLeft == BaldurHostSleep::kMaxWakeRetries);

    // Restore fails while appleTerminate() timed out holding gNub.
    assert(pm.finishRestore(/*ok=*/false, 5200, false, /*nubHeld=*/true) == nullptr);
    assert(pm.state == HostPmState::stuck && pm.lateRetry);
    assert(pm.retriesLeft == BaldurHostSleep::kMaxWakeRetries);
    assert(pm.nextStep() == HostPmStep::park);
    assert(!pm.beginRetry());

    // Late termination finishes: beginLateStop() -> finishLateStop(true) restores retry state (not asleep).
    assert(pm.beginLateStop());
    assert(pm.state == HostPmState::sleeping);
    // Sleep arrives mid-late-stop and is cancelled or acked on finishLateStop.
    const auto sleepDuringLate = pm.onWillSleep(&tok2);
    assert(sleepDuringLate.needAck && !pm.lateRetry);
    // If interrupt drain fails, finishLateStop(false) returns tok2 and stays stuck.
    assert(pm.finishLateStop(/*ok=*/false) == &tok2);
    assert(pm.state == HostPmState::stuck);

    // Wake clears sleepWanted; next late stop succeeds and transitions to asleep (since sleep cleared lateRetry).
    pm.onWake();
    assert(pm.beginLateStop());
    assert(pm.finishLateStop(/*ok=*/true) == nullptr);
    assert(pm.state == HostPmState::asleep);
    assert(pm.nextStep() == HostPmStep::restore);

    // Fail again with nubHeld=true while awake, then clean late stop without intervening sleep -> HostPmState::retry!
    assert(pm.finishRestore(/*ok=*/false, 5100, false, /*nubHeld=*/true) == nullptr);
    assert(pm.state == HostPmState::stuck && pm.lateRetry);
    assert(pm.beginLateStop());
    assert(pm.finishLateStop(/*ok=*/true) == nullptr);
    assert(pm.state == HostPmState::retry && !pm.lateRetry);
    assert(pm.nextStep() == HostPmStep::retryWait);
    assert(pm.beginRetry());
    assert(pm.retriesLeft == BaldurHostSleep::kMaxWakeRetries - 1);
    assert(pm.finishRestore(/*ok=*/true, 310, true, /*nubHeld=*/false) == nullptr);
    assert(pm.state == HostPmState::running);
  }

  // 3. Sleep arrives during late stop and late stop succeeds: pendingRef is still acknowledged cleanly.
  {
    BaldurHostSleep pm;
    assert(pm.beginStart());
    assert(pm.finishStart(/*ok=*/false, /*nubHeld=*/true) == nullptr);
    assert(pm.state == HostPmState::stuck);
    assert(pm.beginLateStop());
    const auto a = pm.onWillSleep(&tok3);
    assert(a.needAck);
    assert(pm.finishLateStop(/*ok=*/true) == &tok3);
    assert(pm.state == HostPmState::asleep);
  }

  std::puts("PASS: BaldurHostSleep nubHeld, lateRetry, and beginLateStop/finishLateStop ACK");
}

void testDualPortDwellElapsedTime()
{
  BaldurUsbDwell d;
  d.begin(/*connected=*/false, 1000);
  assert(d.timing && d.emptyAt == 1000);

  // Rapid kicks (e.g. 50 calls over 14,999 ms) must NOT prematurely switch ports.
  for (uint64_t t = 1000; t < 16000; t += 300) {
    assert(!d.change(/*connected=*/false, t));
  }
  assert(!d.change(false, 15999));

  // Exactly at 15,000 ms elapsed: switches once and re-anchors emptyAt.
  assert(d.change(false, 16000));
  assert(d.emptyAt == 16000);
  assert(!d.change(false, 30999));
  assert(d.change(false, 31000));

  // Device connects: cancels dwell timer cleanly.
  assert(!d.change(/*connected=*/true, 32000));
  assert(!d.timing);

  // Unplug starts a fresh 15 s dwell window from unplug time.
  assert(!d.change(/*connected=*/false, 40000));
  assert(d.timing && d.emptyAt == 40000);
  assert(!d.change(false, 54999));
  assert(d.change(false, 55000));

  // Backward clock jump re-anchors safely without unsigned underflow.
  assert(!d.change(false, 1000));
  assert(d.timing && d.emptyAt == 1000);
  assert(!d.change(false, 15999));
  assert(d.change(false, 16000));

  std::puts("PASS: BaldurUsbDwell 15 s elapsed-time dual-port dwell");
}

void testSecondaryInterruptDrainAndFirstZeroQuiesce()
{
  MockTarget t;
  MockNub nub1, nub2;
  SecState st;
  TestSource src, sec[2];

  unsigned slept = 0;
  auto waitMs = [&](unsigned ms) { slept += ms; };

  // Open primary + two secondary interrupter sources (1 and 2).
  src.open();
  sec[0].open();
  sec[1].open();
  assert(src.install(&t, mockHandler, &st, &nub1) && src.enable(&nub1));
  assert(sec[0].install(&t, mockHandler, &st, &nub1) && sec[0].enable(&nub1));
  assert(sec[1].install(&t, mockHandler, &st, &nub1) && sec[1].enable(&nub1));

  // Verify source indices 0, 1, 2 are forwarded verbatim to the handler.
  assert(src.deliver() && st.calls[0] == 1 && st.lastSource == 0);
  assert(sec[0].deliver(1) && st.calls[1] == 1 && st.lastSource == 1);
  assert(sec[1].deliver(2) && st.calls[2] == 1 && st.lastSource == 2);

  // Foreign/retired nub cannot enable, disable, or remove active secondary sources.
  assert(!sec[0].enable(&nub2));
  sec[0].disable(&nub2);
  assert(sec[0].live());
  assert(sec[0].remove(&nub2, waitMs, 10) && sec[0].registered());

  // Multi-source close + drain when secondary source 1 has an in-flight callback that clears on wait #3.
  sec[0].inFlight = 1;
  (void)src.close(waitMs, 0);
  (void)sec[0].close(waitMs, 0);
  (void)sec[1].close(waitMs, 0);
  unsigned elapsed = 0;
  bool drained = false;
  for (; elapsed <= 10; ++elapsed) {
    bool ok = src.quiesce(waitMs, 0);
    for (int i = 0; i < 2; ++i)
      if (!sec[i].quiesce(waitMs, 0)) ok = false;
    if (ok) {
      drained = true;
      break;
    }
    if (elapsed == 2) sec[0].inFlight = 0;
  }
  assert(drained && elapsed == 3);
  assert(!src.deliver() && !sec[0].deliver(1) && !sec[1].deliver(2));
  assert(!sec[0].enable(&nub1) && !sec[1].enable(&nub1));

  // First-zero quiesce check (08-usb-quiesce.patch):
  // Once inFlight hits 0 after enabled=0, quiesce() returns true immediately even if rejected
  // concurrent deliver() entrants keep bumping inFlight without running the handler.
  TestSource raceSrc;
  raceSrc.open();
  assert(raceSrc.install(&t, mockHandler, &st, &nub1) && raceSrc.enable(&nub1));
  std::atomic<bool> stopHammer{false};
  std::atomic<uint64_t> rejectedEntries{0};
  std::thread hammer([&] {
    while (!stopHammer.load(std::memory_order_acquire)) {
      if (!raceSrc.deliver(1)) rejectedEntries.fetch_add(1, std::memory_order_relaxed);
    }
  });
  unsigned raceSlept = 0;
  const bool qOk = raceSrc.quiesce([&](unsigned ms) {
    raceSlept += ms;
    std::this_thread::yield();
  }, 5000);
  stopHammer.store(true, std::memory_order_release);
  hammer.join();
  assert(qOk);
  assert(raceSrc.inFlight == 0);

  // Bounded budget 0 with inFlight == 1 returns false without sleeping.
  TestSource busySrc;
  busySrc.open();
  busySrc.inFlight = 1;
  slept = 0;
  assert(!busySrc.quiesce(waitMs, 0) && slept == 0);
  assert(!busySrc.quiesce(waitMs, 4) && slept == 4);
  busySrc.inFlight = 0;
  slept = 0;
  assert(busySrc.quiesce(waitMs, 0) && slept == 0);

  std::puts("PASS: NubSource secondary interrupter drain, stale rejection, and first-zero quiesce");
}

void testBaldurUsbEmptyIrqPolicy()
{
  constexpr uint32_t kEmpty = 0x0e0002a0u;

  // Exact observed idle TB323FU signature: suppress 250 ms fast-poll burst rearm.
  assert(baldurUsbEmptyIrq(true, true, false, 2, kEmpty, kEmpty, 2, 2, 2));
  assert(baldurUsbEmptyIrq(true, true, false, 2, kEmpty, kEmpty, 2, 2, 2, true));

  // Boot-arg opt-out baldur-usb-idle-opt=0 disables idle suppression immediately.
  assert(!baldurUsbEmptyIrq(true, true, false, 2, kEmpty, kEmpty, 2, 2, 2, false));

  // Non-baldur board, unattached SPI line, fallback polling, or port count != 2 -> keep fast path.
  assert(!baldurUsbEmptyIrq(false, true, false, 2, kEmpty, kEmpty, 2, 2, 2));
  assert(!baldurUsbEmptyIrq(true, false, false, 2, kEmpty, kEmpty, 2, 2, 2));
  assert(!baldurUsbEmptyIrq(true, true, true, 2, kEmpty, kEmpty, 2, 2, 2));
  assert(!baldurUsbEmptyIrq(true, true, false, 1, kEmpty, kEmpty, 2, 2, 2));
  assert(!baldurUsbEmptyIrq(true, true, false, 3, kEmpty, kEmpty, 2, 2, 2));

  // Any connected device (CCS bit 0), port change bit (CSC), reset, or speed -> keep fast path.
  assert(!baldurUsbEmptyIrq(true, true, false, 2, 0x0e000a03u, kEmpty, 2, 2, 2));
  assert(!baldurUsbEmptyIrq(true, true, false, 2, kEmpty, kEmpty | 1u, 2, 2, 2));
  assert(!baldurUsbEmptyIrq(true, true, false, 2, kEmpty | (1u << 17), kEmpty, 2, 2, 2));

  // Any pending or disabled interrupter (IMAN != 2) -> keep fast path.
  assert(!baldurUsbEmptyIrq(true, true, false, 2, kEmpty, kEmpty, 3, 2, 2));
  assert(!baldurUsbEmptyIrq(true, true, false, 2, kEmpty, kEmpty, 2, 3, 2));
  assert(!baldurUsbEmptyIrq(true, true, false, 2, kEmpty, kEmpty, 2, 2, 3));
  assert(!baldurUsbEmptyIrq(true, true, false, 2, kEmpty, kEmpty, 0, 2, 2));

  std::puts("PASS: baldurUsbEmptyIrq exact idle signature and baldur-usb-idle-opt=0 opt-out");
}

}  // namespace

int main()
{
  testSleepNubOwnershipAndLateRetry();
  testDualPortDwellElapsedTime();
  testSecondaryInterruptDrainAndFirstZeroQuiesce();
  testBaldurUsbEmptyIrqPolicy();
  std::puts("PASS: usb_stability_idle_host (all scenarios verified)");
  return 0;
}
