// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for SM8850 (baldur / Adreno 840v2) BaldurGpu speed-bin OPP selection,
// DDR bus quantization, ACD packing (>17 OPPs), TSENS5 11-sensor GPU thermal decoding,
// dynamic GPU DCVS + BW-DCVS policy, and NativeAdrenoAbiFencePage v2 parity.
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "BaldurGen8Regs.h"
#include "BaldurMemoryRequest.h"
#include "BaldurPowerProto.h"
#include "BaldurGpuDiag.h"
#include "BaldurGpuIdlePolicy.h"
#include "BaldurGlSurface.h"
#include "BaldurRecoveryGuard.h"
#include "Sm8750Gpu/adreno830/NativeAdrenoABI.h"

using namespace opd2515_power;

static void testSpeedBinAndOppTables() {
    // QFPROM + 0x140 word: byte 0x142 bits [11:3] -> shift 19, mask 0x1ff
    assert(baldurDecodeGpuSpeedBin(0x0ddu << 19) == kBaldurSpeedBin0);
    assert(baldurDecodeGpuSpeedBin((0x0fcu << 19) | 0x0007ffffu | (0xau << 28)) == kBaldurSpeedBin1);
    assert(baldurDecodeGpuSpeedBin((0x111u << 19) | 0x0007ffffu | (0xfu << 28)) == kBaldurSpeedBin2);

    uint32_t binIdx = 99u;
    assert(baldurSelectGpuOppCount(kBaldurSpeedBin0, -1, &binIdx) == 16u && binIdx == 0u);
    assert(baldurSelectGpuOppCount(kBaldurSpeedBin1, -1, &binIdx) == 18u && binIdx == 1u);
    assert(baldurSelectGpuOppCount(kBaldurSpeedBin2, -1, &binIdx) == 19u && binIdx == 2u);
    // Unknown/unfused speed-bin safely falls back to Bin 0 (16 OPPs, 1050 MHz max)
    assert(baldurSelectGpuOppCount(0u, -1, &binIdx) == 16u && binIdx == 0u);
    assert(baldurSelectGpuOppCount(0x1ffu, -1, &binIdx) == 16u && binIdx == 0u);
    // Explicit overrides
    assert(baldurSelectGpuOppCount(kBaldurSpeedBin2, 0, &binIdx) == 16u && binIdx == 0u);
    assert(baldurSelectGpuOppCount(0u, 1, &binIdx) == 18u && binIdx == 1u);
    assert(baldurSelectGpuOppCount(0u, 2, &binIdx) == 19u && binIdx == 2u);

    // Strictly ascending frequency and voltage across all 19 SM8850 OPPs
    for (uint32_t i = 0; i < kBaldurGpuOppMaxCount; ++i) {
        if (i > 0) {
            assert(kBaldurGpuOppsAll[i].mhz > kBaldurGpuOppsAll[i - 1].mhz);
            assert(kBaldurGpuOppsAll[i].level > kBaldurGpuOppsAll[i - 1].level);
        }
        assert(kBaldurGpuOppsAll[i].kbps <= kAdrenoGen8MaxDdrIbKbps);
    }
    assert(kBaldurGpuOppsAll[0].mhz == 160u && kBaldurGpuOppsAll[0].level == 0x32u);
    assert(kBaldurGpuOppsAll[15].mhz == 1050u && kBaldurGpuOppsAll[15].level == 0x1a0u);
    assert(kBaldurGpuOppsAll[16].mhz == 1100u && kBaldurGpuOppsAll[16].level == 0x1b0u);
    assert(kBaldurGpuOppsAll[17].mhz == 1200u && kBaldurGpuOppsAll[17].level == 0x1c0u);
    assert(kBaldurGpuOppsAll[18].mhz == 1300u && kBaldurGpuOppsAll[18].level == 0x1c4u);
    // tb323fu-linux 0227 DDR bus floors at 826/902/1000/1050+ MHz
    assert(kBaldurGpuOppsAll[12].mhz == 826u && kBaldurGpuOppsAll[12].kbps == 16500000u);
    assert(kBaldurGpuOppsAll[13].mhz == 902u && kBaldurGpuOppsAll[13].kbps == 16500000u);
    assert(kBaldurGpuOppsAll[14].mhz == 1000u && kBaldurGpuOppsAll[14].kbps == 18671875u);
    assert(kBaldurGpuOppsAll[15].kbps == 20832031u);
}

