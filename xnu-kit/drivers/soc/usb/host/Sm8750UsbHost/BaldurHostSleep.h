// SPDX-License-Identifier: BSD-2-Clause-Patent
// BaldurHostSleep.h: portable sleep/wake state machine for SM8850 (baldur) standalone USB host mode
// (baldur-usbhost=1 sm8750-usbhost=6 sm8750-usbhost-a2=1).
//
// Why teardown/restore is required across S2idle on Qualcomm SM8850 DWC3:
//   IOPMrootDomain drives AppleUSBXHCI (Sm8750XhciHost) through 3 -> 2 -> 1 -> 0 on sleep and
//   0 -> 1 -> 2 -> 3 on wake. AppleUSBXHCI::lowerOnePowerStateTo(1) issues USBCMD.CSS (Controller Save
//   State, unsupported when DWC3 hibernation is off), removes interrupt sources, lowerOnePowerStateTo(0)
//   discards all device slots, and raiseOnePowerStateTo(2) issues USBCMD.HCRST without re-running
//   SM8850 PHY/DWC3 bring-up. Meanwhile Sm8750UsbHost kept nubSecPoll and appleTick active (risking
//   TLMM gpio30 port flipping).
//
// Sequence coordinated by this state machine:
//   - kIOMessageSystemWillSleep (before IOPMrootDomain calls setPowerState(kOff) on the power tree):
//     worker thread runs appleDown() cleanly (terminates Sm8750UsbHostNub + Sm8750XhciHost while
//     interrupts are still live, releases runtime WFI hold, cancels nubSecPoll, masks SPI 133,
//     halts and resets xHCI), parks, and acknowledges sleep via acknowledgeSleepWakeNotification().
//   - Duplicate kIOMessageSystemWillSleep while already asleep (IOServicePM sends tellChangeDown twice):
//     acknowledged immediately with zero delay.
//   - kIOMessageSystemHasPoweredOn / kIOMessageSystemWillNotSleep:
//     worker thread verifies/restores SMMU stream 0x40, runs baldurPrepHostPhy() + hostSwitchLogged()
//     + appleUp(), re-enumerating attached hubs and HID devices cleanly.
#pragma once
#include <stdint.h>

namespace sm8750usbhost {

// Adapted from xqy272-AsterPad USB stability patches (05-usb-sleep, 06-usb-dwell, 09-usb-idle;
// BSD-2-Clause-Patent): elapsed-time dual-port dwell, idle IRQ rearm suppression, and nub ownership.
//
// Both USB-C sockets share a controller. Kicks and custom polling periods must
// not shorten the 15 second link-training budget for a newly selected socket.
struct BaldurUsbDwell {
  static constexpr uint64_t kDwellMs = 15000;
  bool timing = false;
  uint64_t emptyAt = 0;

