// SPDX-License-Identifier: BSD-2-Clause-Patent
// Track G host tests (ASan + UBSan) for Iris VPU 4.0 AV1-only BUF_PARTIAL gating
// (VideoBuffers.h) and NV12/P010 zero-copy slot/surface validation (VideoZeroCopy.h).
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#define VIDEO_BUFFERS_HOST_TEST 1
#define VIDEO_ZEROCOPY_HOST_TEST 1
#include "../VideoBuffers.h"
#include "../VideoZeroCopy.h"

using namespace sm8750video;
namespace sess = sm8750video::session;
namespace zc = sm8750video::zerocopy;

static unsigned gChecks = 0;
#define CHECK(expr)                                                                               \
  do {                                                                                            \
    if (!(expr)) {                                                                                \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);                        \
      std::exit(1);                                                                               \
    }                                                                                             \
    ++gChecks;                                                                                    \
  } while (0)

static void verifyArenaInvariants(const sess::Layout &l)
{
  CHECK(l.used > 0 && l.used <= sess::kSlots);
  CHECK(l.bytes > 0 && l.arenaBytes() > 0 && l.arenaBytes() <= sess::kArenaBytes);
  for (unsigned i = 0; i < l.used; ++i) {
    const auto &b = l.buf[i];
    CHECK(b.capacity > 0);
    CHECK((b.off & 16383u) == 0);
    const uint64_t end = uint64_t(b.off) + ((uint64_t(b.capacity) + 16383ull) & ~16383ull);
    CHECK(end + 16384ull <= l.bytes);
    if (i + 1u < l.used) {
      CHECK(end + 16384ull <= l.buf[i + 1u].off); // 16 KiB unmapped guard page between buffers
    }
  }
}