static void testBusTableAndAcdPacking() {
    assert(kAlorBusTableDdrCount == 12u);
    assert(kAdrenoGen8MaxDdrIbKbps == 20832031u);
    assert(kAlorBusTableDdr[11] == 20832031u);

    // Every SM8850 OPP must map to a valid non-zero bus index (regression guard: never 0 on max OPP!)
    for (uint32_t i = 0; i < kBaldurGpuOppMaxCount; ++i) {
        const uint32_t idx = baldurBwIdxForKbps(kAlorBusTableDdr, kAlorBusTableDdrCount, kBaldurGpuOppsAll[i].kbps);
        assert(idx >= 1u && idx < kAlorBusTableDdrCount);
        assert(kAlorBusTableDdr[idx] == kBaldurGpuOppsAll[i].kbps);
    }
    // Over-max request must clamp to highest entry (11), never return 0
    assert(baldurBwIdxForKbps(kAlorBusTableDdr, kAlorBusTableDdrCount, 99999999u) == 11u);
    assert(baldurBwIdxForKbps(kAlorBusTableDdr, kAlorBusTableDdrCount, 0u) == 0u);

    // ACD packing for all 19 OPPs (Bin 2): first 3 OPPs (160/191/222 MHz) have acd==0, remaining 16 are packed
    uint32_t acdIn[kBaldurGpuOppMaxCount] = {};
    for (uint32_t i = 0; i < kBaldurGpuOppMaxCount; ++i) acdIn[i] = kBaldurGpuOppsAll[i].acd;
    uint32_t msg[kHfiMsgAcdWords] = {};
    const uint32_t packed = buildAdrenoAcdTableMsg(msg, acdIn, kBaldurGpuOppMaxCount);
    assert(packed == 16u);
    assert(msg[1] == 1u);
    assert(msg[4] == 16u);
    // Bits 1..3 (OPPs 160/191/222) are 0; bits 4..19 (OPPs 282..1300 MHz) are 1
    assert((msg[2] & 0x0eu) == 0u);
    assert((msg[2] & (1u << 4)) != 0u);
    assert((msg[2] & (1u << 19)) != 0u);
    assert(msg[5u + 15u] == 0x802d5ffdu); // 1300 MHz ACD level preserved!

    // Quantized AB vote at SM8850 max IB 20832031 kB/s
    const uint32_t bwWord = adrenoGmuBwVoteWord(11u, kAlorBusTableDdr[11], false, true, kAdrenoGen8MaxDdrIbKbps, 20000u);
    assert((bwWord & 0xffu) == 11u);
    assert((bwWord & 0x100u) == 0x100u);
    assert((bwWord >> 16) > 0u);
    assert(adrenoGmuBwVoteWord(11u, kAlorBusTableDdr[11], true, true, kAdrenoGen8MaxDdrIbKbps, 20000u) == 0x00000100u);
}

static void testTsens5AndThermalPolicy() {
    assert(kTsensCtrls[kTsensGpuCtrlIdx].tmPhys == 0x0c22e000ULL);
    assert(kTsensCtrls[kTsensGpuCtrlIdx].numSensors == 12u);
    assert(kTsensGpuSensorCount == 11u);
    assert(kTsensDdrSensorIdx == 11u);

    int32_t grid[kTsensCtrlCount][kTsensMaxSensors];
    for (uint32_t c = 0; c < kTsensCtrlCount; ++c) {
        for (uint32_t i = 0; i < kTsensMaxSensors; ++i) grid[c][i] = kTsensInvalidDeciC;
    }
    // gpuss-0..10 on tsens5[0..10], ddr on tsens5[11]
    grid[5][0]  = 520; // 52.0 C
    grid[5][10] = 865; // 86.5 C on gpuss-10 (sensor index 10 > Alor's 8!)
    grid[5][11] = 940; // 94.0 C on ddr (must NOT pollute gpuMaxDeciC!)

    TsensSummary sum = {};
    tsensSummarize(grid, &sum);
    assert(sum.gpuMaxDeciC == 865);
    assert(sum.ddrDeciC == 940);

    // Verify 3-read consensus decoder
    bool valid = false;
    assert(tsensResolveReads(kTsensTrdyBit | 855u, 0u, 0u, &valid) == 855 && valid);
    assert(tsensResolveReads(0u, 720u, 720u, &valid) == 720 && valid);
    assert(tsensResolveReads(kTsensTrdyBit | 0xfe0u, 0u, 0u, &valid) == -32 && valid); // -3.2 C

    // Pressure steps
    assert(baldurGpuThermalPressure(kTsensInvalidDeciC) == 0u);
    assert(baldurGpuThermalPressure(700) == 0u);
    assert(baldurGpuThermalPressure(850) == 1u);
    assert(baldurGpuThermalPressure(920) == 2u);
    assert(baldurGpuThermalPressure(980) == 3u);
}

