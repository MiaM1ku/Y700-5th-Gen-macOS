// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for FrameTrace ring decoding, wrap-around, fence matching, and per-frame latency decomposition.
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../FrameTraceAnalyze.h"

/* 19.2 MHz ARM generic timer: 1 ms = 19200 ticks, numer=125 denom=3 (Wait: 19.2MHz is 1000/19.2 = 125/2.4 -> 625/12 ns/tick). */
static const uint32_t kNumer = 625;
static const uint32_t kDenom = 12;
static uint64_t ms_to_ticks(double ms) {
    return (uint64_t)(ms * 1e6 * (double)kDenom / (double)kNumer + 0.5);
}

static int approx(double a, double b, double eps) {
    return fabs(a - b) <= eps;
}

static uint8_t *build_ring_blob(uint32_t cap, uint64_t next, const BaldurTraceEntry *slots, size_t *out_len) {
    size_t sz = sizeof(BaldurTraceHeader) + (size_t)cap * sizeof(BaldurTraceEntry);
    uint8_t *buf = (uint8_t *)calloc(1, sz);
    assert(buf != NULL);
    BaldurTraceHeader h;
    memset(&h, 0, sizeof(h));
    h.magic = BALDUR_TRACE_MAGIC;
    h.version = BALDUR_TRACE_VERSION;
    h.entryBytes = sizeof(BaldurTraceEntry);
    h.capacity = cap;
    h.on = 0;
    h.numer = kNumer;
    h.denom = kDenom;
    h.next = next;
    h.now = ms_to_ticks(1000.0);
    memcpy(buf, &h, sizeof(h));
    if (cap && slots) memcpy(buf + sizeof(h), slots, (size_t)cap * sizeof(BaldurTraceEntry));
    *out_len = sz;
    return buf;
}

