// SPDX-License-Identifier: BSD-2-Clause-Patent
// NativeGopDisplay <-> Sm8750Dp callPlatformFunction contract (v1).
// Header-only POD ABI with zero kext link dependency; byte-identical to
// drivers/soc/dp/BaldurDpDisplayContract.h (verified via size and offset static_asserts).
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace baldurdp {

constexpr const char *kDpServiceClass = "Sm8750Dp";
constexpr const char *kFnRegisterDisplay = "BaldurDpRegisterDisplay";
constexpr const char *kFnGetDisplayInfo = "BaldurDpGetDisplayInfo";
constexpr const char *kFnSetMode = "BaldurDpSetMode";

constexpr uint32_t kContractVersion = 1u;
constexpr uint32_t kMaxModes = 16u;
constexpr uint32_t kKeepActiveMode = 0xffffffffu;

// Invoked from Sm8750Dp's serialized worker thread (outside workLock, never from PMIC-GLINK IRQ)
// whenever external DPU streaming enters or exits. Consumers must only signal their own work loop.
using HotplugCallback = void (*)(void *context, uint32_t generation, uint32_t connected);

struct BaldurDpModeDesc {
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
static_assert(sizeof(BaldurDpModeDesc) == 32, "BaldurDpModeDesc ABI size");
static_assert(offsetof(BaldurDpModeDesc, pixelHz) == 24, "BaldurDpModeDesc pixelHz offset");
static_assert(offsetof(BaldurDpModeDesc, refresh16_16) == 28, "BaldurDpModeDesc refresh16_16 offset");

struct BaldurDpDisplayInfo {
    uint32_t size;
    uint32_t version;
    uint32_t generation;
    uint32_t connected;
    uint32_t activeModeIdx;
    uint32_t modeCount;
    uint16_t widthMm;
    uint16_t heightMm;
    uint16_t mfgId;
    uint16_t productId;
    uint32_t serialNumber;
    uint8_t mfgWeek;
    uint8_t mfgYear;
    uint8_t reserved0[2];
    char mfgCode[4];
    char productName[32];
    BaldurDpModeDesc modes[kMaxModes];
};
static_assert(sizeof(BaldurDpDisplayInfo) == 588, "BaldurDpDisplayInfo ABI size");
static_assert(offsetof(BaldurDpDisplayInfo, widthMm) == 24, "BaldurDpDisplayInfo widthMm offset");
static_assert(offsetof(BaldurDpDisplayInfo, serialNumber) == 32, "BaldurDpDisplayInfo serialNumber offset");
static_assert(offsetof(BaldurDpDisplayInfo, mfgWeek) == 36, "BaldurDpDisplayInfo mfgWeek offset");
static_assert(offsetof(BaldurDpDisplayInfo, mfgCode) == 40, "BaldurDpDisplayInfo mfgCode offset");
static_assert(offsetof(BaldurDpDisplayInfo, productName) == 44, "BaldurDpDisplayInfo productName offset");
static_assert(offsetof(BaldurDpDisplayInfo, modes) == 76, "BaldurDpDisplayInfo modes offset");

struct BaldurDpModeRequest {
    uint32_t size;
    uint32_t version;
    uint32_t modeIndex;
    uint32_t fbIova;
    uint32_t fbWidth;
    uint32_t fbHeight;
    uint32_t fbStride;
};
static_assert(sizeof(BaldurDpModeRequest) == 28, "BaldurDpModeRequest ABI size");
static_assert(offsetof(BaldurDpModeRequest, fbStride) == 24, "BaldurDpModeRequest fbStride offset");

}  // namespace baldurdp