static void testDcvsAndBwDcvsOnSm8850() {
    uint32_t mhz[kBaldurGpuOppMaxCount + 1u] = {};
    for (uint32_t i = 0; i < kBaldurGpuOppMaxCount; ++i) mhz[i + 1u] = kBaldurGpuOppsAll[i].mhz;
    const uint32_t maxOpp = kBaldurGpuOppMaxCount;
    const uint32_t uiFloor = gpuOppForMhz(mhz, maxOpp, kBaldurGpuUiFloorMhz);
    const uint32_t bwFloor = gpuOppForMhz(mhz, maxOpp, 826u);
    assert(uiFloor == 6u && mhz[uiFloor] == 382u);
    assert(bwFloor == 13u && mhz[bwFloor] == 826u);

    GpuDcvsState st = {};
    st.init(uiFloor, maxOpp, uiFloor);
    const uint64_t span = 16000000ULL;
    const uint32_t caps[4] = { 0u, 826u, 646u, 422u };

    // 1. Idle 80ms -> drops to 160 MHz (OPP 1)
    uint64_t nowMs = 1000ULL;
    uint32_t opp = uiFloor;
    for (int i = 0; i < 6; ++i) {
        nowMs += 16ULL;
        opp = gpuDcvsStep(mhz, st, 0ULL, span, false, false, 450, true, 0u, nowMs, 85u, 850, 750, caps);
    }
    assert(opp == 1u && mhz[opp] == 160u);

    // 2. Touch/UI active -> jumps immediately to 382 MHz UI floor (OPP 6), and light 35% UI load stays at 382 MHz with 75% target util
    nowMs += 16ULL;
    opp = gpuDcvsStep(mhz, st, 1000000ULL, span, true, true, 480, false, 0u, nowMs, kBaldurGpuUiUtilPct, 850, 750, caps);
    assert(opp == uiFloor && mhz[opp] == 382u);
    for (int i = 0; i < 4; ++i) {
        nowMs += 16ULL;
        opp = gpuDcvsStep(mhz, st, (span * 35ULL) / 100ULL, span, true, true, 480, false, 0u, nowMs, kBaldurGpuUiUtilPct, 850, 750, caps);
        assert(opp == uiFloor && mhz[opp] == 382u);
    }

    // 3. Sustained 98% GPU load (4 ticks = 64ms >= 50ms) -> boosts all the way to 1300 MHz (OPP 19)
    for (int i = 0; i < 4; ++i) {
        nowMs += 16ULL;
        opp = gpuDcvsStep(mhz, st, (span * 98ULL) / 100ULL, span, true, false, 600, false, 0u, nowMs, 85u, 850, 750, caps);
    }
    assert(opp == maxOpp && mhz[opp] == 1300u);

    // 4. External ceiling ("sm8750-gpu-ceiling"): multi-client slot arbitration + persistent DCVS cap until lifted
    GpuCeilingSlots slots = {};
    bool changed = false;
    assert(!slots.set(kGpuCeilingClients, 607000u, &changed) && !changed); // out-of-range client rejected
    assert(slots.set(1u, 607000u, &changed) && changed && slots.effectiveKhz == 607000u); // Sm8750Policy LPM 607 MHz
    assert(slots.set(0u, 902000u, &changed) && !changed && slots.effectiveKhz == 607000u); // Thermal higher cap keeps 607 MHz
    st.externalCapOpp = gpuCapOppForKhz(mhz, maxOpp, slots.effectiveKhz);
    assert(st.externalCapOpp == 10u && mhz[st.externalCapOpp] == 578u); // <= 607 MHz
    for (int i = 0; i < 4; ++i) {
        nowMs += 16ULL;
        opp = gpuDcvsStep(mhz, st, (span * 98ULL) / 100ULL, span, true, false, 600, false, 0u, nowMs, 85u, 850, 750, caps);
        assert(opp <= st.externalCapOpp && mhz[opp] <= 607u);
    }
    // Lifting policy slot leaves thermal 902 MHz slot active
    assert(slots.set(1u, 0u, &changed) && changed && slots.effectiveKhz == 902000u);
    st.externalCapOpp = gpuCapOppForKhz(mhz, maxOpp, slots.effectiveKhz);
    nowMs += 16ULL;
    opp = gpuDcvsStep(mhz, st, (span * 98ULL) / 100ULL, span, true, false, 600, false, 0u, nowMs, 85u, 850, 750, caps);
    assert(opp == 14u && mhz[opp] == 902u);
    // Lifting thermal slot restores full 1300 MHz
    assert(slots.set(0u, 0u, &changed) && changed && slots.effectiveKhz == 0u);
    st.externalCapOpp = gpuCapOppForKhz(mhz, maxOpp, slots.effectiveKhz);
    assert(st.externalCapOpp == 0u);
    nowMs += 16ULL;
    opp = gpuDcvsStep(mhz, st, (span * 98ULL) / 100ULL, span, true, false, 600, false, 0u, nowMs, 85u, 850, 750, caps);
    assert(opp == maxOpp && mhz[opp] == 1300u);

    // 5. Thermal protection: at 88 C (pressure 1, passive >= 85 C), GPU caps <= 826 MHz!
    nowMs += 100ULL;
    opp = gpuDcvsStep(mhz, st, (span * 98ULL) / 100ULL, span, true, false, 880, true,
                      baldurGpuThermalPressure(880), nowMs, 85u, 850, 750, caps);
    assert(mhz[opp] <= 826u);

    // 6. Critical 115 C -> immediate emergency floor to 160 MHz (OPP 1)
    nowMs += 100ULL;
    opp = gpuDcvsStep(mhz, st, (span * 98ULL) / 100ULL, span, true, false, 1150, true,
                      baldurGpuThermalPressure(1150), nowMs, 85u, 850, 750, caps);
    assert(opp == 1u && mhz[opp] == 160u);

    // 7. BW-DCVS sustained memory-bound workload caps GX to bwFloor (826 MHz) while keeping max DDR bus (11)
    GpuBwDcvsState bst = {};
    bst.init();
    uint32_t outCap = maxOpp, outBw = 0u, outAb = 0u;
    for (int i = 0; i < 6; ++i) {
        gpuBwDcvsStep(bst, 9u, 11u, maxOpp, 90u, 48000u, 25u, 42000u, false, false, true, bwFloor,
                      outCap, outBw, outAb);
    }
    assert(outCap == bwFloor && mhz[outCap] == 826u);
    assert(outBw == 11u);
}