static void test_pipeline_decomposition(void) {
    /* Construct 4 frames on a 120 Hz display:
     * Frame 1 (content 10, fence 100): shown at t=10.0 ms (submit 2.0, gpu 2.5->5.0, prog 3.0, fdone 5.5, flip 6.0->9.8, latch 3800us)
     * Frame 2 (content 11, fence 101): shown at t=18.3 ms (interval 8.3 ms, normal)
     * Frame 3 (content 12, fence 102): shown at t=38.3 ms (interval 20.0 ms, long frame > 16.667 ms)
     * Frame 4 (content 13, fence 103): shown at t=46.6 ms (interval 8.3 ms, copy fallback shown b=0)
     */
    BaldurTraceEntry gpu[16];
    memset(gpu, 0, sizeof(gpu));
    size_t gi = 0;
    gpu[gi++] = (BaldurTraceEntry){ms_to_ticks(2.5), kBaldurTraceGpuSubmit, 100, 42, 0};
    gpu[gi++] = (BaldurTraceEntry){ms_to_ticks(5.0), kBaldurTraceGpuRetire, 100, 99, 0}; /* IRQ */
    gpu[gi++] = (BaldurTraceEntry){ms_to_ticks(6.0), kBaldurTraceGpuFreq, 900, 600, 5};
    gpu[gi++] = (BaldurTraceEntry){ms_to_ticks(11.0), kBaldurTraceGpuSubmit, 101, 42, 0};
    gpu[gi++] = (BaldurTraceEntry){ms_to_ticks(13.0), kBaldurTraceGpuRetire, 101, 100, 0};
    gpu[gi++] = (BaldurTraceEntry){ms_to_ticks(21.0), kBaldurTraceGpuSubmit, 102, 42, 0};
    gpu[gi++] = (BaldurTraceEntry){ms_to_ticks(33.0), kBaldurTraceGpuRetire, 102, 101, 1}; /* polled */
    gpu[gi++] = (BaldurTraceEntry){ms_to_ticks(35.0), kBaldurTraceGpuFreq, 1100, 800, 7};
    gpu[gi++] = (BaldurTraceEntry){ms_to_ticks(39.0), kBaldurTraceGpuSubmit, 103, 42, 0};
    gpu[gi++] = (BaldurTraceEntry){ms_to_ticks(41.5), kBaldurTraceGpuRetire, 103, 102, 0};

    BaldurTraceEntry disp[32];
    memset(disp, 0, sizeof(disp));
    size_t di = 0;
    /* Frame 1 */
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(2.0), kBaldurTraceSwapSubmit, 1, 0, 0};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(3.0), kBaldurTraceSwapProgram, 1, 100, 10};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(5.5), kBaldurTraceFenceDone, 10, 100, 7};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(6.0), kBaldurTraceFlipRequest, 10, 0, 0};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(9.8), kBaldurTraceFlipDone, 10, (1u << 16), 3800};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(10.0), kBaldurTraceShown, 10, 1, 0};
    /* Frame 2 */
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(10.5), kBaldurTraceSwapSubmit, 2, 0, 0};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(11.5), kBaldurTraceSwapProgram, 2, 101, 11};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(13.5), kBaldurTraceFenceDone, 11, 101, 7};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(14.0), kBaldurTraceFlipRequest, 11, 0, 0};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(18.0), kBaldurTraceFlipDone, 11, (1u << 16), 4000};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(18.3), kBaldurTraceShown, 11, 1, 0};
    /* Frame 3 (long frame, 20 ms interval) */
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(20.0), kBaldurTraceSwapSubmit, 3, 0, 0};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(22.0), kBaldurTraceSwapProgram, 3, 102, 12};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(33.5), kBaldurTraceFenceDone, 12, 102, 7};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(34.0), kBaldurTraceFlipRequest, 12, 0, 0};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(38.0), kBaldurTraceFlipDone, 12, (1u << 16), 4000};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(38.3), kBaldurTraceShown, 12, 1, 0};
    /* Frame 4 (copy fallback) */
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(38.5), kBaldurTraceSwapSubmit, 4, 0, 0};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(39.5), kBaldurTraceSwapProgram, 4, 103, 13};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(42.0), kBaldurTraceFenceDone, 13, 103, 7};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(46.6), kBaldurTraceShown, 13, 0, 0};

    size_t glen = 0, dlen = 0;
    uint8_t *gbuf = build_ring_blob(16, gi, gpu, &glen);
    uint8_t *dbuf = build_ring_blob(32, di, disp, &dlen);

    BaldurTraceHeader gh, dh;
    BaldurTraceEntry *ge = NULL, *de = NULL;
    size_t gn = 0, dn = 0;
    int gw = 0, dw = 0;
    assert(baldurTraceDecode(gbuf, glen, &gh, &ge, &gn, &gw) == 0);
    assert(baldurTraceDecode(dbuf, dlen, &dh, &de, &dn, &dw) == 0);
    assert(gn == gi && dn == di && gw == 0 && dw == 0);

    BaldurTraceSummary s;
    assert(baldurTraceAnalyzeEntries(ge, gn, gw, de, dn, dw, dh.numer, dh.denom, 120.0, &s) == 0);
    assert(s.shown_frames == 4);
    assert(s.flipped_frames == 3);
    assert(s.copied_frames == 1);
    assert(s.long_frames == 1);
    assert(approx(s.long_frame_pct, 100.0 / 3.0, 0.05));
    assert(s.frame_ms.n == 3);
    assert(approx(s.frame_ms.min_v, 8.3, 0.05));
    assert(approx(s.frame_ms.max_v, 20.0, 0.05));
    assert(s.gpu_render_ms.n == 4);
    assert(approx(s.gpu_render_ms.min_v, 2.0, 0.05));
    assert(approx(s.gpu_render_ms.max_v, 12.0, 0.05));
    assert(s.submit_to_program_ms.n == 4);
    assert(approx(s.submit_to_program_ms.min_v, 1.0, 0.05));
    assert(approx(s.submit_to_program_ms.max_v, 2.0, 0.05));
    assert(s.flip_latch_ms.n == 3);
    assert(approx(s.flip_latch_ms.min_v, 3.8, 0.05));
    assert(s.dpu_latch_us.n == 3);
    assert(approx(s.dpu_latch_us.min_v, 3800.0, 1.0));
    assert(s.gpu_retire_irq == 3 && s.gpu_retire_polled == 1);
    assert(s.gpu_freq_samples == 2);
    assert(approx(s.gpu_avg_busy_permille, 700.0, 0.1));
    assert(approx(s.gpu_freq_mhz.min_v, 900.0, 0.1) && approx(s.gpu_freq_mhz.max_v, 1100.0, 0.1));

    /* Touch-to-display helper: move_abs at 10.2 ms should match Frame 2 submit (10.5) & shown (18.3). */
    uint64_t shown_abs = 0, submit_abs = 0;
    assert(baldurTraceFindFirstShown(de, dn, ms_to_ticks(10.2), &shown_abs, &submit_abs) == 1);
    assert(approx(baldurTicksToMs(submit_abs - ms_to_ticks(10.2), kNumer, kDenom), 0.3, 0.05));
    assert(approx(baldurTicksToMs(shown_abs - ms_to_ticks(10.2), kNumer, kDenom), 8.1, 0.05));
    /* Move after all frames returns 0. */
    assert(baldurTraceFindFirstShown(de, dn, ms_to_ticks(50.0), &shown_abs, &submit_abs) == 0);

    free(ge); free(de); free(gbuf); free(dbuf);
}

