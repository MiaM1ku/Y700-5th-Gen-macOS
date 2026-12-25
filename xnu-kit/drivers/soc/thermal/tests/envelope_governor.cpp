// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Governor.h"
#include "ThermalEnvelope.h"

#include <chrono>
#include <cstring>
#include <initializer_list>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <mutex>

#define CHECK(cond)                                                                                    \
    do {                                                                                               \
        if (!(cond)) {                                                                                 \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                       \
            std::abort();                                                                              \
        }                                                                                              \
    } while (0)

namespace {

using namespace sm8750thermal;
using namespace sm8750thermal::envelope;

constexpr uint32_t kPerfOpps[16] = {
    384000,  556800,  748800,  960000,  1152000, 1363200, 1555200, 1785600,
    1996800, 2227200, 2400000, 2745600, 2918400, 3072000, 3321600, 3532800,
};
constexpr uint32_t kPrimeOpps[16] = {
    1017600, 1209600, 1401600, 1689600, 1958400, 2246400, 2438400, 2649600,
    2745600, 2841600, 3072000, 3321600, 3532800, 3801600, 4089600, 4320000,
};

scmi::Domain makeDomain(const uint32_t (&table)[16])
{
    scmi::Domain d{};
    d.count = 16;
    d.canSet = true;
    for (unsigned i = 0; i < 16; ++i) {
        d.levels[i].khz = table[i];
        d.levels[i].key = i;
        d.levels[i].latencyUs = 30;
    }
    return d;
}

// What baldur_gpu_levels_khz returns for this board's bin 2, and with the top at 342 MHz (no ACD).
constexpr uint32_t kBin2[14] = {160000, 222000, 342000, 389000, 443000, 525000, 607000,
                                660000, 734000, 832000, 900000, 967000, 1050000, 1100000};
constexpr unsigned kBin2NoAcd = 3;

// Zones with this board's level counts: 16 CPU levels per cluster, 14 GPU levels.
Zones boardZones()
{
    Zones z;
    z.setMaxState(kCpu0, 15);
    z.setMaxState(kCpu1, 15);
    z.setMaxState(kGpu, 13);
    return z;
}

// Every passive zone of a CPU cluster at one temperature.
void sampleCluster(Zones &z, unsigned cluster, int milliC, uint64_t ms)
{
    for (unsigned s = 1; s <= baldur::tsens[cluster].passiveLast; ++s) z.sample(z.tsens[cluster][s], milliC, ms);
}

void testCpuFullSpeedBelowPassiveTrip()
{
    const scmi::Domain prime = makeDomain(kPrimeOpps);
    Zones z = boardZones();
    uint64_t ms = 0;
    // Ten minutes from 25 C up to 117.9 C, then ten at 100 C, sampled every 100 ms as the driver does.
    for (int t = 25000; t <= 117900; t += 10, ms += 100) sampleCluster(z, 1, t, ms);
    for (unsigned i = 0; i < 6000; ++i, ms += 100) sampleCluster(z, 1, 100000, ms);
    CHECK(z.cdev[kCpu1].state == 0 && z.cdev[kCpu0].state == 0);
    CHECK(prime.levels[cpuCeilingLevel(prime, z.cdev[kCpu1].state)].khz == 4320000u);
    CHECK(z.stage() == Stage::Nominal);
    CHECK(iopmThermalWarningLevel(z.stage()) == 0u);
    CHECK(cpuSpeedLimitPercent(prime.levels[15].khz, prime.levels[15].khz) == 100u);
}

void testCpuStepsAtPassiveTrip()
{
    Zones z = boardZones();
    Zone &zone = z.tsens[0][3];
    uint64_t ms = 0;
    for (; ms < 1000; ms += 100) z.sample(zone, 117000, ms);
    CHECK(z.cdev[kCpu0].state == 0);
    // Crossing 118 C is the sensor's threshold interrupt: one step at once.
    int t = 118000;
    CHECK(z.sample(zone, t, ms) && z.cdev[kCpu0].state == 1);
    // Still rising: a step at every 250 ms of passive polling (sampled by the 100 ms poll), none in between.
    const uint64_t start = ms;
    unsigned steps = 1;
    for (ms += 100; ms <= start + 2000; ms += 100) {
        t += 50;
        const bool evaluated = z.sample(zone, t, ms);
        if (evaluated) ++steps;
        CHECK(z.cdev[kCpu0].state == steps);
    }
    CHECK(steps == 1 + 8);   // 2 s of polling at 250 ms
    CHECK(z.cdev[kCpu1].state == 0 && z.cdev[kGpu].state == 0);
    CHECK(z.stage() == Stage::Fair);
    // A steady temperature above the trip holds the state.
    for (unsigned i = 0; i < 50; ++i, ms += 100) z.sample(zone, t, ms);
    CHECK(z.cdev[kCpu0].state == steps);
    // Cooling inside the hysteresis band (110-118 C): a step back up at every poll, never past the first state.
    unsigned prev = steps;
    for (t = 117000; t >= 110500; t -= 100, ms += 100) {
        z.sample(zone, t, ms);
        CHECK(z.cdev[kCpu0].state <= prev && prev - z.cdev[kCpu0].state <= 1 && z.cdev[kCpu0].state >= 1);
        prev = z.cdev[kCpu0].state;
    }
    CHECK(prev == 1);
    // Below 110 C and falling: the trip is left and the cluster runs at its fastest level.
    z.sample(zone, 109900, ms);
    CHECK(z.cdev[kCpu0].state == 0 && z.stage() == Stage::Nominal);
    // Within the band again, below the trip: nothing happens until 118 C.
    for (unsigned i = 0; i < 50; ++i, ms += 100) z.sample(zone, 115000 + int(i), ms);
    CHECK(z.cdev[kCpu0].state == 0);
}

void testCpuZonesShareTheCluster()
{
    Zones z = boardZones();
    uint64_t ms = 0;
    z.sample(z.tsens[1][1], 119000, ms);
    z.sample(z.tsens[1][2], 118000, ms);
    // Each zone steps from the cluster's current state (step_wise reads the cooling device's state).
    CHECK(z.cdev[kCpu1].state == 2);
    ms += 300;
    z.sample(z.tsens[1][1], 119500, ms);
    CHECK(z.cdev[kCpu1].state == 3);
    // One zone leaves its trip; the cluster keeps the deepest state another zone holds.
    z.sample(z.tsens[1][2], 109000, ms);
    CHECK(z.cdev[kCpu1].state == 3);
    // The slowest level with a passive trip still reached is the end of the hardware's steps.
    for (unsigned i = 0; i < 100; ++i) {
        ms += 300;
        z.sample(z.tsens[1][1], 120000 + int(i), ms);
    }
    CHECK(z.cdev[kCpu1].state == 15 && z.cdev[kCpu0].state == 0);
    const scmi::Domain prime = makeDomain(kPrimeOpps);
    CHECK(cpuCeilingLevel(prime, z.cdev[kCpu1].state) == 0u);
    CHECK(cpuSpeedLimitPercent(prime.levels[0].khz, prime.levels[15].khz) == 24u);
    CHECK(z.stage() == Stage::Serious);   // also the 120 C hot trip
}

void testGpuStepsAtPassiveTrip()
{
    Zones z = boardZones();
    Zone &zone = z.tsens[2][4];
    uint64_t ms = 0;
    for (; ms < 600000; ms += 100) z.sample(zone, 104900, ms);
    CHECK(z.cdev[kGpu].state == 0 && gpuCeilingKhz(kBin2, 14, 0) == 0);
    // At 105 C and rising: a level at every TSENS read (the stock 4 ms period is shorter than the read).
    int t = 105000;
    for (unsigned i = 1; i <= 5; ++i, ms += 100, t += 100) {
        z.sample(zone, t, ms);
        CHECK(z.cdev[kGpu].state == i);
    }
    CHECK(gpuCeilingKhz(kBin2, 14, 1) == 1050000u && gpuCeilingKhz(kBin2, 14, 5) == 734000u && gpuCeilingKhz(kBin2, 14, 13) == 160000u);
    CHECK(z.cdev[kCpu0].state == 0 && z.cdev[kCpu1].state == 0);
    // A sensor without a reading leaves the zone as it is.
    const unsigned held = z.cdev[kGpu].state;
    CHECK(held == 5);
    // Dropping inside the band (100-105 C): back up a level per read, not past the first.
    for (t = 104000; t >= 100500; t -= 500, ms += 100) z.sample(zone, t, ms);
    CHECK(z.cdev[kGpu].state == 1);
    z.sample(zone, 99900, ms);
    CHECK(z.cdev[kGpu].state == 0 && z.stage() == Stage::Nominal);
    // The GPU zones carry no hot trip; the CPU's 105 C does nothing.
    sampleCluster(z, 0, 110000, ms);
    CHECK(z.cdev[kCpu0].state == 0);
}

void testGpuLevels()
{
    CHECK(gpuCeilingKhz(kBin2, kBin2NoAcd, 1) == 222000u && gpuCeilingKhz(kBin2, kBin2NoAcd, 2) == 160000u);
    CHECK(gpuCeilingKhz(kBin2, kBin2NoAcd, 9) == 160000u && gpuCeilingKhz(kBin2, 0, 3) == 0);
    Zones z = boardZones();
    for (unsigned i = 0; i < 20; ++i) z.sample(z.tsens[2][1], 106000 + int(i), 100 * i);
    CHECK(z.cdev[kGpu].state == 13);
    z.setMaxState(kGpu, kBin2NoAcd - 1);
    CHECK(z.cdev[kGpu].state == 2);
}

void testXoTrips()
{
    Zones z = boardZones();
    uint64_t ms = 0;
    // The XO thermistor is read every second.
    for (; ms < 60000; ms += 1000) z.sample(z.xo, 87900, ms);
    CHECK(z.cdev[kCpu0].state == 0 && z.cdev[kGpu].state == 0);
    z.sample(z.xo, 88000, ms);
    // 88 C: both clusters a level down, the GPU to at least cooling state 5 (734 MHz on this bin).
    CHECK(z.cdev[kCpu0].state == 1 && z.cdev[kCpu1].state == 1 && z.cdev[kGpu].state == 5);
    CHECK(gpuCeilingKhz(kBin2, 14, z.cdev[kGpu].state) == 734000u);
    // Rising: the next step comes with the 5 s passive poll.
    int t = 88000;
    for (unsigned i = 0; i < 4; ++i) {
        ms += 1000;
        z.sample(z.xo, t += 100, ms);
        CHECK(z.cdev[kCpu0].state == 1);
    }
    ms += 1000;
    z.sample(z.xo, t += 100, ms);
    CHECK(z.cdev[kCpu0].state == 2 && z.cdev[kCpu1].state == 2 && z.cdev[kGpu].state == 6);
    // 90 C is a crossing: evaluated at once, both trips step from the same state.
    ms += 1000;
    z.sample(z.xo, 90000, ms);
    CHECK(z.cdev[kCpu0].state == 3 && z.cdev[kGpu].state == 7);
    CHECK(z.stage() == Stage::Fair);
    ms += 1000;
    z.sample(z.xo, 100000, ms);
    CHECK(z.stage() == Stage::Serious);
    // Below 80 C and falling: both trips are left (88 - 8, 90 - 10).
    ms += 1000;
    z.sample(z.xo, 80000, ms);
    CHECK(z.cdev[kCpu0].state >= 1);
    ms += 1000;
    z.sample(z.xo, 79900, ms);
    CHECK(z.cdev[kCpu0].state == 0 && z.cdev[kCpu1].state == 0 && z.cdev[kGpu].state == 0);
    CHECK(z.stage() == Stage::Nominal);
}

void testHotTripsReport()
{
    Zones z = boardZones();
    z.sample(z.tsens[3][2], 119900, 0);
    CHECK(z.stage() == Stage::Nominal);
    z.sample(z.tsens[3][2], 120000, 100);
    CHECK(z.stage() == Stage::Serious && z.cdev[kCpu0].state == 0);
    z.sample(z.tsens[3][2], 115100, 200);
    CHECK(z.stage() == Stage::Serious);
    z.sample(z.tsens[3][2], 114900, 300);
    CHECK(z.stage() == Stage::Nominal);

    CHECK(iopmThermalWarningLevel(Stage::Nominal) == 0u);
    CHECK(iopmThermalWarningLevel(Stage::Fair) == 5u && iopmThermalWarningLevel(Stage::Serious) == 5u);
    CHECK(iopmThermalWarningLevel(Stage::Critical) == 10u);
    // Warning (100) and Trap (110) start ThermalTrap's sleep and screen trap: never sent.
    for (Stage s : {Stage::Nominal, Stage::Fair, Stage::Serious, Stage::Critical})
        CHECK(iopmThermalWarningLevel(s) < 100u);
}

// Each branch of Linux's get_target_state (gov_step_wise.c), on a 16-level device.
void testStepWiseRules()
{
    Instance fresh, lowered;
    lowered.lower = 5;
    CHECK(stepWiseTarget(fresh, 0, 15, Trend::raising, true) == 1);
    CHECK(stepWiseTarget(fresh, 0, 15, Trend::stable, true) == 1);
    CHECK(stepWiseTarget(lowered, 0, 15, Trend::raising, true) == 5);
    CHECK(stepWiseTarget(fresh, 15, 15, Trend::raising, true) == 15);
    CHECK(stepWiseTarget(fresh, 3, 15, Trend::raising, false) == kNoTarget);
    Instance on;
    on.initialized = true;
    on.target = 4;
    CHECK(stepWiseTarget(on, 4, 15, Trend::raising, true) == 5);
    CHECK(stepWiseTarget(on, 15, 15, Trend::raising, true) == 15);
    CHECK(stepWiseTarget(on, 4, 15, Trend::dropping, true) == 3);
    CHECK(stepWiseTarget(on, 1, 15, Trend::dropping, true) == 1);
    CHECK(stepWiseTarget(on, 0, 15, Trend::dropping, true) == 1);
    CHECK(stepWiseTarget(on, 7, 15, Trend::stable, true) == 4);
    CHECK(stepWiseTarget(on, 4, 15, Trend::dropping, false) == kNoTarget);
    CHECK(stepWiseTarget(on, 4, 15, Trend::raising, false) == 4);
    CHECK(stepWiseTarget(on, 4, 15, Trend::stable, false) == 4);
    lowered.initialized = true;
    CHECK(stepWiseTarget(lowered, 6, 15, Trend::dropping, true) == 6);
    CHECK(stepWiseTarget(lowered, 9, 15, Trend::dropping, true) == 8);
    // A lower bound past the device's levels is its last level.
    CHECK(stepWiseTarget(lowered, 0, 2, Trend::raising, true) == 2);
    CHECK(stepWiseTarget(fresh, 0, 0, Trend::raising, true) == 0);
}

// The zones and their bindings, as the trees describe them.
void testZoneBindings()
{
    const Zones z;
    CHECK(z.tsens[0][0].hasHot && !z.tsens[0][0].passiveCount);        // aoss0
    CHECK(z.tsens[0][1].passiveCount == 1 && z.tsens[0][1].instances[0][0].cdev == kCpu0);
    CHECK(z.tsens[0][12].passiveCount == 1 && z.tsens[0][12].hasHot);
    CHECK(z.tsens[0][12].instances[0][1].cdev == kCdevs);
    CHECK(z.tsens[0][13].hasHot && !z.tsens[0][13].passiveCount);      // cpuss-0-0
    CHECK(z.tsens[1][1].passiveCount == 1 && z.tsens[1][1].instances[0][0].cdev == kCpu1);
    CHECK(z.tsens[1][4].passiveCount == 1 && z.tsens[1][5].passiveCount == 0);
    CHECK(z.tsens[0][1].passive[0].milliC == 118000 && z.tsens[0][1].passive[0].hystMilliC == 8000);
    CHECK(z.tsens[0][1].pollMs == 250 && z.tsens[1][4].pollMs == 250);
    CHECK(!z.tsens[2][1].hasHot && !z.tsens[2][8].hasHot);              // gpuss0, gpuss7
    CHECK(z.tsens[2][1].instances[0][0].cdev == kGpu && z.tsens[2][8].instances[0][0].cdev == kGpu);
    CHECK(z.tsens[2][1].passive[0].milliC == 105000 && z.tsens[2][1].passive[0].hystMilliC == 5000);
    CHECK(z.tsens[2][9].hasHot && !z.tsens[2][9].passiveCount);         // modem0
    CHECK(z.tsens[3][8].hasHot && !z.tsens[3][8].passiveCount);
    CHECK(z.tsens[0][1].hot.milliC == 120000 && z.tsens[0][1].hot.hystMilliC == 5000);
    CHECK(z.xo.passiveCount == 2 && z.xo.pollMs == 5000);
    CHECK(z.xo.instances[0][0].cdev == kCpu0 && z.xo.instances[0][1].cdev == kCpu1);
    CHECK(z.xo.instances[0][2].cdev == kGpu && z.xo.instances[0][2].lower == 5);
    CHECK(z.xo.instances[1][2].cdev == kCdevs);
    CHECK(z.xo.hasHot && z.xo.hot.milliC == 100000 && z.xo.hot.hystMilliC == 0);
}

// Cooling state n is the n-th level below the top (devfreq and cpufreq cooling).
void testCoolingStateLevels()
{
    const uint32_t bin[14] = {1100000, 1050000, 967000, 900000, 832000, 734000, 660000,
                              607000, 525000, 443000, 389000, 342000, 222000, 160000};
    CHECK(gpuCeilingKhz(kBin2, 14, 0) == 0);
    for (unsigned s = 1; s < 14; ++s) CHECK(gpuCeilingKhz(kBin2, 14, s) == bin[s]);
    CHECK(gpuCeilingKhz(kBin2, 14, 20) == 160000u);
    CHECK(gpuCeilingKhz(kBin2 + 1, 13, 0) == 0 && gpuCeilingKhz(kBin2 + 1, 13, 12) == 222000u);
    CHECK(gpuCeilingKhz(kBin2, 13, 1) == 967000u);

    const scmi::Domain perf = makeDomain(kPerfOpps);
    CHECK(cpuCeilingLevel(perf, 0) == 15u && cpuCeilingLevel(perf, 1) == 14u);
    CHECK(cpuCeilingLevel(perf, 15) == 0u && cpuCeilingLevel(perf, 40) == 0u);
    CHECK(cpuCeilingLevel(scmi::Domain{}, 3) == 0u);
    CHECK(cpuSpeedLimitPercent(3532800u, 3532800u) == 100u);
    CHECK(cpuSpeedLimitPercent(perf.levels[14].khz, perf.levels[15].khz) == 94u);
    CHECK(cpuSpeedLimitPercent(384000u, 3532800u) == 11u);
    CHECK(cpuSpeedLimitPercent(1u, 3532800u) == 1u && cpuSpeedLimitPercent(5u, 0u) == 100u);
}

// A zone that has not been read, or a sensor that stops reading, changes nothing.
void testMissingReadings()
{
    Zones z = boardZones();
    CHECK(z.stage() == Stage::Nominal && !z.tsens[0][1].seen);
    z.sample(z.tsens[0][1], 119000, 0);
    CHECK(z.cdev[kCpu0].state == 1);
    for (uint64_t ms = 100; ms < 10000; ms += 100) z.sample(z.tsens[0][2], 60000, ms);
    CHECK(z.cdev[kCpu0].state == 1 && z.tsens[0][1].passiveState[0].reached);
    z.sample(z.tsens[0][1], 119500, 10000);
    CHECK(z.cdev[kCpu0].state == 2);
}

void testGpuVoteFailures()
{
    GpuVote slot;
    bool online = false;
    unsigned checks = 0, votes = 0, requiredKhz = 0;
    auto vote = [&](unsigned) { ++votes; return online; };
    auto parkIfAbove = [&](unsigned required) {
        ++checks;
        requiredKhz = required;
    };
    slot.update(525000, 0, vote, parkIfAbove);
    CHECK(votes == 1 && !checks && !slot.acceptedKhz);
    slot.update(160000, 160000, vote, parkIfAbove);
    CHECK(votes == 2 && checks == 1 && requiredKhz == 160000 && !slot.acceptedKhz);
    online = true;  // GPU service starts after the emergency park found no live DCVS.
    slot.update(160000, 160000, vote, parkIfAbove);
    CHECK(slot.acceptedKhz == 160000 && votes == 3);
    online = false;
    slot.update(734000, 734000, vote, parkIfAbove);
    CHECK(checks == 2 && slot.acceptedKhz == 160000 && requiredKhz == 734000);
    slot.update(0, 0, vote, parkIfAbove);
    CHECK(slot.acceptedKhz == 160000);
    online = true;
    slot.update(0, 0, vote, parkIfAbove);
    slot.update(0, 0, vote, parkIfAbove);
    CHECK(votes == 6 && checks == 2 && !slot.acceptedKhz);
    online = false;
    slot.update(734000, 734000, vote, parkIfAbove);
    CHECK(checks == 3 && requiredKhz == 734000);
}

void testMultiThreadContinuityAndSubordinateInteractiveFloor()
{
    const scmi::Domain perf = makeDomain(kPerfOpps);
    const uint32_t maxKhz = perf.levels[15].khz;
    constexpr uint64_t kUs = 192ULL;

    governor::Tracker tr;
    tr.halfLife = 32000ULL * kUs;
    tr.base = 0;

    // 4 short pipeline threads (WindowServer, Metal encoder, IPC worker, driver workloop) rotating on CPU 0
    // every 400 us with zero idle time. Each individual thread only runs 25% of wall time (~0.25 PELT),
    // which previously dropped core.slot on every contextSwitch and starved CPU->GPU submission!
    governor::ThreadLoad pipeline[4]{};
    uint64_t now = 1000ULL * kUs;
    uint32_t curKhz = perf.levels[4].khz;   // start low (1.15 GHz)
    tr.contextSwitch(0, now, nullptr, &pipeline[0], curKhz, maxKhz);
    for (unsigned step = 1; step <= 400; ++step) {
        now += 400ULL * kUs;   // 400 us slice -> 160 ms total continuous 4-thread handoff
        governor::ThreadLoad *off = &pipeline[(step - 1) % 4];
        governor::ThreadLoad *on = &pipeline[step % 4];
        tr.contextSwitch(0, now, off, on, curKhz, maxKhz);
        const uint32_t req = tr.domainDemandKhz(1ULL << 0, now, curKhz, maxKhz);
        curKhz = perf.levels[scmi::slowestAtLeast(perf, req)].khz;
    }
    // Individual thread PELT is ~25%, yet per-CPU runqueue continuity drives the domain to 100% max OPP!
    CHECK(pipeline[0].util < (governor::kUtilOne * 40) / 100);
    CHECK(curKhz == maxKhz);

    // Interactive burst floor test on CPU 1: two short threads briefly hand off (total busy < 1.2 ms),
    // activating the ~1.69 GHz interactive floor even before PELT builds high utilization.
    governor::ThreadLoad uiA{}, uiB{};
    // Pre-age both threads so their individual PELT utilization is near zero (< 5%).
    uiA.stamp = 100ULL * kUs;
    uiA.util = governor::kUtilOne / 32;
    uiA.fiUtil = governor::kUtilOne / 32;
    uiB.stamp = 100ULL * kUs;
    uiB.util = governor::kUtilOne / 32;
    uiB.fiUtil = governor::kUtilOne / 32;

    uint64_t t1 = 500000ULL * kUs;
    const uint32_t lowCur = perf.levels[0].khz;   // 384 MHz
    tr.contextSwitch(1, t1, nullptr, &uiA, lowCur, maxKhz);
    t1 += 200ULL * kUs;
    tr.contextSwitch(1, t1, &uiA, &uiB, lowCur, maxKhz);
    t1 += 200ULL * kUs;
    tr.contextSwitch(1, t1, &uiB, &uiA, lowCur, maxKhz);

    CHECK(tr.coreInteractiveFloorKhz(1, t1) == governor::kInteractiveFloorKhz);
    const uint32_t boostedReq = tr.domainDemandKhz(1ULL << 1, t1, lowCur, maxKhz);
    CHECK(boostedReq >= governor::kInteractiveFloorKhz);

    // Thermal ceiling strictly dominates interactive floor!
    CHECK(tr.domainDemandKhz(1ULL << 1, t1, lowCur, maxKhz, 1152000u) == 1152000u);
    CHECK(tr.domainDemandKhz(1ULL << 1, t1, lowCur, maxKhz, 384000u) == 384000u);
    CHECK(governor::effectiveTargetKhz(960000u, 2400000u, governor::kInteractiveFloorKhz) == 960000u);
    CHECK(governor::effectiveTargetKhz(2400000u, 748800u, governor::kInteractiveFloorKhz) ==
          governor::kInteractiveFloorKhz);

    // Enter idle and let 300 ms pass: interactive floor decays to 0 and Perf drops back to 384 MHz minimum OPP!
    t1 += 100ULL * kUs;
    tr.contextSwitch(1, t1, &uiA, nullptr, lowCur, maxKhz);
    const uint64_t idleLater = t1 + 300000ULL * kUs;
    CHECK(tr.coreInteractiveFloorKhz(1, idleLater) == 0u);
    const uint32_t idleReq = tr.domainDemandKhz(1ULL << 1, idleLater, lowCur, maxKhz);
    CHECK(scmi::slowestAtLeast(perf, idleReq) == 0u);
    CHECK(perf.levels[scmi::slowestAtLeast(perf, idleReq)].khz == 384000u);
}

void testUninterruptedQuantumRise()
{
    const auto domain = makeDomain(kPerfOpps);
    governor::Tracker tracker;
    tracker.halfLife = 32000;
    governor::SchedutilDomain policy;
    policy.upRateLimitAbs = governor::rateLimitUs(domain);
    policy.downRateLimitAbs = governor::downRateLimitUs(domain);
    policy.maxLevel = domain.count - 1;
    uint32_t reg = domain.levels[0].key;
    scmi::FastChannel channel{&reg};

    // An established worker just below the existing 80% target resumes at the lowest OPP.
    constexpr uint64_t dispatch = 1000000;
    governor::ThreadLoad worker{dispatch, governor::kUtilOne * 25 / 32, governor::kUtilOne / 16, 0, 0};
    tracker.contextSwitch(0, dispatch, nullptr, &worker, kPerfOpps[0], kPerfOpps[15]);
    const auto target = [&](uint64_t now) {
        return scmi::slowestAtLeast(domain, tracker.domainDemandKhz(1, now, kPerfOpps[0], kPerfOpps[15]));
    };
    CHECK(target(dispatch) == 0u);
    CHECK(target(dispatch + 500) == 0u);  // A short wake does not cross an OPP.

    // XNU's normal AMP timeslice is 10 ms (sched_amp.c initial_quantum_size, sched_prim.c).
    const uint64_t quantum = dispatch + 10000;
    const unsigned requested = target(quantum);
    uint64_t now = quantum;
    const auto clock = [&] { return now; };
    const auto rise = [&](unsigned level) {
        return policy.commitFast(channel, domain, level, clock, governor::FastRequest::RiseOnly);
    };
    CHECK(requested == 1u);
    CHECK(rise(requested) == 1 && reg == domain.levels[1].key);
    CHECK(tracker.coreInteractiveFloorKhz(0, quantum) == 0u);
    now += policy.upRateLimitAbs - 1;
    CHECK(rise(2) < 0);

    // The preceding candidate is stale by the time this writer owns the shared domain.
    ++now;
    CHECK(policy.commitFast(channel, domain, 3, clock) == 3);
    now += policy.upRateLimitAbs;
    CHECK(rise(requested) < 0);
    policy.maxLevel = 2;
    CHECK(rise(4) < 0);

    // Asymmetric down rate limit: lowering blocks until downRateLimitAbs elapses, while Clamp is immediate.
    CHECK(policy.commitFast(channel, domain, 2, clock) < 0);
    now += policy.downRateLimitAbs - policy.upRateLimitAbs - 1;
    CHECK(policy.commitFast(channel, domain, 2, clock) < 0);
    ++now;
    CHECK(policy.commitFast(channel, domain, 2, clock) == 2 && reg == domain.levels[2].key);
    policy.maxLevel = 1;
    CHECK(policy.commitFast(channel, domain, 1, clock, governor::FastRequest::Clamp) == 1 && reg == domain.levels[1].key);
}

void testDelayedSecondDomainWrite()
{
    const auto dom = makeDomain(kPrimeOpps);
    governor::SchedutilDomain policy[2]{};
    for (auto &ds : policy) {
        ds.upRateLimitAbs = 100;
        ds.downRateLimitAbs = 100;
        ds.maxLevel = dom.count - 1;
    }
    uint32_t reg[2]{};
    const scmi::FastChannel fc0{&reg[0]}, fc1{&reg[1]};
    constexpr uint64_t pollSample = 1000;
    CHECK(policy[0].commitFast(fc0, dom, 1, [] { return pollSample; }) == 1);

    // Both domains share the load sample, but domain 0's telemetry delays domain 1.
    // Its write is issued at 1300 and completes at 1310, after the register changes.
    CHECK(policy[1].commitFast(fc1, dom, 2, [&] { return reg[1] == dom.levels[2].key ? 1310 : 1300; }) == 2);
    CHECK(policy[1].lastUpdate == 1310);
    uint64_t now = 1311;
    const auto clock = [&] { return now; };
    const auto rise = [&] { return policy[1].commitFast(fc1, dom, 3, clock, governor::FastRequest::RiseOnly); };
    CHECK(rise() < 0 && reg[1] == dom.levels[2].key);
    now = 1409;
    CHECK(rise() < 0 && policy[1].lastUpdate == 1310);
    ++now;
    CHECK(rise() == 3 && reg[1] == dom.levels[3].key && policy[1].lastUpdate == 1410);

    ++now;
    CHECK(policy[1].commitFast(fc1, dom, 1, clock, governor::FastRequest::SetUnknown) < 0);
    policy[1].maxLevel = 1;
    CHECK(policy[1].commitFast(fc1, dom, 1, clock, governor::FastRequest::Clamp) == 1);
    CHECK(reg[1] == dom.levels[1].key && policy[1].lastUpdate == now);
    now += 100;
    CHECK(policy[1].commitFast({}, dom, 0, clock) < 0 && policy[1].lastUpdate == 1411);
}

void testIdleReleaseAndPeriodicDaemonWakeDropsToMinOpp()
{
    const scmi::Domain perf = makeDomain(kPerfOpps);
    const uint32_t maxKhz = perf.levels[15].khz;
    const uint32_t minKhz = perf.levels[0].khz;
    constexpr uint64_t kUs = 192ULL;

    governor::Tracker tr;
    tr.halfLife = 32000ULL * kUs;
    tr.base = 0;

    // 1. Trigger 1.69 GHz interactive floor with continuous UI handoff, then enter idle immediately:
    //    coreInteractiveFloorKhz must drop to 0 on the thread->idle switch without waiting 16-300 ms.
    governor::ThreadLoad uiA{}, uiB{};
    uiA.stamp = 100ULL * kUs;
    uiA.util = governor::kUtilOne / 32;
    uiA.fiUtil = governor::kUtilOne / 32;
    uiB.stamp = 100ULL * kUs;
    uiB.util = governor::kUtilOne / 32;
    uiB.fiUtil = governor::kUtilOne / 32;

    uint64_t now = 100000ULL * kUs;
    tr.contextSwitch(0, now, nullptr, &uiA, minKhz, maxKhz);
    now += 200ULL * kUs;
    tr.contextSwitch(0, now, &uiA, &uiB, minKhz, maxKhz);
    now += 200ULL * kUs;
    tr.contextSwitch(0, now, &uiB, &uiA, minKhz, maxKhz);
    CHECK(tr.coreInteractiveFloorKhz(0, now) == governor::kInteractiveFloorKhz);

    now += 50ULL * kUs;
    tr.contextSwitch(0, now, &uiA, nullptr, governor::kInteractiveFloorKhz, maxKhz);
    CHECK(tr.coreInteractiveFloorKhz(0, now) == 0u);
    CHECK(scmi::slowestAtLeast(perf, tr.domainDemandKhz(0x3FULL, now, governor::kInteractiveFloorKhz, maxKhz)) == 0u);

    // 2. Periodic background daemon wakeups (2.5 ms idle, brief 150 us double-thread work, idle) across 6 cores
    //    must not latch the cluster at 1.69 GHz across sleep gaps.
    governor::ThreadLoad bgA{}, bgB{};
    bgA.stamp = now;
    bgA.util = governor::kUtilOne / 64;
    bgA.fiUtil = governor::kUtilOne / 64;
    bgB.stamp = now;
    bgB.util = governor::kUtilOne / 64;
    bgB.fiUtil = governor::kUtilOne / 64;

    uint64_t t = now + 5000ULL * kUs;
    for (unsigned round = 0; round < 12; ++round) {
        const unsigned cpu = round % 6u;
        tr.contextSwitch(cpu, t, nullptr, &bgA, minKhz, maxKhz);
        t += 150ULL * kUs;
        tr.contextSwitch(cpu, t, &bgA, &bgB, minKhz, maxKhz);
        t += 150ULL * kUs;
        tr.contextSwitch(cpu, t, &bgB, nullptr, minKhz, maxKhz);
        CHECK(tr.domainInteractiveFloorKhz(0x3FULL, t) == 0u);
        t += 3000ULL * kUs;
    }
}

#include "registered_callbacks.inc"

void testSm8850TsensTableAndDecoder()
{
    // Verified boards/baldur/live-fdt.dtb 7-controller / 55-sensor TSENS map.
    unsigned total = 0;
    for (unsigned c = 0; c < baldur::sm8850::kTsensCount; ++c) {
        const auto &spec = baldur::sm8850::tsens[c];
        CHECK(spec.tm == 0x0c229000u + 0x1000u * c);
        CHECK(spec.count > 0 && spec.count <= baldur::sm8850::kTsensMaxSensors);
        total += spec.count;
    }
    CHECK(total == baldur::sm8850::kTsensTotalSensors && total == 55u);
    CHECK(baldur::sm8850::tsens[0].cdev == 0 && baldur::sm8850::tsens[1].cdev == 0);
    CHECK(baldur::sm8850::tsens[2].cdev == 1 && baldur::sm8850::tsens[3].cdev == 1);
    CHECK(baldur::sm8850::tsens[5].cdev == 2 && baldur::sm8850::tsens[5].passiveLast == 10);
    CHECK(baldur::sm8850::kDdrCtrl == 5u && baldur::sm8850::kDdrSensor == 11u);

    // TSENS 3-read consensus decoder + dead all-zero rejection + sign extension.
    int32_t deci = 0;
    CHECK(resolveTsensReads(kTsensTrdyBit | 452u, 0u, 0u, deci) && deci == 452);
    CHECK(resolveTsensReads(0u, kTsensTrdyBit | 815u, 0u, deci) && deci == 815);
    CHECK(resolveTsensReads(0u, 0u, kTsensTrdyBit | 990u, deci) && deci == 990);
    CHECK(resolveTsensReads(512u, 512u, 0u, deci) && deci == 512);           // 2-of-3 consensus without TRDY
    CHECK(resolveTsensReads(100u, 512u, 512u, deci) && deci == 512);         // r1==r2 consensus
    CHECK(!resolveTsensReads(0u, 0u, 0u, deci) && deci == kTsensInvalidDeciC);  // dead all-zero MMIO rejected!
    CHECK(!resolveTsensReads(100u, 200u, 300u, deci));                       // no consensus
    const uint32_t neg15C = kTsensTrdyBit | (uint32_t(-150) & 0xfffu);
    CHECK(resolveTsensReads(neg15C, neg15C, neg15C, deci) && deci == -150);  // -15.0 C valid
    const uint32_t tooHot = kTsensTrdyBit | 1600u;
    CHECK(!resolveTsensReads(tooHot, tooHot, tooHot, deci));                 // >150.0 C rejected
}

void testSm8850ScmiSmallShmemAndFastChannelGuard()
{
    // Forbidden SM8850 PDP/CPUCP RX write range guard [0x17610000, 0x17630000).
    CHECK(scmi::isForbiddenFastChannelWriteAddr(0u, 4u));
    CHECK(scmi::isForbiddenFastChannelWriteAddr(0x19980118ULL, 0u));
    CHECK(scmi::isForbiddenFastChannelWriteAddr(0x17610000ULL, 4u));
    CHECK(scmi::isForbiddenFastChannelWriteAddr(0x17610118ULL, 4u));
    CHECK(scmi::isForbiddenFastChannelWriteAddr(0x1762fffcULL, 4u));
    CHECK(scmi::isForbiddenFastChannelWriteAddr(0x1760fffcULL, 8u));  // overlaps start
    CHECK(!scmi::isForbiddenFastChannelWriteAddr(0x17630000ULL, 4u));
    CHECK(!scmi::isForbiddenFastChannelWriteAddr(0x19980118ULL, 4u));
    CHECK(!scmi::isForbiddenFastChannelWriteAddr(0x1998011cULL, 4u));
    CHECK(!scmi::isForbiddenFastChannelWriteAddr(0x1a980118ULL, 4u));
    CHECK(!scmi::isForbiddenFastChannelWriteAddr(0x1a98011cULL, 4u));

    // Mock SM8850 0x80-byte PDP SCMI shmem serving 29 Prime OPPs (v4, 5 words/entry => 4 levels/batch).
    struct MockPdp {
        uint32_t shmem[scmi::sm8850::kShmemBytes / 4]{};
        uint64_t us = 0;
        unsigned rings = 0;
        bool msgAttrFails = true;
        enum : unsigned { kLevels = 29 };
        MockPdp() { shmem[scmi::kChanStatus / 4] = scmi::kStatusFree; }
        static uint32_t rd(void *p, uint32_t off)
        {
            CHECK(off + 4u <= scmi::sm8850::kShmemBytes);
            return static_cast<MockPdp *>(p)->shmem[off / 4];
        }
        static void wr(void *p, uint32_t off, uint32_t v)
        {
            CHECK(off + 4u <= scmi::sm8850::kShmemBytes);
            static_cast<MockPdp *>(p)->shmem[off / 4] = v;
        }
        static uint64_t now(void *p) { return static_cast<MockPdp *>(p)->us; }
        static void pause(void *p, uint32_t dt) { static_cast<MockPdp *>(p)->us += dt; }
        static void ring(void *p)
        {
            auto *m = static_cast<MockPdp *>(p);
            ++m->rings;
            const auto h = scmi::decodeHeader(m->shmem[scmi::kHeader / 4]);
            const uint32_t p0 = m->shmem[scmi::kPayload / 4];
            const uint32_t p1 = m->shmem[scmi::kPayload / 4 + 1];
            uint32_t *out = &m->shmem[scmi::kPayload / 4];
            unsigned words = 1;
            out[0] = 0;
            if (h.message == scmi::kDomainAttributes) {
                out[1] = scmi::kDomSetLevel | scmi::kDomLevelIndexing;  // note: omits kDomFastChannel!
                out[2] = 500u;                                          // rateLimitUs
                out[3] = 4396800u;                                      // sustainedKhz
                out[4] = 27u;                                           // sustainedLevel
                std::memcpy(&out[5], "prime-cluster\0\0\0", 16);
                words = 9;
            } else if (h.message == scmi::kDescribeLevels) {
                const unsigned start = p1;
                const unsigned batch = (start + 4u <= kLevels) ? 4u : (start < kLevels ? kLevels - start : 0u);
                const unsigned rem = (start + batch < kLevels) ? (kLevels - start - batch) : 0u;
                out[1] = batch | (rem << 16);
                for (unsigned i = 0; i < batch; ++i) {
                    const unsigned idx = start + i;
                    const uint32_t khz = 883200u + idx * 133000u;
                    uint32_t *e = &out[2 + i * 5];
                    e[0] = idx;
                    e[1] = 0;
                    e[2] = 30;
                    e[3] = (idx == kLevels - 1u) ? 4608000u : khz;
                    e[4] = idx;
                }
                words = 2u + batch * 5u;
            } else if (h.message == scmi::kMessageAttributes) {
                out[0] = m->msgAttrFails ? uint32_t(-1) : 0u;
                words = 1;
            } else if (h.message == scmi::kDescribeFastchannel) {
                CHECK(p0 == 1u && p1 == scmi::kLevelSet);
                out[1] = scmi::kFcDoorbell | (2u << 1);  // 4-byte doorbell
                out[2] = 500u;
                out[3] = 0x1a980118u;
                out[4] = 0u;
                out[5] = 4u;
                out[6] = 0x1a98011cu;
                out[7] = 0u;
                out[8] = 1u;
                out[9] = 0u;
                out[10] = 0u;
                out[11] = 0u;
                words = 12;
            }
            m->shmem[scmi::kLength / 4] = 4u + 4u * words;
            m->shmem[scmi::kChanStatus / 4] = scmi::kStatusFree;
        }
    } pdp;

    scmi::Channel ch;
    ch.shmemBytes = scmi::sm8850::kShmemBytes;
    CHECK(ch.maxPayloadWords() == 25u);
    ch.io = {&pdp, MockPdp::rd, MockPdp::wr, MockPdp::ring, MockPdp::now, MockPdp::pause};

    scmi::Domain dom{};
    CHECK(scmi::describeDomain(ch, 0x40000u, 1u, dom) == 0);
    CHECK(dom.count == 29u && dom.canSet && dom.indexing);
    CHECK(dom.levels[0].khz == 883200u && dom.levels[28].khz == 4608000u);
    CHECK(dom.levels[28].key == 28u && std::strcmp(dom.name, "prime-cluster") == 0);

    // Non-forced fastchannel fails when PROTOCOL_MESSAGE_ATTRIBUTES returns -1; forced SM8850 probe succeeds.
    scmi::FastChannelDesc fc{};
    CHECK(scmi::describeFastChannel(ch, 1u, scmi::kLevelSet, 4u, true, false, fc) == -1);
    CHECK(scmi::describeFastChannel(ch, 1u, scmi::kLevelSet, 4u, true, true, fc) == 0);
    CHECK(fc.valid && fc.chanAddr == 0x1a980118ULL && fc.hasDoorbell && fc.dbAddr == 0x1a98011cULL && fc.dbWidth == 4u);
    CHECK(!scmi::isForbiddenFastChannelWriteAddr(fc.chanAddr, fc.chanSize));
    CHECK(!scmi::isForbiddenFastChannelWriteAddr(fc.dbAddr, fc.dbWidth));
}

void testSm8850JunctionAndSkinEnvelope()
{
    // Construct realistic SM8850 28-OPP Perf (384..3628.8 MHz) and 29-OPP Prime (883.2..4608 MHz) domains.
    scmi::Domain perf{}, prime{};
    perf.count = 28;
    perf.canSet = true;
    for (unsigned i = 0; i < perf.count; ++i) {
        perf.levels[i].khz = (i == 27u) ? 3628800u : (384000u + i * 120000u);
        perf.levels[i].key = i;
    }
    prime.count = 29;
    prime.canSet = true;
    for (unsigned i = 0; i < prime.count; ++i) {
        prime.levels[i].khz = (i == 28u) ? 4608000u : (883200u + i * 128000u);
        prime.levels[i].key = i;
    }

    // Balanced (0): full speed below 90 C; performance (1): below 95 C; quiet (2): below 80 C. All reach OPP 0 at 105 C.
    CHECK(junctionBudgetPermille(899, 0) == 1000u);
    CHECK(junctionBudgetPermille(950, 0) == 850u);
    CHECK(junctionBudgetPermille(1000, 0) == 620u);
    CHECK(junctionBudgetPermille(1030, 0) == 400u);
    CHECK(junctionBudgetPermille(949, 1) == 1000u);
    CHECK(junctionBudgetPermille(980, 1) == 850u);
    CHECK(junctionBudgetPermille(799, 2) == 1000u);
    CHECK(junctionBudgetPermille(850, 2) == 850u);
    CHECK(junctionBudgetPermille(980, 2) == 400u);
    CHECK(junctionBudgetPermille(950, 99) == junctionBudgetPermille(950, 0));   // an unknown profile is Balanced
    for (unsigned profile = 0; profile < baldur::sm8850::kProfileCount; ++profile) {
        uint32_t last = 1000u;
        for (int32_t t = 0; t <= 1300; ++t) {   // never rises with temperature, always at the floor from 105 C
            const uint32_t now = junctionBudgetPermille(t, profile);
            CHECK(now <= last);
            CHECK(t < 1050 || now == 0u);
            last = now;
        }
        const auto &gears = baldur::sm8850::kSkinGears[profile];
        for (unsigned g = 0; g < baldur::sm8850::kSkinGearCount; ++g) {
            CHECK(gears[g].leaveMilliC < gears[g].enterMilliC && gears[g].enterMilliC <= 58000);
            CHECK(!g || (gears[g].enterMilliC > gears[g - 1].enterMilliC && gears[g].cpu0CapKhz <= gears[g - 1].cpu0CapKhz &&
                         gears[g].cpu1CapKhz <= gears[g - 1].cpu1CapKhz && gears[g].gpuCapKhz <= gears[g - 1].gpuCapKhz));
        }
    }

    // Anti-sawtooth JunctionCeiling: at most kDropSteps OPPs a sample below the third knee, at once from there up.
    JunctionCeiling jc{};
    jc.reset(prime);
    uint64_t ms = 1000;
    CHECK(jc.update(prime, 750, 0, ms) == 28u);   // 75.0 C -> full 4.608 GHz
    ms += 100;
    CHECK(jc.update(prime, 940, 0, ms) == 26u);   // one hot sample: two OPPs
    for (int i = 0; i < 20; ++i) jc.update(prime, 940, 0, ms += 100);
    const unsigned at94 = jc.level;               // held there: settles on the budget (88% at 94.0 C)
    CHECK(at94 < 26u && prime.levels[at94].khz <= 4608000u * 88u / 100u && prime.levels[at94 + 1].khz > 4608000u * 88u / 100u);
    ms += 1000;
    CHECK(jc.update(prime, 930, 0, ms) == at94);  // 1.0 C cooler: inside the 2.0 C hysteresis
    // Near the knee +1 OPP per 200 ms, from 10 C below it +2, from 20 C +4.
    CHECK(jc.update(prime, 850, 0, ms += 200) == at94 + 1u);
    CHECK(jc.update(prime, 850, 0, ms += 150) == at94 + 1u);
    CHECK(jc.update(prime, 800, 0, ms += 100) == at94 + 3u);
    CHECK(jc.update(prime, 400, 0, ms += 200) == (at94 + 7u > 28u ? 28u : at94 + 7u));
    // From the third knee the budget at once; at 105.0 C OPP 0, whatever the level was.
    jc.reset(prime);
    CHECK(prime.levels[jc.update(prime, 1000, 0, ms += 100)].khz <= 4608000u * 62u / 100u);
    jc.reset(prime);
    CHECK(jc.update(prime, 1050, 0, ms += 100) == 0u);
    // The device log's case (v0.2.4: 2438 MHz at 56 C): one 99.9 C sample, then a cool die. Full speed again within 200 ms.
    jc.reset(prime);
    jc.update(prime, 999, 0, ms += 100);
    unsigned back = 0;
    while (jc.level < 28u && back < 10000u) { jc.update(prime, 560, 0, ms += 100); back += 100; }
    CHECK(back <= 200u);
    // Worst case, from OPP 0 on a cool die: 28 OPPs in seven steps of 200 ms.
    jc.update(prime, 1050, 0, ms += 100);
    back = 0;
    while (jc.level < 28u && back < 10000u) { jc.update(prime, 560, 0, ms += 100); back += 100; }
    CHECK(back <= 1400u);

    // SkinGearTracker, quiet profile: 43/45/47/49 C entry, 41/43/45/47 C release.
    SkinGearTracker skin{};
    CHECK(skin.update(42900, 2) == 0u && skin.cpuCapKhz(0) == 0u && skin.gpuCapKhz() == 0u);
    CHECK(skin.update(43000, 2) == 1u && skin.cpuCapKhz(0) == 1996800u && skin.cpuCapKhz(1) == 2880000u &&
          skin.gpuCapKhz() == 902000u);
    CHECK(skin.update(41500, 2) == 1u);   // hysteresis holds gear 1 until < 41 C
    CHECK(skin.update(40900, 2) == 0u);
    CHECK(skin.update(49500, 2) == 4u && skin.cpuCapKhz(0) == 384000u && skin.cpuCapKhz(1) == 883200u &&
          skin.gpuCapKhz() == 222000u);
    CHECK(skin.update(46900, 2) == 3u);
    CHECK(skin.update(40000, 2) == 0u);

    // Balanced and performance: a mild first gear, Android's caps later; a profile change starts from its own table.
    CHECK(skin.update(47000, 2) == 3u);
    CHECK(skin.update(47000, 0) == 0u);
    CHECK(skin.update(48000, 0) == 1u && skin.cpuCapKhz(0) == 2899200u && skin.cpuCapKhz(1) == 3763200u);
    CHECK(skin.update(48000, 1) == 0u);
    CHECK(skin.update(58000, 1) == 4u && skin.cpuCapKhz(0) == 384000u);

    // Verified-TSENS safety guard: !tsensHealthy strictly clamps ceiling <= boot OPP (or 0 if unknown).
    bool skinLim = false;
    CHECK(sm8850EffectiveCeiling(prime, 8, false, 28u, 0u, skinLim) == 8u && !skinLim);
    CHECK(sm8850EffectiveCeiling(prime, -1, false, 28u, 0u, skinLim) == 0u);
    CHECK(sm8850EffectiveCeiling(prime, 8, true, 28u, 0u, skinLim) == 28u && !skinLim);
    const unsigned skinCapped = sm8850EffectiveCeiling(prime, 8, true, 28u, 2880000u, skinLim);
    CHECK(skinLim && prime.levels[skinCapped].khz <= 2880000u);

    // CriticalTracker: 118.0 C x 3 consecutive polls OR 122.0 C immediate.
    CriticalTracker crit{};
    CHECK(!crit.step(1179));
    CHECK(!crit.step(1180));
    CHECK(!crit.step(1185));
    CHECK(!crit.step(1170));   // drop resets streak
    CHECK(!crit.step(1180));
    CHECK(!crit.step(1180));
    CHECK(crit.step(1180));    // 3rd consecutive >= 118.0 C latches!
    CHECK(crit.step(400));     // stays latched

    CriticalTracker imm{};
    CHECK(!imm.step(1219));
    CHECK(imm.step(1220));     // >= 122.0 C latches immediately
}

}  // namespace

int main()
{
    testCpuFullSpeedBelowPassiveTrip();
    testCpuStepsAtPassiveTrip();
    testCpuZonesShareTheCluster();
    testGpuStepsAtPassiveTrip();
    testGpuLevels();
    testXoTrips();
    testHotTripsReport();
    testStepWiseRules();
    testZoneBindings();
    testCoolingStateLevels();
    testMissingReadings();
    testGpuVoteFailures();
    testMultiThreadContinuityAndSubordinateInteractiveFloor();
    testUninterruptedQuantumRise();
    registered_callbacks::testRegisteredQuantum();
    registered_callbacks::testUnregister(false);
    registered_callbacks::testUnregister(true);
    registered_callbacks::testUnregister(true, true);   // Secondary CPU with IPIs disabled
    registered_callbacks::testOldDispatchAfterRestart();
    registered_callbacks::testInputBoost();
    registered_callbacks::testBaldurBootArgGating();
    testDelayedSecondDomainWrite();
    testIdleReleaseAndPeriodicDaemonWakeDropsToMinOpp();
    testSm8850TsensTableAndDecoder();
    testSm8850ScmiSmallShmemAndFastChannelGuard();
    testSm8850JunctionAndSkinEnvelope();
    return 0;
}