  void begin(bool connected, uint64_t now)
  {
    timing = !connected;
    emptyAt = now;
  }
  bool change(bool connected, uint64_t now)
  {
    if (connected || !timing || now < emptyAt) {
      begin(connected, now);
      return false;
    }
    if (now - emptyAt < kDwellMs) return false;
    emptyAt = now;
    return true;
  }
};

// R23 on TB323FU: both empty, powered ports report RxDetect (0x0e0002a0), no changes,
// speed or reset, and all three interrupters report enabled/not pending (IMAN == 2).
// Preserve the existing fast path on any other state, including fallback polling or
// when opted out via boot-arg baldur-usb-idle-opt=0.
inline bool baldurUsbEmptyIrq(bool board, bool line, bool fallback,
                              uint32_t count, uint32_t first, uint32_t second,
                              uint32_t iman0, uint32_t iman1, uint32_t iman2,
                              bool optEnabled = true)
{
  constexpr uint32_t kEmptyPortSc = 0x0e0002a0u;
  return optEnabled && board && line && !fallback && count == 2u &&
         first == kEmptyPortSc && second == kEmptyPortSc &&
         iman0 == 2u && iman1 == 2u && iman2 == 2u;
}

enum class HostPmState : uint8_t {
  idle = 0,     // before initial bring-up (e.g. boot delay)
  starting = 1, // initial bring-up in progress
  running = 2,  // host session live
  sleeping = 3, // teardown (appleDown) in progress
  asleep = 4,   // torn down cleanly, parked until wake
  waking = 5,   // wake restore in progress
  retry = 6,    // wake restore failed; bounded retry pending
  stuck = 7,    // teardown timed out with nub still attached
};

inline const char *hostPmStateName(HostPmState s)
{
  switch (s) {
    case HostPmState::idle: return "idle";
    case HostPmState::starting: return "starting";
    case HostPmState::running: return "running";
    case HostPmState::sleeping: return "sleeping";
    case HostPmState::asleep: return "asleep";
    case HostPmState::waking: return "waking";
    case HostPmState::retry: return "retry";
    case HostPmState::stuck: return "stuck";
  }
  return "unknown";
}

enum class HostPmStep : uint8_t {
  poll = 0,      // wait period and tick live host
  teardown = 1,  // run appleDown() and acknowledge pending sleep
  restore = 2,   // restore SMMU + PHY + DWC3 + appleUp()
  park = 3,      // wait for next PM notification
  retryWait = 4, // wait backoff before bounded restore retry
};

struct HostPmCallbackAction {
  bool needAck = false;     // set IOPowerStateChangeNotification::returnValue = kSleepAckUs
  bool kickWorker = false;  // wake the host worker thread
  void *staleRef = nullptr; // acknowledge immediately outside the lock
};

struct BaldurHostSleep {
  static constexpr uint32_t kSleepAckUs = 10000000u; // 10 s budget (5 s terminate + 1 s quiesce + 1 s xhciStop)
  static constexpr uint32_t kMaxWakeRetries = 2u;

  HostPmState state = HostPmState::idle;
  bool sleepWanted = false;
  void *pendingRef = nullptr;
  uint32_t sleeps = 0, wakes = 0;
  uint32_t teardownOk = 0, teardownFail = 0;
  uint32_t restoreOk = 0, restoreFail = 0;
  uint32_t retriesLeft = 0;
  uint64_t lastDownMs = 0, lastUpMs = 0;
  bool lastSmmuRestored = false;
  bool lateRetry = false; // a failed restore still owns its nub: preserve the remaining retry budget

  // Called under lock from IOPMrootDomain's sleep/wake interest callback on kIOMessageSystemWillSleep.
  HostPmCallbackAction onWillSleep(void *powerRef)
  {
    HostPmCallbackAction a;
    sleepWanted = true;
    lateRetry = false;
    if (state == HostPmState::idle || state == HostPmState::asleep || state == HostPmState::stuck) {
      a.kickWorker = (state == HostPmState::idle);
      return a;
    }
    if (state == HostPmState::retry) {
      state = HostPmState::asleep;
      retriesLeft = 0;
      a.kickWorker = true;
      return a;
    }
    a.staleRef = pendingRef;
    pendingRef = powerRef;
    a.needAck = (powerRef != nullptr);
    a.kickWorker = true;
    return a;
  }

  // Called under lock from IOPMrootDomain's sleep/wake interest callback on
  // kIOMessageSystemHasPoweredOn or kIOMessageSystemWillNotSleep.
  HostPmCallbackAction onWake()
  {
    HostPmCallbackAction a;
    sleepWanted = false;
    a.staleRef = pendingRef;
    pendingRef = nullptr;
    a.kickWorker = true;
    return a;
  }

  // Called under lock by worker before initial boot bring-up.
  bool beginStart()
  {
    if (sleepWanted) return false;
    state = HostPmState::starting;
    return true;
  }

  // Called under lock by worker after initial boot bring-up.
  // Returns a powerRef to acknowledge immediately outside lock, if any.
  void *finishStart(bool ok, bool nubHeld = false)
  {
    if (ok) {
      state = HostPmState::running;
      if (!sleepWanted) {
        void *ref = pendingRef;
        pendingRef = nullptr;
        return ref;
      }
      // sleepWanted arrived during initial start: keep pendingRef for immediate teardown step.
      return nullptr;
    }
    state = sleepWanted && !nubHeld ? HostPmState::asleep : HostPmState::stuck;
    void *ref = pendingRef;
    pendingRef = nullptr;
    return ref;
  }

