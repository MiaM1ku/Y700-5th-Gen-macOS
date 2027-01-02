// SPDX-License-Identifier: BSD-2-Clause-Patent
// Interrupt-driven UFS async submission and completion queue.
// Separates slot allocation (UfsSlotPool) from the host submission/completion queue backend
// (UfsSdbQueue for legacy single-doorbell mode; MCQ replaces only the queue backend).
#pragma once
#include <stddef.h>
#include "UfsAhit.h"
#if (defined(KERNEL) || defined(XNU_KERNEL_PRIVATE)) && !defined(UFS_ASYNC_HOST_TEST)
#if defined(__has_include)
#if __has_include(<pexpert/pexpert.h>)
#include <pexpert/pexpert.h>
#endif
#endif
#endif

static inline bool ufsTimeoutReapEnabled ()
{
#if (defined(KERNEL) || defined(XNU_KERNEL_PRIVATE)) && !defined(UFS_ASYNC_HOST_TEST)
  uint32_t v = 1U;
  if (PE_parse_boot_argn ("native-ufs-timeout-reap", &v, sizeof (v))) return v != 0U;
#endif
  return true;
}

enum : uint32_t {
  kUfsIrqUtrcs = 0x1U,             // IS/IE bit 0: UTP Transfer Request Completion Status
  kUfsIrqEnableMask = kUfsIrqUtrcs | kUfsFatalStatus,
  kUfsScsiTimeoutUs = 30000000U,   // 30 s, matching Linux SD_TIMEOUT
  kUfsOcsInvalid = 0x0FU,          // OCS_INVALID_COMMAND_STATUS (Linux include/ufs/ufshci.h)
  kUfsMaxSlots = 32U,
};

enum : int {
  kUfsAsyncOk = 0,
  kUfsAsyncIoError = -1,
  kUfsAsyncTimeout = -2,
  kUfsAsyncFatal = -3,
};

// Slot allocator independent of SDB vs MCQ transport.
// When count > 1, slot (count - 1) is reserved for the error handler's own commands (UfsReset.h) and never handed out by the
// normal pool (31 concurrent data slots + 1 recovery slot on a 32-slot controller): a recovery can run with every pool slot held.
struct UfsSlotPool {
  unsigned count = 1;
  unsigned recoverySlot = 0;
  uint32_t poolMask = 1;
  uint32_t freeMask = 1;
  uint32_t busy = 0;
  uint32_t peak = 0;
  uint64_t waits = 0;

  void init (unsigned slotCount)
  {
    count = slotCount < 1 ? 1 : slotCount > kUfsMaxSlots ? kUfsMaxSlots : slotCount;
    recoverySlot = count - 1;
    poolMask = count > 1 ? ((1U << (count - 1)) - 1U) : 1U;
    freeMask = poolMask;
    busy = 0;
    peak = 0;
    waits = 0;
  }

  unsigned poolCount () const { return count > 1 ? count - 1 : 1; }
  bool isIdle () const { return freeMask == poolMask && busy == 0; }
  unsigned freeCount () const { return static_cast<unsigned> (__builtin_popcount (freeMask)); }

  // Non-blocking allocation from the normal pool. Returns -1 when held or exhausted.
  int tryAlloc (bool held = false)
  {
    if (held || !freeMask) return -1;
    const unsigned idx = static_cast<unsigned> (__builtin_ctz (freeMask));
    freeMask &= ~(1U << idx);
    if (++busy > peak) peak = busy;
    return static_cast<int> (idx);
  }

  // Atomic all-or-nothing batch allocation of `wanted` normal slots.
  bool tryAllocBatch (unsigned wanted, unsigned *outSlots, bool held = false)
  {
    if (held || !wanted || wanted > poolCount () || freeCount () < wanted) return false;
    for (unsigned i = 0; i < wanted; ++i) {
      const unsigned idx = static_cast<unsigned> (__builtin_ctz (freeMask));
      freeMask &= ~(1U << idx);
      outSlots[i] = idx;
    }
    busy += wanted;
    if (busy > peak) peak = busy;
    return true;
  }