static void testAbiParityAndRegs() {
    // Verify BaldurFencePage matches Turnip 0050 NativeAdrenoAbiFencePage byte-for-byte
    assert(sizeof(BaldurFencePage) == sizeof(NativeAdrenoAbiFencePage));
    assert(offsetof(BaldurFencePage, magic)    == offsetof(NativeAdrenoAbiFencePage, magic));
    assert(offsetof(BaldurFencePage, version)  == offsetof(NativeAdrenoAbiFencePage, version));
    assert(offsetof(BaldurFencePage, retired)  == offsetof(NativeAdrenoAbiFencePage, retired));
    assert(offsetof(BaldurFencePage, flags)    == offsetof(NativeAdrenoAbiFencePage, flags));
    assert(offsetof(BaldurFencePage, epoch)    == offsetof(NativeAdrenoAbiFencePage, epoch));
    assert(offsetof(BaldurFencePage, reserved) == offsetof(NativeAdrenoAbiFencePage, reserved));
    assert(static_cast<uint32_t>(kBaldurFencePageType)    == static_cast<uint32_t>(NativeAdrenoFencePageType));
    assert(static_cast<uint32_t>(kBaldurFencePageMagic)   == static_cast<uint32_t>(NativeAdrenoFencePageMagic));
    assert(static_cast<uint32_t>(kBaldurFencePageVersion) == static_cast<uint32_t>(NativeAdrenoFencePageVersion));

    // Verify Adreno Gen8 CP interrupt/fault mask register offsets
    assert(opd2515_gen8::CP_HW_FAULT_STATUS_MASK_PIPE    == 0x008b4u);
    assert(opd2515_gen8::CP_INTERRUPT_STATUS_MASK_GLOBAL == 0x008b6u);
    assert(opd2515_gen8::CP_INTERRUPT_STATUS_MASK_PIPE   == 0x008b8u);
}

static void testGlSurfaceWireAndLayout() {
    using namespace baldur_gl_surface;

    // 1. GL drawable index -> kernel buffer slot mapping (IOGPUSurfaceMTL exact parity)
    assert(convertGlIndexToSlot(kGlIdxBack) == 1);
    assert(convertGlIndexToSlot(kGlIdxFront) == 0);
    assert(convertGlIndexToSlot(kGlIdxFrontLegacy) == 0);
    assert(convertGlIndexToSlot(2u) == -1);
    assert(convertGlIndexToSlot(0xffffffffu) == -1);

    // 2. Color-depth mode decoding (SetIDMode strict vs broker non-strict)
    uint32_t bpp = 0u, fourcc = 0u;
    assert(!decodeColorDepthMode(0x04u, true, &bpp, &fourcc));    // missing windowed bit 0x20
    assert(!decodeColorDepthMode(0x4004u, true, &bpp, &fourcc));  // missing windowed bit 0x20
    assert(!decodeColorDepthMode(0x25u, true, &bpp, &fourcc));    // unknown depth 5
    assert(decodeColorDepthMode(0x4020u, true, &bpp, &fourcc) && bpp == 4u && fourcc == 0x42475241u);
    assert(decodeColorDepthMode(0x4023u, true, &bpp, &fourcc) && bpp == 2u && fourcc == 0x35353531u);
    assert(decodeColorDepthMode(0x4024u, true, &bpp, &fourcc) && bpp == 4u && fourcc == 0x42475241u);
    assert(decodeColorDepthMode(0x402au, true, &bpp, &fourcc) && bpp == 4u && fourcc == 0x42475241u);
    assert(decodeColorDepthMode(0x402bu, true, &bpp, &fourcc) && bpp == 8u && fourcc == 0x6c363472u);
    assert(decodeColorDepthMode(0x402cu, true, &bpp, &fourcc) && bpp == 8u && fourcc == 0x52476841u);
    assert(decodeColorDepthMode(0x402du, true, &bpp, &fourcc) && bpp == 16u && fourcc == 0x52476641u);
    assert(decodeColorDepthMode(0x402fu, true, &bpp, &fourcc) && bpp == 4u && fourcc == 0x6c313072u);
    assert(decodeColorDepthMode(0x00u, false, &bpp, &fourcc) && bpp == 4u && fourcc == 0x42475241u);

    // 3. 256B-row / 4-row-height buffer layout + bounds validation
    SurfaceBufferLayout lay{};
    assert(computeBufferLayout(300u, 200u, 4u, 0x42475241u, &lay));
    assert(lay.width == 300u && lay.height == 200u && lay.bytesPerRow == 1280u && lay.allocSize == 1280ULL * 200ULL);
    assert(computeBufferLayout(513u, 257u, 8u, 0x52476841u, &lay));
    assert(lay.bytesPerRow == 4352u && lay.allocSize == 4352ULL * 260ULL);
    assert(computeBufferLayout(0u, 0u, 4u, 0x42475241u, &lay) && lay.width == 1u && lay.height == 1u && lay.allocSize == 1024ULL);
    assert(!computeBufferLayout(16385u, 100u, 4u, 0x42475241u, &lay));
    assert(!computeBufferLayout(100u, 100u, 0u, 0x42475241u, &lay));

    // 4. IOAccelDeviceRegion parser
    ParsedRegion pr{};
    assert(parseDeviceRegion(nullptr, 0u, 0ULL, &pr) && pr.empty);
    struct { AccelDeviceRegionHdr hdr; AccelBounds r[1]; } rgn1 = {
        { 1u, { 0, 0, 1200, 800 } }, { { 10, 20, 640, 480 } }
    };
    assert(parseDeviceRegion(&rgn1, sizeof(rgn1), 0ULL, &pr) && !pr.empty &&
           pr.boundsW == 1200u && pr.boundsH == 800u && pr.clipW == 1200u && pr.clipH == 800u);
    assert(parseDeviceRegion(&rgn1, sizeof(rgn1), 0x10000ULL, &pr) && !pr.empty &&
           pr.boundsW == 1200u && pr.boundsH == 800u && pr.clipW == 640u && pr.clipH == 480u);
    // Zero bounds clamp to 1x1; negative or mismatched num_rects rejected
    AccelDeviceRegionHdr rgnZero = { 0u, { 0, 0, 0, 0 } };
    assert(parseDeviceRegion(&rgnZero, sizeof(rgnZero), 0ULL, &pr) && !pr.empty && pr.boundsW == 1u && pr.boundsH == 1u);
    AccelDeviceRegionHdr rgnNeg = { 0u, { 0, 0, -5, 10 } };
    assert(!parseDeviceRegion(&rgnNeg, sizeof(rgnNeg), 0ULL, &pr));
    AccelDeviceRegionHdr rgnBadCnt = { 3u, { 0, 0, 100, 100 } };
    assert(!parseDeviceRegion(&rgnBadCnt, sizeof(rgnBadCnt), 0ULL, &pr));
    assert(!parseDeviceRegion(&rgnZero, 8u, 0ULL, &pr));

    // 5. 88-byte IOAccelSurfaceInformation packing (IOGPUSurfaceMTL::surface_lock_options parity)
    AccelSurfaceInfo info{};
    fillAccelSurfaceInfo(&info, false, false, 800u, 600u, 0x4024u);
    assert(info.address[0] == 0ULL && info.rowBytes == 0u && info.width == 800u && info.height == 600u && info.pixelFormat == 4u);

    fillAccelSurfaceInfo(&info, true, false, 800u, 600u, 0x4024u);
    assert(info.address[0] == kGlInfoMagicAddr0 && info.rowBytes == kGlInfoMagicRowBytes &&
           info.address[2] == 1ULL && info.address[3] == 0x800ULL);

    fillAccelSurfaceInfo(&info, false, true, 800u, 600u, 0x4024u);
    assert(info.address[0] == kGlInfoMagicAddr0 && info.rowBytes == kGlInfoMagicRowBytes &&
           info.address[2] == 0ULL && info.address[3] == 0x400ULL);

    fillAccelSurfaceInfo(&info, true, true, 800u, 600u, 0x402cu);
    assert(info.address[0] == kGlInfoMagicAddr0 && info.rowBytes == kGlInfoMagicRowBytes &&
           info.address[2] == 0ULL && info.address[3] == 0xc00ULL && info.pixelFormat == 0x0cu);
}

