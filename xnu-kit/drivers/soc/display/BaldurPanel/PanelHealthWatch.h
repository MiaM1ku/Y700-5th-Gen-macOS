// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable panel health watch state machine for BaldurPanel (adapted from OPPO #422 for Y700 5th Gen / baldur).
//
// While the glass is lit, periodically checks MIPI DCS `get_power_mode` (0x0a, expecting 0x9c: booster on, sleep out,
// normal mode, display on). If a lit, previously responsive panel stops answering 0x9c for kWatchBadInARow consecutive
// probes, triggers up to kWatchRestarts recovery restarts (`PanelSleep::down()` + `PanelSleep::up()`) before standing
// down (`alone = true`) until the next off/on cycle so a misbehaving readback never blinks the screen endlessly.
//
// Hardware readback hook (SM8850 baldur, CSOT NT36523 dual-DSI video mode):
//   - DSI0 phys base in BaldurPanel.cpp: 0x09ac0000 (DSI1: 0x09ac3000), Mdp: 0x09801000.
//   - Required on-device verification before enabling `baldur-panel-watch=1` by default:
//       1. Exact SM8850 DSI0 BTA / readback registers (`DSI_RDBK_DATA_CTRL`, `DSI_RDBK_DATA0..3`, CMD_DMA BTA flag)
//          and video-mode BLLP command/BTA safety without disturbing active scanout or Novatek TDDI touch.
//       2. Confirmed DCS 0x0a response data type (0x21) and power-mode byte (0x9c) on CSOT NT36523.
//
// No kernel dependencies; host-tested in tests/panel_health_watch_host.cpp.
#pragma once
#include <stdint.h>