static void testVpu4Av1PartialGating()
{
  // 1. 8K (7680x4320) HEVC/VP9/AVC on Iris VPU 4.0: omitting AV1 IBC BUF_PARTIAL saves 66,670,592 B post-PSC.
  {
    sess::Layout hevcOpt, hevcLegacy;
    CHECK(hevcOpt.initCodec(caps::CodecId::Hevc, 7680, 4320, 8, 6, true));
    CHECK(hevcLegacy.initCodecWithPolicy(caps::CodecId::Hevc, 7680, 4320, 8, 6, true, false));
    CHECK(!hevcOpt.needsPartialBuffer() && hevcOpt.scratchCount() == 4u);
    CHECK(hevcLegacy.needsPartialBuffer() && hevcLegacy.scratchCount() == 5u);
    CHECK(hevcOpt.find(sess::Partial, 0) == nullptr && hevcOpt.find(sess::Partial, 1) == nullptr);
    CHECK(hevcLegacy.find(sess::Partial, 0) != nullptr && hevcLegacy.find(sess::Partial, 1) != nullptr);
    CHECK(hevcOpt.scratchSize(4, hevcOpt.dpbCount, 0) == 0u);
    CHECK(hevcOpt.scratchSize(4, hevcOpt.dpbCount, 1) == 0u);
    CHECK(hevcLegacy.geo.partial == 66670592u);
    CHECK(hevcOpt.partialSavingsBytes() == hevcOpt.initGeo.partial + 66670592u);
    CHECK(hevcLegacy.bytes > hevcOpt.bytes);
    CHECK(hevcLegacy.bytes - hevcOpt.bytes >= 66670592u);
    verifyArenaInvariants(hevcOpt);
    verifyArenaInvariants(hevcLegacy);
  }

  // 2. 4K (3840x2160) across H.264, HEVC (8/10-bit), VP9 (8/10-bit): PARTIAL skipped, ~16.8 MB saved.
  const struct {
    caps::CodecId id;
    uint32_t w, h, depth, minDpb;
  } nonAv1Cases[] = {
      {caps::CodecId::Avc, 1920, 1088, 8, 4},
      {caps::CodecId::Avc, 3840, 2160, 8, 6},
      {caps::CodecId::Hevc, 3840, 2160, 8, 6},
      {caps::CodecId::Hevc, 3840, 2176, 10, 6},
      {caps::CodecId::Vp9, 3840, 2160, 8, 0},
      {caps::CodecId::Vp9, 3840, 2160, 10, 0},
  };
  for (const auto &c : nonAv1Cases) {
    sess::Layout optL, legL;
    CHECK(optL.initCodec(c.id, c.w, c.h, c.depth, c.minDpb, true));
    CHECK(legL.initCodecWithPolicy(c.id, c.w, c.h, c.depth, c.minDpb, true, false));
    CHECK(!optL.needsPartialBuffer() && optL.scratchCount() == 4u);
    CHECK(optL.find(sess::Partial, 0) == nullptr && optL.find(sess::Partial, 1) == nullptr);
    CHECK(optL.find(sess::Bin, 0) != nullptr && optL.find(sess::Line, 0) != nullptr);
    CHECK(optL.find(sess::Bin, 1) != nullptr && optL.find(sess::Line, 1) != nullptr);
    CHECK(optL.partialSavingsBytes() == optL.initGeo.partial + optL.geo.partial);
    CHECK(optL.geo.partial == sess::CodecGeometry::calcAv1Ibc(c.w, c.h));
    if (c.w == 3840u && c.h == 2176u) {
      CHECK(optL.geo.partial == 16818176u);
      CHECK(legL.bytes - optL.bytes >= 16818176u);
    } else if (c.w == 3840u && c.h == 2160u) {
      CHECK(optL.geo.partial >= 16600000u);
      CHECK(legL.bytes - optL.bytes >= optL.geo.partial);
    }
    CHECK(optL.bytes < legL.bytes);
    verifyArenaInvariants(optL);
  }

  // 3. AV1 on Iris VPU 4.0 MUST still allocate full BUF_PARTIAL (IBC) for both set=0 and set=1.
  const struct {
    uint32_t w, h, depth;
  } av1Cases[] = {
      {1920, 1088, 8},
      {3840, 2160, 10},
      {3840, 2176, 10},
  };
  for (const auto &c : av1Cases) {
    sess::Layout av1Opt, av1Leg;
    CHECK(av1Opt.initCodec(caps::CodecId::Av1, c.w, c.h, c.depth, 0, true));
    CHECK(av1Leg.initCodecWithPolicy(caps::CodecId::Av1, c.w, c.h, c.depth, 0, true, false));
    CHECK(av1Opt.needsPartialBuffer() && av1Opt.scratchCount() == 5u);
    CHECK(av1Opt.partialSavingsBytes() == 0u);
    CHECK(av1Opt.find(sess::Partial, 0) != nullptr && av1Opt.find(sess::Partial, 1) != nullptr);
    CHECK(av1Opt.scratchSize(4, av1Opt.dpbCount, 1) == av1Opt.geo.partial);
    CHECK(av1Opt.geo.partial == sess::CodecGeometry::calcAv1Ibc(c.w, c.h));
    CHECK(av1Opt.bytes == av1Leg.bytes && av1Opt.used == av1Leg.used);
    verifyArenaInvariants(av1Opt);
  }

  // 4. VPU 3.5 (vpu4=false) & legacy fixed Layout::init() preserve backwards-compatible PARTIAL allocation.
  {
    sess::Layout vpu35, legacy;
    CHECK(vpu35.initCodec(caps::CodecId::Hevc, 3840, 2176, 10, 5, false));
    CHECK(vpu35.needsPartialBuffer() && vpu35.scratchCount() == 5u && vpu35.find(sess::Partial, 0) != nullptr);
    CHECK(legacy.init() && legacy.needsPartialBuffer() && legacy.scratchCount() == 5u && legacy.find(sess::Partial, 1) != nullptr);
  }
}

static zc::LayoutSpec makeLayout(uint32_t w, uint32_t h, uint32_t cw, uint32_t ch, uint32_t depth, uint32_t fmt)
{
  const bool ten = (depth == 10u);
  const uint32_t bprAlign = ten ? 256u : 128u;
  const uint32_t sampleBytes = ten ? 2u : 1u;
  zc::LayoutSpec l;
  l.width = w;
  l.height = h;
  l.codedWidth = cw;
  l.codedHeight = ch;
  l.cropLeft = 0;
  l.cropTop = 0;
  l.stride = (cw * sampleBytes + bprAlign - 1u) & ~(bprAlign - 1u);
  l.scanlines = (ch + 31u) & ~31u;
  l.yOffset = 0;
  l.uvOffset = l.stride * l.scanlines;
  const uint64_t pic = uint64_t(l.stride) * l.scanlines + uint64_t(l.stride) * (l.scanlines / 2u);
  l.bytes = uint32_t((pic + 4095ull) & ~4095ull);
  l.bitdepth = depth;
  l.format = fmt;
  return l;
}

