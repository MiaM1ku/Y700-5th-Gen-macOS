// SPDX-License-Identifier: BSD-2-Clause-Patent
// Thermal zones and cooling devices as Linux runs them (linux-sm8750 e87020348141, baldur-v1.0.2): trip lists
// (thermal_core.c thermal_zone_handle_trips), passive polling (monitor_thermal_zone), step_wise (gov_step_wise.c),
// deepest instance wins (thermal_helpers.c __thermal_cdev_update). Cooling state n is n levels below the fastest.
#pragma once

#include <stdint.h>
#include "BaldurThermalBoard.h"
#include "Scmi.h"

namespace sm8750thermal::envelope {

// NSProcessInfoThermalState order. Fair: a cooling device is below its fastest level. Serious: a hot trip is reached,
// or a device is at its slowest level with a passive trip still reached. Critical: a critical trip, halting.
enum class Stage : uint8_t { Nominal = 0, Fair = 1, Serious = 2, Critical = 3 };

enum Cdev : uint8_t { kCpu0, kCpu1, kGpu, kCdevs };
constexpr int kNoTarget = -1;   // THERMAL_NO_TARGET
enum class Trend : uint8_t { stable, raising, dropping };

struct TripState {
    bool reached = false;
    int threshold(const baldur::Trip &t) const { return reached ? t.milliC - t.hystMilliC : t.milliC; }
    bool crosses(const baldur::Trip &t, int milliC) const { return reached ? milliC < threshold(t) : milliC >= t.milliC; }
};

// struct thermal_instance; THERMAL_NO_LIMIT bounds are 0 and the device's maximum state.
struct Instance {
    uint8_t cdev = kCdevs;
    uint8_t lower = 0;
    int target = kNoTarget;
    bool initialized = false;
};

constexpr int clampState(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

// gov_step_wise.c get_target_state.
inline int stepWiseTarget(const Instance &in, unsigned cur, unsigned maxState, Trend trend, bool throttle)
{
    const int upper = int(maxState), lower = in.lower < maxState ? int(in.lower) : upper;
    if (!in.initialized) return throttle ? clampState(int(cur) + 1, lower, upper) : kNoTarget;
    if (throttle) {
        if (trend == Trend::raising) return clampState(int(cur) + 1, lower, upper);
        if (trend == Trend::dropping) return clampState(int(cur) - 1, lower + 1 < upper ? lower + 1 : upper, upper);
    } else if (trend == Trend::dropping) {
        return kNoTarget;
    }
    return in.target;
}

struct Zone {
    static constexpr unsigned kMaxPassive = 2, kMaxInstances = 3;
    baldur::Trip passive[kMaxPassive]{};
    Instance instances[kMaxPassive][kMaxInstances]{};
    unsigned passiveCount = 0;
    baldur::Trip hot{};
    bool hasHot = false;
    uint32_t pollMs = 0;   // polling-delay-passive

    TripState passiveState[kMaxPassive]{}, hotState{};
    bool seen = false;
    int temperature = 0, lastTemperature = 0;
    uint64_t nextPollMs = 0;

    bool anyPassiveReached() const
    {
        for (unsigned i = 0; i < passiveCount; ++i)
            if (passiveState[i].reached) return true;
        return false;
    }
    bool crossing(int milliC) const
    {
        for (unsigned i = 0; i < passiveCount; ++i)
            if (passiveState[i].crosses(passive[i], milliC)) return true;
        return hasHot && hotState.crosses(hot, milliC);
    }
};

struct CoolingDevice {
    unsigned maxState = 0, state = 0;
};

class Zones {
public:
    static constexpr unsigned kTsensSensors = 16;
    Zone tsens[4][kTsensSensors]{};
    Zone xo{};
    CoolingDevice cdev[kCdevs]{};

    Zones()
    {
        for (unsigned c = 0; c < 4; ++c) {
            for (unsigned s = 0; s < baldur::tsens[c].count && s < kTsensSensors; ++s) {
                Zone &z = tsens[c][s];
                const bool passive = s >= 1 && s <= baldur::tsens[c].passiveLast;
                if (passive && c < 2) {
                    bindPassive(z, baldur::cpuPassive, c == 0 ? kCpu0 : kCpu1);
                    z.pollMs = baldur::cpuPollMs;
                } else if (passive && c == 2) {
                    bindPassive(z, baldur::gpuPassive, kGpu);
                    z.pollMs = baldur::gpuPollMs;
                }
                // gpuss0-7 have no hot trip.
                if (!(passive && c == 2)) {
                    z.hot = baldur::tsensHot;
                    z.hasHot = true;
                }
            }
        }
        bindPassive(xo, baldur::xoPassive0, kCpu0, kCpu1, kGpu);
        xo.instances[0][2].lower = baldur::xoGpuLowerState;
        bindPassive(xo, baldur::xoPassive1, kCpu0, kCpu1);
        xo.hot = baldur::xoHot;
        xo.hasHot = true;
        xo.pollMs = baldur::xoPollMs;
    }

    // Evaluates the zone on a trip crossing (the threshold interrupt) or when its passive poll is due. A sensor without
    // a reading is not sampled and keeps its state, as thermal_zone_recheck does.
    bool sample(Zone &zone, int milliC, uint64_t nowMs)
    {
        const bool polled = zone.anyPassiveReached() && nowMs >= zone.nextPollMs;
        if (zone.seen && !polled && !zone.crossing(milliC)) return false;
        zone.lastTemperature = zone.seen ? zone.temperature : INT32_MIN;   // THERMAL_TEMP_INIT
        zone.temperature = milliC;
        zone.seen = true;
        for (unsigned i = 0; i < zone.passiveCount; ++i) cross(zone.passiveState[i], zone.passive[i], milliC);
        if (zone.hasHot) cross(zone.hotState, zone.hot, milliC);
        const Trend trend = milliC > zone.lastTemperature ? Trend::raising
                          : milliC < zone.lastTemperature ? Trend::dropping : Trend::stable;
        for (unsigned i = 0; i < zone.passiveCount; ++i) {
            const bool throttle = milliC >= zone.passiveState[i].threshold(zone.passive[i]);
            for (Instance &in : zone.instances[i]) {
                if (in.cdev >= kCdevs) continue;
                const CoolingDevice &d = cdev[in.cdev];
                in.target = stepWiseTarget(in, d.state, d.maxState, trend, throttle);
                in.initialized = true;
            }
        }
        for (unsigned d = 0; d < kCdevs; ++d) update(d);
        if (zone.anyPassiveReached())
            zone.nextPollMs = polled && zone.nextPollMs + zone.pollMs > nowMs ? zone.nextPollMs + zone.pollMs
                                                                              : nowMs + zone.pollMs;
        return true;
    }

    void setMaxState(unsigned d, unsigned maxState)
    {
        if (cdev[d].maxState == maxState) return;
        cdev[d].maxState = maxState;
        update(d);
    }

    Stage stage() const
    {
        bool limited = false;
        for (unsigned d = 0; d < kCdevs; ++d) {
            if (!cdev[d].state) continue;
            limited = true;
            if (cdev[d].state >= cdev[d].maxState && passiveReached(d)) return Stage::Serious;
        }
        for (const auto &controller : tsens)
            for (const Zone &z : controller)
                if (z.hotState.reached) return Stage::Serious;
        if (xo.hotState.reached) return Stage::Serious;
        return limited ? Stage::Fair : Stage::Nominal;
    }

private:
    static void bindPassive(Zone &z, const baldur::Trip &trip, Cdev a, Cdev b = kCdevs, Cdev c = kCdevs)
    {
        const unsigned i = z.passiveCount++;
        z.passive[i] = trip;
        z.instances[i][0].cdev = a;
        z.instances[i][1].cdev = b;
        z.instances[i][2].cdev = c;
    }

    static void cross(TripState &st, const baldur::Trip &t, int milliC)
    {
        if (st.crosses(t, milliC)) st.reached = !st.reached;
    }

    template <typename F> void forEachZone(F f) const
    {
        for (const auto &controller : tsens)
            for (const Zone &z : controller) f(z);
        f(xo);
    }

    void update(unsigned d)
    {
        int target = 0;
        forEachZone([&](const Zone &z) {
            for (unsigned i = 0; i < z.passiveCount; ++i)
                for (const Instance &in : z.instances[i])
                    if (in.cdev == d && in.target > target) target = in.target;
        });
        cdev[d].state = unsigned(target) > cdev[d].maxState ? cdev[d].maxState : unsigned(target);
    }

    bool passiveReached(unsigned d) const
    {
        bool reached = false;
        forEachZone([&](const Zone &z) {
            for (unsigned i = 0; i < z.passiveCount; ++i)
                for (const Instance &in : z.instances[i])
                    if (in.cdev == d && z.passiveState[i].reached) reached = true;
        });
        return reached;
    }
};

inline unsigned cpuCeilingLevel(const scmi::Domain &dom, unsigned state)
{
    if (!dom.count) return 0;
    return state >= dom.count ? 0 : dom.count - 1 - state;
}

// levels: the GPU driver's levels for the fused bin, lowest first (baldur_gpu_levels_khz). 0 clears the thermal slot.
inline uint32_t gpuCeilingKhz(const uint32_t *levels, unsigned n, unsigned state)
{
    if (!state || !n) return 0;
    return levels[state >= n ? 0 : n - 1 - state];
}

struct GpuVote {
    unsigned acceptedKhz = 0;  // Last accepted thermal slot request, before OPP rounding.

    template <typename Vote, typename ParkIfAbove>
    void update(unsigned cap, unsigned required, Vote vote, ParkIfAbove parkIfAbove)
    {
        if (cap == acceptedKhz) return;
        if (vote(cap)) acceptedKhz = cap;
        else if (required) parkIfAbove(required);
        // Leave failed votes pending on the existing poll. A pre-registration
        // park can be a no-op; a live DCVS park lasts for the boot.
    }
};

// Thermal_Level_Warning. Only Warning (100) and Trap (110) act: IOPMrootDomain sets thermalWarningState, powerd creates
// /private/var/run/thermal/.thermalpressure, ThermalTrap shows its warning and sleeps the system or traps the screen.
// Linux takes no action before the critical trip, which halts here, so neither is sent.
constexpr uint32_t iopmThermalWarningLevel(Stage s)
{
    switch (s) {
    case Stage::Nominal:
        return 0u;
    case Stage::Fair:
    case Stage::Serious:
        return 5u;
    case Stage::Critical:
        return 10u;
    }
    return 0u;
}

// kIOPMCPUPowerLimitProcessorSpeedKey, percent of the fastest level.
constexpr uint32_t cpuSpeedLimitPercent(uint32_t ceilingKhz, uint32_t maxKhz)
{
    if (!maxKhz || ceilingKhz >= maxKhz) return 100u;
    const uint32_t pct = uint32_t((uint64_t(ceilingKhz) * 100u + maxKhz / 2u) / maxKhz);
    return pct ? pct : 1u;
}

// ============================================================================
// SM8850 (baldur) 7-TSENS / 55-sensor Thermal Safety & Proportional Envelope
// ============================================================================
constexpr int32_t kTsensInvalidDeciC = -2049;
constexpr uint32_t kTsensTrdyBit = 1u << 21;

inline bool validTsensDeciC(int32_t deci) { return deci >= -400 && deci <= 1500; }

inline int32_t decodeTsensDeciC(uint32_t raw)
{
    int32_t t = int32_t(raw & 0xfffu);
    if (t & 0x800) t -= 4096;
    return t;
}

// Resolve 3 consecutive TSENS-v2 TM_STATUS reads (Linux MAX_READ_RETRY=3 consensus),
// rejecting dead all-zero MMIO (TRDY=0 & r0==r1==r2==0) and out-of-range readings.
inline bool resolveTsensReads(uint32_t r0, uint32_t r1, uint32_t r2, int32_t &outDeciC)
{
    uint32_t raw = 0;
    bool got = false;
    if (r0 & kTsensTrdyBit) {
        raw = r0;
        got = true;
    } else if (r1 & kTsensTrdyBit) {
        raw = r1;
        got = true;
    } else if (r2 & kTsensTrdyBit) {
        raw = r2;
        got = true;
    } else if ((r0 & 0xfffu) == (r1 & 0xfffu) && r0 != 0u) {
        raw = r1;
        got = true;
    } else if ((r1 & 0xfffu) == (r2 & 0xfffu) && r1 != 0u) {
        raw = r2;
        got = true;
    }
    if (!got) {
        outDeciC = kTsensInvalidDeciC;
        return false;
    }
    const int32_t deci = decodeTsensDeciC(raw);
    if (!validTsensDeciC(deci)) {
        outDeciC = kTsensInvalidDeciC;
        return false;
    }
    outDeciC = deci;
    return true;
}

// Desired max permille of domain maxKhz for a cluster junction temperature (deci-C); 0 forces OPP 0 (>= 105.0 C).
// The profiles are baldur::sm8850::kJunctionKnees'; an unknown one is Balanced.
inline unsigned knownProfile(unsigned profile) { return profile < baldur::sm8850::kProfileCount ? profile : 0u; }
inline uint32_t junctionBudgetPermille(int32_t tempDeciC, unsigned profile)
{
    if (tempDeciC <= kTsensInvalidDeciC) return 1000u;
    const auto &knee = baldur::sm8850::kJunctionKnees[knownProfile(profile)];
    const int32_t k0 = knee[0];   // 100% -> 85%
    const int32_t k1 = knee[1];   // 85% -> 62%
    const int32_t k2 = knee[2];   // 62% -> 40%
    const int32_t k3 = knee[3];   // 40% -> 25%
    const int32_t kFloor = baldur::sm8850::kFloorDeciC; // 105.0 C always!

    if (tempDeciC < k0) return 1000u;
    if (tempDeciC >= kFloor) return 0u;

    auto lerp = [](int32_t t, int32_t t0, int32_t t1, uint32_t p0, uint32_t p1) -> uint32_t {
        if (t <= t0 || t1 <= t0) return p0;
        if (t >= t1) return p1;
        return p0 - uint32_t((uint64_t(t - t0) * uint64_t(p0 - p1)) / uint64_t(t1 - t0));
    };
    if (tempDeciC < k1) return lerp(tempDeciC, k0, k1, 1000u, 850u);
    if (tempDeciC < k2) return lerp(tempDeciC, k1, k2, 850u, 620u);
    if (tempDeciC < k3) return lerp(tempDeciC, k2, k3, 620u, 400u);
    return lerp(tempDeciC, k3, kFloor, 400u, 250u);
}

// Per-domain anti-sawtooth junction ceiling. The input is the hottest of ten sensors, which a burst drives past the first knee
// within one sample while the die as a whole is cool, so a sample below the third knee takes at most kDropSteps OPPs (the next one
// follows 100 ms later); from the third knee up the ceiling drops to the budget at once, and from 105 C to OPP 0. It climbs back
// from >= 2.0 C below the knee, every kRecoveryStepMs, by more OPPs the further the die has cooled.
// Under sustained oscillating load (>= kSawtoothTripCount drop episodes within kSawtoothWindowMs), smooth recovery dampening
// widens recovery hysteresis, slows climb cadence, holds recovery on positive heating slope near knee[0], and settles around
// the sustainable equilibrium floor until the die cools >= 15 C below knee[0] (opt-out: baldur-thermal-smooth=0).
struct JunctionCeiling {
    unsigned level = 0;
    bool initialized = false;
    uint64_t lastRiseMs = 0;
    bool smoothEnabled = true;
    bool smoothActive = false;
    bool wasDropping = false;
    bool bootArgChecked = false;
    int32_t prevTempDeciC = kTsensInvalidDeciC;
    uint64_t lastDropMs = 0;
    unsigned recentDrops = 0;
    unsigned settledFloorLevel = 0;
    unsigned smoothHeldTicks = 0;

    void setSmoothEnabled(bool enabled)
    {
        smoothEnabled = enabled;
        bootArgChecked = true;
        if (!enabled) {
            smoothActive = false;
            recentDrops = 0u;
        }
    }

    void reset(const scmi::Domain &dom)
    {
        level = dom.count ? dom.count - 1u : 0u;
        initialized = dom.count > 0u;
        lastRiseMs = 0;
        smoothActive = false;
        wasDropping = false;
        prevTempDeciC = kTsensInvalidDeciC;
        lastDropMs = 0;
        recentDrops = 0u;
        settledFloorLevel = level;
        smoothHeldTicks = 0u;
#ifdef KERNEL
        if (!bootArgChecked) {
            uint32_t smoothArg = 1u;
            (void)PE_parse_boot_argn("baldur-thermal-smooth", &smoothArg, sizeof(smoothArg));
            smoothEnabled = (smoothArg != 0u);
            bootArgChecked = true;
        }
#endif
    }

    unsigned update(const scmi::Domain &dom, int32_t tempDeciC, unsigned profile, uint64_t nowMs)
    {
        if (!dom.count) return 0u;
        const unsigned top = dom.count - 1u;
        if (!initialized || level > top) {
            level = top;
            initialized = true;
            settledFloorLevel = top;
        }
        if (tempDeciC <= kTsensInvalidDeciC) return level;

        const unsigned prof = knownProfile(profile);
        const auto &knees = baldur::sm8850::kJunctionKnees[prof];
        const int32_t k0 = knees[0];
        const uint32_t maxKhz = dom.levels[top].khz;
        const uint32_t pmDown = junctionBudgetPermille(tempDeciC, prof);
        unsigned wantDown = 0u;
        if (pmDown == 0u) {
            wantDown = 0u;
        } else if (pmDown >= 1000u) {
            wantDown = top;
        } else {
            const uint32_t capKhz = uint32_t((uint64_t(maxKhz) * pmDown) / 1000u);
            wantDown = scmi::fastestAtMost(dom, capKhz);
        }

        if (wantDown < level) {
            // Downward thermal safety trips are NEVER delayed or weakened by smoothing.
            const bool severe = tempDeciC >= knees[2];
            const unsigned most = baldur::sm8850::kDropSteps;
            level = severe || level - wantDown <= most ? wantDown : level - most;
            lastRiseMs = nowMs;
            if (smoothEnabled) {
                if (!wasDropping) {
                    if (lastDropMs && nowMs >= lastDropMs && (nowMs - lastDropMs) <= baldur::sm8850::kSawtoothWindowMs) {
                        ++recentDrops;
                    } else {
                        recentDrops = 1u;
                    }
                    if (recentDrops >= baldur::sm8850::kSawtoothTripCount) smoothActive = true;
                    wasDropping = true;
                }
                lastDropMs = nowMs;
                if (recentDrops <= 1u) {
                    settledFloorLevel = level;
                } else {
                    settledFloorLevel = (settledFloorLevel * 3u + level) / 4u;
                }
            }
            prevTempDeciC = tempDeciC;
            return level;
        }

        const int32_t tempDelta = (prevTempDeciC > kTsensInvalidDeciC) ? (tempDeciC - prevTempDeciC) : 0;
        prevTempDeciC = tempDeciC;
        if (tempDeciC < k0 || wantDown > level) wasDropping = false;

        if (!smoothEnabled) {
            smoothActive = false;
        } else if (smoothActive) {
            const bool cooledWell = (k0 - tempDeciC) >= baldur::sm8850::kSmoothCoolClearDeciC;
            const bool longCalm = lastDropMs && nowMs >= lastDropMs + baldur::sm8850::kSawtoothWindowMs * 2u;
            if (cooledWell || longCalm) {
                smoothActive = false;
                recentDrops = 0u;
            }
        }

        // Recovery uses +2.0 C hysteresis margin (+4.0 C while settling from active sawtooth).
        const int32_t hystDeciC =
            baldur::sm8850::kRecoveryHystDeciC + (smoothActive ? baldur::sm8850::kSmoothHystExtraDeciC : 0);
        const uint32_t pmUp = junctionBudgetPermille(tempDeciC + hystDeciC, prof);
        unsigned wantUp = top;
        if (pmUp == 0u) {
            wantUp = 0u;
        } else if (pmUp < 1000u) {
            const uint32_t capKhz = uint32_t((uint64_t(maxKhz) * pmUp) / 1000u);
            wantUp = scmi::fastestAtMost(dom, capKhz);
        }

        if (smoothActive) {
            // Track when extra hysteresis prevented a premature climb that legacy +2 C would have tried.
            if (wantUp <= level) {
                const uint32_t legacyPmUp = junctionBudgetPermille(tempDeciC + baldur::sm8850::kRecoveryHystDeciC, prof);
                const unsigned legacyWantUp = legacyPmUp == 0u ? 0u
                    : legacyPmUp >= 1000u ? top
                    : scmi::fastestAtMost(dom, uint32_t((uint64_t(maxKhz) * legacyPmUp) / 1000u));
                if (legacyWantUp > level) ++smoothHeldTicks;
            }
            // While actively oscillating near knee[0], hold ceiling when temperature is climbing or spiking
            // rapidly, and bound climb near the settled equilibrium floor until genuinely cooled.
            const bool nearKneeRising =
                (tempDeciC >= k0 - baldur::sm8850::kSmoothNearKneeBandDeciC) && (tempDelta > 0);
            const bool rapidHeating = tempDelta >= baldur::sm8850::kSmoothSlopeWarnDeciC;
            if (wantUp > level && (nearKneeRising || rapidHeating)) {
                ++smoothHeldTicks;
                return level;
            }
            if (tempDeciC >= k0 - baldur::sm8850::kSmoothEquilibriumBandDeciC) {
                const unsigned eqCap = settledFloorLevel + baldur::sm8850::kSmoothEquilibriumHeadroomOpps;
                if (wantUp > eqCap) {
                    wantUp = eqCap;
                    if (wantUp <= level) ++smoothHeldTicks;
                }
            }
        }

        const unsigned stepMs = smoothActive ? baldur::sm8850::kSmoothRecoveryStepMs : baldur::sm8850::kRecoveryStepMs;
        if (wantUp > level && nowMs >= lastRiseMs + stepMs) {
            const int32_t headroom = k0 - tempDeciC;
            unsigned steps = headroom >= 200 ? 4u : headroom >= 100 ? 2u : 1u;
            if (smoothActive && headroom < baldur::sm8850::kSmoothCoolClearDeciC) steps = 1u;
            level = wantUp - level < steps ? wantUp : level + steps;
            lastRiseMs = nowMs;
        } else if (smoothActive && wantUp > level) {
            ++smoothHeldTicks;
        }
        return level;
    }
};

// 4-gear hysteresis board skin thermistor ("quiet_therm") tracker matching baldur-skin-thermal.dtsi.
struct SkinGearTracker {
    unsigned gear = 0;   // 0 = uncapped, 1..4 = baldur::sm8850::kSkinGears[profile][gear - 1]
    unsigned profile = 0;

    unsigned update(int32_t milliC, unsigned wantedProfile = 0)
    {
        if (milliC < -40000 || milliC > 125000) return gear;
        if (knownProfile(wantedProfile) != profile) {   // another table: from its own first gear
            profile = knownProfile(wantedProfile);
            gear = 0;
        }
        while (gear < baldur::sm8850::kSkinGearCount &&
               milliC >= baldur::sm8850::kSkinGears[profile][gear].enterMilliC) {
            ++gear;
        }
        while (gear > 0 &&
               milliC < baldur::sm8850::kSkinGears[profile][gear - 1].leaveMilliC) {
            --gear;
        }
        return gear;
    }

    uint32_t cpuCapKhz(unsigned domain) const
    {
        if (gear == 0 || gear > baldur::sm8850::kSkinGearCount) return 0u;
        const auto &g = baldur::sm8850::kSkinGears[profile][gear - 1];
        return domain ? g.cpu1CapKhz : g.cpu0CapKhz;
    }

    uint32_t gpuCapKhz() const
    {
        if (gear == 0 || gear > baldur::sm8850::kSkinGearCount) return 0u;
        return baldur::sm8850::kSkinGears[profile][gear - 1].gpuCapKhz;
    }
};

// Critical overtemp shutdown tracker: 118.0 C x 3 consecutive polls OR 122.0 C immediate.
struct CriticalTracker {
    unsigned hotTicks = 0;
    bool latched = false;

    bool step(int32_t maxDieDeciC)
    {
        if (latched) return true;
        if (maxDieDeciC <= kTsensInvalidDeciC) {
            hotTicks = 0;
            return false;
        }
        if (maxDieDeciC >= baldur::sm8850::kCriticalImmediateDeciC) {
            latched = true;
            return true;
        }
        if (maxDieDeciC >= baldur::sm8850::kCriticalDebounceDeciC) {
            if (++hotTicks >= baldur::sm8850::kCriticalDebounceTicks) latched = true;
        } else {
            hotTicks = 0;
        }
        return latched;
    }
};

// SM8850 safety-guarded ceiling combiner:
//   - If !tsensHealthy (no verified CPU TSENS readings within kTsensStaleMs), clamps ceiling <= bootLevel
//     so boost OPPs are NEVER unlocked without live temperature telemetry!
//   - Otherwise takes min(junctionCeiling, skinGearCap).
inline unsigned sm8850EffectiveCeiling(const scmi::Domain &dom, int bootLevel, bool tsensHealthy,
                                       unsigned junctionLevel, uint32_t skinCapKhz, bool &outSkinLimited)
{
    outSkinLimited = false;
    if (!dom.count) return 0u;
    unsigned ceiling = junctionLevel < dom.count ? junctionLevel : (dom.count - 1u);
    if (skinCapKhz > 0u) {
        const unsigned skinLvl = scmi::fastestAtMost(dom, skinCapKhz);
        if (skinLvl < ceiling) {
            ceiling = skinLvl;
            outSkinLimited = true;
        }
    }
    if (!tsensHealthy) {
        const unsigned safeBoot = (bootLevel >= 0 && unsigned(bootLevel) < dom.count) ? unsigned(bootLevel) : 0u;
        if (ceiling > safeBoot) ceiling = safeBoot;
    }
    return ceiling;
}

}  // namespace sm8750thermal::envelope
