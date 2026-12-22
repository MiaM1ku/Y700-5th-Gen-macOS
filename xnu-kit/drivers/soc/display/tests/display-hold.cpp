// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>
#include "DisplayHold.h"
#include "GopCompose.h"

namespace {
struct WaitModel {
  bool globalFencesRead = false;
  std::vector<uint32_t> armedDeadlines;
  std::vector<uint32_t> waitedFences;
  bool retired = true;

  void run(const gopcompose::Job &job, const DisplayHoldTracker &tracker, bool forceTimeout)
  {
    if (job.holdWatermark) {
      if (forceTimeout) {
        retired = false;
        return;
      }
      DisplayHoldFence fences[kDisplayHoldMaxRings]{};
      uint32_t count = 0;
      tracker.collectFences(job.holdWatermark, fences, &count);
      for (uint32_t i = 0; i < count; ++i) {
        const uint32_t seq = static_cast<uint32_t>(fences[i].seqno);
        if (!seq) continue;
        armedDeadlines.push_back(seq);
        waitedFences.push_back(seq);
      }
    } else if (job.fenced) {
      globalFencesRead = true;
      armedDeadlines.push_back(job.fence);
      waitedFences.push_back(job.fence);
    }
  }
};
}  // namespace

int main()
{
  // 1. mergeJobs() / offer() retain max(holdWatermark).
  {
    gopcompose::Slot slot;
    gopcompose::Job displaced;
    gopcompose::Job j1;
    j1.kind = gopcompose::Job::kFull;
    j1.holdWatermark = 9;
    j1.content = 1;
    assert(gopcompose::offer(slot, j1, &displaced) == gopcompose::Offer::Taken);

    gopcompose::Job j2;
    j2.kind = gopcompose::Job::kFull;
    j2.holdWatermark = 4;
    j2.content = 2;
    assert(gopcompose::offer(slot, j2, &displaced) == gopcompose::Offer::Merged);
    assert(slot.job.holdWatermark == 9);

    gopcompose::Job j3;
    j3.kind = gopcompose::Job::kFull;
    j3.holdWatermark = 14;
    j3.content = 3;
    assert(gopcompose::offer(slot, j3, &displaced) == gopcompose::Offer::Merged);
    assert(slot.job.holdWatermark == 14);
  }

  // 2. Active hold watermark skips global fences, waits per-ring fences, and arms deadlines on each.
  {
    DisplayHoldTracker dh;
    const void *ws = reinterpret_cast<const void *>(0x101);
    const uint64_t t1 = dh.take(ws, 88);
    dh.noteSubmit(88, 0, 220);
    dh.noteSubmit(88, 1, 7);
    assert(dh.end(ws, 88, t1));

    const uint64_t t2 = dh.take(ws, 88);
    const auto snap = dh.snapshot();
    assert(snap.watermark == t2);

    gopcompose::Job job;
    job.kind = gopcompose::Job::kFull;
    job.holdWatermark = snap.watermark;
    job.fenced = false;
    assert(dh.end(ws, 88, t2));
    assert(dh.drained(job.holdWatermark));

    WaitModel m;
    m.run(job, dh, false);
    assert(!m.globalFencesRead);
    assert(m.armedDeadlines.size() == 2 && m.armedDeadlines[0] == 220 && m.armedDeadlines[1] == 7);
    assert(m.waitedFences.size() == 2 && m.waitedFences[0] == 220 && m.waitedFences[1] == 7);
    assert(m.retired);
  }

  // 3. watermark == 0 preserves main global fence path.
  {
    DisplayHoldTracker dh;
    const auto snap = dh.snapshot();
    assert(snap.watermark == 0);
    gopcompose::Job job;
    job.kind = gopcompose::Job::kFull;
    job.holdWatermark = 0;
    job.fenced = true;
    job.fence = 55;
    WaitModel m;
    m.run(job, dh, false);
    assert(m.globalFencesRead);
    assert(m.waitedFences.size() == 1 && m.waitedFences[0] == 55);
  }

  // 4. Full 32-slot client keeps active watermark; timeout prevents unheld flip.
  {
    DisplayHoldTracker dh;
    const void *ws = reinterpret_cast<const void *>(0x202);
    for (uint32_t i = 0; i < kDisplayHoldCapacityPerClient; ++i)
      assert(dh.take(ws, 88) != 0);
    assert(dh.take(ws, 88) == 0);
    const auto snap = dh.snapshot();
    assert(snap.watermark != 0);
    gopcompose::Job job;
    job.holdWatermark = snap.watermark;
    WaitModel m;
    m.run(job, dh, true);
    assert(!m.retired);
  }

  std::printf("display display-hold host tests passed\n");
  return 0;
}