static void test_ring_wrap_and_fence_wrap(void) {
    /* Capacity 4 ring with next=6 (wrapped twice): oldest entries at indices 2,3, newest at 0,1. */
    BaldurTraceEntry slots[4];
    slots[2] = (BaldurTraceEntry){ms_to_ticks(10.0), kBaldurTraceGpuSubmit, 0xfffffffeU, 1, 0};
    slots[3] = (BaldurTraceEntry){ms_to_ticks(13.0), kBaldurTraceGpuRetire, 0x00000001U, 0xfffffffdU, 0};
    slots[0] = (BaldurTraceEntry){ms_to_ticks(20.0), kBaldurTraceGpuSubmit, 0x00000002U, 1, 0};
    slots[1] = (BaldurTraceEntry){ms_to_ticks(24.0), kBaldurTraceGpuRetire, 0x00000002U, 0x00000001U, 0};

    size_t glen = 0;
    uint8_t *gbuf = build_ring_blob(4, 6, slots, &glen);
    BaldurTraceHeader gh;
    BaldurTraceEntry *ge = NULL;
    size_t gn = 0;
    int gw = 0;
    assert(baldurTraceDecode(gbuf, glen, &gh, &ge, &gn, &gw) == 0);
    assert(gw == 1 && gn == 4);
    assert(ge[0].a == 0xfffffffeU && ge[3].a == 0x00000002U);

    BaldurTraceEntry disp[4];
    disp[0] = (BaldurTraceEntry){ms_to_ticks(11.0), kBaldurTraceSwapProgram, 1, 0xfffffffeU, 50};
    disp[1] = (BaldurTraceEntry){ms_to_ticks(15.0), kBaldurTraceShown, 50, 1, 0};
    disp[2] = (BaldurTraceEntry){ms_to_ticks(21.0), kBaldurTraceSwapProgram, 2, 0x00000002U, 51};
    disp[3] = (BaldurTraceEntry){ms_to_ticks(25.0), kBaldurTraceShown, 51, 1, 0};

    BaldurTraceSummary s;
    assert(baldurTraceAnalyzeEntries(ge, gn, gw, disp, 4, 0, kNumer, kDenom, 120.0, &s) == 0);
    assert(s.gpu_wrapped == 1 && s.shown_frames == 2);
    assert(s.gpu_render_ms.n == 2);
    assert(approx(s.gpu_render_ms.min_v, 3.0, 0.05));
    assert(approx(s.gpu_render_ms.max_v, 4.0, 0.05));

    /* Corrupt header rejection */
    gbuf[0] ^= 0xff;
    BaldurTraceEntry *bad = NULL;
    size_t badn = 0;
    assert(baldurTraceDecode(gbuf, glen, NULL, &bad, &badn, NULL) != 0);
    assert(bad == NULL && badn == 0);

    free(ge);
    free(gbuf);
}

int main(void) {
    test_pipeline_decomposition();
    test_ring_wrap_and_fence_wrap();
    puts("test_bench_host: OK");
    return 0;
}
