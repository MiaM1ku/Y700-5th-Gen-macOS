// SPDX-License-Identifier: BSD-2-Clause-Patent
// Simulates the banded copy against a scanning beam and looks for a scan that shows rows of both frames.
#include "../BeamPacer.h"
#include <cassert>
#include <cstdio>
#include <vector>
using namespace gopbeam;

struct Panel { uint32_t height, vTotal, vStart; double hz; };

// rowNs: one worker's time per row. Returns true when some scan is mixed.
static bool tears(const Panel &p, uint32_t line, unsigned workers, double rowNs, int32_t top, int32_t bottom, bool paced, double *endNs)
{
  const double lineNs = 1e9 / p.hz / p.vTotal;
  ScanLine s{1, 7, line, p.vTotal, p.vStart, p.height};
  const int32_t rows = bottom - top;
  const uint64_t copyNs = uint64_t(rowNs * ((rows + workers - 1) / workers));
  Pace pace;
  if (paced) pace = plan(s, p.height, uint32_t(lineNs * 256), copyNs, top, 0);
  std::vector<double> written(p.height, -1);
  *endNs = 0;
  for (unsigned w = 0; w < workers; ++w) {
    double t = 0;
    const int32_t a = top + rows * int32_t(w) / int32_t(workers), b = top + rows * int32_t(w + 1) / int32_t(workers);
    for (int32_t y = a; y < b; ++y) {
      if ((y - a) % int32_t(kChunkRows) == 0) {
        const int32_t end = y + int32_t(kChunkRows) < b ? y + int32_t(kChunkRows) : b;
        t += double(pace.waitNs(end, uint64_t(t)));
      }
      t += rowNs;
      written[y] = t;
    }
    if (t > *endNs) *endNs = t;
  }
  for (int scan = 0; scan < 5; ++scan) {
    bool old = false, fresh = false;
    for (int32_t y = top; y < bottom; ++y) {
      const double read = (double(p.vStart) + y - line + double(scan) * p.vTotal) * lineNs;
      if (read < 0) { old = true; continue; }
      (written[y] <= read ? fresh : old) = true;
    }
    if (old && fresh) return true;
  }
  return false;
}

int main()
{
  const Panel panels[] = {{3040, 3120, 40, 165}, {3040, 3120, 40, 60}, {1440, 1481, 36, 60}, {1080, 1125, 41, 120}};
  unsigned before = 0, runs = 0;
  for (const Panel &p : panels)
    for (uint32_t line = 0; line < p.vTotal; line += 7)
      for (double copyMs : {0.8, 1.5, 2.2, 3.4, 4.5}) {
        const unsigned workers = 6;
        const double frameNs = 1e9 / p.hz;
        double end = 0;
        const double rowNs = copyMs * 1e6 / (p.height / double(workers));
        before += tears(p, line, workers, rowNs, 0, int32_t(p.height), false, &end);
        assert(!tears(p, line, workers, rowNs, 0, int32_t(p.height), true, &end));
        assert(end < 2 * frameNs + copyMs * 1e6);
        assert(!tears(p, line, 1, 1500, int32_t(p.height) / 2, int32_t(p.height) / 2 + 96, true, &end));   // the cursor
        ++runs;
      }
  assert(before > runs / 4);   // the unpaced copy does tear in this model

  // Unusable readings leave the copy as it was.
  ScanLine s{1, 0, 100, 3120, 40, 3040};
  assert(!plan(s, 1440, 500, 1000000, 0, 0).on && !plan(s, 3040, 0, 1000000, 0, 0).on && !plan(s, 3040, 500, 9000000, 0, 0).on);
  s.valid = 0;
  assert(!plan(s, 3040, 500, 1000000, 0, 0).on);
  // Line time: across a frame, stuck counters, absurd rates.
  ScanLine a{1, 10, 3000, 3120, 40, 3040}, b{1, 11, 100, 3120, 40, 3040};
  const uint32_t per = lineTime(a, b, uint64_t(220 * 1942.5));
  assert(per && near(per, uint32_t(1942.5 * 256)));
  assert(!lineTime(a, a, 200000) && !lineTime(a, b, 0) && !lineTime(a, b, 10));
  printf("beam_pacer_host: ok (%u of %u unpaced copies tore, none paced)\n", before, runs);
}
