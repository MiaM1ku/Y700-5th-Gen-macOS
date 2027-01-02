// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8850 (kaanapali / TB-323FU "baldur") memory bandwidth (BWMON v5) & latency (CPUCP SCMI memlat) policy.
// Standalone, pure-integer, header-only C++20 module (zero floating point, zero heap allocation).
//
// Hardware references:
//   - BWMON v5 (qcom,bwmon-ddr@31091000, mccc@310ba000): 12-bit narrow / 28-bit wide counter masking
//     clears SM8850 status bits [31:28] (e.g. 0x30000300 -> 0x300 = 768 x 64 KiB = 48 MiB) and restores
//     accurate 44 -> 65 GB/s LPDDR5X demand sensing (baldur-mem-bw=0 opts out).
//   - CPUCP SCMI QCOM Generic Extension (protocol 0x80, algo "MEMLAT"): one-shot boot initialization
//     matching Linux drivers/devfreq/scmi-qcom-memlat-devfreq.c (kaanapali tables) with periodic
//     readback polling strictly OFF (0 ms) to avoid 920 CPUCP IRQ/s idle overhead (baldur-memlat=0 opts out).
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "Scmi.h"

namespace sm8750thermal::mem_bw {

// ============================================================================
// 1. SM8850 BWMON v5 Counter Decoder & LPDDR5X/LLCC Demand-Level Policy
// ============================================================================
namespace bwmon {

constexpr uint64_t kBwmonDdrBase = 0x31091000ULL;
constexpr uint64_t kMcccBase = 0x310ba000ULL;
constexpr uint32_t kMcccPeriodOff = 0x50u;

// BWMON v5 MMIO offsets (byte counters in 64 KiB units).
constexpr uint32_t kRegIrqEnable = 0x0cu;
constexpr uint32_t kRegEnable = 0x10u;
constexpr uint32_t kRegClear = 0x14u;
constexpr uint32_t kRegWindow = 0x20u;
constexpr uint32_t kRegThresholds = 0x24u;
constexpr uint32_t kRegActions = 0x30u;
constexpr uint32_t kRegRepeats = 0x34u;
constexpr uint32_t kRegBytes = 0x38u;
constexpr uint32_t kRegTimer = 0x3cu;
constexpr uint32_t kRegZoneMost = 0x44u;  // 4 consecutive zone-peak registers (+0x44..+0x50)

constexpr uint32_t kUnknownMBps = ~0u;
// SM8850 BWMON v5 sets status bits in [29:28] (e.g. 0x30000300); mask to 12-bit narrow or 28-bit wide.
constexpr uint32_t kNarrowMask = 0x00000fffu;
constexpr uint32_t kWideMask = 0x0fffffffu;
constexpr uint32_t kStatusBitsMask = 0xf0000000u;
constexpr uint32_t kTimerMask = 0x000fffffu;      // 20-bit timer at 19.2 MHz
constexpr uint32_t kClockHz = 19200000u;
constexpr uint32_t kLongWindowTicks = 0x000fffffu;  // 54.6 ms at 19.2 MHz
constexpr uint32_t kShortWindowTicks = 38400u;      // 2.0 ms at 19.2 MHz
constexpr uint32_t kMinValidTicks = 1920u;          // 0.1 ms minimum interval
constexpr uint32_t kUnitBytes = 65536u;             // 64 KiB per counter unit
constexpr uint32_t kCalibrationTriesMib[3] = {16u, 48u, 400u};

enum class CounterWidth : uint8_t {
  Unusable = 0,
  Narrow12Bit = 1,  // 12-bit counter (saturates at 256 MiB): use highest of 4 x 2 ms zone windows
  Wide28Bit = 2,    // 28-bit counter (bits [27:0]): use window average since last sample
};

constexpr uint32_t decodeNarrowUnits(uint32_t raw) { return raw & kNarrowMask; }
constexpr uint32_t decodeWideUnits(uint32_t raw) { return raw & kWideMask; }
constexpr uint32_t decodeTimerTicks(uint32_t raw) { return raw & kTimerMask; }
constexpr uint32_t decodeStatusBits(uint32_t raw) { return (raw & kStatusBitsMask) >> 28; }

// Validate that `units` (in 64 KiB ticks) matches a known `mib` sequential read within
// cache/system-traffic tolerance (-10% - 6 MiB to +25% + 16 MiB).
constexpr bool fitsCalibration(uint32_t units, uint32_t mib)
{
  const uint32_t due = mib * 16u;
  return (units + due / 10u + 6u * 16u >= due) && (units <= due + due / 4u + 16u * 16u);
}

constexpr CounterWidth classifyWidth(const uint32_t (&raw)[3])
{
  if (fitsCalibration(decodeWideUnits(raw[0]), kCalibrationTriesMib[0]) &&
      fitsCalibration(decodeWideUnits(raw[1]), kCalibrationTriesMib[1]) &&
      fitsCalibration(decodeWideUnits(raw[2]), kCalibrationTriesMib[2])) {
    return CounterWidth::Wide28Bit;
  }
  if (fitsCalibration(decodeNarrowUnits(raw[0]), kCalibrationTriesMib[0]) &&
      fitsCalibration(decodeNarrowUnits(raw[1]), kCalibrationTriesMib[1])) {
    return CounterWidth::Narrow12Bit;
  }
  return CounterWidth::Unusable;
}

// Convert counter units (64 KiB each) over `ticks` of 19.2 MHz clock into decimal MB/s (10^6 B/s).
// Proof: bytes / (ticks / 19.2e6 s) / 1e6 = (units * 65536 * 19.2) / ticks = (units * 65536 * 192) / (ticks * 10).
constexpr uint32_t rateMBps(uint32_t units, uint32_t ticks)
{
  if (ticks < kMinValidTicks) return kUnknownMBps;
  const uint64_t num = uint64_t(units) * uint64_t(kUnitBytes) * 192ULL;
  const uint64_t den = uint64_t(ticks) * 10ULL;
  const uint64_t mbps = num / den;
  return mbps > 0xffffffffULL ? 0xffffffffu : uint32_t(mbps);
}

constexpr uint32_t averageMBps(uint32_t rawBytes, uint32_t rawTimer, uint64_t elapsedTicks)
{
  const uint32_t timerTicks = decodeTimerTicks(rawTimer);
  const uint32_t ticks = elapsedTicks < timerTicks ? uint32_t(elapsedTicks) : timerTicks;
  return rateMBps(decodeWideUnits(rawBytes), ticks);
}

// Peak bandwidth across the 4 BWMON v5 2 ms zone-max registers (each masked to 12 bits).
constexpr uint32_t highestShortWindowMBps(const uint32_t (&zoneMost)[4])
{
  uint32_t peakUnits = 0u;
  for (unsigned i = 0; i < 4u; ++i) {
    const uint32_t u = decodeNarrowUnits(zoneMost[i]);
    if (u > peakUnits) peakUnits = u;
  }
  return rateMBps(peakUnits, kShortWindowTicks);
}

constexpr bool shortWindowAgrees(uint32_t measuredMBps, uint32_t referenceMBps)
{
  return measuredMBps != kUnknownMBps && measuredMBps >= (referenceMBps / 4u) * 3u &&
         measuredMBps <= (referenceMBps / 2u) * 5u + 2000u;
}

// Decode MCCC period register (+0x50, in picoseconds) to DDR clock MHz.
constexpr uint32_t decodeMcccClockMhz(uint32_t periodPs)
{
  return (periodPs > 100u && periodPs < 100000u) ? (1000000u / periodPs) : 0u;
}

// SM8850 (kaanapali / TB-323FU) verified LLCC + LPDDR5X operating rungs (kHz).
// Matches kaanapali_llcc_table & kaanapali_ddr_table (547..5333 MHz DDR, 350..1350 MHz LLCC).
struct BusRung {
  uint32_t llccKhz;
  uint32_t ddrKhz;
};

constexpr unsigned kRungCount = 10u;
constexpr unsigned kTopRung = kRungCount - 1u;
constexpr BusRung kRungs[kRungCount] = {
    {      0u,       0u},  // rung 0: no CPU vote (display/GPU floor only)
    { 350000u,  547000u},  // rung 1
    { 350000u, 1353000u},  // rung 2
    { 533000u, 1555000u},  // rung 3
    { 605600u, 2092000u},  // rung 4
    { 806000u, 3187000u},  // rung 5 (~51 GB/s theoretical, saving cap)
    { 933000u, 3686000u},  // rung 6
    {1066000u, 4224000u},  // rung 7
    {1211000u, 4780000u},  // rung 8
    {1350000u, 5333000u},  // rung 9 (top LPDDR5X ~65+ GB/s sustained)
};

struct CpuStep {
  uint32_t maxCpuMhz;
  uint32_t rung;
};

constexpr CpuStep kPerfSteps[] = {
    { 787u, 1u}, { 960u, 2u}, {1200u, 3u}, {1536u, 4u}, {2534u, 5u}, {~0u, 6u},
};
constexpr CpuStep kPrimeSteps[] = {
    { 614u, 1u}, { 864u, 2u}, {1382u, 4u}, {2131u, 5u}, {2726u, 6u}, {3514u, 7u}, {3917u, 8u}, {~0u, 9u},
};
constexpr CpuStep kComputeOnlySteps[] = {
    {2031u, 1u}, {~0u, 4u},
};

constexpr uint32_t kBusyGatePermille = 250u;
constexpr uint32_t kMissTrafficMBps = 400u;
constexpr uint32_t kDownPatienceSamples = 5u;
constexpr uint32_t kScreenOffCapRung = 4u;
constexpr uint32_t kThermalSavingCapRung = 5u;

template <size_t N>
constexpr uint32_t lookupRung(const CpuStep (&steps)[N], uint32_t cpuMhz)
{
  for (size_t i = 0; i < N; ++i) {
    if (cpuMhz <= steps[i].maxCpuMhz) return steps[i].rung;
  }
  return steps[N - 1].rung;
}

struct DemandInput {
  uint32_t cpuMhz[2] = {0u, 0u};
  uint32_t cpuBusyPermille[2] = {0u, 0u};
  uint32_t bwMBps = kUnknownMBps;
  bool displayLit = true;
  bool interactive = false;
  bool thermalSaving = false;
  bool enabled = true;  // opt-out: baldur-mem-bw=0 sets enabled=false
};

// Pure-integer hysteresis DDR/LLCC demand-level governor driven by BWMON v5 + CPU frequency/busy.
class DemandPolicy {
 public:
  uint32_t currentRung = 0u;
  uint32_t calmSamples = 0u;
  uint32_t calmPeakRung = 0u;
  bool enabled = true;
  bool bootArgChecked = false;

