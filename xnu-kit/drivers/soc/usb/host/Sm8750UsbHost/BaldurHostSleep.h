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

  // Called under lock from IOPMrootDomain's sleep/wake interest callback on kIOMessageSystemWillSleep.
  HostPmCallbackAction onWillSleep(void *powerRef)
  {
    HostPmCallbackAction a;
    sleepWanted = true;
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
  void *finishStart(bool ok)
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
    state = sleepWanted ? HostPmState::asleep : HostPmState::stuck;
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
  void *finishRestore(bool ok, uint64_t elapsedMs, bool smmuRestored)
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

  // If a previously timed-out nub termination finished while asleep, allow recovery on wake.
  bool resolveStuck(bool nubGone)
  {
    if (state == HostPmState::stuck && nubGone) {
      state = HostPmState::asleep;
      return true;
    }
    return false;
  }
};

}  // namespace sm8750usbhost
