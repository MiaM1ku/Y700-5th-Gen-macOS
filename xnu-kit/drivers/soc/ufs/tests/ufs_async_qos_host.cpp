// SPDX-License-Identifier: BSD-2-Clause-Patent
// Track G host tests (ASan + UBSan) for UfsAsyncQueue.h IRQ stack hardening,
// timeout reap-before-recover, bitmask replay, and UfsCpuQos.h bounded burst QoS.
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

#define UFS_ASYNC_HOST_TEST 1
#define UFS_QOS_HOST_TEST 1
#include "../UfsAsyncQueue.h"
#include "../UfsCpuQos.h"

namespace {

struct FakeMmio {
  std::atomic<uint32_t> db { 0 };
  uint32_t is = 0;
  uint32_t ie = 0;
  uint32_t hcs = 0xFU; // DP | UTRLRDY | UTMRLRDY | UCRDY
  uint32_t uecdl = 0;

  uint32_t read32 (unsigned offset)
  {
    switch (offset) {
      case 0x20: return is;
      case 0x24: return ie;
      case 0x30: return hcs;
      case 0x58: return db.load (std::memory_order_acquire);
      case kUfsUecdlOffset: return uecdl;
      default: return 0;
    }
  }

  void write32 (unsigned offset, uint32_t value)
  {
    switch (offset) {
      case 0x20: is &= ~value; break;
      case 0x24: ie = value; break;
      case 0x58: db.fetch_or (value, std::memory_order_acq_rel); break;
      default: break;
    }
  }
};

struct DirectWake {
  bool woken = false;
  unsigned count = 0;
  int status = 0;
  uint32_t ocs = kUfsOcsInvalid;
  bool live = false;
};

struct FakePort {
  FakeMmio &mmio;
  uint64_t clockTick = 100;
  uint32_t ocs[kUfsMaxSlots] = {};
  DirectWake directWakes[kUfsMaxSlots] = {};
  unsigned prepared[kUfsMaxSlots] = {};
  unsigned deliveryScheduled = 0;
  unsigned recoveriesScheduled = 0;
  uint64_t armedDeadline = 0;
  unsigned armCalls = 0;
  unsigned cancelCalls = 0;
  bool irqLocked = false;
  bool timeoutLocked = false;

  explicit FakePort (FakeMmio &m) : mmio (m)
  {
    for (unsigned i = 0; i < kUfsMaxSlots; ++i) ocs[i] = kUfsOcsInvalid;
  }

