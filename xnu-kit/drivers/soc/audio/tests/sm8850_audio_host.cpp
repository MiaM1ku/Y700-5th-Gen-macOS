// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for SM8850 (TB-323FU / baldur) audio components:
//   - AwAcf.h (ACF v0.0.0.1 & v1.0.0.0 parser, CRC-8, aw_bin checksum, safety attenuation floor)
//   - AwSysst.h (AW88461 PID 0x2308 SYSST checks with/without noise gate)
//   - StreamMap.h (SM8850 apps-smmu CB exclusions 0/3/7/8/>=78, CBAR/FSR filtering, 4 audio SIDs)
//   - BaldurAudioBoard.h & BaldurMicBoard.h hardware map invariants & TX SWR_MIC mux mapping
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>
#include "BaldurAudioBoard.h"
#include "BaldurMicBoard.h"
#include "AwAcf.h"
#include "AwSysst.h"
#include "StreamMap.h"

static unsigned gChecks = 0;
#define CHECK(x) do { \
    if (!(x)) { \
        fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x); \
        exit(1); \
    } \
    ++gChecks; \
} while (0)

static void put16(std::vector<uint8_t> &v, size_t off, uint16_t val) {
    v[off] = uint8_t(val & 0xffu);
    v[off + 1] = uint8_t(val >> 8);
}

static void put32(std::vector<uint8_t> &v, size_t off, uint32_t val) {
    v[off] = uint8_t(val & 0xffu);
    v[off + 1] = uint8_t((val >> 8) & 0xffu);
    v[off + 2] = uint8_t((val >> 16) & 0xffu);
    v[off + 3] = uint8_t((val >> 24) & 0xffu);
}

struct RegPair { uint16_t reg, val; };

static std::vector<uint8_t> makeAwBin(const std::vector<RegPair> &pairs) {
    const uint32_t dataLen = 4u + uint32_t(pairs.size()) * 4u;
    std::vector<uint8_t> b(60u + dataLen, 0);
    put32(b, 4, baldur::aw::kBinHdrVer100);
    put32(b, 8, baldur::aw::kBinDataTypeReg);
    put32(b, 12, baldur::aw::kBinDataVer1);
    put32(b, 16, dataLen);
    put32(b, 32, 2u);
    put32(b, 36, 2u);
    put32(b, 60, uint32_t(pairs.size()));
    for (size_t i = 0; i < pairs.size(); ++i) {
        put16(b, 64u + i * 4u, pairs[i].reg);
        put16(b, 64u + i * 4u + 2u, pairs[i].val);
    }
    uint32_t sum = 0;
    for (size_t i = 4; i < b.size(); ++i) sum += b[i];
    put32(b, 0, sum);
    return b;
}

static std::vector<uint8_t> makeRawRegs(const std::vector<RegPair> &pairs) {
    std::vector<uint8_t> b(pairs.size() * 4u, 0);
    for (size_t i = 0; i < pairs.size(); ++i) {
        put16(b, i * 4u, pairs[i].reg);
        put16(b, i * 4u + 2u, pairs[i].val);
    }
    return b;
}

struct DdeSpec {
    uint16_t devIdx;
    uint16_t devProf;
    uint32_t dataType;
    std::vector<uint8_t> payload;
};

static std::vector<uint8_t> makeAcf(uint32_t hdrVer, const std::vector<DdeSpec> &specs) {
    const uint32_t entrySize = (hdrVer == baldur::aw::kAcfHdrVer1000) ? 100u : 64u;
    const uint32_t hdrOff = 80u;
    const uint32_t ddtSize = uint32_t(specs.size()) * entrySize;
    uint32_t total = hdrOff + ddtSize;
    for (const auto &s : specs) total += uint32_t(s.payload.size());
    std::vector<uint8_t> acf(total, 0);
    put32(acf, 0, baldur::aw::kAcfFileId);
    put32(acf, 52, ddtSize);
    put32(acf, 56, uint32_t(specs.size()));
    put32(acf, 60, hdrOff);
    put32(acf, 64, hdrVer);
    uint32_t cursor = hdrOff + ddtSize;
    for (size_t i = 0; i < specs.size(); ++i) {
        const size_t dde = hdrOff + i * entrySize;
        const auto &s = specs[i];
        put16(acf, dde + 20, s.devIdx);
        put16(acf, dde + 26, s.devProf);
        put32(acf, dde + 28, s.dataType);
        put32(acf, dde + 32, uint32_t(s.payload.size()));
        put32(acf, dde + 36, cursor);
        put32(acf, dde + 40, baldur::aw::crc8(s.payload.data(), uint32_t(s.payload.size())));
        memcpy(acf.data() + cursor, s.payload.data(), s.payload.size());
        cursor += uint32_t(s.payload.size());
    }
    return acf;
}