// The memory goes slow only when no display needs it: a dark panel beside a lit monitor (a closed lid) must not.
void testMemoryRequest() {
    using namespace baldur_memory;
    using D = Display;
    const D none[4] = {}, starting[4] = {D::unknown}, lit[4] = {D::lit}, dark[4] = {D::off};
    const D closed[4] = {D::off, D::lit}, newMonitor[4] = {D::off, D::unknown}, bothOff[4] = {D::off, D::off}, gone[4] = {D::none, D::off};
    assert(!allOff(none) && !allOff(starting) && !allOff(lit) && !allOff(closed) && !allOff(newMonitor));
    assert(allOff(dark) && allOff(bothOff) && allOff(gone));
    const uint32_t words[] = {kBoot.memory, kBoot.cache, kDark.memory, kDark.cache};
    for (const uint32_t word : words) assert(word >> 29 == 3u);                 // commit, valid
    assert((kDark.memory & 0x3fffu) < (kBoot.memory & 0x3fffu) && (kDark.cache & 0x3fffu) < (kBoot.cache & 0x3fffu));
    assert(kBoot.cache == rpmhBcmVoteWord(806000u * 16u, 4800000u, 64u, 16u, false) + 1u);     // cmd-db's SH0, 16 bytes a tick, rounded up
}