  // Called under lock by worker at the top of each loop iteration.
  HostPmStep nextStep()
  {
    switch (state) {
      case HostPmState::running:
        if (sleepWanted) {
          state = HostPmState::sleeping;
          return HostPmStep::teardown;
        }
        return HostPmStep::poll;
      case HostPmState::asleep:
        if (!sleepWanted) {
          state = HostPmState::waking;
          retriesLeft = kMaxWakeRetries;
          return HostPmStep::restore;
        }
        return HostPmStep::park;
      case HostPmState::retry:
        if (sleepWanted) {
          state = HostPmState::asleep;
          retriesLeft = 0;
          return HostPmStep::park;
        }
        return retriesLeft > 0 ? HostPmStep::retryWait : HostPmStep::park;
      case HostPmState::idle:
      case HostPmState::starting:
      case HostPmState::sleeping:
      case HostPmState::waking:
      case HostPmState::stuck:
        return HostPmStep::park;
    }
    return HostPmStep::park;
  }

  // Called under lock by worker after appleDown() completes.
  // Always releases pendingRef so system sleep can never hang.
  void *finishTeardown(bool ok, uint64_t elapsedMs, bool nubGone)
  {
    ++sleeps;
    lastDownMs = elapsedMs;
    if (ok) {
      ++teardownOk;
      state = HostPmState::asleep;
    } else {
      ++teardownFail;
      state = nubGone ? HostPmState::asleep : HostPmState::stuck;
    }
    void *ref = pendingRef;
    pendingRef = nullptr;
    return ref;
  }

  // Called under lock by worker after wake restore (SMMU + PHY + DWC3 + appleUp) completes.
  void *finishRestore(bool ok, uint64_t elapsedMs, bool smmuRestored, bool nubHeld = false)
  {
    ++wakes;
    lastUpMs = elapsedMs;
    lastSmmuRestored = smmuRestored;
    if (ok) {
      ++restoreOk;
      retriesLeft = 0;
      state = HostPmState::running;
      if (!sleepWanted) {
        void *ref = pendingRef;
        pendingRef = nullptr;
        return ref;
      }
      // sleepWanted arrived mid-restore: keep pendingRef for immediate teardown step.
      return nullptr;
    }
    ++restoreFail;
    // A failed appleUp() can leave appleTerminate() in flight after the 5 s wait.
    // Block both the retry timer and the wake path until that exact nub is gone.
    if (nubHeld) {
      state = HostPmState::stuck;
      lateRetry = !sleepWanted;
      void *ref = pendingRef;
      pendingRef = nullptr;
      return ref;
    }
    if (sleepWanted) {
      retriesLeft = 0;
      state = HostPmState::asleep;
      void *ref = pendingRef;
      pendingRef = nullptr;
      return ref;
    }
    state = HostPmState::retry;
    return nullptr;
  }

  // Called under lock after retryWait backoff expires.
  bool beginRetry()
  {
    if (state == HostPmState::retry && !sleepWanted && retriesLeft > 0) {
      --retriesLeft;
      state = HostPmState::waking;
      return true;
    }
    return false;
  }

  // Reserve a teardown interval so a sleep request during late cleanup gets an ACK.
  bool beginLateStop()
  {
    if (state != HostPmState::stuck || sleepWanted) return false;
    state = HostPmState::sleeping;
    return true;
  }

  void *finishLateStop(bool ok)
  {
    state = HostPmState::stuck;
    if (ok) resolveStuck(true);
    void *ref = pendingRef;
    pendingRef = nullptr;
    return ref;
  }

  // If a previously timed-out nub termination finished while asleep, allow recovery on wake.
  bool resolveStuck(bool nubGone)
  {
    if (state == HostPmState::stuck && nubGone) {
      state = lateRetry && !sleepWanted ? HostPmState::retry : HostPmState::asleep;
      lateRetry = false;
      return true;
    }
    return false;
  }
};

}  // namespace sm8750usbhost