static void testAcfParser() {
    using namespace baldur::aw;
    // Safety attenuation floor and volume clamping.
    CHECK(clampAttenuation(0) == kMinAtten);
    CHECK(clampAttenuation(20) == kMinAtten);
    CHECK(clampAttenuation(21) == 21u);
    CHECK(clampAttenuation(159) == 159u);
    CHECK(clampAttenuation(5000) == kMuteVol);
    CHECK(attenuatedVolume(11, 0) == 32u);     // 11 + floor(21)
    CHECK(attenuatedVolume(11, 159) == 170u);  // 11 + 159
    CHECK(attenuatedVolume(950, 159) == kMuteVol);

    const std::vector<RegPair> amp0Regs = {
        {0x03, 0x1234},
        {0x04, 0xf240}, // I2STXEN (bit 13) set
        {0x05, 0xc00b}, // initVol = 11
        {0x1f, 0xa30b},
        {0x5e, 0x0651}, // NG_EN (bit 0) set
        {0x00ff, 0x0000}, // end sentinel skipped
    };
    const std::vector<RegPair> amp1Regs = {
        {0x03, 0x5678},
        {0x04, 0xd240}, // I2STXEN (bit 13) clear
        {0x05, 0xc00c}, // initVol = 12
        {0x5e, 0x0650}, // NG_EN clear
    };
    const std::vector<RegPair> voiceRegs = {
        {0x05, 0xc099}, // non-Music profile (prof=1) must be ignored
    };

    // Valid ACF v0.0.0.1 mixing HDR_REG (amp 0) and raw REG (amp 1) plus ignored prof=1.
    auto valid0001 = makeAcf(kAcfHdrVer0001, {
        {0, 0, kAcfSecHdrReg, makeAwBin(amp0Regs)},
        {1, 0, kAcfSecReg, makeRawRegs(amp1Regs)},
        {0, 1, kAcfSecReg, makeRawRegs(voiceRegs)},
    });
    AcfTable tbl;
    const char *err = nullptr;
    CHECK(parseAcf(valid0001.data(), uint32_t(valid0001.size()), tbl, &err) && !err);
    CHECK(tbl.headerVersion == kAcfHdrVer0001 && tbl.ddtCount == 3u);
    CHECK(tbl.amp[0].count == 5u && tbl.amp[0].initVolume == 11u && tbl.amp[0].intMask == 0x1234u);
    CHECK(tbl.amp[0].txenEnabled && tbl.amp[0].noiseGateEnabled);
    CHECK(tbl.amp[1].count == 4u && tbl.amp[1].initVolume == 12u && tbl.amp[1].intMask == 0x5678u);
    CHECK(!tbl.amp[1].txenEnabled && !tbl.amp[1].noiseGateEnabled);

    // Valid ACF v1.0.0.0 (100-byte DDE entries).
    auto valid1000 = makeAcf(kAcfHdrVer1000, {
        {0, 0, kAcfSecHdrReg, makeAwBin(amp0Regs)},
        {1, 0, kAcfSecHdrReg, makeAwBin(amp1Regs)},
    });
    CHECK(parseAcf(valid1000.data(), uint32_t(valid1000.size()), tbl, &err) && !err);
    CHECK(tbl.headerVersion == kAcfHdrVer1000 && tbl.amp[0].count == 5u && tbl.amp[1].count == 4u);

    // Corrupt magic.
    auto badMagic = valid0001;
    badMagic[0] ^= 0xffu;
    CHECK(!parseAcf(badMagic.data(), uint32_t(badMagic.size()), tbl, &err) && err);

    // Unsupported header version.
    auto badVer = valid0001;
    put32(badVer, 64, 0x02000000u);
    CHECK(!parseAcf(badVer.data(), uint32_t(badVer.size()), tbl, &err) && err);

    // Corrupt payload byte breaks CRC-8.
    auto badCrc = valid0001;
    badCrc.back() ^= 1u;
    CHECK(!parseAcf(badCrc.data(), uint32_t(badCrc.size()), tbl, &err) && err);

    // Corrupt aw_bin checksum with recomputed valid outer CRC-8.
    auto badBinPayload = makeAwBin(amp0Regs);
    badBinPayload[0] ^= 1u;
    auto badBin = makeAcf(kAcfHdrVer0001, {
        {0, 0, kAcfSecHdrReg, badBinPayload},
        {1, 0, kAcfSecReg, makeRawRegs(amp1Regs)},
    });
    CHECK(!parseAcf(badBin.data(), uint32_t(badBin.size()), tbl, &err) && err);

    // Out-of-range writable register (>= 0x6f, not 0xff).
    auto badReg = makeAcf(kAcfHdrVer0001, {
        {0, 0, kAcfSecReg, makeRawRegs({{0x05, 0x10}, {0x70, 0x1234}})},
        {1, 0, kAcfSecReg, makeRawRegs(amp1Regs)},
    });
    CHECK(!parseAcf(badReg.data(), uint32_t(badReg.size()), tbl, &err) && err);

    // Missing amp 1 Music profile.
    auto missingAmp1 = makeAcf(kAcfHdrVer0001, {
        {0, 0, kAcfSecHdrReg, makeAwBin(amp0Regs)},
        {1, 1, kAcfSecReg, makeRawRegs(amp1Regs)},
    });
    CHECK(!parseAcf(missingAmp1.data(), uint32_t(missingAmp1.size()), tbl, &err) && err);

    // Truncated / empty / null.
    CHECK(!parseAcf(nullptr, 0, tbl, &err));
    CHECK(!parseAcf(valid0001.data(), 79u, tbl, &err));
    CHECK(!parseAcf(valid0001.data(), uint32_t(valid0001.size()) - 1u, tbl, &err));
}