  bool free (unsigned slot)
  {
    if (slot >= kUfsMaxSlots) return false;
    const uint32_t bit = 1U << slot;
    if (!(poolMask & bit) || (freeMask & bit)) return false;
    freeMask |= bit;
    if (busy) --busy;
    return true;
  }
};

// Legacy Single-DoorBell (SDB) queue backend for UFSHCI.
// Mmio supplies: uint32_t read32(unsigned offset) (ordered with a read barrier, matching Linux readl/__iormb),
// void write32(unsigned offset, uint32_t value).
template <class Mmio>
struct UfsSdbQueue {
  Mmio &mmio;
  UfsAhit ahit {};
  bool irqReady = false;
  bool paused = false;

  void submitMask (uint32_t mask) { mmio.write32 (0x58, mask); }
  uint32_t readInterruptStatus () { return mmio.read32 (0x20); }
  uint32_t readHostStatus () { return mmio.read32 (0x30); }
  uint32_t readDoorbell () { return mmio.read32 (0x58); }
  bool hasFault () { return ahit.unsafe () || (readInterruptStatus () & ahit.fatalMask ()); }
  void ackTransferCompletion () { mmio.write32 (0x20, kUfsIrqUtrcs); }
  void enableInterrupts () { mmio.write32 (0x24, irqReady && !paused ? kUfsIrqUtrcs | ahit.fatalMask () : 0U); }
  void maskInterrupts () { mmio.write32 (0x24, 0); }
  uint32_t completedMask (uint32_t outstanding) { return outstanding & ~readDoorbell (); }

  bool replayReady ()
  {
    return irqReady && !paused && ufsTransferReady (ahit, [&] (unsigned offset) { return mmio.read32 (offset); },
      [&] (unsigned offset, uint32_t value) { mmio.write32 (offset, value); },
      [&] (uint32_t is) { return ahit.captureUecdl (is, [&] { return mmio.read32 (kUfsUecdlOffset); }, true); });
  }

  // SPI setup may sleep. Publish the route and controller mask under the IRQ lock after setup.
  template <class Attach, class Enable, class Publish>
  bool startInterrupts (Attach attach, Enable enable, Publish publish)
  {
    maskInterrupts ();
    if (!attach () || !enable ()) return false;
    publish ([&] {
      irqReady = true;
      ackTransferCompletion ();
      enableInterrupts ();
    });
    return true;
  }
};

using UfsAsyncCallback = void (*) (void *ctx, int status, uint32_t ocs, bool live);

// How often one command is sent again after the error handler's reset took it back: Linux sd's SD_MAX_RETRIES (drivers/scsi/sd.h),
// the retries the SCSI midlayer allows a command its error handler requeued.
static constexpr unsigned kUfsRequeueMax = 5;

// After a command ends without success, what Linux's SCSI midlayer does with it. BUSY / TASK SET FULL: requeued after SCSI_QUEUE_DELAY
// (scsi_lib.c) until its (SD_MAX_RETRIES + 1) * SD_TIMEOUT run out (scsi_lib.c scsi_cmd_runtime_exceeced). An error the controller or the
// response reports (DID_ERROR): sent again up to SD_MAX_RETRIES times. Anything else (another SCSI status, a transport that is down,
// a command the controller may still hold) is final.
enum class UfsRetry { Final, Busy, Again };
static constexpr uint32_t kUfsQueueDelayMs = 3;
static constexpr uint64_t kUfsBusyWindowUs = uint64_t (kUfsRequeueMax + 1) * kUfsScsiTimeoutUs;
static inline UfsRetry ufsRetryVerdict (bool busy, bool transferError, bool live, unsigned errors, uint64_t elapsedUs)
{
  if (busy) return elapsedUs < kUfsBusyWindowUs ? UfsRetry::Busy : UfsRetry::Final;
  if (transferError && !live && errors < kUfsRequeueMax) return UfsRetry::Again;
  return UfsRetry::Final;
}