static void testHangRecoveryGuard() {
    using namespace baldur_gpu_recovery;

    // 1. Recovery return-value contract: coreOk && !hasFenceView must report failure.
    assert(RecoveryGuard::recoverySucceeded(true, true));
    assert(!RecoveryGuard::recoverySucceeded(true, false));
    assert(!RecoveryGuard::recoverySucceeded(false, true));
    assert(!RecoveryGuard::recoverySucceeded(false, false));

    // 2. WaitFence KINV tail contract: closed or stopped connection must never return success.
    assert(waitFenceTailOutcome(false, false) == WaitFenceTailOutcome::Retired);
    assert(waitFenceTailOutcome(true, false) == WaitFenceTailOutcome::ConnectionInactive);
    assert(waitFenceTailOutcome(false, true) == WaitFenceTailOutcome::ConnectionInactive);
    assert(waitFenceTailOutcome(true, true) == WaitFenceTailOutcome::ConnectionInactive);

    // 3. IFPC suppression must not clobber concurrent policy/user gGpuIfpcWant changes.
    RecoveryGuard g = {};
    volatile bool apiUp = true;
    volatile uint32_t ifpcWant = 1u;
    assert(g.effectiveIfpcWant(&ifpcWant));
    const uint32_t genBefore = g.snapshotHfiGen();
    const uint32_t genDuring = g.beginRecovery(&apiUp);
    assert(!apiUp);
    assert(g.isRecovering());
    assert(g.statusEffectivelyUp(apiUp));
    assert(genDuring == genBefore + 1u);
    assert(!g.effectiveIfpcWant(&ifpcWant));
    assert(ifpcWant == 1u); // user/policy desire preserved, only suppressed
    // Policy disables IFPC mid-recovery; endRecovery() must honor that disable.
    __atomic_store_n(&ifpcWant, 0u, __ATOMIC_RELEASE);
    g.endRecovery(true);
    assert(!g.isRecovering());
    assert(!g.statusEffectivelyUp(false));
    assert(g.statusEffectivelyUp(true));
    assert(!g.gateClosed());
    assert(!g.effectiveIfpcWant(&ifpcWant));
    assert(ifpcWant == 0u);
    // Re-enabling IFPC works cleanly, and another recovery without external disable keeps it enabled.
    __atomic_store_n(&ifpcWant, 1u, __ATOMIC_RELEASE);
    assert(g.effectiveIfpcWant(&ifpcWant));
    (void)g.beginRecovery(&apiUp);
    assert(g.gateClosed());
    assert(!g.effectiveIfpcWant(&ifpcWant));
    g.endRecovery(true);
    assert(!g.gateClosed());
    assert(g.effectiveIfpcWant(&ifpcWant));

    // Failed recovery keeps the waiter gate closed while clearing IFPC suppression.
    (void)g.beginRecovery(&apiUp);
    g.endRecovery(false);
    assert(g.gateClosed());
    __atomic_store_n(&apiUp, true, __ATOMIC_RELEASE);
    assert(!g.tryEnterWait(&apiUp));
    g.endRecovery(true);
    assert(!g.gateClosed());

    // 4. HFI session generation guard rejects pre-recovery votes even after apiUp returns true.
    __atomic_store_n(&apiUp, true, __ATOMIC_RELEASE);
    const uint32_t preGen = g.snapshotHfiGen();
    assert(g.canVoteHfi(&apiUp, true, preGen));
    assert(!g.canVoteHfi(&apiUp, false, preGen)); // unmapped HFI rejected
    const uint32_t postGen = g.beginRecovery(&apiUp);
    assert(!g.canVoteHfi(&apiUp, true, preGen));
    assert(!g.canVoteHfi(&apiUp, true, postGen)); // apiUp still false
    __atomic_store_n(&apiUp, true, __ATOMIC_RELEASE);
    g.endRecovery(true);
    assert(!g.canVoteHfi(&apiUp, true, preGen));  // stale pre-recovery vote rejected!
    assert(g.canVoteHfi(&apiUp, true, postGen));  // fresh post-recovery vote accepted!

    // 5. WaiterScope single-word CAS admission & last-waiter wake notification.
    std::atomic<uint32_t> wakes{0u};
    auto wakeFn = [&]() { wakes.fetch_add(1u, std::memory_order_acq_rel); };
    {
        WaiterScope w1(&g, &apiUp, wakeFn);
        WaiterScope w2(&g, &apiUp, wakeFn);
        assert(w1.entered && w2.entered && g.waiters() == 2u);
        assert(wakes.load() == 0u);
    }
    assert(g.waiters() == 0u);
    assert(wakes.load() == 1u); // exactly one wake on 1 -> 0 transition

    // Rejected entry when closed/down must not bump waiters or spuriously wake.
    (void)g.beginRecovery(&apiUp);
    wakes.store(0u);
    {
        WaiterScope wDown(&g, &apiUp, wakeFn);
        assert(!wDown.entered);
        assert(g.waiters() == 0u);
    }
    assert(wakes.load() == 0u);
    __atomic_store_n(&apiUp, true, __ATOMIC_RELEASE);
    g.endRecovery(true);

    // 6. Multi-threaded stress test: concurrent waiters + HFI voters vs repeated recovery cycles.
    std::mutex hfiMutex;
    std::atomic<bool> stop{false};
    std::atomic<bool> inTeardown{false};
    std::atomic<uint32_t> staleVoteViolations{0u};
    std::atomic<uint32_t> waiterTeardownViolations{0u};
    std::atomic<uint32_t> recoveryRounds{0u};

    std::vector<std::thread> workers;
    for (int i = 0; i < 4; ++i) {
        workers.emplace_back([&]() {
            while (!stop.load(std::memory_order_acquire)) {
                WaiterScope ws(&g, &apiUp, []() {});
                if (!ws.entered) {
                    std::this_thread::yield();
                    continue;
                }
                if (inTeardown.load(std::memory_order_acquire)) {
                    waiterTeardownViolations.fetch_add(1u, std::memory_order_relaxed);
                }
                while (__atomic_load_n(&apiUp, __ATOMIC_ACQUIRE) && !stop.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
            }
        });
    }
    for (int i = 0; i < 2; ++i) {
        workers.emplace_back([&]() {
            while (!stop.load(std::memory_order_acquire)) {
                const uint32_t snap = g.snapshotHfiGen();
                if (!__atomic_load_n(&apiUp, __ATOMIC_ACQUIRE)) {
                    std::this_thread::yield();
                    continue;
                }
                std::lock_guard<std::mutex> lk(hfiMutex);
                if (!g.canVoteHfi(&apiUp, true, snap)) continue;
                if (inTeardown.load(std::memory_order_acquire)) {
                    staleVoteViolations.fetch_add(1u, std::memory_order_relaxed);
                }
            }
        });
    }

    for (int r = 0; r < 64; ++r) {
        (void)g.beginRecovery(&apiUp);
        {
            std::lock_guard<std::mutex> lk(hfiMutex);
            while (g.waiters() != 0u) {
                std::this_thread::yield();
            }
            inTeardown.store(true, std::memory_order_release);
            assert(g.waiters() == 0u);
            std::this_thread::yield();
            assert(g.waiters() == 0u);
            inTeardown.store(false, std::memory_order_release);
            __atomic_store_n(&apiUp, true, __ATOMIC_RELEASE);
            g.endRecovery(true);
        }
        recoveryRounds.fetch_add(1u, std::memory_order_relaxed);
        std::this_thread::yield();
    }
    stop.store(true, std::memory_order_release);
    for (auto &t : workers) t.join();

    assert(recoveryRounds.load() == 64u);
    assert(staleVoteViolations.load() == 0u);
    assert(waiterTeardownViolations.load() == 0u);
    assert(g.waiters() == 0u);

    // 7. Space-destroy deferral guard: prevent SMMU page-table UAF if CB0 switch did not retire.
    assert(!shouldDeferSpaceFree(false, false));
    assert(!shouldDeferSpaceFree(false, true));
    assert(!shouldDeferSpaceFree(true, true));
    assert(shouldDeferSpaceFree(true, false));

    // 8. Hang submission trace ring: chronological unretired extraction across capacity & 32-bit fence wrap.
    SubmitTraceRing ring = {};
    SubmitTraceEntry out[8] = {};
    assert(ring.collectUnretired(0u, out, 8u) == 0u);

    for (uint32_t i = 0; i < 20u; ++i) {
        const uint32_t f = 0xfffffff8u + i; // crosses 0xffffffff -> 0x00000000 wraparound!
        const SubmitTraceEntry e = {
            f, i % 4u, 2u + (i % 4u), 1u + (i % 3u),
            0x100000000ULL + i * 0x1000ULL, 64u + i,
            static_cast<uint16_t>(i * 10u), static_cast<uint16_t>(i * 10u + 8u),
            static_cast<uint8_t>(i & 1u), 1u, 0u
        };
        ring.record(e);
    }
    // Last 16 recorded fences are 0xfffffffc..0x0000000b; retired = 0x00000008 -> expect 9, 10, 11 in order.
    const size_t n = ring.collectUnretired(0x00000008u, out, 8u);
    assert(n == 3u);
    assert(out[0].fence == 0x00000009u && out[0].firstIb == 0x100011000ULL);
    assert(out[1].fence == 0x0000000au && out[1].firstIb == 0x100012000ULL);
    assert(out[2].fence == 0x0000000bu && out[2].firstIb == 0x100013000ULL);
    // Respect maxOut cap and clear().
    assert(ring.collectUnretired(0x00000008u, out, 2u) == 2u);
    ring.clear();
    assert(ring.collectUnretired(0x00000008u, out, 8u) == 0u);
}

static void testGpuIdleBackoffAndUchePolicy() {
    using namespace baldur_gpu_idle;

    // 1. Both DCVS and IFPC off -> 2000 ms watchdog tick
    WorkerSleepInput in{};
    in.dcvsOn = false;
    in.ifpcOn = false;
    in.ifpcWant = false;
    in.backoffEnabled = true;
    assert(computeWorkerSleepMs(in) == kWatchdogTickMs);

    // 2. Backoff disabled -> fixed 16 ms tick
    in.dcvsOn = true;
    in.backoffEnabled = false;
    in.curOpp = 1u;
    in.idleMs = 5000ULL;
    assert(computeWorkerSleepMs(in) == kActiveTickMs);

    // 3. Active rendering / pending fence / UI activity / above floor OPP / unsettled MINBW or IFPC -> 16 ms
    in.backoffEnabled = true;
    in.hasPendingFence = true;
    assert(computeWorkerSleepMs(in) == kActiveTickMs);
    in.hasPendingFence = false;
    in.uiActive = true;
    assert(computeWorkerSleepMs(in) == kActiveTickMs);
    in.uiActive = false;
    in.curOpp = 5u;
    assert(computeWorkerSleepMs(in) == kActiveTickMs);
    in.curOpp = 1u;
    in.minbwWant = true;
    in.minbwActive = false;
    assert(computeWorkerSleepMs(in) == kActiveTickMs);
    in.minbwActive = true;
    in.ifpcOn = true;
    in.ifpcWant = true;
    in.ifpcSettled = false;
    assert(computeWorkerSleepMs(in) == kActiveTickMs);

    // 4. Mode transition pending -> stays at 16 ms so toggle takes effect immediately
    in.ifpcSettled = true;
    in.dcvsTransitionPending = true;
    assert(computeWorkerSleepMs(in) == kActiveTickMs);
    in.dcvsTransitionPending = false;
    in.ifpcWant = false;
    assert(computeWorkerSleepMs(in) == kActiveTickMs);
    in.ifpcWant = true;

    // 5. Settled idle tiers: <250 ms -> 16 ms; 250..999 ms -> 100 ms; >=1000 ms -> 250 ms
    in.idleMs = 249ULL;
    assert(computeWorkerSleepMs(in) == kActiveTickMs);
    in.idleMs = 250ULL;
    assert(computeWorkerSleepMs(in) == kLightIdleTickMs);
    in.idleMs = 999ULL;
    assert(computeWorkerSleepMs(in) == kLightIdleTickMs);
    in.idleMs = 1000ULL;
    assert(computeWorkerSleepMs(in) == kDeepIdleTickMs);

    // 6. UCHE flush policy: default (mode=1) always flushes; opt-in (mode=0) flushes only on space switch
    assert(submitNeedsUcheFlush(1u, false));
    assert(submitNeedsUcheFlush(1u, true));
    assert(!submitNeedsUcheFlush(0u, false));
    assert(submitNeedsUcheFlush(0u, true));

    // 7. Zero HFI MINBW ping-pong under gpu-ifpc=1 (fast), gpu-minbw=0 while idle >= 80 ms
    uint32_t mhz[kBaldurGpuOppMaxCount + 1u] = {};
    for (uint32_t i = 0; i < kBaldurGpuOppMaxCount; ++i) mhz[i + 1u] = kBaldurGpuOppsAll[i].mhz;
    GpuDcvsState dcvs = {};
    dcvs.init(1u, kBaldurGpuOppMaxCount, gpuOppForMhz(mhz, kBaldurGpuOppMaxCount, kBaldurGpuUiFloorMhz));
    const uint64_t span = 16000000ULL;
    uint64_t nowMs = 2000ULL;
    bool minbwActive = false;
    uint32_t transitions = 0u;
    for (int tick = 0; tick < 200; ++tick) {
        nowMs += 16ULL;
        const uint32_t prevOpp = dcvs.curOpp;
        const uint32_t nextOpp = gpuDcvsStep(mhz, dcvs, 0ULL, span, false, false, 450, false, 0u, nowMs);
        // Simulate gpuIfpcTick() entering MINBW once idle >= 80 ms
        if (!minbwActive && dcvs.idleMs >= 80ULL) {
            minbwActive = true;
            dcvs.curOpp = 1u;
            transitions++;
        }
        const MinBwTransitionInput mbwIn = {
            minbwActive, false /* gpu-minbw=0 */, true /* gpu-ifpc=1 */, true /* fast */,
            nextOpp == prevOpp, false, false, dcvs.idleMs,
        };
        const bool effMinBw = computeEffectiveMinBw(mbwIn);
        if (effMinBw != minbwActive) {
            minbwActive = effMinBw;
            transitions++;
        }
        assert(!minbwActive || effMinBw);
    }
    // Exactly 1 transition (entering MINBW at 80 ms) and zero ping-pong over 200 idle ticks!
    assert(minbwActive && transitions == 1u);

    // Exiting idle (fence moved, UI active, non-zero busy -> idleMs==0, or IFPC disabled) clears MINBW cleanly
    assert(!computeEffectiveMinBw({true, false, true, true, true, true, false, 160ULL}));
    assert(!computeEffectiveMinBw({true, false, true, true, true, false, true, 160ULL}));
    assert(!computeEffectiveMinBw({true, false, true, true, true, false, false, 0ULL}));
    assert(!computeEffectiveMinBw({true, false, false, true, true, false, false, 160ULL}));
    assert(!computeEffectiveMinBw({true, false, true, true, false, false, false, 160ULL}));
}

static void testAppleArmIoDeviceSgxContract() {
    auto readAll = [](const std::string &path) {
        std::ifstream f(path);
        assert(f.is_open());
        std::stringstream ss;
        ss << f.rdbuf();
        return ss.str();
    };
    const std::string here(__FILE__);
    const size_t slash = here.rfind('/');
    const std::string gpuDir = slash == std::string::npos ? ".." : here.substr(0, slash) + "/..";

    const std::string json = readAll(gpuDir + "/Sm8750Gpu.json");
    assert(json.find("\"org.baldur.driver.ARMPlatformStandIn\": \"1.0.0\"") != std::string::npos);

    const std::string agx = readAll(gpuDir + "/BaldurGpu/BaldurAgxAccelerator.cpp");
    assert(agx.find("class NativeAdrenoGpuPublished : public AppleARMIODevice") != std::string::npos);
    assert(agx.find("OSDefineMetaClassAndStructors(NativeAdrenoGpuPublished, AppleARMIODevice);") != std::string::npos);
    const size_t dtypeAt = agx.find("static const char kAGXDeviceType[] = \"sgx\";");
    const size_t setAt = agx.find("nub->setProperty(\"device_type\", dtype);", dtypeAt);
    const size_t regAt = agx.find("nub->registerService(kIOServiceSynchronous);", setAt);
    assert(dtypeAt != std::string::npos && setAt != std::string::npos && regAt != std::string::npos);
    assert(dtypeAt < setAt && setAt < regAt);
}

int main() {
    testSpeedBinAndOppTables();
    testBusTableAndAcdPacking();
    testTsens5AndThermalPolicy();
    testDcvsAndBwDcvsOnSm8850();
    testAbiParityAndRegs();
    testGlSurfaceWireAndLayout();
    testMemoryRequest();
    testHangRecoveryGuard();
    testGpuIdleBackoffAndUchePolicy();
    testAppleArmIoDeviceSgxContract();
    std::puts("PASS: baldur-gpu-sm8850 (QFPROM bins 16/18/19 OPPs, 20.8GB/s bus, ACD, TSENS5, DCVS/BW-DCVS, FNC1 ABI v2, GL surface 0x20, hang recovery guard, idle backoff, UCHE policy & AppleARMIODevice/sgx contract)");
    return 0;
}