static void testSysst() {
    CHECK(aw88261_sysst_ready(0x0011u));
    CHECK(!aw88261_sysst_ready(0x0001u));
    CHECK(!aw88261_sysst_ready(0x0010u));
    // PID 0x2308 with noise gate enabled requires BSTS|CLKS|PLLS (0x0211).
    CHECK(aw2308_sysst_ready(0x0211u, true));
    CHECK(aw2308_sysst_ready(0x0311u, true));
    CHECK(!aw2308_sysst_ready(0x0011u, true)); // missing BSTS
    CHECK(!aw2308_sysst_ready(0x0201u, true)); // missing CLKS
    CHECK(!aw2308_sysst_ready(0x0210u, true)); // missing PLLS
    // Without noise gate, SWS (bit 8) is also required (0x0311).
    CHECK(!aw2308_sysst_ready(0x0211u, false));
    CHECK(aw2308_sysst_ready(0x0311u, false));
}

struct MockSmmu {
    static constexpr unsigned kPages = 128u;
    static constexpr unsigned kBanks = 80u;
    static constexpr unsigned kGroups = 128u;
    uint32_t smr[kGroups] = {};
    uint32_t s2cr[kGroups] = {};
    uint32_t cbar[kBanks] = {};
    uint32_t sctlr[kBanks] = {};
    uint32_t fsr[kBanks] = {};
    bool trapForbiddenReads = true;
    unsigned forbiddenReadCount = 0;

    uint32_t read(unsigned off) {
        using namespace sm8750wifi::iova;
        if (off == kIdr0) return kIdr0S1ts | kGroups;
        // pages = 2 << ((id1 >> 28) & 7) -> 128 = 2 << 6 -> field=6.
        if (off == kIdr1) return (6u << 28) | kBanks;
        if (off == kIdr2) return kIdr2Ptfs4k | (1u << 4); // 36-bit OAS
        if (off >= smrOffset(0) && off < smrOffset(kGroups))
            return smr[(off - smrOffset(0)) / 4u];
        if (off >= s2crOffset(0) && off < s2crOffset(kGroups))
            return s2cr[(off - s2crOffset(0)) / 4u];
        if (off >= cbarOffset(0) && off < cbarOffset(kBanks))
            return cbar[(off - cbarOffset(0)) / 4u];
        if (off >= kPages * 4096u) {
            const unsigned b = (off - kPages * 4096u) / 4096u;
            const unsigned reg = (off - kPages * 4096u) % 4096u;
            CHECK(b < kBanks);
            if (baldur::isForbiddenAudioBank(b)) {
                ++forbiddenReadCount;
                if (trapForbiddenReads) CHECK(!"read forbidden SM8850 CB MMIO");
            }
            if (reg == kCbSctlr) return sctlr[b];
            if (reg == kCbFsr) return fsr[b];
        }
        return 0;
    }
};