struct UfsAsyncCompletion {
  unsigned slot = 0;
  uint32_t ocs = 15;
  int status = kUfsAsyncIoError;
  bool live = false;
  uint64_t reapTick = 0;
  UfsAsyncCallback callback = nullptr;
  void *ctx = nullptr;
};

// Manages up to kUfsMaxSlots in-flight asynchronous UFS commands.
// Two completion modes:
//   - Callback mode (submit): reaped in primary IRQ, invoked in deferred delivery thread(s).
//   - Direct-wait mode (submitDirect): reaped in primary IRQ and wakes the waiting thread directly via port.wakeDirect().
// Timeout watchdog is lazy one-shot: armed when needed (outside lockIrq) and never cancelled on the hot completion path; when it fires
// with no active slots it simply disarms.
//
// Errors (Linux ufshcd_err_handler's order): a fatal interrupt status or a command past its deadline starts a recovery. The commands
// whose doorbell cleared with valid OCS complete as usual (ufshcd_complete_requests); every other command in flight is taken
// back, not completed: its waiter keeps waiting. The interrupt stays masked and port.scheduleRecovery() runs the error handler in
// thread context (RootRecover.h: host reset, link start-up, device init). Commands submitted meanwhile are held, not rung. The handler
// ends with finishRecovery: recovered, every held command is rung again (the taken-back ones at most kUfsRequeueMax times each) with
// a fresh deadline; not recovered, every held command fails and the transport stays down (Linux UFSHCD_STATE_ERROR).
//
// Port:
//   void lockIrq(); void unlockIrq(); uint64_t now(); uint32_t readOcs(unsigned slot);
//   void wakeDirect(unsigned slot, int status, uint32_t ocs, bool live);
//   void scheduleDelivery(unsigned count);
//   void armTimeout(uint64_t deadline); void cancelTimeout(); void lockTimeout(); void unlockTimeout();
//   void scheduleRecovery();            run the error handler (thread context); it ends with finishRecovery
//   void prepareRequeue(unsigned slot); a taken-back command's OCS and response reset for its second ring (no lock held)
template <class Queue, class Port>
class UfsAsyncEngine {
  struct SlotState {
    bool active = false;
    bool directWait = false;
    bool held = false;        // not rung: submitted during a recovery, or taken back by one
    bool takenBack = false;   // rung before the recovery: needs prepareRequeue and counts against kUfsRequeueMax
    int cause = kUfsAsyncFatal;
    unsigned requeues = 0;
    uint32_t entry = 0;
    uint32_t bit = 0;
    uint64_t submitTick = 0;
    uint64_t deadline = 0;
    uint64_t timeoutTicks = 0;
    UfsAsyncCallback callback = nullptr;
    void *ctx = nullptr;
  };

  struct DirectWakeItem {
    unsigned slot = 0;
    int status = kUfsAsyncIoError;
    uint32_t ocs = kUfsOcsInvalid;
    bool live = false;
  };

  // What a locked section hands to the code after it: direct wakes to deliver outside lockIrq.
  struct Deliveries {
    DirectWakeItem wakes[kUfsMaxSlots];
    unsigned wakeCount = 0;
  };
  // Only finishRecovery fails held callback commands outside lockIrq; keep them off the IRQ stack.
  struct FailedCalls {
    UfsAsyncCompletion items[kUfsMaxSlots];
    unsigned count = 0;
  };

  static constexpr unsigned kReadyCap = 64;

  Queue &queue;
  Port &port;
  unsigned maxSlots = kUfsMaxSlots;
  uint32_t outstanding = 0;
  uint64_t armedDeadline = 0;
  bool down = false;         // a recovery failed: the transport is down
  bool recovering = false;   // a recovery runs: the interrupt is masked, new commands are held
  int8_t entryToSlot[32];
  SlotState slots[kUfsMaxSlots];
  UfsAsyncCompletion ready[kReadyCap];
  unsigned readyHead = 0, readyTail = 0;

  void pushReadyLocked (const UfsAsyncCompletion &item)
  {
    const unsigned next = (readyTail + 1U) % kReadyCap;
    if (next == readyHead) return;
    ready[readyTail] = item;
    readyTail = next;
  }