static zc::SurfaceSpec makeSurface(const zc::LayoutSpec &l, uint64_t p0Off = 0, uint64_t extraTail = 0,
                                   uint64_t planeW = 0, uint64_t planeH = 0)
{
  zc::SurfaceSpec s;
  s.format = l.format;
  s.planes = 2u;
  const uint64_t pw = planeW ? planeW : l.codedWidth;
  const uint64_t ph = planeH ? planeH : l.codedHeight;
  s.plane[0] = {pw, ph, p0Off, l.stride, 0};
  s.plane[1] = {pw / 2u, ph / 2u, p0Off + l.uvOffset, l.stride, 0};
  s.size = p0Off + l.bytes + extraTail;
  return s;
}

static void testZeroCopySlotsAndMetrics()
{
  // 1. Slots::reset() preserves hits/misses/evictions for session-close zc-hits stats (Sm8750Video.cpp:1690).
  {
    zc::Slots slots;
    const uint32_t frameBytes = 3133440u; // 1080p NV12 (765 pages)
    CHECK(slots.configure(frameBytes));
    CHECK(slots.zcOptEnabled);
    int mdA = 1, mdB = 2;
    auto rA = slots.planBind(&mdA, frameBytes);
    CHECK(rA.status == zc::ReserveStatus::Free && rA.slot == 0);
    slots.commit(0, &mdA, 4096, frameBytes, frameBytes / 4096u, &mdA);
    CHECK(slots.releaseInFlight(0));

    uint32_t iova = 0;
    CHECK(slots.tryHit(&mdA, 4096, frameBytes, &iova) == 0 && iova == slots.window.slotIova(0));
    CHECK(slots.hits == 1 && slots.misses == 1);
    CHECK(slots.releaseInFlight(0));

    // 4 KiB-aligned subset reuse hits when zcOptEnabled=true (no redundant unmap/remap).
    const uint32_t smallerBytes = frameBytes - 4096u;
    CHECK(slots.tryHit(&mdA, 4096, smallerBytes, &iova) == 0 && iova == slots.window.slotIova(0));
    CHECK(slots.hits == 2);
    CHECK(slots.releaseInFlight(0));

    // Unaligned or oversized requests must NOT hit.
    CHECK(slots.tryHit(&mdA, 4096, smallerBytes - 16u, &iova) == -1);
    CHECK(slots.tryHit(&mdA, 4096, frameBytes + 4096u, &iova) == -1);

    // Clear slots and call reset(): hits/misses must survive for post-unbind stats accumulation!
    slots.clearSlot(0);
    slots.reset();
    CHECK(slots.window.count == 0 && slots.hits == 2 && slots.misses == 1);

    // Starting the next session via configure() resets counters cleanly.
    CHECK(slots.configure(frameBytes));
    CHECK(slots.hits == 0 && slots.misses == 0);

    // Opt-out (baldur-video-zc-opt=0): subset reuse disabled and reset() clears hits/misses.
    slots.zcOptEnabled = false;
    slots.commit(0, &mdB, 4096, frameBytes, frameBytes / 4096u, &mdB);
    CHECK(slots.releaseInFlight(0));
    CHECK(slots.tryHit(&mdB, 4096, smallerBytes, &iova) == -1);
    CHECK(slots.tryHit(&mdB, 4096, frameBytes, &iova) == 0 && slots.hits == 1);
    CHECK(slots.releaseInFlight(0));
    slots.clearSlot(0);
    slots.reset();
    CHECK(slots.hits == 0 && slots.misses == 0);
  }

  // 2. DirectAttributes::allocationBytes matches CodecGeometry::raw across aligned & non-page-multiple modes.
  const struct {
    uint32_t w, h, cw, ch, depth;
  } attrCases[] = {
      {320, 240, 320, 240, 8},
      {640, 360, 640, 368, 8},
      {640, 480, 640, 480, 8},
      {854, 480, 864, 480, 8},
      {1080, 1920, 1088, 1920, 8},
      {1280, 720, 1280, 720, 8},
      {1280, 720, 1344, 768, 8},
      {1600, 900, 1600, 912, 8},
      {1920, 1080, 1920, 1088, 8},
      {1920, 1080, 1920, 1088, 10},
      {1920, 1090, 1920, 1104, 8},
      {2560, 1440, 2560, 1440, 10},
      {3840, 2160, 3840, 2160, 8},
      {3840, 2160, 3840, 2160, 10},
      {7680, 4320, 7680, 4320, 10},
  };
  for (const auto &c : attrCases) {
    const auto a = zc::directAttributes(c.w, c.h, c.cw, c.ch, c.depth);
    sess::CodecGeometry g;
    CHECK(g.configure(c.depth == 10u ? caps::CodecId::Hevc : caps::CodecId::Avc, c.cw, c.ch, c.depth, true));
    CHECK(a.allocationBytes == g.raw);
    CHECK((a.allocationBytes & 4095u) == 0u);
    CHECK(a.planeAlignment == 4096u);
    CHECK(a.bytesPerRowAlignment == (c.depth == 10u ? 256u : 128u));
  }
}

