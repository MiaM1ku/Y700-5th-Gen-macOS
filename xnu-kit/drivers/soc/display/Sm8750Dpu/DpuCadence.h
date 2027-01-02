// SPDX-License-Identifier: BSD-2-Clause-Patent
// B1b's presentation cadence and the split clean (docs/drivers/dpu.md §4.1 "cadence"): portable, no kernel headers.
//   - Hist: a fixed histogram of microsecond intervals (0.25 ms buckets to 50 ms, one overflow bucket), its percentiles and the
//     coarse bands the 120 Hz analysis grades by (<=9.5 ms one 120 Hz period, 9.5-12.5, 12.5-18 two periods, 18-26, 26-35, >35 ms).
//     No allocation, no floating point in the kernel path; the report reads it once per summary period.
//   - cleanBand: [begin, end) of band i of n over a range of bytes, on line boundaries, the n bands covering every line exactly once
//     (sm8750-dpu-clean-threads: the same DC CVAC over the same lines, from n threads).
// DpuFlip.h (the flipper) and DpuFlip.cpp (the kernel's threads) use it; tests/dpu_flip_host.cpp tests it.
#pragma once
#include <stdint.h>

namespace sm8750dpu {

struct Hist {
  static constexpr uint32_t kBucketUs = 250, kBuckets = 200;   // 0..50 ms, then the overflow bucket kBuckets
  uint32_t b[kBuckets + 1] = {};  // bucket 0 includes zero; other buckets include their upper edge
  uint64_t n = 0, sumUs = 0, maxUs = 0;
  void add(uint64_t us)
  {
    const uint64_t i = us ? (us - 1) / kBucketUs : 0;
    uint32_t &count = b[i < kBuckets ? i : kBuckets];
    if (count == UINT32_MAX) return;  // keep the aggregate count in sync with the buckets
    ++count;
    ++n;
    sumUs += us > UINT64_MAX - sumUs ? UINT64_MAX - sumUs : us;
    if (us > maxUs) maxUs = us;
  }
  void clear() { *this = Hist{}; }
  // The p-th percentile (p in per mille, 500 = median) as its bucket's upper edge in us (the maximum for the overflow bucket); 0 if
  // empty. The rank is ceil(n * p / 1000), at least 1: p999 of 10 samples is the largest.
  uint64_t pct(uint32_t perMille) const
  {
    if (!n) return 0;
    uint64_t rank = (n * (perMille < 1000 ? perMille : 1000) + 999) / 1000;
    if (!rank) rank = 1;
    uint64_t seen = 0;
    for (uint32_t i = 0; i <= kBuckets; ++i) {
      seen += b[i];
      if (seen >= rank) return i < kBuckets ? uint64_t(i + 1) * kBucketUs : maxUs;
    }
    return maxUs;
  }
  // Count through the bucket holding us. Positive edges up to 50 ms give exact counts. The overflow bucket
  // is counted once the cutoff reaches the maximum sample.
  uint64_t atMost(uint64_t us) const
  {
    if (us >= maxUs) return n;
    uint64_t c = 0;
    const uint64_t last = us ? (us - 1) / kBucketUs : 0;
    for (uint32_t i = 0; i < kBuckets && i <= last; ++i) c += b[i];
    return c;
  }
  // The six bands: <=9.5, 9.5-12.5, 12.5-18, 18-26, 26-35, >35 ms.
  void bands(uint64_t out[6]) const
  {
    static constexpr uint64_t edges[5] = {9500, 12500, 18000, 26000, 35000};
    uint64_t prev = 0;
    for (int i = 0; i < 5; ++i) {
      const uint64_t c = atMost(edges[i]);
      out[i] = c - prev;
      prev = c;
    }
    out[5] = n - prev;
  }
};

// Band i of n of [0, bytes) in whole lines (line a power of two): every line in exactly one band, the bands in order, the last one
// to the end. Empty bands when there are fewer lines than bands.
struct Band {
  uint64_t begin, end;
};
constexpr Band cleanBand(uint64_t bytes, unsigned i, unsigned n, uint64_t line)
{
  if (!n || i >= n || !line) return Band{0, 0};
  const uint64_t lines = bytes / line + (bytes % line != 0);
  const auto boundary = [&](unsigned band) {
    if (band == n) return bytes;
    return ((lines / n) * band + (lines % n) * band / n) * line;
  };
  return Band{boundary(i), boundary(i + 1)};
}

// ----------------------------------------------------------------------------- HBLANK & cadence diagnostics (Track H)
// Reference: joonhoekim/tb323fu-linux docs/hardware-status.md:199-200:
//   - Vendor 165 Hz timing on Y700 5th Gen (baldur, 3040x1904) has overly tight HBLANK and underruns every frame.
//   - 164 Hz (using 120 Hz horizontal blanking) and 144 Hz (164 Hz horizontal timing + longer VFP) run clean.
// Zero allocation, no floating point; safe for kernel and host tests.
constexpr uint32_t kPeriod60HzUs = 16667u;
constexpr uint32_t kPeriod90HzUs = 11111u;
constexpr uint32_t kPeriod120HzUs = 8333u;
constexpr uint32_t kPeriod144HzUs = 6944u;
constexpr uint32_t kPeriod164HzUs = 6098u;
constexpr uint32_t kPeriod165HzUs = 6061u;
constexpr uint32_t kCadenceIdleGapUs = 100000u;
constexpr uint32_t kCadenceCopyStallUs = 18000u;   // 18-23 ms CPU-copy fallback stall observed in ioreg telemetry
constexpr uint32_t kMinSafeHblankPixels = 120u;    // Minimum HBLANK pixel margin for underrun-free high-Hz scanout
constexpr uint32_t kMinSafeHblankPermille = 60u;   // Minimum HBLANK / HACTIVE ratio (6.0%)

enum class RefreshTimingClass : uint8_t {
  Unknown = 0,
  SafeStandard = 1,
  Safe144Hz = 2,
  Safe164Hz = 3,
  TightHblank165Hz = 4,
  UnderrunProne = 5,
};

inline const char *refreshTimingClassName(RefreshTimingClass c)
{
  switch (c) {
    case RefreshTimingClass::SafeStandard: return "safe-standard";
    case RefreshTimingClass::Safe144Hz: return "safe-144hz";
    case RefreshTimingClass::Safe164Hz: return "safe-164hz";
    case RefreshTimingClass::TightHblank165Hz: return "tight-hblank-165hz";
    case RefreshTimingClass::UnderrunProne: return "underrun-prone";
    default: return "unknown";
  }
}

struct PanelTimingSpec {
  uint32_t hActive = 0;
  uint32_t hTotal = 0;
  uint32_t vActive = 0;
  uint32_t vTotal = 0;
  uint32_t refreshHz = 0;
  uint32_t pixelClockKhz = 0;
};

constexpr uint32_t hblankPixels(const PanelTimingSpec &t)
{
  return t.hTotal > t.hActive ? (t.hTotal - t.hActive) : 0u;
}

constexpr uint32_t hblankPermille(const PanelTimingSpec &t)
{
  return (t.hActive != 0u && t.hTotal > t.hActive)
             ? static_cast<uint32_t>((uint64_t(t.hTotal - t.hActive) * 1000u) / t.hActive)
             : 0u;
}

constexpr uint32_t targetFramePeriodUs(uint32_t refreshHz)
{
  return refreshHz != 0u ? (1000000u + refreshHz / 2u) / refreshHz : 0u;
}

// Classify panel horizontal blanking margin & 165 Hz vs 164 Hz / 144 Hz underrun tolerance.
inline RefreshTimingClass classifyPanelTiming(const PanelTimingSpec &t)
{
  if (t.hActive == 0u || t.hTotal <= t.hActive || t.vActive == 0u || t.vTotal <= t.vActive || t.refreshHz == 0u) {
    return RefreshTimingClass::Unknown;
  }
  const uint32_t hb = hblankPixels(t);
  const uint32_t hbPm = hblankPermille(t);
  const bool tightHblank = (hb < kMinSafeHblankPixels) || (hbPm < kMinSafeHblankPermille);
  if (t.refreshHz >= 165u && tightHblank) return RefreshTimingClass::TightHblank165Hz;
  if (tightHblank) return RefreshTimingClass::UnderrunProne;
  if (t.refreshHz == 164u || t.refreshHz == 163u) return RefreshTimingClass::Safe164Hz;
  if (t.refreshHz == 144u) return RefreshTimingClass::Safe144Hz;
  return RefreshTimingClass::SafeStandard;
}

// Tracks frame cadence jitter, missed vblank deadlines, HBLANK/underrun anomalies,
// and CPU-copy fallback vs zero-copy flip ratio without touching NativeGopDisplay.cpp.
struct CadenceAnomalyTracker {
  uint32_t targetHz = 120u;
  uint32_t targetPeriodUs = kPeriod120HzUs;
  uint32_t jitterToleranceUs = 833u;
  RefreshTimingClass timingClass = RefreshTimingClass::Unknown;
  bool optEnabled = true;