  uint64_t nextEarliestLocked () const
  {
    uint64_t earliest = 0;
    for (unsigned s = 0; s < maxSlots; ++s) {
      if (!slots[s].active || slots[s].held) continue;
      if (!earliest || slots[s].deadline < earliest) earliest = slots[s].deadline;
    }
    return earliest;
  }

  // The slots of `done` (doorbell bits the controller cleared) complete: direct waiters into d, callbacks onto the ready ring.
  unsigned reapLocked (uint32_t done, uint64_t reapTick, Deliveries &d, unsigned *cbCount)
  {
    unsigned reaped = 0;
    uint32_t retired = 0;
    while (done) {
      const unsigned entry = static_cast<unsigned> (__builtin_ctz (done));
      done &= done - 1U;
      const int s = entryToSlot[entry];
      if (s < 0 || !slots[s].active || slots[s].held) continue;
      uint32_t ocs = port.readOcs (static_cast<unsigned> (s));
      if (ocs == kUfsOcsInvalid) {
        // Re-read after the barrier on a write-combined UTRD page.
        ocs = port.readOcs (static_cast<unsigned> (s));
      }
      // UTRCS is shared. DB clear without valid OCS cannot retire this
      // command. Leave it for the next completion or the existing watchdog.
      if (ocs >= kUfsOcsInvalid) continue;
      const SlotState st = slots[s];
      slots[s].active = false;
      entryToSlot[entry] = -1;
      retired |= st.bit;
      const int status = ocs == 0 ? kUfsAsyncOk : kUfsAsyncIoError;
      if (reapTick > st.submitTick) __atomic_fetch_add (&devTicks, reapTick - st.submitTick, __ATOMIC_RELAXED);
      if (st.directWait) {
        d.wakes[d.wakeCount++] = { static_cast<unsigned> (s), status, ocs, false };
      } else {
        pushReadyLocked ({ static_cast<unsigned> (s), ocs, status, false, reapTick, st.callback, st.ctx });
        ++*cbCount;
      }
      __atomic_fetch_add (&completions, 1ULL, __ATOMIC_RELAXED);
      ++reaped;
    }
    __atomic_store_n (&outstanding, outstanding & ~retired, __ATOMIC_RELEASE);
    return reaped;
  }

  // A recovery starts (`cause`: kUfsAsyncFatal or kUfsAsyncTimeout): the interrupt masked, the commands the controller finished
  // completed, every other one taken back.
  void beginRecoveryLocked (int cause, uint64_t reapTick, Deliveries &d, unsigned *cbCount)
  {
    queue.maskInterrupts ();
    __atomic_store_n (&recovering, true, __ATOMIC_RELEASE);
    ++recoveries;
    if (cause == kUfsAsyncTimeout) ++timeouts; else ++fatalCount;
    reapLocked (queue.completedMask (outstanding), reapTick, d, cbCount);
    for (unsigned s = 0; s < maxSlots; ++s) {
      if (!slots[s].active || slots[s].held) continue;
      slots[s].held = true;
      slots[s].takenBack = true;
      slots[s].cause = cause;
      if (slots[s].entry < 32) entryToSlot[slots[s].entry] = -1;
    }
    // A held, taken-back slot still represents DMA ownership until HCE stop.
    armedDeadline = 0;
  }

  void deliver (Deliveries &d, unsigned cbCount, FailedCalls *calls = nullptr)
  {
    for (unsigned i = 0; i < d.wakeCount; ++i) port.wakeDirect (d.wakes[i].slot, d.wakes[i].status, d.wakes[i].ocs, d.wakes[i].live);
    if (calls) {
      for (unsigned i = 0; i < calls->count; ++i) {
        if (calls->items[i].callback) {
          calls->items[i].callback (calls->items[i].ctx, calls->items[i].status, calls->items[i].ocs, calls->items[i].live);
        }
      }
    }
    if (cbCount) port.scheduleDelivery (cbCount);
  }