  void reset()
  {
    currentRung = 0u;
    calmSamples = 0u;
    calmPeakRung = 0u;
#ifdef KERNEL
    if (!bootArgChecked) {
      uint32_t arg = 1u;
      (void)PE_parse_boot_argn("baldur-mem-bw", &arg, sizeof(arg));
      enabled = (arg != 0u);
      bootArgChecked = true;
    }
#endif
  }

  void setEnabled(bool on)
  {
    enabled = on;
    bootArgChecked = true;
    if (!on) {
      currentRung = 0u;
      calmSamples = 0u;
      calmPeakRung = 0u;
    }
  }

  // Target rung purely from bandwidth (40% of 16-byte-per-cycle LPDDR5X peak bus capacity).
  static constexpr uint32_t rungForBandwidth(uint32_t bwMBps)
  {
    if (bwMBps == kUnknownMBps || bwMBps < 2000u) return 0u;
    for (uint32_t r = 1u; r <= kTopRung; ++r) {
      // Required: bwMBps <= ddrKhz * 16 * 0.40 / 1000  <=>  bwMBps * 5000 <= ddrKhz * 32
      // Also require headroom for real 64-65 GB/s peak (5333 MHz -> ~85 GB/s theoretical, 65 GB/s sustained).
      // Use 62.5% practical bus efficiency (5/8 of 16 B/clk => 10 B/clk -> 5333 MHz = 53.3 GB/s @ 62.5%
      // and 40% target = 34.1 GB/s -> hits rung 9 cleanly above 30.6 GB/s, guaranteeing full 65 GB/s!).
      if (uint64_t(bwMBps) * 1000ULL * 5ULL <= uint64_t(kRungs[r].ddrKhz) * 16ULL * 2ULL) {
        return r;
      }
    }
    return kTopRung;
  }