  uint64_t framesTotal = 0;
  uint64_t framesFlipped = 0;
  uint64_t framesCopied = 0;
  uint64_t idleGaps = 0;
  uint64_t jitterAnomalies = 0;
  uint64_t missedDeadlines = 0;
  uint64_t severeStalls = 0;
  uint64_t underrunEvents = 0;
  uint64_t hblankUnderrunSuspects = 0;
  uint64_t consecutiveUnderruns = 0;
  uint64_t maxConsecutiveUnderruns = 0;
  uint64_t maxJitterUs = 0;

  void reset()
  {
    framesTotal = framesFlipped = framesCopied = idleGaps = 0;
    jitterAnomalies = missedDeadlines = severeStalls = 0;
    underrunEvents = hblankUnderrunSuspects = 0;
    consecutiveUnderruns = maxConsecutiveUnderruns = maxJitterUs = 0;
  }

  void configure(const PanelTimingSpec &spec, uint32_t jitterTolUs = 0u, bool enabled = true)
  {
    optEnabled = enabled;
    targetHz = spec.refreshHz ? spec.refreshHz : 120u;
    targetPeriodUs = targetFramePeriodUs(targetHz);
    const uint32_t defaultTol = targetPeriodUs >= 10u ? (targetPeriodUs / 10u) : 1u;
    jitterToleranceUs = jitterTolUs ? jitterTolUs : defaultTol;
    timingClass = classifyPanelTiming(spec);
  }