  // A held command that will not be rung fails now.
  void failLocked (unsigned s, int status, bool live, Deliveries &d, FailedCalls &calls)
  {
    const SlotState st = slots[s];
    slots[s].active = false;
    slots[s].held = false;
    if (st.directWait) d.wakes[d.wakeCount++] = { s, status, kUfsOcsInvalid, live };
    else calls.items[calls.count++] = { s, kUfsOcsInvalid, status, live, 0, st.callback, st.ctx };
  }

  bool submitInternal (unsigned slot, uint32_t entry, uint64_t deadline, bool directWait,
                       UfsAsyncCallback cb, void *ctx)
  {
    if (slot >= maxSlots || entry >= 32 || !deadline || (!directWait && !cb)) return false;
    const uint64_t nowTick = port.now ();
    port.lockIrq ();
    if (!queue.irqReady || queue.paused || down || slots[slot].active || (outstanding & (1U << entry))) {
      port.unlockIrq ();
      return false;
    }
    const uint32_t bit = 1U << entry;
    slots[slot] = {};
    slots[slot].active = true;
    slots[slot].held = true;
    slots[slot].directWait = directWait;
    slots[slot].entry = entry;
    slots[slot].bit = bit;
    slots[slot].submitTick = nowTick;
    slots[slot].deadline = deadline;
    slots[slot].timeoutTicks = deadline > nowTick ? deadline - nowTick : 1;
    slots[slot].callback = cb;
    slots[slot].ctx = ctx;
    const bool statusFault = !recovering && queue.hasFault ();
    const bool listLost = !recovering && !ufsTransferListReady (queue.readHostStatus ());
    if (recovering || statusFault || listLost) {
      // Rung by finishRecovery once the controller is back (or failed with the rest).
      ++heldSubmits;
      if (recovering) {
        port.unlockIrq ();
      } else {
        Deliveries d;
        unsigned cbCount = 0;
        // The reset owner can see a ready HCS and a new UH. Preserve the
        // physical evidence before publishing recovery and releasing IRQ exclusion.
        if (listLost) queue.ahit.listLostAtSubmit = true;
        beginRecoveryLocked (kUfsAsyncFatal, nowTick, d, &cbCount);
        port.unlockIrq ();
        deliver (d, cbCount);
        port.scheduleRecovery ();
      }
      return true;
    }
    slots[slot].held = false;
    entryToSlot[entry] = static_cast<int8_t> (slot);
    __atomic_store_n (&outstanding, outstanding | bit, __ATOMIC_RELEASE);
    queue.submitMask (bit);
    const bool needArm = !armedDeadline || deadline < armedDeadline;
    port.unlockIrq ();
    if (needArm) rearm ();
    return true;
  }

  void rearm ()
  {
    port.lockTimeout ();
    uint64_t armTarget = 0;
    port.lockIrq ();
    if (!down && !recovering) {
      const uint64_t earliest = nextEarliestLocked ();
      if (earliest && (!armedDeadline || earliest < armedDeadline)) {
        armedDeadline = earliest;
        armTarget = earliest;
      }
    }
    port.unlockIrq ();
    if (armTarget) port.armTimeout (armTarget);
    port.unlockTimeout ();
  }

public:
  uint64_t irqCount = 0;
  uint64_t completions = 0;
  uint64_t timeouts = 0;
  uint64_t fatalCount = 0;
  uint64_t recoveries = 0;      // recoveries started
  uint64_t recovered = 0;       // ... that brought the controller back
  uint64_t requeued = 0;        // commands rung again after one
  uint64_t heldSubmits = 0;     // commands submitted while one ran
  uint64_t devTicks = 0;
  uint64_t irq2cbTicks = 0;
  uint64_t irq2cbCount = 0;
  uint64_t timeoutReaped = 0;   // completed commands reaped before declaring timeout recovery
  bool reapOnTimeout = true;    // opt-out: native-ufs-timeout-reap=0

  static constexpr size_t deliveryStackBytes () { return sizeof (Deliveries); }
  static constexpr size_t failedCallsStackBytes () { return sizeof (FailedCalls); }