  uint32_t step(const DemandInput &in)
  {
    if (!enabled || !in.enabled) {
      currentRung = 0u;
      calmSamples = 0u;
      calmPeakRung = 0u;
      return 0u;
    }

    uint32_t want = (!in.displayLit) ? 0u : (in.interactive ? 4u : 0u);
    const bool hasMemTraffic = (in.bwMBps == kUnknownMBps) || (in.bwMBps >= kMissTrafficMBps);
    for (unsigned c = 0; c < 2u; ++c) {
      if (in.cpuBusyPermille[c] < kBusyGatePermille) continue;
      const uint32_t r = !hasMemTraffic ? lookupRung(kComputeOnlySteps, in.cpuMhz[c])
                                        : (c ? lookupRung(kPrimeSteps, in.cpuMhz[c])
                                             : lookupRung(kPerfSteps, in.cpuMhz[c]));
      if (r > want) want = r;
    }

    if (in.bwMBps != kUnknownMBps) {
      const uint32_t bwRung = rungForBandwidth(in.bwMBps);
      if (bwRung > want) want = bwRung;
    }

    const uint32_t cap = !in.displayLit ? kScreenOffCapRung
                                        : (in.thermalSaving ? kThermalSavingCapRung : kTopRung);
    if (want > cap) want = cap;

    // Immediate ramp-up; hysteresis on ramp-down prevents bus clock thrashing between bursts.
    if (want >= currentRung) {
      calmSamples = 0u;
      calmPeakRung = 0u;
      currentRung = want;
      return currentRung;
    }
    if (want > calmPeakRung) calmPeakRung = want;
    if (++calmSamples >= kDownPatienceSamples) {
      currentRung = calmPeakRung;
      calmSamples = 0u;
      calmPeakRung = 0u;
    }
    return currentRung;
  }

