// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure portable external DisplayPort display geometry, EDID mode filtering, IOAV timing
// packing, and refresh-bound logic for NativeGopDisplay's secondary external instance.
// Zero kernel headers; host-tested in NativeGopDisplay/tests/gop_host.cpp.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "BaldurDpClient.h"
#include "GopRefresh.h"

namespace gopext {

constexpr uint32_t kMaxExtWidth = 3840u;
constexpr uint32_t kMaxExtHeight = 2400u;
constexpr uint32_t kMinExtWidth = 640u;
constexpr uint32_t kMinExtHeight = 480u;
constexpr uint32_t kFallbackWidth = 1920u;
constexpr uint32_t kFallbackHeight = 1080u;
constexpr uint32_t kFallbackRefreshHz = 60u;
constexpr uint32_t kFallbackWidthMm = 600u;
constexpr uint32_t kFallbackHeightMm = 340u;
constexpr uint32_t kUnpluggedMinHz = 24u;
constexpr uint32_t kUnpluggedMaxHz = 165u;
constexpr uint64_t kScanoutAlign = 0x10000ULL;  // 64 KiB guard alignment above primary panel FB
constexpr uint32_t kStrideAlign = 64u;          // DPU 13.0 DMA0/DMA1 burst-friendly row pitch
constexpr uint32_t kMaxSrcPipeWidth = 8192u;    // Allows native 3440x1440 and 2x HiDPI backing
constexpr uint32_t kMaxSrcPipeHeight = 4320u;

struct ExtScanoutWindow {
    uint64_t phys = 0;
    uint64_t size = 0;
    bool valid = false;
};

constexpr uint64_t alignUp64(uint64_t value, uint64_t align)
{
    return align ? ((value + align - 1ULL) & ~(align - 1ULL)) : value;
}

constexpr uint32_t alignedStride(uint32_t width)
{
    const uint64_t raw = static_cast<uint64_t>(width) * 4ULL;
    const uint64_t aligned = (raw + kStrideAlign - 1ULL) & ~uint64_t(kStrideAlign - 1ULL);
    return static_cast<uint32_t>(aligned);
}

constexpr bool rangesOverlap(uint64_t aStart, uint64_t aSize, uint64_t bStart, uint64_t bSize)
{
    if (!aSize || !bSize)
        return false;
    const uint64_t aEnd = aStart + aSize;
    const uint64_t bEnd = bStart + bSize;
    if (aEnd < aStart || bEnd < bStart)
        return true;
    return aStart < bEnd && bStart < aEnd;
}

// Carve the external DP scanout window out of the upper unused half of splash_region
// (e.g. 0xfde20000..0xff300000 = 20.875 MiB on baldur), strictly disjoint from the
// built-in panel framebuffer and within 32-bit identity DPU IOVA range (< 4 GiB).
constexpr ExtScanoutWindow computeExtScanout(uint64_t splashBase, uint64_t splashSize,
                                             uint64_t primaryPhys, uint64_t primaryBytes,
                                             uint64_t overrideBase = 0, uint64_t overrideSize = 0)
{
    ExtScanoutWindow out{};
    uint64_t base = 0;
    uint64_t size = 0;
    if (overrideBase && overrideSize) {
        base = overrideBase;
        size = overrideSize;
    } else if (splashBase && splashSize) {
        const uint64_t regionEnd = splashBase + splashSize;
        if (regionEnd <= splashBase)
            return out;
        uint64_t start = splashBase;
        if (primaryBytes && rangesOverlap(splashBase, splashSize, primaryPhys, primaryBytes)) {
            const uint64_t primaryEnd = primaryPhys + primaryBytes;
            if (primaryEnd < primaryPhys || primaryEnd >= regionEnd)
                return out;
            start = primaryEnd;
        }
        base = alignUp64(start, kScanoutAlign);
        if (base >= regionEnd)
            return out;
        size = regionEnd - base;
    } else {
        return out;
    }
    const uint64_t minBytes = uint64_t(alignedStride(kMinExtWidth)) * kMinExtHeight;
    if (!base || size < minBytes)
        return out;
    if (base + size < base || (base + size) > 0x100000000ULL)
        return out;
    if (rangesOverlap(base, size, primaryPhys, primaryBytes))
        return out;
    out.phys = base;
    out.size = size;
    out.valid = true;
    return out;
}

struct ExtMode {
    uint32_t timingId = 0;
    uint32_t score = 0;
    uint32_t dpModeIndex = 0;
    uint32_t rowBytes = 0;
    uint32_t refreshHz = 60;
    baldurdp::BaldurDpModeDesc desc{};
};

struct ExtModeTable {
    unsigned count = 0;
    unsigned initialIdx = 0;
    ExtMode modes[baldurdp::kMaxModes]{};
};

constexpr uint32_t roundedHz(uint32_t refresh16_16)
{
    const uint32_t hz = (refresh16_16 + 0x8000u) >> 16;
    if (hz < 24u)
        return 24u;
    if (hz > 240u)
        return 240u;
    return hz;
}

constexpr bool modeFitsBudget(const baldurdp::BaldurDpModeDesc &m, uint64_t maxScanoutBytes,
                              uint32_t maxWidth = kMaxExtWidth, uint32_t maxHeight = kMaxExtHeight)
{
    if (m.hActive < kMinExtWidth || m.hActive > maxWidth)
        return false;
    if (m.vActive < kMinExtHeight || m.vActive > maxHeight)
        return false;
    if (m.hTotal <= m.hActive || m.vTotal <= m.vActive)
        return false;
    if (!m.pixelHz || m.refresh16_16 < (24u << 16) || m.refresh16_16 > (240u << 16))
        return false;
    const uint64_t stride = alignedStride(m.hActive);
    const uint64_t bytes = stride * m.vActive;
    return bytes != 0 && bytes <= maxScanoutBytes;
}

constexpr ExtModeTable buildExtModes(const baldurdp::BaldurDpDisplayInfo &info, uint64_t maxScanoutBytes,
                                     uint32_t baseTimingId = 1000u,
                                     uint32_t maxWidth = kMaxExtWidth, uint32_t maxHeight = kMaxExtHeight)
{
    ExtModeTable table{};
    const uint32_t rawCount = info.modeCount > baldurdp::kMaxModes ? baldurdp::kMaxModes : info.modeCount;
    bool matchedActive = false;
    for (uint32_t i = 0; i < rawCount && table.count < baldurdp::kMaxModes; ++i) {
        const baldurdp::BaldurDpModeDesc &m = info.modes[i];
        if (!modeFitsBudget(m, maxScanoutBytes, maxWidth, maxHeight))
            continue;
        ExtMode &dst = table.modes[table.count];
        dst.timingId = baseTimingId + table.count;
        dst.dpModeIndex = i;
        dst.rowBytes = alignedStride(m.hActive);
        dst.refreshHz = roundedHz(m.refresh16_16);
        dst.desc = m;
        if (i == info.activeModeIdx) {
            table.initialIdx = table.count;
            matchedActive = true;
        }
        ++table.count;
    }
    for (unsigned i = 0; i < table.count; ++i)
        table.modes[i].score = (table.count - i) * 1000u;
    if (!matchedActive)
        table.initialIdx = 0;
    return table;
}

constexpr ExtModeTable fallbackExtModes(uint64_t maxScanoutBytes, uint32_t baseTimingId = 1000u)
{
    ExtModeTable table{};
    const uint32_t w = (uint64_t(alignedStride(kFallbackWidth)) * kFallbackHeight <= maxScanoutBytes)
                           ? kFallbackWidth
                           : kMinExtWidth;
    const uint32_t h = (w == kFallbackWidth) ? kFallbackHeight : kMinExtHeight;
    ExtMode &m = table.modes[0];
    m.timingId = baseTimingId;
    m.score = 1000u;
    m.dpModeIndex = baldurdp::kKeepActiveMode;
    m.rowBytes = alignedStride(w);
    m.refreshHz = kFallbackRefreshHz;
    m.desc.hActive = static_cast<uint16_t>(w);
    m.desc.hSyncWidth = 44u;
    m.desc.hBackPorch = 148u;
    m.desc.hFrontPorch = 88u;
    m.desc.hTotal = static_cast<uint16_t>(w + 44u + 148u + 88u);
    m.desc.vActive = static_cast<uint16_t>(h);
    m.desc.vSyncWidth = 5u;
    m.desc.vBackPorch = 36u;
    m.desc.vFrontPorch = 4u;
    m.desc.vTotal = static_cast<uint16_t>(h + 5u + 36u + 4u);
    m.desc.hSyncPos = 1u;
    m.desc.vSyncPos = 1u;
    m.desc.pixelHz = uint32_t(uint64_t(m.desc.hTotal) * m.desc.vTotal * kFallbackRefreshHz);
    m.desc.refresh16_16 = kFallbackRefreshHz << 16;
    table.count = 1u;
    table.initialIdx = 0u;
    return table;
}

constexpr const ExtMode *findExtModeByTimingId(const ExtModeTable &table, uint32_t timingId)
{
    for (unsigned i = 0; i < table.count; ++i) {
        if (table.modes[i].timingId == timingId)
            return &table.modes[i];
    }
    return nullptr;
}

struct RefreshBounds {
    uint32_t minHz = kUnpluggedMinHz;
    uint32_t maxHz = kUnpluggedMaxHz;
};

constexpr RefreshBounds extRefreshBounds(const ExtModeTable &table, bool connected)
{
    if (!connected || !table.count)
        return {kUnpluggedMinHz, kUnpluggedMaxHz};
    uint32_t lo = 240u;
    uint32_t hi = 24u;
    for (unsigned i = 0; i < table.count; ++i) {
        const uint32_t hz = table.modes[i].refreshHz;
        if (hz < lo)
            lo = hz;
        if (hz > hi)
            hi = hz;
    }
    if (lo > hi)
        return {kFallbackRefreshHz, kFallbackRefreshHz};
    return {lo, hi};
}

// Fill IOMFB::RefreshTimingAttributes (6 words) covering [minHz, maxHz].
// Remember minInterval corresponds to maxHz (shortest frame period) and maxInterval to minHz.
template <class NsToAbs>
bool rangeRefreshAttributes(uint32_t minHz, uint32_t maxHz, NsToAbs nsToAbs, uint64_t words[goprefresh::kWords])
{
    if (minHz < 24u || maxHz > 240u || minHz > maxHz)
        return false;
    words[goprefresh::kMinFixed] = goprefresh::periodFixed(maxHz);
    words[goprefresh::kMinAbs] = nsToAbs(goprefresh::periodNs(maxHz));
    words[goprefresh::kMaxFixed] = goprefresh::periodFixed(minHz);
    words[goprefresh::kMaxAbs] = nsToAbs(goprefresh::periodNs(minHz));
    words[goprefresh::kStepFixed] = 0;
    words[goprefresh::kStepAbs] = 0;
    return true;
}

// Pack the 80-byte IOAVVideoTimingData structure expected by IOAVVideoTimingElement::withData.
inline void fillIoavTimingData(const baldurdp::BaldurDpModeDesc &m, uint8_t data[80])
{
    memset(data, 0, 80);
    auto put32 = [&](size_t off, uint32_t v) { memcpy(data + off, &v, sizeof(v)); };
    put32(4, m.hTotal);
    put32(8, m.hActive);
    put32(12, m.hSyncWidth);
    put32(16, m.hBackPorch);
    put32(20, m.hFrontPorch);
    put32(28, m.hSyncPos ? 1u : 0u);
    put32(36, m.vTotal);
    put32(40, m.vActive);
    put32(44, m.vSyncWidth);
    put32(48, m.vBackPorch);
    put32(52, m.vFrontPorch);
    put32(56, m.refresh16_16);
    put32(60, m.vSyncPos ? 1u : 0u);
    put32(68, m.pixelHz);
}

inline void sanitizeMfgCode(const char in[4], char out[4])
{
    bool ok = true;
    for (unsigned i = 0; i < 3; ++i) {
        const char c = in ? in[i] : '\0';
        if (c < 'A' || c > 'Z')
            ok = false;
    }
    if (ok) {
        out[0] = in[0];
        out[1] = in[1];
        out[2] = in[2];
        out[3] = '\0';
    } else {
        out[0] = 'E';
        out[1] = 'X';
        out[2] = 'T';
        out[3] = '\0';
    }
}

inline void sanitizeProductName(const char in[32], char out[32])
{
    size_t len = 0;
    if (in) {
        for (size_t i = 0; i < 31 && in[i] != '\0'; ++i) {
            const unsigned char ch = static_cast<unsigned char>(in[i]);
            if (ch >= 0x20u && ch < 0x7fu)
                out[len++] = static_cast<char>(ch);
        }
    }
    while (len > 0 && out[len - 1] == ' ')
        --len;
    if (len == 0) {
        static constexpr char kDef[] = "Baldur External Display";
        memcpy(out, kDef, sizeof(kDef));
        return;
    }
    out[len] = '\0';
}

}  // namespace gopext