  UfsAsyncEngine (Queue &q, Port &p) : queue (q), port (p) { reset (kUfsMaxSlots); }

  void reset (unsigned slotCount)
  {
    queue.paused = false;
    maxSlots = slotCount < 1 ? 1 : slotCount > kUfsMaxSlots ? kUfsMaxSlots : slotCount;
    __atomic_store_n (&outstanding, 0U, __ATOMIC_RELEASE);
    armedDeadline = 0;
    __atomic_store_n (&down, false, __ATOMIC_RELEASE);
    __atomic_store_n (&recovering, false, __ATOMIC_RELEASE);
    readyHead = 0;
    readyTail = 0;
    for (unsigned i = 0; i < 32; ++i) entryToSlot[i] = -1;
    for (unsigned s = 0; s < kUfsMaxSlots; ++s) slots[s] = {};
    irqCount = completions = timeouts = fatalCount = recoveries = recovered = requeued = heldSubmits = 0;
    devTicks = irq2cbTicks = irq2cbCount = timeoutReaped = 0;
    reapOnTimeout = ufsTimeoutReapEnabled ();
  }

  bool isDown () const { return __atomic_load_n (&down, __ATOMIC_ACQUIRE); }
  bool isRecovering () const { return __atomic_load_n (&recovering, __ATOMIC_ACQUIRE); }
  uint32_t outstandingMask () const { return __atomic_load_n (&outstanding, __ATOMIC_ACQUIRE); }

  // A level IRQ may already be pending when IE is masked for clock gating.
  // Serialize with its handler before the HC becomes inaccessible.
  void pauseInterrupts (bool paused)
  {
    port.lockIrq ();
    queue.paused = paused;
    if (queue.irqReady && !down && !recovering) queue.enableInterrupts ();
    port.unlockIrq ();
  }

  // The sleep owner holds the IRQ lock after draining. A dispatched level
  // IRQ must return before touching MMIO, even when IE cannot be masked.
  void failDrainedLocked (bool clocksUp)
  {
    queue.paused = true;
    if (clocksUp) queue.maskInterrupts ();
    __atomic_store_n (&down, true, __ATOMIC_RELEASE);
    __atomic_store_n (&recovering, false, __ATOMIC_RELEASE);
  }

  // Cancel any armed timeout (suspend / stop only; never needed on hot completion path).
  void disarmTimeout ()
  {
    port.lockTimeout ();
    port.cancelTimeout ();
    uint64_t rearmDeadline = 0;
    port.lockIrq ();
    if (!queue.irqReady || down || recovering) {
      armedDeadline = 0;
    } else {
      rearmDeadline = nextEarliestLocked ();
      armedDeadline = rearmDeadline;
    }
    port.unlockIrq ();
    if (rearmDeadline) port.armTimeout (rearmDeadline);
    port.unlockTimeout ();
  }

  // Non-blocking callback submit: rings doorbell and delivers via deferred thread_call(s).
  bool submit (unsigned slot, uint32_t entry, uint64_t deadline, UfsAsyncCallback cb, void *ctx)
  {
    return submitInternal (slot, entry, deadline, false, cb, ctx);
  }

  // Non-blocking direct-wait submit: rings doorbell and wakes the waiter directly from IRQ.
  bool submitDirect (unsigned slot, uint32_t entry, uint64_t deadline)
  {
    return submitInternal (slot, entry, deadline, true, nullptr, nullptr);
  }