static void testSmmuBankSelection() {
    using namespace baldur;
    using namespace sm8750wifi::iova;
    CHECK(isForbiddenAudioBank(0));
    CHECK(isForbiddenAudioBank(3));
    CHECK(isForbiddenAudioBank(7));
    CHECK(isForbiddenAudioBank(8));
    CHECK(isForbiddenAudioBank(78));
    CHECK(isForbiddenAudioBank(79));
    CHECK(isForbiddenAudioBank(127));
    CHECK(!isForbiddenAudioBank(1));
    CHECK(!isForbiddenAudioBank(9));
    CHECK(!isForbiddenAudioBank(76));
    CHECK(!isForbiddenAudioBank(77));

    MockSmmu mmu;
    // Simulate VPU taking the top 2 SMRs (127, 126) and CB 77; low SMRs 0..3 remain free
    // and must NOT be touched because audio allocates from the high end (125..122).
    mmu.smr[127] = 0x80000000u | 0x1940u; mmu.s2cr[127] = 77u;
    mmu.smr[126] = 0x80000000u | 0x1941u; mmu.s2cr[126] = 77u;
    // CB 77 active (e.g. Iris VPU), CB 76 faulted, CB 75 non-S1 CBAR (type=0, nonzero).
    mmu.sctlr[77] = kSctlrM;
    mmu.fsr[76] = 2u;
    mmu.cbar[75] = 0x00001234u;
    // CB 74 clean S1 bank.
    mmu.cbar[74] = kCbarStage1;

    Match matches[count];
    unsigned nMatches = 0, bank = 0, cb = 0, oas = 0;
    CHECK(findAudioBank(mmu, matches, nMatches, bank, cb, oas));
    CHECK(mmu.forbiddenReadCount == 0u);
    CHECK(bank == 74u && cb == (MockSmmu::kPages + 74u) * 4096u && oas == 1u);
    CHECK(nMatches == 4u);
    bool seenSid[4] = {};
    for (unsigned i = 0; i < nMatches; ++i) {
        CHECK(matches[i].slot >= 122u && matches[i].slot <= 125u);
        for (unsigned j = 0; j < 4; ++j)
            if (matches[i].desired == (0x80000000u | baldur_audio_sids[j])) seenSid[j] = true;
    }
    for (bool s : seenSid) CHECK(s);

    // If all non-forbidden banks are busy/faulted, must fail WITHOUT touching CB 0/3/7/8/78/79.
    MockSmmu full;
    for (unsigned b = 0; b < MockSmmu::kBanks; ++b) {
        if (!isForbiddenAudioBank(b)) full.sctlr[b] = kSctlrM;
    }
    CHECK(!findAudioBank(full, matches, nMatches, bank, cb, oas));
    CHECK(full.forbiddenReadCount == 0u);

    // Pre-existing SMR pointing an audio SID to forbidden CB 8 must be rejected without reading CB 8.
    MockSmmu badExisting;
    badExisting.smr[0] = 0x80000000u | 0x1001u;
    badExisting.s2cr[0] = 8u; // type=0 (translate), cb=8 (forbidden)
    CHECK(!findAudioBank(badExisting, matches, nMatches, bank, cb, oas));
    CHECK(badExisting.forbiddenReadCount == 0u);
}

