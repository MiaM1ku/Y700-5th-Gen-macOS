// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared diagnostics and lockless retired-fence page contract between
// BaldurGpuProbe.cpp and BaldurAgxAccelerator.cpp (SM8850 Adreno 840v2).
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Live GPU telemetry snapshot published to AGXAccelerator IORegistry properties.
struct BaldurGpuDiag {
    uint32_t up;
    uint32_t chipId;
    uint32_t speedBin;
    uint32_t binIdx;
    uint32_t oppCount;
    uint32_t curOpp;
    uint32_t curMhz;
    uint32_t maxMhz;
    uint32_t bwKbps;
    uint32_t busyPct;
    uint32_t dcvsOn;
    uint32_t ifpcOn;
    uint32_t ifpcPct;
    uint32_t ccLive;
    int32_t  tempDeciC;
    uint32_t issued;
    uint32_t retired;
    uint32_t irqs;
    uint32_t cb0Fsr;
    uint32_t acdArmed;
    uint32_t llccOn;
    uint32_t gxOn;
};

// Mirror of NativeAdrenoAbiFencePage (ABI v2, selector 0x464E 'FN', 24 bytes)
// for Turnip 0050-turnip-darwin-retired-fence-memstore.patch compatibility.
enum {
    kBaldurFencePageType          = 0x464Eu,
    kBaldurFencePageMagic         = 0x464E4331u, // 'FNC1'
    kBaldurFencePageVersion       = 2u,
    kBaldurFenceFlagLost          = 1u << 0,
    kBaldurFenceFlagPolling       = 1u << 1,
    kBaldurFenceFlagRecovering    = 1u << 2,
};

struct BaldurFencePage {
    uint32_t magic;
    uint32_t version;
    uint32_t retired;
    uint32_t flags;
    uint32_t epoch;
    uint32_t reserved;
};

#ifdef __cplusplus
static_assert(sizeof(BaldurFencePage) == 24, "NativeAdrenoAbiFencePage ABI v2 layout");
#endif

void baldur_gpu_get_diag(struct BaldurGpuDiag *out);
void baldur_gpu_agx_fence_page(void *page);
void baldur_gpu_wake_dcvs(void);

#ifdef __cplusplus
}
#endif
