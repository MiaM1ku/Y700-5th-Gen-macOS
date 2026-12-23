// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable Awinic ACF (v0.0.0.1 / v1.0.0.0) runtime parser and AW88461 (PID 0x2308)
// speaker-protection attenuation helper. No kernel headers; host-testable.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace baldur::aw {

constexpr uint32_t kAcfFileId = 0x0a15f908u;
constexpr uint32_t kAcfHdrVer0001 = 0x00000001u;
constexpr uint32_t kAcfHdrVer1000 = 0x01000000u;
constexpr uint32_t kAcfSecReg = 0u;
constexpr uint32_t kAcfSecHdrReg = 4u;
constexpr uint32_t kBinHdrVer100 = 0x01000000u;
constexpr uint32_t kBinDataTypeReg = 0u;
constexpr uint32_t kBinDataVer1 = 1u;
constexpr uint32_t kAcfMaxBytes = 65536u;
constexpr unsigned kMaxAmps = 2u;
constexpr unsigned kMaxRegs = 128u;
constexpr uint16_t kPid2308 = 0x2308u;
constexpr uint16_t kMuteVol = 1023u;
constexpr uint32_t kMinAtten = 21u;
constexpr uint32_t kDefaultAtten = 159u;

struct RegEntry {
    uint8_t reg;
    uint16_t value;
};

struct AmpProfile {
    RegEntry regs[kMaxRegs];
    unsigned count = 0;
    uint16_t initVolume = 0;
    uint16_t intMask = 0xffffu;
    bool txenEnabled = false;
    bool noiseGateEnabled = false;
};

struct AcfTable {
    AmpProfile amp[kMaxAmps];
    uint32_t headerVersion = 0;
    uint32_t ddtCount = 0;
};

inline uint16_t le16(const uint8_t *p) {
    return uint16_t(p[0]) | (uint16_t(p[1]) << 8);
}