static void testBoardInvariants() {
    CHECK(BALDUR_AUDIO_SM8850 == 1u);
    CHECK(BALDUR_AUDIO_TLMM == 0xf100000u);
    CHECK(BALDUR_AUDIO_SMMU == 0x15000000u);
    CHECK(BALDUR_AUDIO_SMMU_SIZE == 0x100000u);
    CHECK(BALDUR_AUDIO_SMMU_MAX_CB == 77u);
    CHECK(BALDUR_AUDIO_AMP_COUNT == 2u);
    CHECK(BALDUR_AUDIO_AMP_PID == 0x2308u);
    CHECK(BALDUR_AUDIO_I2S_CHANNELS == 2u);
    CHECK(BALDUR_AUDIO_I2S_SD_LINE == 2u);
    CHECK(BALDUR_AUDIO_DEFAULT_ATTEN == 159u);
    CHECK(BALDUR_AUDIO_MIN_ATTEN == 21u);
    CHECK(baldur_amp_addrs[0] == 0x34u && baldur_amp_addrs[1] == 0x37u);
    CHECK(baldur_amp_reset_pins[0] == 114u && baldur_amp_reset_pins[1] == 71u);
    CHECK(baldur_i2c_pins[0] == 36u && baldur_i2c_pins[1] == 37u);
    CHECK(baldur_tdm_pins[0] == 122u && baldur_tdm_pins[1] == 125u &&
          baldur_tdm_pins[2] == 123u && baldur_tdm_pins[3] == 124u);

    // Microphone & WCD9395 invariants.
    using namespace baldur::micboard;
    CHECK(reset_pin == 161u && reset_drive_ma_code == 7u);
    CHECK(!spmi_observe_ldos);
    CHECK(tx_master == 0x7630000u && rx_master == 0x6ad0000u);
    CHECK(tx_macro == 0x6ae0000u && rx_macro == 0x6ac0000u && va_macro == 0x7660000u && lpi == 0x7760000u);
    CHECK(tx_port_mapping[0] == 3u && tx_lane[2] == 1u && tx_sample_interval[2] == 1u);
    CHECK(paths[0].amic == 1u && paths[0].adc == 1u && paths[0].bias == 1u && paths[0].dec == 0u);
    CHECK(paths[1].amic == 4u && paths[1].adc == 3u && paths[1].bias == 4u && paths[1].dec == 1u);
    CHECK(sizeof(dec_tuning) / sizeof(*dec_tuning) == 10u);
    // Verify TX macro SWR_MIC mux formula: port 3 -> SWR_MIC4 (5) for ADC1, SWR_MIC6 (7) for ADC3.
    const unsigned mux0 = (tx_port_mapping[0] - 2u) * 4u + paths[0].adc;
    const unsigned mux1 = (tx_port_mapping[0] - 2u) * 4u + paths[1].adc;
    CHECK(mux0 == 5u && mux1 == 7u);
}

static void testExternalAcfFile(const char *path) {
    FILE *f = fopen(path, "rb");
    CHECK(f != nullptr);
    CHECK(fseek(f, 0, SEEK_END) == 0);
    const long sz = ftell(f);
    CHECK(sz > 0 && sz <= long(baldur::aw::kAcfMaxBytes));
    rewind(f);
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    CHECK(fread(buf.data(), 1, buf.size(), f) == buf.size());
    fclose(f);
    baldur::aw::AcfTable tbl;
    const char *err = nullptr;
    CHECK(baldur::aw::parseAcf(buf.data(), uint32_t(buf.size()), tbl, &err) && !err);
    CHECK(tbl.amp[0].count > 50u && tbl.amp[1].count > 50u);
    CHECK(tbl.amp[0].initVolume == 11u && tbl.amp[1].initVolume == 11u);
    CHECK(tbl.amp[0].txenEnabled && tbl.amp[1].txenEnabled);
    CHECK(tbl.amp[0].noiseGateEnabled && tbl.amp[1].noiseGateEnabled);
    CHECK(baldur::aw::attenuatedVolume(tbl.amp[0].initVolume, BALDUR_AUDIO_DEFAULT_ATTEN) == 170u);
    printf("PASS external ACF (%s): %u/%u regs, initVol=%u/%u, effVol=%u\n",
           path, tbl.amp[0].count, tbl.amp[1].count, tbl.amp[0].initVolume, tbl.amp[1].initVolume,
           baldur::aw::attenuatedVolume(tbl.amp[0].initVolume, BALDUR_AUDIO_DEFAULT_ATTEN));
}

int main(int argc, char **argv) {
    testAcfParser();
    testSysst();
    testSmmuBankSelection();
    testBoardInvariants();
    if (argc > 1) testExternalAcfFile(argv[1]);
    printf("PASS sm8850_audio: %u checks\n", gChecks);
    return 0;
}
