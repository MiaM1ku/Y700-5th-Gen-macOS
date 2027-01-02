// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Copyright (c) 2026 Leo Zhang.
// Direction-agnostic SMMU L1[1] external buffer slot cache and minimal session
// zero-copy policy. Portable (tested in bringup_host, geometry_host, vt_contract_host).
#pragma once
#include <stdint.h>
#include "VideoSmmu.h"
#if (defined(KERNEL) || defined(XNU_KERNEL_PRIVATE)) && !defined(VIDEO_ZEROCOPY_HOST_TEST)
#if defined(__has_include)
#if __has_include(<pexpert/pexpert.h>)
#include <pexpert/pexpert.h>
#endif
#endif
#endif

namespace sm8750video {
namespace zerocopy {

constexpr unsigned kMaxSlots = 64u;
constexpr uint64_t kMaxDirectSurfaceBytes = 128ull << 20; // up to 8K P010 IOSurface

// Track G zero-copy optimization toggle (opt-out: baldur-video-zc-opt=0):
//   - preserves hits/misses/evictions across reset() so session-close stats report real zc-hits;
//   - allows 4 KiB-aligned subset-size slot reuse in tryHit() without redundant SMMU remap/TLB sync;
//   - publishes whole-page allocationBytes in DirectAttributes & accepts coded-aligned NV12/P010 planes.
inline bool defaultZcOptEnabled()
{
#if (defined(KERNEL) || defined(XNU_KERNEL_PRIVATE)) && !defined(VIDEO_ZEROCOPY_HOST_TEST)
  uint32_t opt = 1u;
  if (PE_parse_boot_argn("baldur-video-zc-opt", &opt, sizeof(opt)))
    return opt != 0u;
#endif
  return true;
}

struct Window {
  uint32_t base = vsmmu::kZeroCopyBase;
  uint32_t size = vsmmu::kZeroCopyBytes;
  uint32_t stride = 0;
  unsigned count = 0;
  uint32_t slotIova(unsigned slot) const { return base + slot * stride; }
  bool contains(uint32_t iova, uint32_t bytes) const
  {
    if (!count || !bytes || iova < base) return false;
    const uint64_t end = uint64_t(iova) + uint64_t(bytes);
    return end <= uint64_t(base) + uint64_t(count) * stride;
  }
};

// Derive slot stride (4 KiB aligned, no guard pages per Linux iommu-dma) and
// slot count from the session's frame buffer size and window size.
inline Window deriveWindow(uint32_t bufferBytes, uint32_t base = vsmmu::kZeroCopyBase,
                           uint32_t size = vsmmu::kZeroCopyBytes)
{
  Window w;
  w.base = base;
  w.size = size;
  const uint64_t stride = (uint64_t(bufferBytes) + 4095ull) & ~4095ull;
  if (!bufferBytes || !stride || stride > size) return w;
  const uint64_t n = uint64_t(size) / stride;
  w.stride = uint32_t(stride);
  w.count = n > kMaxSlots ? kMaxSlots : unsigned(n);
  return w;
}

// Lifetime invariant:
// A slot's SMMU L3 PTEs share the exact lifetime of its IOMemoryDescriptor::prepare().
// Unbind MUST run in strict order:
//   firmware no longer holds the buffer (after FBD, or after STOP/flush ack; never while inFlight)
//   -> vsmmu::unmap() -> barrier -> per-bank vsmmu::tlbSync() (no globalSync, no Sm8750AppsSmmuGuard)
//   -> complete() / release().
struct Slot {
  const void *md = nullptr;
  uint64_t offset = 0;
  uint32_t iova = 0, bytes = 0;
  unsigned pages = 0;
  uint64_t lastUse = 0;
  bool active = false, inFlight = false;
  void *handle = nullptr;
};

enum class ReserveStatus : uint8_t { Free, Evict, Busy, Full, Invalid };

struct Reserve {
  ReserveStatus status = ReserveStatus::Invalid;
  int slot = -1;
  void *evictedHandle = nullptr;
  uint32_t evictedIova = 0;
  unsigned evictedPages = 0;
};

struct Slots {
  Window window;
  Slot entries[kMaxSlots] = {};
  uint64_t clock = 0, hits = 0, misses = 0, evictions = 0;
  uint64_t restored = 0, leaked = 0, tlbFailures = 0;
  bool zcOptEnabled = true;

  unsigned activeCount() const
  {
    unsigned n = 0;
    for (unsigned i = 0; i < window.count && i < kMaxSlots; ++i)
      if (entries[i].active) ++n;
    return n;
  }

