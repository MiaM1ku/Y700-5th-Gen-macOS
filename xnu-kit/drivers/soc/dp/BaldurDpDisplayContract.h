// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable kernel-to-kernel ABI contract between Sm8750Dp (SM8850 DP Alt Mode) and an external
// IOMobileFramebufferLegacy consumer (e.g. NativeGopDisplay secondary instance).
// Zero kernel-header dependencies and zero implicit padding so both drivers can share or mirror
// exact byte layouts via IOService::callPlatformFunction without symbol linkage.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "DpEdid.h"
#include "DpExternalModes.h"

namespace sm8750dp::baldur {

constexpr uint32_t kBaldurDpDisplayContractVersion = 1u;
constexpr uint32_t kBaldurDpMaxDisplayModes = uint32_t(DpExternalModes::kMaxModes);
constexpr uint32_t kBaldurDpKeepActiveMode = 0xffffffffu;

// callPlatformFunction names exported by Sm8750Dp when baldur-dp >= 1:
//   "BaldurDpRegisterDisplay" : p1 = BaldurDpDisplayCallback (or nullptr), p2 = void *ctx
//   "BaldurDpGetDisplayInfo"  : p1 = BaldurDpDisplayInfo *out
//   "BaldurDpSetMode"         : p1 = const BaldurDpModeRequest *req
constexpr const char kBaldurDpFnRegisterDisplay[] = "BaldurDpRegisterDisplay";
constexpr const char kBaldurDpFnGetDisplayInfo[] = "BaldurDpGetDisplayInfo";
constexpr const char kBaldurDpFnSetMode[] = "BaldurDpSetMode";

// Invoked on Sm8750Dp's worker thread (NEVER inside workLock or an interrupt) whenever the external
// DP stream becomes connected/re-trained (connected=1) or disconnected (connected=0).
using BaldurDpDisplayCallback = void (*)(void *ctx, uint32_t generation, uint32_t connected);

struct BaldurDpDisplayMode {
  uint16_t hTotal;
  uint16_t hActive;
  uint16_t hSyncWidth;
  uint16_t hBackPorch;
  uint16_t hFrontPorch;
  uint16_t vTotal;
  uint16_t vActive;
  uint16_t vSyncWidth;
  uint16_t vBackPorch;
  uint16_t vFrontPorch;
  uint8_t hSyncPos;
  uint8_t vSyncPos;
  uint8_t reserved[2];
  uint32_t pixelHz;
  uint32_t refresh16_16;
};
static_assert(sizeof(BaldurDpDisplayMode) == 32u, "BaldurDpDisplayMode ABI size");

struct BaldurDpDisplayInfo {
  uint32_t size;          // caller sets sizeof(BaldurDpDisplayInfo)
  uint32_t version;       // caller sets kBaldurDpDisplayContractVersion (1)
  uint32_t generation;    // incremented on every connect / re-train / disconnect
  uint32_t connected;     // 1 when DP stream is active, 0 otherwise
  uint32_t activeModeIdx; // active index in modes[0..modeCount-1]
  uint32_t modeCount;     // <= kBaldurDpMaxDisplayModes (16)
  uint16_t widthMm;       // EDID physical width in mm (0 if unknown)
  uint16_t heightMm;      // EDID physical height in mm (0 if unknown)
  uint16_t mfgId;         // EDID raw 16-bit big-endian manufacturer ID ((b8 << 8) | b9)
  uint16_t productId;     // EDID raw 16-bit little-endian product code
  uint32_t serialNumber;  // EDID raw 32-bit little-endian serial number
  uint8_t mfgWeek;        // EDID byte 16
  uint8_t mfgYear;        // EDID byte 17 (year - 1990)
  uint8_t reserved0[2];
  char mfgCode[4];        // NUL-terminated 3-letter PNP ID (e.g. "XMI")
  char productName[32];   // NUL-terminated monitor name from EDID 0xfc descriptor (fallback "Baldur DP")
  BaldurDpDisplayMode modes[kBaldurDpMaxDisplayModes];
};
static_assert(sizeof(BaldurDpDisplayInfo) == 588u, "BaldurDpDisplayInfo ABI size");
static_assert(offsetof(BaldurDpDisplayInfo, widthMm) == 24u, "BaldurDpDisplayInfo widthMm offset");
static_assert(offsetof(BaldurDpDisplayInfo, serialNumber) == 32u, "BaldurDpDisplayInfo serialNumber offset");
static_assert(offsetof(BaldurDpDisplayInfo, mfgCode) == 40u, "BaldurDpDisplayInfo mfgCode offset");
static_assert(offsetof(BaldurDpDisplayInfo, productName) == 44u, "BaldurDpDisplayInfo productName offset");
static_assert(offsetof(BaldurDpDisplayInfo, modes) == 76u, "BaldurDpDisplayInfo modes offset");

struct BaldurDpModeRequest {
  uint32_t size;      // caller sets sizeof(BaldurDpModeRequest)
  uint32_t version;   // caller sets kBaldurDpDisplayContractVersion (1)
  uint32_t modeIndex; // kBaldurDpKeepActiveMode (UINT32_MAX) or [0..modeCount-1]
  uint32_t fbIova;    // 0 = keep current scanout fbIova
  uint32_t fbWidth;   // 0 = use selected/active mode hActive
  uint32_t fbHeight;  // 0 = use selected/active mode vActive
  uint32_t fbStride;  // 0 = fbWidth * 4
};
static_assert(sizeof(BaldurDpModeRequest) == 28u, "BaldurDpModeRequest ABI size");

// Extract NUL-terminated display product name from EDID base block descriptor 0xfc (fallback "Baldur DP").
inline void extractEdidProductName(const uint8_t *edidRaw, size_t edidLen, char out[32])
{
  static constexpr char kFallback[] = "Baldur DP";
  memset(out, 0, 32u);
  if (edidRaw && edidLen >= kEdidBlockBytes) {
    for (size_t off = 54u; off <= 108u; off += 18u) {
      const uint8_t *d = edidRaw + off;
      if (d[0] == 0u && d[1] == 0u && d[2] == 0u && d[3] == 0xfcu && d[4] == 0u) {
        size_t len = 0;
        for (size_t i = 0; i < 13u; ++i) {
          const uint8_t ch = d[5u + i];
          if (ch == 0x0au || ch == 0x00u) break;
          if (ch >= 0x20u && ch < 0x7fu) out[len++] = char(ch);
        }
        while (len > 0u && out[len - 1u] == ' ') --len;
        out[len] = '\0';
        if (len > 0u) return;
      }
    }
  }
  memcpy(out, kFallback, sizeof(kFallback));
}

inline void fillDisplayInfo(BaldurDpDisplayInfo &out, uint32_t generation, bool connected,
                            uint32_t activeModeIdx, const DpExternalModes &modes,
                            const EdidInfo &edid, const uint8_t *edidRaw, size_t edidLen)
{
  const uint32_t reqSize = out.size;
  const uint32_t reqVer = out.version;
  memset(&out, 0, sizeof(out));
  out.size = reqSize;
  out.version = reqVer;
  out.generation = generation;
  out.connected = connected ? 1u : 0u;
  if (!connected) return;

  const uint32_t count = uint32_t(modes.count <= kBaldurDpMaxDisplayModes ? modes.count : kBaldurDpMaxDisplayModes);
  out.modeCount = count;
  out.activeModeIdx = (count > 0u && activeModeIdx < count) ? activeModeIdx : 0u;
  out.widthMm = edid.widthMm;
  out.heightMm = edid.heightMm;
  memcpy(out.mfgCode, edid.manufacturer, sizeof(out.mfgCode));
  out.mfgCode[3] = '\0';

  if (edidRaw && edidLen >= kEdidBlockBytes) {
    out.mfgId = uint16_t((uint16_t(edidRaw[8]) << 8) | edidRaw[9]);
    out.productId = uint16_t(uint16_t(edidRaw[10]) | (uint16_t(edidRaw[11]) << 8));
    out.serialNumber = uint32_t(edidRaw[12]) | (uint32_t(edidRaw[13]) << 8) |
                       (uint32_t(edidRaw[14]) << 16) | (uint32_t(edidRaw[15]) << 24);
    out.mfgWeek = edidRaw[16];
    out.mfgYear = edidRaw[17];
  } else {
    out.productId = edid.productCode;
  }
  extractEdidProductName(edidRaw, edidLen, out.productName);

  for (uint32_t i = 0; i < count; ++i) {
    const DpExternalTiming &src = modes.modes[i];
    BaldurDpDisplayMode &dst = out.modes[i];
    dst.hTotal = src.horizontal.total;
    dst.hActive = src.horizontal.active;
    dst.hSyncWidth = src.horizontal.syncWidth;
    dst.hBackPorch = src.horizontal.backPorch;
    dst.hFrontPorch = src.horizontal.frontPorch;
    dst.vTotal = src.vertical.total;
    dst.vActive = src.vertical.active;
    dst.vSyncWidth = src.vertical.syncWidth;
    dst.vBackPorch = src.vertical.backPorch;
    dst.vFrontPorch = src.vertical.frontPorch;
    dst.hSyncPos = src.horizontal.positiveSync ? 1u : 0u;
    dst.vSyncPos = src.vertical.positiveSync ? 1u : 0u;
    dst.pixelHz = src.pixelHz;
    dst.refresh16_16 = src.refresh16_16;
  }
}

}  // namespace sm8750dp::baldur
