// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "BaldurAudioBoard.h"
#include "../wifi/Sm8750Wifi/WifiSmmuWindow.h"
namespace baldur {
using namespace sm8750wifi::iova;
constexpr unsigned count = sizeof(baldur_audio_sids) / sizeof(*baldur_audio_sids);
struct Match { unsigned slot; uint32_t oldSmr, oldS2cr, desired; };
inline bool isForbiddenAudioBank(unsigned b) {
#if defined(BALDUR_AUDIO_SM8850) && BALDUR_AUDIO_SM8850
    // On SM8850 apps-smmu@15000000, CB 0/3/7/8 and >= 78 are platform/hypervisor reserved.
    return b == 0u || b == 3u || b == 7u || b == 8u || b > BALDUR_AUDIO_SMMU_MAX_CB;
#else
    (void)b;
    return false;
#endif
}
template<class Registers>
bool findAudioBank(Registers &mmu, Match (&matches)[count], unsigned &nMatches, unsigned &bank, unsigned &cb, unsigned &oas) {
    const unsigned id0 = mmu.read(kIdr0), id1 = mmu.read(kIdr1), id2 = mmu.read(kIdr2);
    unsigned groups = id0 & 255, banks = id1 & 255, pages = 2u << ((id1 >> 28) & 7);
    if (groups > 128) groups = 128;
    oas = idr2Oas(id2);
    if (!(id0 & kIdr0S1ts) || !(id2 & kIdr2Ptfs4k) || (id1 >> 31) || !groups || banks < 2 ||
        banks > 128 || (pages + banks)*4096 > BALDUR_AUDIO_SMMU_SIZE || !oas || oas > 5) return false;
    bool used[128] = {}, covered[count] = {};
    unsigned freeSlots[count], nFree = 0;
    nMatches = 0;
    // Scan descending so newly allocated SMR slots come from the high end (127..), matching VideoSmmu.h
    // and staying clear of low bootloader/handoff/hypervisor SMR groups.
    for (unsigned i = groups; i-- > 0;) {
        unsigned smr = mmu.read(smrOffset(i)), s2cr = mmu.read(s2crOffset(i));
        if (!(smr >> 31)) { if (nFree < count) freeSlots[nFree++] = i; continue; }
        const unsigned type = (s2cr >> 16) & 3, assigned = s2cr & 255, mask = (smr >> 16) & 0x7fff;
        if (type == 0 && assigned < banks) used[assigned] = true;
        unsigned hit = 0;
        for (unsigned j=0; j<count; ++j) {
            if ((baldur_audio_sids[j] ^ smr) & 0x7fff & ~mask) continue;
            if (covered[j]) return false;
            covered[j] = true;
            ++hit;
        }
        if (!hit) continue;
        // A masked firmware entry can be redirected only if ALL its IDs belong to audio.
        if (hit != (1u << __builtin_popcount(mask)) || nMatches == count ||
            (type == 0 && (assigned >= banks || isForbiddenAudioBank(assigned) || (mmu.read((pages+assigned)*4096) & kSctlrM)))) return false;
        matches[nMatches++] = {i,smr,s2cr,smr};
    }
    for (unsigned i=0; i<count; ++i) if (!covered[i]) {
        if (!nFree) return false;
        unsigned slot = freeSlots[--nFree];
        matches[nMatches++] = {slot, mmu.read(smrOffset(slot)), mmu.read(s2crOffset(slot)), 0x80000000u | baldur_audio_sids[i]};
    }
    // Stage-2-only banks precede the stage-1 banks. Allocate from the high end like Sm8750Wifi and Sm8750Sensors.
    const unsigned firstS1 = (id1 >> 16) & 255;
    for (unsigned b = banks - 1; b-- > firstS1;) {
        if (isForbiddenAudioBank(b)) continue;
        if (used[b]) continue;
        const unsigned off = (pages + b) * 4096;
        if (mmu.read(off) & kSctlrM) continue;
#if defined(BALDUR_AUDIO_SM8850) && BALDUR_AUDIO_SM8850
        const uint32_t cbar = mmu.read(cbarOffset(b));
        if ((cbar != 0u && ((cbar >> 16) & 3u) != 1u) || (mmu.read(off + kCbFsr) & kFsrFaults)) continue;
#endif
        bank = b; cb = off;
        return true;
    }
    return false;
}
}