  bool anyInFlight() const
  {
    for (unsigned i = 0; i < window.count && i < kMaxSlots; ++i)
      if (entries[i].active && entries[i].inFlight) return true;
    return false;
  }

  bool configure(uint32_t bufferBytes, uint32_t base = vsmmu::kZeroCopyBase,
                 uint32_t size = vsmmu::kZeroCopyBytes)
  {
    if (activeCount() != 0) return false;
    window = deriveWindow(bufferBytes, base, size);
    clock = hits = misses = evictions = restored = leaked = tlbFailures = 0;
    zcOptEnabled = defaultZcOptEnabled();
    for (auto &e : entries) e = Slot{};
    return window.count > 0;
  }

  // Keyed strictly by retained IOMemoryDescriptor* (plus offset/bytes), never
  // surfaceId or first-page PA: a retained descriptor is never reallocated.
  int tryHit(const void *md, uint64_t offset, uint32_t bytes, uint32_t *outIova)
  {
    if (outIova) *outIova = 0;
    if (!md || !bytes || (bytes & 4095u) || !window.count) return -1;
    for (unsigned i = 0; i < window.count; ++i) {
      auto &e = entries[i];
      if (!e.active || e.md != md || e.offset != offset) continue;
      const bool sizeMatch = zcOptEnabled ? (bytes <= e.bytes) : (bytes == e.bytes);
      if (!sizeMatch) continue;
      if (e.inFlight) return -2;
      e.inFlight = true;
      e.lastUse = ++clock;
      ++hits;
      if (outIova) *outIova = e.iova;
      return int(i);
    }
    return -1;
  }

  Reserve planBind(const void *md, uint32_t bytes) const
  {
    Reserve r;
    if (!md || !bytes || (bytes & 4095u) || !window.count || bytes > window.stride) return r;
    for (unsigned i = 0; i < window.count; ++i) {
      const auto &e = entries[i];
      if (!e.active || e.md != md) continue;
      if (e.inFlight) { r.status = ReserveStatus::Busy; return r; }
      r.status = ReserveStatus::Evict;
      r.slot = int(i);
      r.evictedHandle = e.handle;
      r.evictedIova = e.iova;
      r.evictedPages = e.pages;
      return r;
    }
    for (unsigned i = 0; i < window.count; ++i) {
      if (!entries[i].active) {
        r.status = ReserveStatus::Free;
        r.slot = int(i);
        return r;
      }
    }
    int victim = -1;
    uint64_t oldest = UINT64_MAX;
    for (unsigned i = 0; i < window.count; ++i) {
      if (!entries[i].inFlight && entries[i].lastUse < oldest) {
        oldest = entries[i].lastUse;
        victim = int(i);
      }
    }
    if (victim < 0) { r.status = ReserveStatus::Full; return r; }
    r.status = ReserveStatus::Evict;
    r.slot = victim;
    r.evictedHandle = entries[victim].handle;
    r.evictedIova = entries[victim].iova;
    r.evictedPages = entries[victim].pages;
    return r;
  }

  void commit(unsigned slot, const void *md, uint64_t offset, uint32_t bytes,
              unsigned pages, void *handle)
  {
    if (slot >= window.count) return;
    auto &e = entries[slot];
    e.md = md;
    e.offset = offset;
    e.iova = window.slotIova(slot);
    e.bytes = bytes;
    e.pages = pages;
    e.lastUse = ++clock;
    e.active = true;
    e.inFlight = true;
    e.handle = handle;
    ++misses;
  }

  void clearSlot(unsigned slot)
  {
    if (slot < kMaxSlots) entries[slot] = Slot{};
  }

  bool releaseInFlight(unsigned slot)
  {
    if (slot >= window.count || !entries[slot].active || !entries[slot].inFlight) return false;
    entries[slot].inFlight = false;
    return true;
  }

  bool canUnbind(unsigned slot) const
  {
    return slot < window.count && entries[slot].active && !entries[slot].inFlight;
  }

  void markAllIdle()
  {
    for (unsigned i = 0; i < window.count && i < kMaxSlots; ++i)
      entries[i].inFlight = false;
  }

