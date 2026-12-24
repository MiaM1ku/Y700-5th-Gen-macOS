// SPDX-License-Identifier: BSD-2-Clause-Patent
// Tear-free copies into the one framebuffer the panel scans (portable; tests/beam_pacer_host.cpp).
//
// The copy thread composes each frame into the very buffer the DPU is reading, so a row written just ahead of the beam in one place
// and behind it in another shows two frames at once: a tear. There is no second buffer to flip to, but the copy is faster than a
// refresh, so it is enough to order it against the beam: a row is written only once the beam has passed it, and the whole copy is
// over before the beam comes back. The panel then shows the old frame to the end of this scan and the new one from the next.
#pragma once
#include <stdint.h>

namespace gopbeam {

// What Sm8750Dp reads of an INTF timing engine ("BaldurDpScanLine", shared layout with drivers/soc/dp/BaldurDpDisplayContract.h).
struct ScanLine {
  uint32_t valid = 0;
  uint32_t frame = 0;    // INTF_FRAME_COUNT
  uint32_t line = 0;     // INTF_LINE_COUNT: 0..vTotal-1 from the vsync's start
  uint32_t vTotal = 0;
  uint32_t vStart = 0;   // the first active line
  uint32_t vActive = 0;
};
static_assert(sizeof(ScanLine) == 24, "ScanLine ABI size");
constexpr const char *kFnScanLine = "BaldurDpScanLine";
constexpr uintptr_t kIntfDp = 0, kIntfPanel = 1;

constexpr uint32_t kGuardRows = 24;      // past a row by this much: the DPU's fetch-ahead and the counter's error
constexpr uint32_t kChunkRows = 32;      // rows between two looks at the clock
constexpr uint64_t kMarginNs = 300000;   // spare time a copy must have before the next scan starts

inline bool usable(const ScanLine &s, uint32_t height)
{
  return s.valid && height && s.vActive == height && s.vTotal > height && s.vTotal < 4 * height && s.line < s.vTotal &&
         s.vStart + s.vActive <= s.vTotal;
}

// Nanoseconds per line << 8, from two samples; 0 when they say nothing (no progress, too far apart, an implausible refresh).
inline uint32_t lineTime(const ScanLine &a, const ScanLine &b, uint64_t elapsedNs)
{
  const uint32_t frames = b.frame - a.frame;
  if (a.vTotal != b.vTotal || !elapsedNs || elapsedNs > 1000000000ull || frames > 512) return 0;
  const int64_t lines = int64_t(frames) * b.vTotal + int64_t(b.line) - int64_t(a.line);
  if (lines < 32) return 0;
  const uint64_t per = (elapsedNs << 8) / uint64_t(lines);
  const uint64_t frameNs = (per * b.vTotal) >> 8;
  return frameNs >= 3000000 && frameNs <= 45000000 ? uint32_t(per) : 0;   // 22..333 Hz
}
inline bool near(uint32_t a, uint32_t b)
{
  const uint32_t d = a > b ? a - b : b - a;
  return b && d <= b / 32;
}

struct Pace {
  bool on = false;
  uint64_t startNs = 0;     // when the sample was taken
  uint32_t perLine = 0;     // ns << 8
  int64_t firstRowLine = 0; // lines from the sample until the beam starts row 0 of the scan the copy follows

  // From startNs: when rows [.., endRow) may be written.
  uint64_t dueNs(int32_t endRow) const
  {
    const int64_t lines = firstRowLine + endRow + int64_t(kGuardRows);
    return lines <= 0 ? 0 : (uint64_t(lines) * perLine) >> 8;
  }
  uint64_t waitNs(int32_t endRow, uint64_t nowNs) const
  {
    if (!on) return 0;
    const uint64_t due = dueNs(endRow), gone = nowNs > startNs ? nowNs - startNs : 0;
    return due > gone ? due - gone : 0;
  }
};

// The copy of rows [top, bottom) that needs copyNs of work, starting now at the sampled line.
inline Pace plan(const ScanLine &s, uint32_t height, uint32_t perLine, uint64_t copyNs, int32_t top, uint64_t nowNs)
{
  Pace p;
  if (!usable(s, height) || !perLine) return p;
  const uint64_t frameNs = (uint64_t(s.vTotal) * perLine) >> 8;
  if (copyNs + kMarginNs >= frameNs) return p;   // no order avoids a tear: as before, at once
  int64_t row0 = int64_t(s.vStart) - int64_t(s.line);   // this scan's row 0, in lines from now (negative: begun)
  auto ns = [perLine](int64_t lines) { return lines <= 0 ? uint64_t(0) : (uint64_t(lines) * perLine) >> 8; };
  // Everything is still ahead of the beam and will be written before it gets there: nothing to wait for (a cursor low on the panel).
  if (ns(row0 + top - int64_t(kGuardRows)) > copyNs + kMarginNs) return p;
  // Behind this scan if the copy ends before the next one reaches the rows, else behind the next.
  if (ns(row0 + int64_t(s.vTotal) + top) <= copyNs + kMarginNs) row0 += s.vTotal;
  p.on = true;
  p.startNs = nowNs;
  p.perLine = perLine;
  p.firstRowLine = row0;
  return p;
}

}  // namespace gopbeam