  void lockIrq () { assert (!irqLocked); irqLocked = true; }
  void unlockIrq () { assert (irqLocked); irqLocked = false; }
  uint64_t now () const { return clockTick; }
  uint32_t readOcs (unsigned slot) const { return ocs[slot]; }
  void wakeDirect (unsigned slot, int status, uint32_t ocsVal, bool live)
  {
    assert (!irqLocked && slot < kUfsMaxSlots);
    directWakes[slot].woken = true;
    ++directWakes[slot].count;
    directWakes[slot].status = status;
    directWakes[slot].ocs = ocsVal;
    directWakes[slot].live = live;
  }
  void scheduleDelivery (unsigned count)
  {
    assert (!irqLocked);
    deliveryScheduled += count;
  }
  void armTimeout (uint64_t deadline)
  {
    assert (timeoutLocked && !irqLocked);
    armedDeadline = deadline;
    ++armCalls;
  }
  void cancelTimeout ()
  {
    assert (timeoutLocked && !irqLocked);
    armedDeadline = 0;
    ++cancelCalls;
  }
  void lockTimeout () { assert (!timeoutLocked && !irqLocked); timeoutLocked = true; }
  void unlockTimeout () { assert (timeoutLocked && !irqLocked); timeoutLocked = false; }
  void scheduleRecovery ()
  {
    assert (!irqLocked);
    ++recoveriesScheduled;
  }
  void prepareRequeue (unsigned slot)
  {
    assert (!irqLocked && slot < kUfsMaxSlots);
    ++prepared[slot];
    ocs[slot] = kUfsOcsInvalid;
  }
};

struct CbRec {
  unsigned calls = 0;
  int status = 0;
  uint32_t ocs = kUfsOcsInvalid;
  bool live = false;
};

static void onCb (void *ctx, int status, uint32_t ocs, bool live)
{
  auto *r = static_cast<CbRec *> (ctx);
  ++r->calls;
  r->status = status;
  r->ocs = ocs;
  r->live = live;
}

static bool startIrq (UfsSdbQueue<FakeMmio> &queue, FakePort &port)
{
  return queue.startInterrupts (
      [] { return true; },
      [] { return true; },
      [&] (auto publish) {
        port.lockIrq ();
        publish ();
        port.unlockIrq ();
      });
}

using Engine = UfsAsyncEngine<UfsSdbQueue<FakeMmio>, FakePort>;

// Verify UfsAsyncCompletion[32] was moved out of Deliveries into FailedCalls.
static_assert (Engine::deliveryStackBytes () <= 560, "Deliveries must stay compact on primary IRQ stack");
static_assert (Engine::failedCallsStackBytes () >= kUfsMaxSlots * sizeof (UfsAsyncCompletion),
               "FailedCalls must carry callback failures off the IRQ path");
static_assert (Engine::deliveryStackBytes () + 1024 <= Engine::deliveryStackBytes () + Engine::failedCallsStackBytes (),
               "IRQ stack savings must exceed 1 KiB");

static void testIrqStackReductionAndReapBeforeRecover ()
{
  // 1) Single completed doorbell past deadline + delayed IRQ delivers exactly once, zero recovery.
  {
    FakeMmio mmio;
    FakePort port { mmio };
    UfsSdbQueue<FakeMmio> queue { mmio };
    Engine engine (queue, port);
    engine.reset (32);
    assert (startIrq (queue, port));

    CbRec rec;
    port.ocs[0] = 0;
    port.clockTick = 100;
    assert (engine.submit (0, 0, 150, onCb, &rec));
    mmio.db.fetch_and (~1U, std::memory_order_acq_rel);

    assert (engine.checkTimeouts (200) == 1);
    assert (engine.recoveries == 0 && engine.timeouts == 0 && engine.timeoutReaped == 1);
    assert (!engine.isRecovering () && port.recoveriesScheduled == 0);
    assert (engine.drainCompletions () == 1 && rec.calls == 1 && rec.status == kUfsAsyncOk && rec.ocs == 0);

    // Delayed IRQ arriving after timeout reap must not double-deliver.
    mmio.is |= kUfsIrqUtrcs;
    assert (engine.handleInterrupt () == 0);
    assert ((mmio.is & kUfsIrqUtrcs) == 0 && engine.drainCompletions () == 0 && rec.calls == 1);
  }

  // 2) Mixed completed slot and truly expired slot: reap completed one, recover expired one, fail via FailedCalls.
  {
    FakeMmio mmio;
    FakePort port { mmio };
    UfsSdbQueue<FakeMmio> queue { mmio };
    Engine engine (queue, port);
    engine.reset (32);
    assert (startIrq (queue, port));

    CbRec doneRec, expRec;
    port.ocs[0] = 0;
    port.clockTick = 100;
    assert (engine.submit (0, 0, 150, onCb, &doneRec));
    assert (engine.submit (1, 1, 160, onCb, &expRec));
    mmio.db.fetch_and (~1U, std::memory_order_acq_rel);

    assert (engine.checkTimeouts (200) == 1);
    assert (engine.recoveries == 1 && engine.timeouts == 1 && engine.timeoutReaped == 1 && engine.isRecovering ());
    assert (engine.drainCompletions () == 1 && doneRec.calls == 1 && doneRec.status == kUfsAsyncOk);
    assert (expRec.calls == 0);

    assert (engine.finishRecovery (false, true) == 0);
    assert (expRec.calls == 1 && expRec.status == kUfsAsyncTimeout && !expRec.live && engine.isDown ());
  }

  // 3) Completed expired slot alongside a later live slot: no recovery and rearm to remaining deadline.
  {
    FakeMmio mmio;
    FakePort port { mmio };
    UfsSdbQueue<FakeMmio> queue { mmio };
    Engine engine (queue, port);
    engine.reset (32);
    assert (startIrq (queue, port));

    CbRec doneRec, liveRec;
    port.ocs[0] = 0;
    port.clockTick = 100;
    assert (engine.submit (0, 0, 150, onCb, &doneRec));
    assert (engine.submit (1, 1, 500, onCb, &liveRec));
    mmio.db.fetch_and (~1U, std::memory_order_acq_rel);

    assert (engine.checkTimeouts (200) == 1);
    assert (engine.recoveries == 0 && engine.timeouts == 0 && !engine.isRecovering ());
    assert (port.armedDeadline == 500);
    assert (engine.drainCompletions () == 1 && doneRec.calls == 1 && doneRec.status == kUfsAsyncOk);
    assert (liveRec.calls == 0);
  }

  // 4) Opt-out native-ufs-timeout-reap=0 restores immediate recovery path on expired deadline.
  {
    FakeMmio mmio;
    FakePort port { mmio };
    UfsSdbQueue<FakeMmio> queue { mmio };
    Engine engine (queue, port);
    engine.reset (32);
    engine.reapOnTimeout = false;
    assert (startIrq (queue, port));

    CbRec rec;
    port.ocs[0] = 0;
    port.clockTick = 100;
    assert (engine.submit (0, 0, 150, onCb, &rec));
    mmio.db.fetch_and (~1U, std::memory_order_acq_rel);

    assert (engine.checkTimeouts (200) == 1);
    assert (engine.recoveries == 1 && engine.timeouts == 1 && engine.timeoutReaped == 0);
    assert (engine.drainCompletions () == 1 && rec.calls == 1 && rec.status == kUfsAsyncOk);
    assert (engine.finishRecovery (true, true) == 0);
  }

  // 5) Out-of-order sparse slot bitmask replay + mixed direct-wait / callback requeue exhaustion.
  {
    FakeMmio mmio;
    FakePort port { mmio };
    UfsSdbQueue<FakeMmio> queue { mmio };
    Engine engine (queue, port);
    engine.reset (32);
    assert (startIrq (queue, port));

    CbRec cb7, cb30;
    port.clockTick = 1000;
    assert (engine.submitDirect (0, 0, 1100));
    assert (engine.submit (7, 7, 1200, onCb, &cb7));
    assert (engine.submit (30, 30, 1300, onCb, &cb30));

    // Complete slot 7 out-of-order via IRQ; slots 0 and 30 remain in flight and time out.
    port.ocs[7] = 0;
    mmio.db.fetch_and (~(1U << 7), std::memory_order_acq_rel);
    mmio.is |= kUfsIrqUtrcs;
    assert (engine.handleInterrupt () == 1);
    assert (engine.drainCompletions () == 1 && cb7.calls == 1 && cb7.status == kUfsAsyncOk);

    for (unsigned round = 0; round <= kUfsRequeueMax; ++round) {
      port.clockTick += 500;
      assert (engine.checkTimeouts (port.clockTick) == 0 && engine.isRecovering ());
      mmio.db.store (0, std::memory_order_release);
      const unsigned replayed = engine.finishRecovery (true, true);
      assert (replayed == (round < kUfsRequeueMax ? 2U : 0U));
    }
    assert (port.prepared[0] == kUfsRequeueMax && port.prepared[30] == kUfsRequeueMax && port.prepared[7] == 0);
    assert (port.directWakes[0].woken && port.directWakes[0].status == kUfsAsyncTimeout && !port.directWakes[0].live);
    assert (cb30.calls == 1 && cb30.status == kUfsAsyncTimeout && !cb30.live);
    assert (!engine.isDown ());
  }
}

struct FakeQosPort {
  uint64_t nowUs = 0;
  bool active = true;
  bool locked = false;
  int nextHandle = 1;
  int activeHandle = -1;
  uint32_t lastLimit = 0;
  unsigned holdCalls = 0;
  unsigned releaseCalls = 0;
  unsigned lockCalls = 0;
  unsigned armCalls = 0;
  unsigned cancelCalls = 0;
  uint64_t lastDelayUs = 0;