namespace baldurpanel {

constexpr uint32_t kWatchEveryMs = 5000u;     // cadence when healthy
constexpr uint32_t kWatchAgainMs = 200u;      // quick retry cadence after an odd/silent probe or restart
constexpr uint32_t kWatchSettleMs = 2000u;    // settle delay after panel lights before first probe
constexpr uint32_t kWatchBadInARow = 3u;      // consecutive bad probes before acting
constexpr uint32_t kWatchRestarts = 2u;       // max restarts without a good reply before standing down
constexpr uint32_t kWatchPowerModeOn = 0x9cu; // MIPI DCS 0x0a normal awake display-on value
constexpr uint32_t kDcsShortRead1Byte = 0x21u;
constexpr uint32_t kWatchMaxUnverifiedProbes = kWatchBadInARow; // bounded retries before classifying readback unverified

// Opt-out boot-arg `baldur-panel-watch-opt=0` disables enhanced readback classification & bounded-retry hardening.
constexpr bool parseWatchOptBootArg(bool present, uint32_t value)
{
    return !present || value != 0u;
}

enum class ReadbackHookState : uint8_t {
    Unverified = 0,
    Probing = 1,
    Verified = 2,
    Unsupported = 3,
    FaultEsd = 4,
    Disabled = 5,
};

enum class FaultClass : uint8_t {
    None = 0,
    ReadbackUnverified = 1,
    TransientGlitch = 2,
    EsdSuspected = 3,
    RestartBudgetExhausted = 4,
};

inline const char *watchHookStateName(ReadbackHookState s)
{
    switch (s) {
        case ReadbackHookState::Unverified: return "dsi0-rdbk-unverified";
        case ReadbackHookState::Probing: return "probing";
        case ReadbackHookState::Verified: return "verified";
        case ReadbackHookState::Unsupported: return "unsupported";
        case ReadbackHookState::FaultEsd: return "fault-esd";
        case ReadbackHookState::Disabled: return "disabled";
        default: return "unknown";
    }
}

inline const char *faultClassName(FaultClass c)
{
    switch (c) {
        case FaultClass::None: return "none";
        case FaultClass::ReadbackUnverified: return "readback-unverified";
        case FaultClass::TransientGlitch: return "transient-glitch";
        case FaultClass::EsdSuspected: return "esd-suspected";
        case FaultClass::RestartBudgetExhausted: return "restart-budget-exhausted";
        default: return "unknown";
    }
}

// First 32-bit word of the DSI host readback FIFO (packet header byte in [31:24], payload byte 0 in [23:16]).
inline bool parsePowerModeResponse(uint32_t word, uint32_t &mode)
{
    if ((word >> 24) != kDcsShortRead1Byte) return false;
    mode = (word >> 16) & 0xffu;
    return true;
}

enum class WatchAction : uint32_t { Nothing, Read, Restart };

struct HealthWatch {
    uint32_t dueMs = 0;       // 32-bit millisecond timestamp of next scheduled step
    uint32_t bad = 0;         // consecutive non-0x9c or failed probes
    uint32_t restarts = 0;    // restarts issued since last good 0x9c reply
    bool lit = false;         // panel was lit at previous watchStep()
    bool known = false;       // panel answered 0x9c at least once during this lit cycle
    bool alone = false;       // stood down until panel goes unlit (!lit)
    uint32_t looks = 0;       // total probes completed
    uint32_t odd = 0;         // probes that replied with unexpected data/mode
    uint32_t silent = 0;      // probes that failed/timed out without valid response
    uint32_t restarted = 0;   // recovery restarts performed
    uint32_t helped = 0;      // recoveries followed by a good 0x9c reply
    bool optEnabled = true;   // opt-out via baldur-panel-watch-opt=0
    bool hookVerified = false; // true once DSI0 BTA readback responded validly on this boot
    ReadbackHookState hookState = ReadbackHookState::Unverified;
    FaultClass faultClass = FaultClass::None;
    uint32_t unverifiedProbes = 0; // bounded failed probes while hook is still unverified
    uint32_t esdFaults = 0;   // confirmed bad-streak events on a previously responsive (known) panel
    uint32_t glitches = 0;    // single/transient bad probes that self-recovered without restart
};

// Configure opt-out and initial DSI0 readback hook verification state.
inline void watchConfigureOpt(HealthWatch &w, bool optEnabled, bool hookVerified)
{
    w.optEnabled = optEnabled;
    w.hookVerified = hookVerified;
    if (!optEnabled) {
        w.hookState = ReadbackHookState::Disabled;
        w.faultClass = FaultClass::None;
        return;
    }
    w.hookState = hookVerified ? ReadbackHookState::Verified : ReadbackHookState::Unverified;
    w.faultClass = FaultClass::None;
}

// Classify current watch state cleanly separating unverified DSI0 readback from real ESD faults.
inline FaultClass watchClassifyFault(const HealthWatch &w)
{
    if (!w.optEnabled) return FaultClass::None;
    if (!w.known) {
        if (w.alone || (!w.hookVerified && (w.silent > 0u || w.unverifiedProbes > 0u))) {
            return FaultClass::ReadbackUnverified;
        }
        return FaultClass::None;
    }
    if (w.alone && w.restarts >= kWatchRestarts) return FaultClass::RestartBudgetExhausted;
    if (w.bad >= kWatchBadInARow || w.restarts > 0u) return FaultClass::EsdSuspected;
    if (w.bad > 0u) return FaultClass::TransientGlitch;
    return FaultClass::None;
}

// Called periodically while display services run. `lit` must be true only when panel is awake and idle from transitions.
inline WatchAction watchStep(HealthWatch &w, uint32_t nowMs, bool lit)
{
    if (!lit) {
        w.lit = w.known = w.alone = false;
        w.bad = w.restarts = 0u;
        w.unverifiedProbes = 0u;
        if (w.optEnabled) {
            w.hookState = w.hookVerified ? ReadbackHookState::Verified : ReadbackHookState::Unverified;
            w.faultClass = FaultClass::None;
        } else {
            w.hookState = ReadbackHookState::Disabled;
            w.faultClass = FaultClass::None;
        }
        return WatchAction::Nothing;
    }
    if (!w.lit) {
        w.lit = true;
        w.dueMs = nowMs + kWatchSettleMs;
        if (w.optEnabled) {
            w.hookState = w.hookVerified ? ReadbackHookState::Verified : ReadbackHookState::Probing;
        }
        return WatchAction::Nothing;
    }
    if (w.alone || static_cast<int32_t>(nowMs - w.dueMs) < 0) return WatchAction::Nothing;
    if (w.optEnabled && !w.known && !w.hookVerified && w.unverifiedProbes >= kWatchMaxUnverifiedProbes) {
        w.alone = true;
        w.hookState = ReadbackHookState::Unverified;
        w.faultClass = FaultClass::ReadbackUnverified;
        return WatchAction::Nothing;
    }
    return w.bad >= kWatchBadInARow ? WatchAction::Restart : WatchAction::Read;
}

// Record the result of one WatchAction::Read probe (`said` == valid DCS 1-byte response parsed).
inline void watchHeard(HealthWatch &w, uint32_t nowMs, bool said, uint32_t mode)
{
    ++w.looks;
    if (said && mode == kWatchPowerModeOn) {
        if (w.restarts != 0u) ++w.helped;
        else if (w.optEnabled && w.known && w.bad > 0u) ++w.glitches;
        w.bad = w.restarts = 0u;
        w.unverifiedProbes = 0u;
        w.known = true;
        if (w.optEnabled) {
            w.hookVerified = true;
            w.hookState = ReadbackHookState::Verified;
            w.faultClass = FaultClass::None;
        }
        w.dueMs = nowMs + kWatchEveryMs;
        return;
    }
    if (said) ++w.odd;
    else ++w.silent;
    if (w.optEnabled && !w.known && !w.hookVerified) {
        ++w.unverifiedProbes;
    }
    w.dueMs = nowMs + kWatchAgainMs;
    if (++w.bad < kWatchBadInARow) {
        if (w.optEnabled) {
            w.faultClass = w.known ? FaultClass::TransientGlitch : FaultClass::ReadbackUnverified;
        }
        return;
    }
    // Never restart if the panel never answered 0x9c in this lit session, or if kWatchRestarts didn't recover it.
    if (!w.known) {
        w.alone = true;
        if (w.optEnabled) {
            w.hookState = said ? ReadbackHookState::Unsupported : ReadbackHookState::Unverified;
            w.faultClass = FaultClass::ReadbackUnverified;
        }
        return;
    }
    if (w.restarts >= kWatchRestarts) {
        w.alone = true;
        if (w.optEnabled) {
            w.hookState = ReadbackHookState::FaultEsd;
            w.faultClass = FaultClass::RestartBudgetExhausted;
        }
        return;
    }
    if (w.optEnabled) {
        ++w.esdFaults;
        w.hookState = ReadbackHookState::FaultEsd;
        w.faultClass = FaultClass::EsdSuspected;
    }
}

// Record completion of one WatchAction::Restart attempt.
inline void watchRestarted(HealthWatch &w, uint32_t nowMs)
{
    ++w.restarted;
    ++w.restarts;
    w.bad = 0u;
    w.dueMs = nowMs + kWatchAgainMs;
}

}  // namespace baldurpanel