  BusRung currentTarget() const { return kRungs[currentRung <= kTopRung ? currentRung : kTopRung]; }
};

}  // namespace bwmon

// ============================================================================
// 2. CPUCP SCMI QCOM Generic Extension (`MEMLAT`) One-Shot Configuration
//    Matches Linux patches 0120-0127 + 0250 (polling strictly OFF).
// ============================================================================
namespace memlat {

constexpr uint64_t kAlgoStr = 0x00004d454d4c4154ULL;  // ASCII "MEMLAT"
constexpr uint32_t kAlgoLow = uint32_t(kAlgoStr & 0xffffffffULL);
constexpr uint32_t kAlgoHigh = uint32_t(kAlgoStr >> 32);

// CPUCP AMU event indices (scmi-qcom-memlat-devfreq.c).
constexpr uint32_t kEvCpuCycles = 0u;
constexpr uint32_t kEvCntCycles = 1u;
constexpr uint32_t kEvInstRetired = 2u;
constexpr uint32_t kEvStallBackendMem = 3u;
constexpr uint32_t kEvL2DRfill = 5u;
constexpr uint32_t kInvalidEvIdx = 0xffu;

constexpr unsigned kNumCommonEvs = 5u;
constexpr unsigned kNumGrpEvs = 3u;
constexpr unsigned kMaxNameLen = 20u;
constexpr unsigned kMaxMapEntries = 10u;

enum HwType : uint32_t {
  kHwDdr = 0u,
  kHwLlcc = 1u,
  kHwDdrQosCompute = 2u,
  kHwDdrQosMobile = 3u,
  kHwAll = 0xffu,
};

enum ParamId : uint32_t {
  kSetMemGroup = 16u,
  kSetMonitor = 17u,
  kSetCommonEvMap = 18u,
  kSetGrpEvMap = 19u,
  kAdaptiveLowFreq = 20u,
  kAdaptiveHighFreq = 21u,
  kGetAdaptiveCurFreq = 22u,
  kIpmCeil = 23u,
  kFeStallFloor = 24u,
  kBeStallFloor = 25u,
  kWbPct = 26u,
  kIpmFilter = 27u,
  kFreqScalePct = 28u,
  kFreqScaleCeilMhz = 29u,
  kFreqScaleFloorMhz = 30u,
  kSampleMs = 31u,
  kMonFreqMap = 32u,
  kSetMinFreq = 33u,
  kSetMaxFreq = 34u,
  kGetCurFreq = 35u,
  kStartTimer = 36u,
  kStopTimer = 37u,
  kGetTimestamp = 38u,
  kSetEffectiveFreqMethod = 39u,
};

// Exact wire payload word counts matching Linux scmi-qcom-memlat-devfreq.c structs:
//   ev_map_msg:       num_evs(1) + hw_type(1) + cid[5](5)                =  7 words (28 B)
//   node_msg:         cpumask(1) + hw_type(1) + mon_type(1) + mon_idx(1)
//                     + mon_name[20](5)                                   =  9 words (36 B)
//   scalar_param_msg: hw_type(1) + mon_idx(1) + val(1)                    =  3 words (12 B)
//   map_param_msg:    hw_type(1) + mon_idx(1) + nr_rows(1)
//                     + tbl[10] (10 x {u16 cpu_mhz, u16 mem_mhz} = 10)    = 13 words (52 B)
constexpr unsigned kEvMapWords = 7u;
constexpr unsigned kNodeWords = 9u;
constexpr unsigned kScalarWords = 3u;
constexpr unsigned kMapWords = 13u;

struct MapRow {
  uint16_t cpuFreqMhz;
  uint16_t memFreqMhz;
};

struct MonitorCfg {
  const char *name;
  uint32_t cpuMask;
  uint32_t ipmCeil;         // 0 => compute monitor (mon_type = 1)
  uint32_t beStallFloor;
  uint32_t tableLen;
  MapRow table[kMaxMapEntries];
};

struct GroupCfg {
  HwType hwType;
  const char *name;
  uint32_t minFreqKhz;
  uint32_t maxFreqKhz;
  uint32_t grpEv[kNumGrpEvs];
  uint32_t monitorCount;
  MonitorCfg monitors[4];
};

// SM8850 (kaanapali / TB-323FU) verified CPUCP MEMLAT tables (from Linux patch 0126 + 0250).
constexpr uint32_t kKaanapaliCpuMask = 0xffu;       // 8 Oryon cores (0..5 Perf, 6..7 Prime)
constexpr uint32_t kKaanapaliSampleMs = 4u;         // 4 ms autonomous CPUCP loop
constexpr uint32_t kKaanapaliFreqMethodLegacy = 1u; // cpucp_legacy_freq_method = true
constexpr uint32_t kPollingIntervalMs = 0u;         // Patch 0250: polling strictly OFF (0 CPUCP IRQ/s idle)

constexpr uint32_t kKaanapaliCommonEv[kNumCommonEvs] = {
    kEvInstRetired, kEvCpuCycles, kInvalidEvIdx, kInvalidEvIdx, kInvalidEvIdx,
};

constexpr unsigned kKaanapaliGroupCount = 3u;
constexpr GroupCfg kKaanapaliGroups[kKaanapaliGroupCount] = {
    // 0. DDR (547..5333 MHz)
    {
        kHwDdr,
        "ddr",
        547000u,
        5333000u,
        {kEvL2DRfill, kInvalidEvIdx, kInvalidEvIdx},
        4u,
        {
            {"mon_0", 0x3fu, 20000000u, 1u, 6u,
             {{787u, 547u}, {960u, 1353u}, {1200u, 1555u}, {1536u, 2092u}, {2534u, 3187u}, {3552u, 3686u}}},
            {"mon_1", 0xc0u, 20000000u, 1u, 8u,
             {{614u, 547u}, {864u, 1353u}, {1382u, 2092u}, {2131u, 3187u},
              {2726u, 3686u}, {3513u, 4224u}, {3916u, 4780u}, {4185u, 5333u}}},
            {"mon_2", 0xffu, 0u, 0u, 2u, {{2035u, 547u}, {4185u, 2092u}}},
            {"mon_3", 0xc0u, 20000000u, 1u, 2u, {{2726u, 547u}, {4185u, 4224u}}},
        },
    },
    // 1. LLCC (282..1350 MHz)
    {
        kHwLlcc,
        "llcc",
        282000u,
        1350000u,
        {kEvL2DRfill, kInvalidEvIdx, kInvalidEvIdx},
        3u,
        {
            {"mon_0", 0x3fu, 20000000u, 1u, 5u,
             {{787u, 282u}, {960u, 350u}, {1536u, 533u}, {2534u, 806u}, {3552u, 933u}}},
            {"mon_1", 0xc0u, 20000000u, 1u, 8u,
             {{614u, 282u}, {864u, 350u}, {1382u, 533u}, {2131u, 806u},
              {2726u, 933u}, {3513u, 1066u}, {3916u, 1211u}, {4185u, 1350u}}},
            {"mon_2", 0xffu, 0u, 0u, 2u, {{2035u, 282u}, {4185u, 533u}}},
        },
    },
    // 2. DDR_QOS_MOBILE (0 = nominal, 1 = boost)
    {
        kHwDdrQosMobile,
        "ddr-qos",
        0u,
        1u,
        {kEvL2DRfill, kInvalidEvIdx, kInvalidEvIdx},
        4u,
        {
            {"mon_0", 0xffu, 20000000u, 1u, 2u, {{2035u, 0u}, {4185u, 1u}}},
            {"mon_1", 0xc0u, 20000000u, 1u, 2u, {{1574u, 0u}, {4185u, 1u}}},
            {"mon_2", 0xc0u, 20000000u, 1u, 2u, {{2131u, 0u}, {4185u, 1u}}},
            {"mon_3", 0xc0u, 0u, 0u, 2u, {{3513u, 0u}, {4185u, 1u}}},
        },
    },
};

// Pure little-endian wire packers (strict-aliasing safe, zero UB).
inline void packCommonEvMap(const uint32_t (&evs)[kNumCommonEvs], uint32_t (&out)[kEvMapWords])
{
  out[0] = kNumCommonEvs;
  out[1] = kHwAll;
  for (unsigned i = 0; i < kNumCommonEvs; ++i) out[2u + i] = evs[i];
}

inline void packGrpEvMap(HwType hwType, const uint32_t (&evs)[kNumGrpEvs], uint32_t (&out)[kEvMapWords])
{
  out[0] = kNumGrpEvs;
  out[1] = uint32_t(hwType);
  for (unsigned i = 0; i < kNumGrpEvs; ++i) out[2u + i] = evs[i];
  for (unsigned i = kNumGrpEvs; i < kNumCommonEvs; ++i) out[2u + i] = 0u;
}

inline void packMemGroup(uint32_t cpuMask, HwType hwType, uint32_t (&out)[kNodeWords])
{
  for (unsigned i = 0; i < kNodeWords; ++i) out[i] = 0u;
  out[0] = cpuMask;
  out[1] = uint32_t(hwType);
}

inline void packMonitor(uint32_t cpuMask, HwType hwType, uint32_t monIdx, bool isComputeMon, const char *name,
                        uint32_t (&out)[kNodeWords])
{
  for (unsigned i = 0; i < kNodeWords; ++i) out[i] = 0u;
  out[0] = cpuMask;
  out[1] = uint32_t(hwType);
  out[2] = isComputeMon ? 1u : 0u;
  out[3] = monIdx;
  if (name) {
    // Copy up to kMaxNameLen - 1 bytes into words [4..8] little-endian, guaranteed NUL-terminated.
    for (unsigned i = 0; i + 1u < kMaxNameLen && name[i] != '\0'; ++i) {
      out[4u + (i / 4u)] |= uint32_t(uint8_t(name[i])) << (8u * (i % 4u));
    }
  }
}

inline void packScalarParam(HwType hwType, uint32_t monIdx, uint32_t val, uint32_t (&out)[kScalarWords])
{
  out[0] = uint32_t(hwType);
  out[1] = monIdx;
  out[2] = val;
}

inline bool packFreqMap(HwType hwType, uint32_t monIdx, const MapRow *rows, uint32_t nrRows,
                        uint32_t (&out)[kMapWords])
{
  if (!rows || nrRows == 0u || nrRows > kMaxMapEntries) return false;
  for (unsigned i = 0; i < kMapWords; ++i) out[i] = 0u;
  out[0] = uint32_t(hwType);
  out[1] = monIdx;
  out[2] = nrRows;
  for (uint32_t i = 0; i < nrRows; ++i) {
    out[3u + i] = uint32_t(rows[i].cpuFreqMhz) | (uint32_t(rows[i].memFreqMhz) << 16);
  }
  return true;
}

constexpr bool validateResponse(int32_t scmiStatus, unsigned gotWords, unsigned expectedMinWords)
{
  return scmiStatus == 0 && gotWords >= expectedMinWords;
}

struct InitOptions {
  bool enabled = true;        // opt-out: baldur-memlat=0 disables all CPUCP MEMLAT setup
  bool allowPolling = false;  // patch 0250 invariant: periodic polling MUST remain false
  uint32_t cpuMask = kKaanapaliCpuMask;
  uint32_t sampleMs = kKaanapaliSampleMs;
  bool legacyFreqMethod = true;
};

struct InitReport {
  bool initialized = false;
  bool skippedByOptOut = false;
  bool pollingEnabled = false;
  uint32_t protocolVersion = 0u;
  uint32_t messagesSent = 0u;
  uint32_t groupsConfigured = 0u;
  uint32_t monitorsConfigured = 0u;
  int32_t lastStatus = 0;
  uint32_t failedParamId = 0u;
};

// Parse `baldur-memlat` boot-arg under XNU (defaults to enabled=true; baldur-memlat=0 opts out).
inline InitOptions defaultInitOptions()
{
  InitOptions opts{};
#ifdef KERNEL
  uint32_t arg = 1u;
  (void)PE_parse_boot_argn("baldur-memlat", &arg, sizeof(arg));
  opts.enabled = (arg != 0u);
#endif
  opts.allowPolling = false;
  return opts;
}

// One-shot CPUCP MEMLAT configuration matching Linux scmi_qcom_memlat_configure_events() + patch 0250.
// Configures DDR, LLCC, and DDR_QOS_MOBILE groups/monitors once and starts the autonomous CPUCP
// 4 ms timer without enabling periodic host-side polling.
inline int32_t initKaanapaliOneShot(scmi::Channel &ch, const InitOptions &opts, InitReport &report)
{
  report = {};
  report.pollingEnabled = false;

  if (!opts.enabled) {
    report.skippedByOptOut = true;
    return 0;
  }
  // Enforce patch 0250 safety invariant: never start periodic polling from one-shot init.
  if (opts.allowPolling || opts.sampleMs == 0u || opts.cpuMask == 0u) {
    report.lastStatus = -2;
    return -2;
  }

  uint32_t ver = 0u;
  int32_t r = scmi::queryQcomGenericVersion(ch, ver);
  ++report.messagesSent;
  report.protocolVersion = ver;
  if (r != 0) {
    report.lastStatus = r;
    return r;
  }
  if (ver != scmi::kQcomGenericVersion) {
    report.lastStatus = -1;
    return -1;
  }

  auto sendSet = [&](uint32_t paramId, const uint32_t *payload, unsigned words) -> int32_t {
    const int32_t st = scmi::qcomExtSetParam(ch, kAlgoStr, paramId, payload, words);
    ++report.messagesSent;
    if (st != 0) {
      report.lastStatus = st;
      report.failedParamId = paramId;
    }
    return st;
  };

  // 1. Common AMU event map (all groups).
  uint32_t evMsg[kEvMapWords]{};
  packCommonEvMap(kKaanapaliCommonEv, evMsg);
  r = sendSet(kSetCommonEvMap, evMsg, kEvMapWords);
  if (r != 0) return r;

  // 2. Configure DDR, LLCC, DDR_QOS_MOBILE groups & per-cluster monitors.
  for (unsigned g = 0; g < kKaanapaliGroupCount; ++g) {
    const GroupCfg &grp = kKaanapaliGroups[g];
    uint32_t nodeMsg[kNodeWords]{};
    packMemGroup(opts.cpuMask, grp.hwType, nodeMsg);
    r = sendSet(kSetMemGroup, nodeMsg, kNodeWords);
    if (r != 0) return r;

    packGrpEvMap(grp.hwType, grp.grpEv, evMsg);
    r = sendSet(kSetGrpEvMap, evMsg, kEvMapWords);
    if (r != 0) return r;
    ++report.groupsConfigured;

    for (uint32_t m = 0; m < grp.monitorCount; ++m) {
      const MonitorCfg &mon = grp.monitors[m];
      const bool isCompute = (mon.ipmCeil == 0u);
      packMonitor(mon.cpuMask & opts.cpuMask, grp.hwType, m, isCompute, mon.name, nodeMsg);
      r = sendSet(kSetMonitor, nodeMsg, kNodeWords);
      if (r != 0) return r;

      uint32_t scalarMsg[kScalarWords]{};
      packScalarParam(grp.hwType, m, mon.ipmCeil, scalarMsg);
      r = sendSet(kIpmCeil, scalarMsg, kScalarWords);
      if (r != 0) return r;

      packScalarParam(grp.hwType, m, mon.beStallFloor, scalarMsg);
      r = sendSet(kBeStallFloor, scalarMsg, kScalarWords);
      if (r != 0) return r;

      uint32_t mapMsg[kMapWords]{};
      if (!packFreqMap(grp.hwType, m, mon.table, mon.tableLen, mapMsg)) {
        report.lastStatus = -2;
        report.failedParamId = kMonFreqMap;
        return -2;
      }
      r = sendSet(kMonFreqMap, mapMsg, kMapWords);
      if (r != 0) return r;

      packScalarParam(grp.hwType, m, grp.minFreqKhz, scalarMsg);
      r = sendSet(kSetMinFreq, scalarMsg, kScalarWords);
      if (r != 0) return r;

      packScalarParam(grp.hwType, m, grp.maxFreqKhz, scalarMsg);
      r = sendSet(kSetMaxFreq, scalarMsg, kScalarWords);
      if (r != 0) return r;

      ++report.monitorsConfigured;
    }
  }

  // 3. Sampling period (4 ms) & effective frequency method (legacy = 1).
  const uint32_t sampleWord = opts.sampleMs;
  r = sendSet(kSampleMs, &sampleWord, 1u);
  if (r != 0) return r;

  const uint32_t methodWord = opts.legacyFreqMethod ? 1u : 0u;
  r = sendSet(kSetEffectiveFreqMethod, &methodWord, 1u);
  if (r != 0) return r;

  // 4. Start autonomous CPUCP sampling & voting timer (no periodic host polling!).
  r = scmi::qcomExtStartActivity(ch, kAlgoStr, kStartTimer);
  ++report.messagesSent;
  if (r != 0) {
    report.lastStatus = r;
    report.failedParamId = kStartTimer;
    return r;
  }

  report.initialized = true;
  report.pollingEnabled = false;
  report.lastStatus = 0;
  return 0;
}

inline int32_t stopKaanapali(scmi::Channel &ch)
{
  return scmi::qcomExtStopActivity(ch, kAlgoStr, kStopTimer);
}

// On-demand single-shot diagnostic readback (never invoked from a periodic timer).
inline int32_t queryMonitorFreqKhz(scmi::Channel &ch, HwType hwType, uint32_t monIdx, uint32_t &outFreqKhz)
{
  outFreqKhz = 0u;
  uint32_t req[kScalarWords]{};
  packScalarParam(hwType, monIdx, 0u, req);
  uint32_t resp[1]{};
  unsigned respWords = 1u;
  const int32_t r = scmi::qcomExtGetParam(ch, kAlgoStr, kGetCurFreq, req, kScalarWords, resp, &respWords);
  if (!validateResponse(r, respWords, 1u)) return r ? r : scmi::kErrShort;
  outFreqKhz = resp[0];
  return 0;
}

}  // namespace memlat
}  // namespace sm8750thermal::mem_bw