static void testZeroCopySurfaceEligibilityAndSafety()
{
  // Valid aligned NV12 (420v/420f) & P010 (x420/xf20) including CoreVideo 4 KiB plane-0 offset and Apple 16 KiB tail padding.
  const struct {
    uint32_t w, h, cw, ch, depth, fmt;
    uint64_t p0Off, allocOff, tail;
  } valids[] = {
      {640, 360, 640, 368, 8, zc::kFmtNv12Video, 4096, 0, 0},
      {640, 480, 640, 480, 8, zc::kFmtNv12Video, 4096, 0, 0},
      {854, 480, 864, 480, 8, zc::kFmtNv12Full, 4096, 4096, 12288},
      {1080, 1920, 1088, 1920, 8, zc::kFmtNv12Video, 4096, 0, 4096},
      {1280, 720, 1344, 768, 8, zc::kFmtNv12Video, 0, 0, 0},
      {1920, 1080, 1920, 1088, 8, zc::kFmtNv12Video, 4096, 0, 8192},
      {1920, 1090, 1920, 1104, 8, zc::kFmtNv12Video, 4096, 0, 0},
      {3840, 2160, 3840, 2160, 10, zc::kFmtP010Video, 4096, 4096, 16384},
      {3840, 2160, 3840, 2176, 10, zc::kFmtP010Full, 4096, 0, 0},
      {7680, 4320, 7680, 4320, 10, zc::kFmtP010Video, 4096, 0, 0},
  };
  for (const auto &v : valids) {
    const auto l = makeLayout(v.w, v.h, v.cw, v.ch, v.depth, v.fmt);
    const auto s = makeSurface(l, v.p0Off, v.tail);
    const auto p = zc::evaluateDirectPlan(l, s, v.allocOff, vsmmu::kZeroCopyBytes, true);
    CHECK(p.ok() && p.refused == nullptr);
    CHECK(p.offset == v.allocOff + v.p0Off);
    CHECK(p.pages == l.bytes / 4096u);
  }

  // Relaxed vs strict opt-out on coded-aligned plane dimensions (e.g. 1920x1080 active with 2048x1088 128B-aligned plane width).
  {
    const auto l = makeLayout(1920, 1080, 2048, 1088, 8, zc::kFmtNv12Video);
    const auto s = makeSurface(l, 4096, 0, 2048, 1088);
    CHECK(zc::evaluateDirectPlan(l, s, 0, vsmmu::kZeroCopyBytes, true).ok());
    // With 1920+128 == 2048 both accept; now test 1920x1080 with coded 2080x1088 (aligned to 128 -> 2176):
    const auto lWide = makeLayout(1920, 1080, 2080, 1088, 8, zc::kFmtNv12Video);
    const auto sWide = makeSurface(lWide, 4096, 0, 2080, 1088);
    CHECK(zc::evaluateDirectPlan(lWide, sWide, 0, vsmmu::kZeroCopyBytes, true).ok());
    const auto pStrict = zc::evaluateDirectPlan(lWide, sWide, 0, vsmmu::kZeroCopyBytes, false);
    CHECK(!pStrict.ok() && std::strcmp(pStrict.refused, "geometry") == 0);
  }

  // Security & SMMU page-boundary rejection matrix (every unsafe surface MUST fail closed).
  const auto baseL = makeLayout(3840, 2160, 3840, 2160, 10, zc::kFmtP010Video);
  const auto baseS = makeSurface(baseL, 4096);
  auto expectRefusal = [](const zc::LayoutSpec &l, const zc::SurfaceSpec &s, uint64_t allocOff,
                          uint32_t winBytes, const char *want) {
    const auto p = zc::evaluateDirectPlan(l, s, allocOff, winBytes, true);
    CHECK(!p.ok() && p.refused != nullptr && std::strcmp(p.refused, want) == 0);
  };

  // Format / nonlinear / plane count
  {
    auto s = baseS; s.format = zc::kFmtNv12Video; expectRefusal(baseL, s, 0, vsmmu::kZeroCopyBytes, "format");
    s = baseS; s.planes = 1; expectRefusal(baseL, s, 0, vsmmu::kZeroCopyBytes, "format");
    s = baseS; s.plane[0].nonlinear = 1; expectRefusal(baseL, s, 0, vsmmu::kZeroCopyBytes, "format");
    s = baseS; s.plane[1].nonlinear = 1; expectRefusal(baseL, s, 0, vsmmu::kZeroCopyBytes, "format");
  }
  // Crop origin
  {
    auto l = baseL; l.cropLeft = 2; expectRefusal(l, baseS, 0, vsmmu::kZeroCopyBytes, "crop-origin");
    l = baseL; l.cropTop = 2; expectRefusal(l, baseS, 0, vsmmu::kZeroCopyBytes, "crop-origin");
    l = baseL; l.yOffset = 4096; expectRefusal(l, baseS, 0, vsmmu::kZeroCopyBytes, "crop-origin");
  }
  // Unaligned allocOffset / plane-0
  {
    expectRefusal(baseL, baseS, 64, vsmmu::kZeroCopyBytes, "alloc-offset-unaligned");
    auto s = baseS; s.plane[0].offset = 128; s.plane[1].offset = 128 + baseL.uvOffset; s.size += 128;
    expectRefusal(baseL, s, 0, vsmmu::kZeroCopyBytes, "plane-0-not-on-4KiB");
  }
  // Stride & UV offset mismatch
  {
    auto s = baseS; s.plane[0].stride += 256; expectRefusal(baseL, s, 0, vsmmu::kZeroCopyBytes, "stride");
    s = baseS; s.plane[1].stride -= 256; expectRefusal(baseL, s, 0, vsmmu::kZeroCopyBytes, "stride");
    s = baseS; s.plane[1].offset += 4096; s.size += 4096; expectRefusal(baseL, s, 0, vsmmu::kZeroCopyBytes, "uv-offset");
    s = baseS; s.plane[1].offset = 0; expectRefusal(baseL, s, 0, vsmmu::kZeroCopyBytes, "uv-offset");
  }
  // Short backing & partial last 4 KiB page (SMMU safety: never allow VPU DMA past IOSurface tail!)
  {
    auto s = baseS; s.size -= 4096; expectRefusal(baseL, s, 0, vsmmu::kZeroCopyBytes, "short");

    const auto lHalf = makeLayout(854, 480, 864, 480, 8, zc::kFmtNv12Video);
    const uint64_t exactPic = uint64_t(lHalf.stride) * lHalf.scanlines * 3ull / 2ull;
    CHECK(exactPic == 645120u && lHalf.bytes == 647168u);
    auto sHalf = makeSurface(lHalf, 0);
    sHalf.size = exactPic; // ends at 157.5 pages -> MUST refuse partial-last-frame!
    expectRefusal(lHalf, sHalf, 0, vsmmu::kZeroCopyBytes, "partial-last-frame");
  }
  // Window limit / overflow / bad plane bounds
  {
    expectRefusal(baseL, baseS, 0, baseL.bytes - 4096u, "geometry");
    expectRefusal(baseL, baseS, UINT64_MAX - 4095ull, vsmmu::kZeroCopyBytes, "geometry");
    auto s = baseS; s.size = zc::kMaxDirectSurfaceBytes + 4096ull;
    expectRefusal(baseL, s, 0, vsmmu::kZeroCopyBytes, "geometry");
    s = baseS; s.plane[1].width += 2;
    expectRefusal(baseL, s, 0, vsmmu::kZeroCopyBytes, "geometry");
  }
}

int main()
{
  testVpu4Av1PartialGating();
  testZeroCopySlotsAndMetrics();
  testZeroCopySurfaceEligibilityAndSafety();
  std::printf("video-buf-zc-host: all tests passed (%u checks)\n", gChecks);
  return 0;
}