  // Primary interrupt handler (matching Linux ufshcd_intr / ufshcd_transfer_req_compl / ufshcd_check_errors).
  // Reaps completed doorbell bits, wakes direct waiters inline, and schedules deferred delivery for callback slots outside lockIrq.
  // A fatal status starts a recovery.
  unsigned handleInterrupt ()
  {
    unsigned reaped = 0;
    unsigned cbCount = 0;
    bool started = false;
    Deliveries d;

    port.lockIrq ();
    const uint64_t reapTick = port.now ();
    ++irqCount;
    if (!queue.irqReady || queue.paused) { port.unlockIrq (); return 0; }
    if (down || recovering) {
      queue.maskInterrupts ();
      port.unlockIrq ();
      return 0;
    }
    // Sample IS once more after the last permitted completion batch, even
    // on a one-slot controller. A late fault still owns that request.
    for (unsigned loops = 0; loops <= maxSlots; ++loops) {
      const uint32_t fatalMask = queue.ahit.fatalMask ();
      const uint32_t is = queue.readInterruptStatus () & (kUfsIrqUtrcs | fatalMask);
      if (!is) break;
      if (is & fatalMask) {
        // The fatal IS bits stay set as the handler's evidence; IE masked deasserts the level line.
        beginRecoveryLocked (kUfsAsyncFatal, reapTick, d, &cbCount);
        started = true;
        break;
      }
      if (loops == maxSlots) break;
      if (is & kUfsIrqUtrcs) {
        queue.ackTransferCompletion ();
        reaped += reapLocked (queue.completedMask (outstanding), reapTick, d, &cbCount);
      }
    }
    port.unlockIrq ();

    deliver (d, cbCount);
    if (started) port.scheduleRecovery ();
    return reaped;
  }

  // Deferred delivery context: invokes completion callbacks outside primary IRQ context.
  // Safe for multiple concurrent delivery threads to drain in parallel.
  unsigned drainCompletions ()
  {
    unsigned delivered = 0;
    for (;;) {
      port.lockIrq ();
      if (readyHead == readyTail) {
        port.unlockIrq ();
        break;
      }
      UfsAsyncCompletion item = ready[readyHead];
      readyHead = (readyHead + 1U) % kReadyCap;
      port.unlockIrq ();
      const uint64_t nowTick = port.now ();
      if (item.reapTick && nowTick > item.reapTick) {
        __atomic_fetch_add (&irq2cbTicks, nowTick - item.reapTick, __ATOMIC_RELAXED);
        __atomic_fetch_add (&irq2cbCount, 1ULL, __ATOMIC_RELAXED);
      }
      if (item.callback) item.callback (item.ctx, item.status, item.ocs, item.live);
      ++delivered;
    }
    return delivered;
  }

  // Timeout watchdog callback (lazy one-shot; never periodic polling). A command past its deadline starts a recovery (Linux: the
  // SCSI timeout, then ufshcd's host reset); the device-side task goes with the reset, so its tag and pages are reused only after it.
  unsigned checkTimeouts (uint64_t now)
  {
    Deliveries d;
    unsigned cbCount = 0;
    uint64_t rearmDeadline = 0;

    port.lockTimeout ();
    port.lockIrq ();
    if (!queue.irqReady || queue.paused || down || recovering) {
      armedDeadline = 0;
      port.unlockIrq ();
      port.unlockTimeout ();
      return 0;
    }
    bool anyExpired = false;
    for (unsigned s = 0; s < maxSlots; ++s) {
      if (slots[s].active && !slots[s].held && now >= slots[s].deadline) {
        anyExpired = true;
        break;
      }
    }
    if (anyExpired && reapOnTimeout) {
      // Reap commands the controller already completed before declaring a timeout recovery.
      const uint32_t done = queue.completedMask (outstanding);
      if (done) timeoutReaped += reapLocked (done, now, d, &cbCount);
      const uint64_t next = nextEarliestLocked ();
      anyExpired = next != 0 && now >= next;
    }
    if (!anyExpired) {
      armedDeadline = nextEarliestLocked ();
      rearmDeadline = armedDeadline;
      port.unlockIrq ();
      if (rearmDeadline) port.armTimeout (rearmDeadline);
      port.unlockTimeout ();
      if (cbCount || d.wakeCount) deliver (d, cbCount);
      return d.wakeCount + cbCount;
    }
    beginRecoveryLocked (kUfsAsyncTimeout, now, d, &cbCount);
    port.unlockIrq ();
    port.cancelTimeout ();
    port.unlockTimeout ();
    deliver (d, cbCount);
    port.scheduleRecovery ();
    return d.wakeCount + cbCount;
  }

