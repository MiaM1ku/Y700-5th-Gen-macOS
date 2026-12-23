// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for SM8850 (baldur / Adreno 840v2) BaldurGpu speed-bin OPP selection,
// DDR bus quantization, ACD packing (>17 OPPs), TSENS5 11-sensor GPU thermal decoding,
// dynamic GPU DCVS + BW-DCVS policy, and NativeAdrenoAbiFencePage v2 parity.
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "BaldurGen8Regs.h"
#include "BaldurPowerProto.h"
#include "BaldurGpuDiag.h"
#include "BaldurGlSurface.h"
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
    const uint32_t uiFloor = gpuOppForMhz(mhz, maxOpp, 578u);
    const uint32_t bwFloor = gpuOppForMhz(mhz, maxOpp, 826u);
    assert(uiFloor == 10u && mhz[uiFloor] == 578u);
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

    // 2. Touch/UI active -> jumps immediately to 578 MHz UI floor (OPP 10, NOT 342 MHz OPP 5!)
    nowMs += 16ULL;
    opp = gpuDcvsStep(mhz, st, 1000000ULL, span, true, true, 480, false, 0u, nowMs, 50u, 850, 750, caps);
    assert(opp == uiFloor && mhz[opp] == 578u);

    // 3. Sustained 98% GPU load (4 ticks = 64ms >= 50ms) -> boosts all the way to 1300 MHz (OPP 19)
    for (int i = 0; i < 4; ++i) {
        nowMs += 16ULL;
        opp = gpuDcvsStep(mhz, st, (span * 98ULL) / 100ULL, span, true, false, 600, false, 0u, nowMs, 85u, 850, 750, caps);
    }
    assert(opp == maxOpp && mhz[opp] == 1300u);

    // 4. Thermal protection: at 88 C (pressure 1, passive >= 85 C), GPU caps <= 826 MHz!
    nowMs += 100ULL;
    opp = gpuDcvsStep(mhz, st, (span * 98ULL) / 100ULL, span, true, false, 880, true,
                      baldurGpuThermalPressure(880), nowMs, 85u, 850, 750, caps);
    assert(mhz[opp] <= 826u);

    // 5. Critical 115 C -> immediate emergency floor to 160 MHz (OPP 1)
    nowMs += 100ULL;
    opp = gpuDcvsStep(mhz, st, (span * 98ULL) / 100ULL, span, true, false, 1150, true,
                      baldurGpuThermalPressure(1150), nowMs, 85u, 850, 750, caps);
    assert(opp == 1u && mhz[opp] == 160u);

    // 6. BW-DCVS sustained memory-bound workload caps GX to bwFloor (826 MHz) while keeping max DDR bus (11)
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

int main() {
    testSpeedBinAndOppTables();
    testBusTableAndAcdPacking();
    testTsens5AndThermalPolicy();
    testDcvsAndBwDcvsOnSm8850();
    testAbiParityAndRegs();
    testGlSurfaceWireAndLayout();
    std::puts("PASS: baldur-gpu-sm8850 (QFPROM bins 16/18/19 OPPs, 20.8GB/s bus, ACD, TSENS5, DCVS/BW-DCVS, FNC1 ABI v2, GL surface 0x20)");
    return 0;
}