  void recordFrame(uint64_t intervalUs, bool zeroCopyFlip, uint32_t underrunBits)
  {
    ++framesTotal;
    if (zeroCopyFlip) ++framesFlipped;
    else ++framesCopied;

    if (underrunBits != 0u) {
      ++underrunEvents;
      ++consecutiveUnderruns;
      if (consecutiveUnderruns > maxConsecutiveUnderruns) {
        maxConsecutiveUnderruns = consecutiveUnderruns;
      }
      if (optEnabled && (timingClass == RefreshTimingClass::TightHblank165Hz ||
                         timingClass == RefreshTimingClass::UnderrunProne)) {
        ++hblankUnderrunSuspects;
      }
    } else {
      consecutiveUnderruns = 0;
    }

    if (!optEnabled) return;

    if (intervalUs >= kCadenceIdleGapUs) {
      ++idleGaps;
      return;
    }
    const uint64_t diff = intervalUs >= targetPeriodUs
                              ? (intervalUs - targetPeriodUs)
                              : (targetPeriodUs - intervalUs);
    if (diff > maxJitterUs) maxJitterUs = diff;
    if (diff > jitterToleranceUs) ++jitterAnomalies;
    if (intervalUs > uint64_t(targetPeriodUs) + uint64_t(targetPeriodUs) / 2u) {
      ++missedDeadlines;
    }
    if (intervalUs >= kCadenceCopyStallUs) {
      ++severeStalls;
    }
  }

  uint32_t copyFallbackPct() const
  {
    if (framesTotal == 0u) return 0u;
    return static_cast<uint32_t>((framesCopied * 100u) / framesTotal);
  }

  bool recommend164HzFallback() const
  {
    return optEnabled && timingClass == RefreshTimingClass::TightHblank165Hz &&
           (hblankUnderrunSuspects >= 3u || maxConsecutiveUnderruns >= 2u);
  }
};

}  // namespace sm8750dpu