  uint64_t now () const { return nowUs; }
  uint64_t ticks (uint32_t us) const { return us; }
  int hold (uint32_t limitUs)
  {
    assert (locked && activeHandle < 0);
    lastLimit = limitUs;
    ++holdCalls;
    activeHandle = nextHandle++;
    return activeHandle;
  }
  void release (int handle)
  {
    assert (locked && handle == activeHandle);
    ++releaseCalls;
    activeHandle = -1;
  }
  bool wanted () const { return active; }
  void arm (uint64_t delayTicks)
  {
    assert (!locked);
    ++armCalls;
    lastDelayUs = delayTicks;
  }
  void cancel ()
  {
    assert (!locked);
    ++cancelCalls;
  }
  void lock () { assert (!locked); locked = true; ++lockCalls; }
  void unlock () { assert (locked); locked = false; }
};

static void testCpuQosHardening ()
{
  // 1) Bounded continuous hold window: trickling 4 ms metadata I/Os cannot pin cpuidle past maxHoldUs.
  {
    FakeQosPort port;
    UfsCpuQos q;
    ufsCpuQosConfigure (q, true, kUfsCpuQosLimitUs, kUfsCpuQosLingerUs, 50000U); // 50 ms cap

    ufsCpuQosBegin (port, q);
    assert (port.holdCalls == 1 && port.activeHandle >= 0);
    port.nowUs += 200;
    ufsCpuQosEnd (port, q);
    assert (port.armCalls == 1 && port.lastDelayUs == kUfsCpuQosLingerUs);

    // Simulate trickling small-block I/Os every 4 ms for 52 ms (never idle >= 10 ms).
    for (unsigned i = 0; i < 13; ++i) {
      port.nowUs += 4000;
      ufsCpuQosBegin (port, q);
      port.nowUs += 100;
      ufsCpuQosEnd (port, q);
    }
    assert (port.holdCalls == 1 && q.burstOps == 13);
    // Elapsed is > 50 ms while currently idle (lastIdle was 1000 us ago < 10 ms linger).
    port.nowUs += 1000;
    ufsCpuQosTimer (port, q);
    assert (port.releaseCalls == 1 && port.activeHandle < 0 && q.cappedReleases == 1);
    assert (q.heldTicks >= 50000U);

    // Next interactive burst cleanly re-acquires hold.
    port.nowUs += 2000;
    ufsCpuQosBegin (port, q);
    assert (port.holdCalls == 2 && port.activeHandle >= 0);
    port.nowUs += 50;
    ufsCpuQosEnd (port, q);
    assert (port.lastDelayUs == kUfsCpuQosLingerUs);
    ufsCpuQosQuiesce (port, q);
    assert (port.releaseCalls == 2 && port.activeHandle < 0);
  }

  // 2) Approaching maxHoldUs clamps linger timer delay to remaining cap / tail.
  {
    FakeQosPort port;
    UfsCpuQos q;
    ufsCpuQosConfigure (q, true, kUfsCpuQosLimitUs, 10000U, 25000U);

    ufsCpuQosBegin (port, q);
    port.nowUs += 22000; // 3 ms remaining before 25 ms cap
    ufsCpuQosEnd (port, q);
    assert (port.armCalls == 1 && port.lastDelayUs == 3000U);

    port.nowUs += 3000;
    ufsCpuQosTimer (port, q);
    assert (port.releaseCalls == 1 && port.activeHandle < 0 && q.cappedReleases == 1);

    // Hold already past cap while in-flight -> uses bounded short tail on End.
    ufsCpuQosBegin (port, q);
    port.nowUs += 30000; // > 25 ms cap while active
    ufsCpuQosEnd (port, q);
    assert (port.lastDelayUs == kUfsCpuQosTailUs);
    port.nowUs += kUfsCpuQosTailUs;
    ufsCpuQosTimer (port, q);
    assert (port.releaseCalls == 2 && port.activeHandle < 0 && q.cappedReleases == 2);
  }

  // 3) Opt-out native-ufs-qos=0 disables holds with zero lock acquisitions on hot path.
  {
    FakeQosPort port;
    UfsCpuQos q;
    ufsCpuQosConfigure (q, false);

    for (unsigned i = 0; i < 64; ++i) {
      ufsCpuQosBegin (port, q);
      port.nowUs += 100;
      ufsCpuQosEnd (port, q);
    }
    assert (port.holdCalls == 0 && port.lockCalls == 0 && port.armCalls == 0 && port.activeHandle < 0);
    ufsCpuQosQuiesce (port, q);
    ufsCpuQosResume (port, q);
    ufsCpuQosBegin (port, q);
    ufsCpuQosEnd (port, q);
    assert (port.holdCalls == 0 && port.activeHandle < 0);
  }

  // 4) Underflow guard prevents inflight wraparound on unmatched ufsCpuQosEnd.
  {
    FakeQosPort port;
    UfsCpuQos q;
    ufsCpuQosEnd (port, q);
    assert (q.inflight == 0 && q.underflows == 1 && port.armCalls == 0);
    ufsCpuQosBegin (port, q);
    assert (q.inflight == 1 && port.holdCalls == 1);
    ufsCpuQosEnd (port, q);
    assert (q.inflight == 0 && port.armCalls == 1);
    ufsCpuQosQuiesce (port, q);
  }
}

} // namespace

int main ()
{
  testIrqStackReductionAndReapBeforeRecover ();
  testCpuQosHardening ();
  std::printf ("ufs-async-qos-host: all tests passed (Deliveries=%zu B, FailedCalls=%zu B)\n",
               Engine::deliveryStackBytes (), Engine::failedCallsStackBytes ());
  return 0;
}