  // A recovery for a reason found outside the interrupt (a register state before a command, a wake whose link did not come back).
  // true: this call started it and the caller runs the error handler itself (then finishRecovery); false: one already runs (the
  // caller waits for it), the transport is down, or a precheck found no
  // current fault. ~0U checks status only, ignoring normal replayed doorbells.
  bool startRecovery (uint32_t checkBit = 0)
  {
    Deliveries d;
    unsigned cbCount = 0;
    // A joining recovery can replay as soon as recovering is published.
    port.lockTimeout ();
    port.lockIrq ();
    if (!queue.irqReady || queue.paused || down || recovering ||
        (checkBit && !queue.hasFault () && (checkBit == ~0U || !(queue.readDoorbell () & checkBit)))) {
      port.unlockIrq ();
      port.unlockTimeout ();
      return false;
    }
    beginRecoveryLocked (kUfsAsyncFatal, port.now (), d, &cbCount);
    port.unlockIrq ();
    port.cancelTimeout ();
    port.unlockTimeout ();
    deliver (d, cbCount);
    return true;
  }

  // The error handler's end. ok: the controller is back; every held command is rung again with a fresh deadline (a taken-back one
  // after prepareRequeue, and failed instead once it has been requeued kUfsRequeueMax times). !ok: every held command fails and the
  // transport stays down; `stopped` says the reset at least stopped the controller (HCE read 0), so no taken-back command can still
  // move data (live false), else live true (its pages must stay with it). Returns the commands rung again.
  unsigned finishRecovery (bool ok, bool stopped)
  {
    return finishRecovery (ok, stopped, [] (bool) {});
  }

  // Not inlined: the error handler's own commands run below its caller, whose stack must not hold what it collects here.
  template <class Publish>
  __attribute__((noinline)) unsigned finishRecovery (bool ok, bool stopped, Publish publish)
  {
    Deliveries d;
    FailedCalls calls;
    unsigned rung = 0;
    port.lockIrq ();
    if (!recovering) {
      port.unlockIrq ();
      publish (false);
      return 0;
    }
    ok = ok && stopped && queue.irqReady && !queue.paused;
    if (ok) {
      uint32_t prep = 0;   // the taken-back slots to ring again
      for (unsigned s = 0; s < maxSlots; ++s)
        if (slots[s].active && slots[s].held && slots[s].takenBack && slots[s].requeues < kUfsRequeueMax) prep |= 1U << s;
      port.unlockIrq ();
      for (unsigned s = 0; s < maxSlots; ++s)
        if ((prep >> s) & 1U) port.prepareRequeue (s);
      port.lockIrq ();
      // The timer can start a new transition while replay descriptors are prepared.
      ok = queue.replayReady ();
    }
    uint32_t replay = 0;
    const uint64_t nowTick = port.now ();
    for (unsigned s = 0; s < maxSlots; ++s) {
      SlotState &st = slots[s];
      if (!st.active || !st.held) continue;
      if (!ok || (st.takenBack && st.requeues >= kUfsRequeueMax)) {
        failLocked (s, st.takenBack ? st.cause : kUfsAsyncFatal, st.takenBack && !stopped, d, calls);
        continue;
      }
      if (st.takenBack) {
        ++st.requeues;
        ++requeued;
        st.takenBack = false;
      }
      st.held = false;
      st.submitTick = nowTick;
      st.deadline = nowTick + st.timeoutTicks;
      entryToSlot[st.entry] = static_cast<int8_t> (s);
      replay |= st.bit;
      ++rung;
    }
    if (ok) {
      __atomic_store_n (&outstanding, replay, __ATOMIC_RELEASE);
      if (replay) queue.submitMask (replay);
      queue.enableInterrupts ();
      ++recovered;
    } else {
      if (stopped) __atomic_store_n (&outstanding, 0U, __ATOMIC_RELEASE);
      __atomic_store_n (&down, true, __ATOMIC_RELEASE);
    }
    __atomic_store_n (&recovering, false, __ATOMIC_RELEASE);
    port.unlockIrq ();
    publish (ok);
    deliver (d, 0, &calls);
    if (rung) rearm ();
    return rung;
  }
};