inline uint32_t le32(const uint8_t *p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

// Awinic ACF reflected CRC-8 (aw_dev_parse_crc8_check).
inline uint8_t crc8(const uint8_t *data, uint32_t size) {
    uint8_t c = 0;
    for (uint32_t k = 0; k < size; ++k) {
        uint8_t b = data[k];
        for (unsigned i = 0; i < 8; ++i) {
            if ((c ^ b) & 1u) {
                c ^= 0x18u;
                c >>= 1;
                c |= 0x80u;
            } else {
                c >>= 1;
            }
            b >>= 1;
        }
    }
    return c;
}

// Clamp speaker attenuation to the hardware safety floor (never below kMinAtten)
// and add to the ACF Music profile's init volume (SYSCTRL2[9:0], max 1023 = mute).
inline uint16_t attenuatedVolume(uint16_t initVol, uint32_t atten) {
    if (atten < kMinAtten) atten = kMinAtten;
    const uint32_t total = uint32_t(initVol & 0x3ffu) + atten;
    return uint16_t(total > kMuteVol ? kMuteVol : total);
}

inline uint32_t clampAttenuation(uint32_t atten) {
    if (atten < kMinAtten) return kMinAtten;
    if (atten > kMuteVol) return kMuteVol;
    return atten;
}

inline bool appendRegPairs(const uint8_t *pairs, uint32_t pairCount, AmpProfile &dst, const char **err) {
    if (pairCount == 0 || pairCount > kMaxRegs) {
        if (err) *err = "invalid register count";
        return false;
    }
    dst = {};
    for (uint32_t i = 0; i < pairCount; ++i) {
        const uint16_t reg = le16(pairs + i * 4u);
        const uint16_t val = le16(pairs + i * 4u + 2u);
        if (reg == 0x00ffu) continue; // Awinic end/delay sentinel
        if (reg >= 0x006fu) {
            if (err) *err = "register address outside writable range";
            return false;
        }
        dst.regs[dst.count++] = {uint8_t(reg), val};
        if (reg == 0x03u) dst.intMask = val;
        else if (reg == 0x04u) dst.txenEnabled = (val & (1u << 13)) != 0;
        else if (reg == 0x05u) dst.initVolume = uint16_t(val & 0x3ffu);
        else if (reg == 0x5eu) dst.noiseGateEnabled = (val & 1u) != 0;
    }
    if (dst.count == 0) {
        if (err) *err = "empty register table";
        return false;
    }
    return true;
}

inline bool parseAcf(const uint8_t *buf, uint32_t len, AcfTable &out, const char **err = nullptr) {
    out = {};
    if (err) *err = nullptr;
    if (!buf || len < 80u || len > kAcfMaxBytes) {
        if (err) *err = "invalid ACF size";
        return false;
    }
    const uint32_t fileId = le32(buf + 0);
    const uint32_t ddtSize = le32(buf + 52);
    const uint32_t ddtNum = le32(buf + 56);
    const uint32_t hdrOffset = le32(buf + 60);
    const uint32_t hdrVer = le32(buf + 64);
    if (fileId != kAcfFileId) {
        if (err) *err = "bad ACF magic";
        return false;
    }
    uint32_t entrySize = 0;
    if (hdrVer == kAcfHdrVer0001) entrySize = 64u;
    else if (hdrVer == kAcfHdrVer1000) entrySize = 100u;
    else {
        if (err) *err = "unsupported ACF header version";
        return false;
    }
    if (hdrOffset < 80u || ddtNum == 0 || ddtNum > 64u || ddtSize != ddtNum * entrySize) {
        if (err) *err = "invalid ACF DDT geometry";
        return false;
    }
    const uint64_t hdrDdtEnd = uint64_t(hdrOffset) + uint64_t(ddtSize);
    if (hdrDdtEnd > len) {
        if (err) *err = "ACF DDT overflows file";
        return false;
    }
    uint64_t totalBytes = hdrDdtEnd;
    for (uint32_t i = 0; i < ddtNum; ++i) {
        const uint8_t *dde = buf + hdrOffset + i * entrySize;
        const uint32_t dataSize = le32(dde + 32);
        const uint32_t dataOffset = le32(dde + 36);
        const uint32_t dataCrc = le32(dde + 40);
        if (uint64_t(dataOffset) + uint64_t(dataSize) > len) {
            if (err) *err = "ACF entry overflows file";
            return false;
        }
        totalBytes += dataSize;
        if (crc8(buf + dataOffset, dataSize) != uint8_t(dataCrc & 0xffu)) {
            if (err) *err = "ACF entry CRC8 mismatch";
            return false;
        }
    }
    if (totalBytes != len) {
        if (err) *err = "ACF total payload size mismatch";
        return false;
    }
    for (uint32_t i = 0; i < ddtNum; ++i) {
        const uint8_t *dde = buf + hdrOffset + i * entrySize;
        const uint16_t devIdx = le16(dde + 20);
        const uint16_t devProf = le16(dde + 26);
        const uint32_t dataType = le32(dde + 28);
        const uint32_t dataSize = le32(dde + 32);
        const uint32_t dataOffset = le32(dde + 36);
        if (devProf != 0u || devIdx >= kMaxAmps) continue; // Music profile (0) for amp 0 & amp 1
        const uint8_t *pay = buf + dataOffset;
        if (dataType == kAcfSecHdrReg) {
            if (dataSize < 64u) {
                if (err) *err = "short aw_bin header";
                return false;
            }
            const uint32_t wantSum = le32(pay + 0);
            uint32_t gotSum = 0;
            for (uint32_t k = 4u; k < dataSize; ++k) gotSum += pay[k];
            if (gotSum != wantSum) {
                if (err) *err = "aw_bin checksum mismatch";
                return false;
            }
            const uint32_t binHdrVer = le32(pay + 4);
            const uint32_t binDataType = le32(pay + 8);
            const uint32_t binDataVer = le32(pay + 12);
            const uint32_t binDataLen = le32(pay + 16);
            const uint32_t regByteLen = le32(pay + 32);
            const uint32_t dataByteLen = le32(pay + 36);
            const uint32_t regNum = le32(pay + 60);
            if (binHdrVer != kBinHdrVer100 || binDataType != kBinDataTypeReg || binDataVer != kBinDataVer1 ||
                regByteLen != 2u || dataByteLen != 2u || binDataLen != dataSize - 60u ||
                binDataLen < 4u || (binDataLen - 4u) % 4u != 0u || regNum != (binDataLen - 4u) / 4u) {
                if (err) *err = "malformed aw_bin register header";
                return false;
            }
            if (!appendRegPairs(pay + 64u, regNum, out.amp[devIdx], err)) return false;
        } else if (dataType == kAcfSecReg) {
            if (dataSize % 4u != 0u) {
                if (err) *err = "unaligned raw register section";
                return false;
            }
            if (!appendRegPairs(pay, dataSize / 4u, out.amp[devIdx], err)) return false;
        }
    }
    if (out.amp[0].count == 0 || out.amp[1].count == 0) {
        if (err) *err = "missing Music profile for amp 0 or amp 1";
        return false;
    }
    out.headerVersion = hdrVer;
    out.ddtCount = ddtNum;
    return true;
}

} // namespace baldur::aw