  void reset()
  {
    if (activeCount() != 0) return;
    window = Window{};
    clock = 0;
    if (!zcOptEnabled) {
      hits = misses = evictions = 0;
    }
  }
};

// CoreVideo pixel buffer attributes matching SM8750/SM8850 Iris linear NV12/P010
// alignment (Linux iris_buffer.c:17-24, 66-141) and 4 KiB SMMU pages.
struct DirectAttributes {
  uint32_t bytesPerRowAlignment = 0;
  uint32_t planeAlignment = 0;
  uint32_t extendedPixelsBottom = 0;
  uint32_t extendedPixelsRight = 0;
  uint32_t allocationBytes = 0; // whole 4 KiB pages matching VPU RAW frame size
};

inline DirectAttributes directAttributes(uint32_t width, uint32_t height, uint32_t codedWidth,
                                         uint32_t codedHeight, uint32_t depth)
{
  DirectAttributes a;
  const uint32_t bprAlign = depth == 10 ? 256u : 128u;
  const uint32_t sampleBytes = depth == 10 ? 2u : 1u;
  const uint32_t wantW = codedWidth > width ? codedWidth : width;
  const uint32_t wantH = codedHeight > height ? codedHeight : height;
  const uint32_t scanlines = (wantH + 31u) & ~31u;
  const uint32_t activeStride = (width * sampleBytes + bprAlign - 1u) & ~(bprAlign - 1u);
  const uint32_t codedStride = (wantW * sampleBytes + bprAlign - 1u) & ~(bprAlign - 1u);
  const uint64_t picBytes = uint64_t(codedStride) * (uint64_t(scanlines) + uint64_t(scanlines / 2u));
  const uint64_t allocBytes = (picBytes + 4095ull) & ~4095ull;
  a.bytesPerRowAlignment = bprAlign;
  a.planeAlignment = 4096u;
  a.extendedPixelsBottom = scanlines > height ? (scanlines - height) : 0u;
  a.extendedPixelsRight = codedStride > activeStride ? (wantW - width) : 0u;
  a.allocationBytes = allocBytes <= UINT32_MAX ? uint32_t(allocBytes) : 0u;
  return a;
}

struct DirectPlan {
  uint64_t offset = 0;
  uint32_t pages = 0;
  const char *refused = nullptr;
  bool ok() const { return !refused; }
};

constexpr uint32_t kFmtNv12Video = 0x34323076u; // '420v'
constexpr uint32_t kFmtNv12Full  = 0x34323066u; // '420f'
constexpr uint32_t kFmtP010Video = 0x78343230u; // 'x420'
constexpr uint32_t kFmtP010Full  = 0x78663230u; // 'xf20'

inline bool isSupportedLinearFormat(uint32_t fmt, uint32_t depth)
{
  if (depth == 10u) return fmt == kFmtP010Video || fmt == kFmtP010Full;
  if (depth == 8u) return fmt == kFmtNv12Video || fmt == kFmtNv12Full;
  return false;
}

struct PlaneSpec {
  uint64_t width = 0, height = 0, offset = 0, stride = 0;
  uint32_t nonlinear = 0;
};

struct SurfaceSpec {
  uint64_t size = 0;
  uint32_t format = 0, planes = 0;
  PlaneSpec plane[2] = {};
};

struct LayoutSpec {
  uint32_t width = 0, height = 0, codedWidth = 0, codedHeight = 0;
  uint32_t cropLeft = 0, cropTop = 0;
  uint32_t stride = 0, scanlines = 0;
  uint32_t yOffset = 0, uvOffset = 0, bytes = 0;
  uint32_t bitdepth = 8, format = 0;
};

inline bool planeExtentValid(uint64_t offset, uint64_t stride, uint64_t rows, uint64_t rowBytes, uint64_t size)
{
  return rows && rowBytes && stride >= rowBytes && offset <= size &&
         rowBytes <= size - offset && rows - 1ull <= (size - offset - rowBytes) / stride;
}

// Validate NV12/P010 IOSurface eligibility for direct SMMU L1[1] VPU writes while keeping
// every 4 KiB page-boundary, alignment, stride, UV offset, and plane-bounds check rock-solid.
inline DirectPlan evaluateDirectPlan(const LayoutSpec &l, const SurfaceSpec &s, uint64_t allocOffset = 0,
                                     uint32_t maxSlotBytes = vsmmu::kZeroCopyBytes,
                                     bool relaxedOpt = defaultZcOptEnabled())
{
  DirectPlan p;
  if (!isSupportedLinearFormat(l.format, l.bitdepth) || s.format != l.format || s.planes != 2u ||
      s.plane[0].nonlinear || s.plane[1].nonlinear) {
    p.refused = "format";
    return p;
  }
  if (l.cropLeft != 0u || l.cropTop != 0u || l.yOffset != 0u) {
    p.refused = "crop-origin";
    return p;
  }
  const bool ten = (l.bitdepth == 10u);
  const uint32_t sampleBytes = ten ? 2u : 1u;
  const uint32_t bprAlign = ten ? 256u : 128u;
  if (!l.width || !l.height || (l.width & 1u) || (l.height & 1u) ||
      l.codedWidth < l.width || l.codedHeight < l.height ||
      (l.codedWidth & 1u) || (l.codedHeight & 1u)) {
    p.refused = "geometry";
    return p;
  }
  const uint32_t expectedStride = (l.codedWidth * sampleBytes + bprAlign - 1u) & ~(bprAlign - 1u);
  const uint32_t expectedScanlines = (l.codedHeight + 31u) & ~31u;
  const uint64_t expectedUv = uint64_t(expectedStride) * expectedScanlines;
  const uint64_t picture = expectedUv + uint64_t(expectedStride) * (expectedScanlines / 2u);
  const uint64_t minRawBytes = (picture + 4095ull) & ~4095ull;
  if (!l.bytes || (l.bytes & 4095u) || l.bytes < minRawBytes ||
      (maxSlotBytes && l.bytes > maxSlotBytes) || l.bytes > kMaxDirectSurfaceBytes ||
      l.stride != expectedStride || l.scanlines != expectedScanlines || l.uvOffset != expectedUv ||
      !s.size || s.size > kMaxDirectSurfaceBytes) {
    p.refused = "geometry";
    return p;
  }
  if (allocOffset & 4095ull) {
    p.refused = "alloc-offset-unaligned";
    return p;
  }
  const uint64_t p0Off = s.plane[0].offset;
  if (p0Off & 4095ull) {
    p.refused = "plane-0-not-on-4KiB";
    return p;
  }
  if (s.plane[0].stride != l.stride || s.plane[1].stride != l.stride) {
    p.refused = "stride";
    return p;
  }
  if (s.plane[1].offset < p0Off || (s.plane[1].offset - p0Off) != l.uvOffset) {
    p.refused = "uv-offset";
    return p;
  }
  if (s.size < p0Off || (s.size - p0Off) < picture) {
    p.refused = "short";
    return p;
  }
  // SMMU maps whole 4 KiB pages: refuse surfaces whose backing ends mid-page before l.bytes.
  if ((s.size - p0Off) / 4096ull < l.bytes / 4096u) {
    p.refused = "partial-last-frame";
    return p;
  }
  // Validate plane dimensions & non-overlapping active bounds.
  const uint64_t activeRowBytes = uint64_t(l.width) * sampleBytes;
  const uint64_t alignedW = (uint64_t(l.codedWidth) + 127ull) & ~127ull;
  const uint64_t maxPlaneW = relaxedOpt
      ? ((alignedW > uint64_t(l.width) + 128ull) ? alignedW : (uint64_t(l.width) + 128ull))
      : (uint64_t(l.width) + 128ull);
  const uint64_t maxPlaneH = relaxedOpt
      ? ((uint64_t(expectedScanlines) > ((uint64_t(l.height) + 95ull) & ~31ull))
             ? uint64_t(expectedScanlines)
             : ((uint64_t(l.height) + 95ull) & ~31ull))
      : ((uint64_t(l.height) + 95ull) & ~31ull);
  if (s.plane[0].width < l.width || s.plane[0].width > maxPlaneW || (s.plane[0].width & 1ull) ||
      s.plane[0].height < l.height || s.plane[0].height > maxPlaneH || (s.plane[0].height & 1ull) ||
      s.plane[1].width != s.plane[0].width / 2ull || s.plane[1].height != s.plane[0].height / 2ull ||
      !planeExtentValid(s.plane[0].offset, s.plane[0].stride, l.height, activeRowBytes, s.size) ||
      !planeExtentValid(s.plane[1].offset, s.plane[1].stride, l.height / 2u, activeRowBytes, s.size) ||
      s.plane[1].offset < s.plane[0].offset + uint64_t(l.height - 1u) * s.plane[0].stride + activeRowBytes) {
    p.refused = "geometry";
    return p;
  }
  if (allocOffset > UINT64_MAX - p0Off) {
    p.refused = "geometry";
    return p;
  }
  p.offset = allocOffset + p0Off;
  p.pages = l.bytes / 4096u;
  return p;
}

} // namespace zerocopy
} // namespace sm8750video
