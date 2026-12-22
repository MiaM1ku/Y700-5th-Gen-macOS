// SPDX-License-Identifier: BSD-2-Clause-Patent
// Kext-safe MMIO mapping, GICD SPI mask, SM8850 TSENS5 GPU temperature polling,
// and SM8850 AOSS QMP mailbox support for BaldurGpu (SM8850 Adreno 840v2).
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <libkern/OSAtomic.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include "Sm8750Spmi.h"
#include "BaldurPowerProto.h"
#include "BaldurGpuDiag.h"

#ifndef VM_WIMG_WCOMB
#define VM_WIMG_WCOMB 0x6
#endif

namespace {
struct IoSlot {
    IOMemoryMap *map;
    vm_offset_t va;
};
constexpr unsigned kMaxMaps = 64;
IoSlot gMaps[kMaxMaps] = {};
IOLock *gMapLock = nullptr;

IOMemoryMap *gGicdMap = nullptr;
volatile uint32_t *gGicd = nullptr;
constexpr uint64_t kGicdPhys = 0x17000000ULL;
constexpr uint32_t kGicdSize = 0x10000u;

// SM8850 TSENS5 (/soc/tsens5@c22e000): ch 0..10 = gpuss-0..10, ch 11 = ddr (read-only TM status)
constexpr uint64_t kTsens5TmPhys = 0x0c22e000ULL;
constexpr uint32_t kTsens5TmSize = 0x1000u;
IOLock *gTsensLock = nullptr;
volatile uint8_t *gTsens5Va = nullptr;
bool gTsens5Attempted = false;
volatile int32_t gLastGpuTempDeciC = opd2515_power::kTsensInvalidDeciC;

// SM8850 AOSS QMP (/soc/power-controller@c300000 + /soc/qcom,ipcc@1106000, mboxes=<&ipcc 0 0>)
constexpr uint64_t kAossQmpPhys = 0x0c300000ULL;
constexpr uint32_t kAossQmpSize = 0x400u;
constexpr uint64_t kIpccPhys    = 0x01106000ULL;
constexpr uint32_t kIpccSize    = 0x1000u;
constexpr uint32_t kIpccSendOff = 0x0cu; // IPCC_REG_SEND_ID: (client=0 AOP << 16) | (signal=0 GLINK_QMP)
constexpr uint32_t kQmpMagic    = 0x4d41494cu; // "MAIL"
constexpr uint32_t kQmpStateUp  = 0x0000ffffu;
constexpr uint32_t kQmpStateDn  = 0xffff0000u;
constexpr uint32_t kQmpMsgBytes = 64u;
IOLock *gQmpLock = nullptr;
volatile uint8_t *gQmpMsgramVa = nullptr;
volatile uint8_t *gQmpIpccVa   = nullptr;
bool gQmpMappedAttempted = false;
bool gQmpOpen = false;
uint32_t gQmpMboxOff = 0u;

static inline uint32_t mmioRd32(volatile uint8_t *base, uint32_t off) {
    uint32_t v = *reinterpret_cast<volatile uint32_t *>(base + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

static inline void mmioWr32(volatile uint8_t *base, uint32_t off, uint32_t v) {
    *reinterpret_cast<volatile uint32_t *>(base + off) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

IOLock *ensureLock(IOLock * volatile *slot) {
    IOLock *lk = *slot;
    if (!lk) {
        IOLock *fresh = IOLockAlloc();
        if (fresh && !OSCompareAndSwapPtr(nullptr, fresh, reinterpret_cast<void * volatile *>(slot))) {
            IOLockFree(fresh);
        }
        lk = *slot;
    }
    return lk;
}

void ensureMapLock() {
    (void)ensureLock(&gMapLock);
}

void ensureGicd() {
    if (gGicd) return;
    IODeviceMemory *m = IODeviceMemory::withRange(kGicdPhys, kGicdSize);
    if (!m) return;
    gGicdMap = m->map(kIOMapAnywhere | kIOMapInhibitCache);
    m->release();
    if (gGicdMap) gGicd = reinterpret_cast<volatile uint32_t *>(gGicdMap->getVirtualAddress());
}

bool qmpWaitWord(uint32_t off, uint32_t want) {
    for (unsigned i = 0u; i < 1000u; ++i) {
        if (mmioRd32(gQmpMsgramVa, off) == want) return true;
        if (i < 50u) IODelay(100);
        else IOSleep(1);
    }
    return false;
}

bool qmpEnsureOpenLocked() {
    if (gQmpOpen) return true;
    if (!gQmpMappedAttempted) {
        gQmpMappedAttempted = true;
        IODeviceMemory *m1 = IODeviceMemory::withRange(kAossQmpPhys, kAossQmpSize);
        if (m1) {
            IOMemoryMap *map = m1->map(kIOMapAnywhere | kIOMapInhibitCache);
            m1->release();
            if (map) gQmpMsgramVa = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
        }
        IODeviceMemory *m2 = IODeviceMemory::withRange(kIpccPhys, kIpccSize);
        if (m2) {
            IOMemoryMap *map = m2->map(kIOMapAnywhere | kIOMapInhibitCache);
            m2->release();
            if (map) gQmpIpccVa = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
        }
    }
    if (!gQmpMsgramVa || !gQmpIpccVa) return false;
    if (mmioRd32(gQmpMsgramVa, 0x00u) != kQmpMagic || mmioRd32(gQmpMsgramVa, 0x04u) != 1u) {
        return false;
    }
    const uint32_t mboxSize = mmioRd32(gQmpMsgramVa, 0x34u);
    const uint32_t mboxOff  = mmioRd32(gQmpMsgramVa, 0x38u);
    if (mboxSize < 4u + kQmpMsgBytes || (mboxOff & 3u) != 0u || mboxOff < 0x3cu ||
        mboxOff > kAossQmpSize || mboxSize > kAossQmpSize - mboxOff) {
        return false;
    }
    gQmpMboxOff = mboxOff;
    if (mmioRd32(gQmpMsgramVa, 0x24u) == kQmpStateUp &&
        mmioRd32(gQmpMsgramVa, 0x28u) == kQmpStateUp &&
        mmioRd32(gQmpMsgramVa, 0x2cu) == kQmpStateUp &&
        mmioRd32(gQmpMsgramVa, 0x14u) == kQmpStateUp &&
        mmioRd32(gQmpMsgramVa, 0x30u) == kQmpStateUp) {
        gQmpOpen = true;
        return true;
    }
    mmioWr32(gQmpMsgramVa, 0x10u, mmioRd32(gQmpMsgramVa, 0x0cu)); // ucore_link_ack
    mmioWr32(gQmpMsgramVa, 0x24u, kQmpStateUp);                   // mcore_link_state
    mmioWr32(gQmpIpccVa, kIpccSendOff, 0u);
    if (!qmpWaitWord(0x28u, kQmpStateUp)) {
        mmioWr32(gQmpMsgramVa, 0x24u, kQmpStateDn);
        mmioWr32(gQmpIpccVa, kIpccSendOff, 0u);
        return false;
    }
    mmioWr32(gQmpMsgramVa, 0x2cu, kQmpStateUp);                   // mcore_ch_state
    mmioWr32(gQmpIpccVa, kIpccSendOff, 0u);
    if (!qmpWaitWord(0x14u, kQmpStateUp)) {
        mmioWr32(gQmpMsgramVa, 0x2cu, kQmpStateDn);
        mmioWr32(gQmpMsgramVa, 0x24u, kQmpStateDn);
        mmioWr32(gQmpIpccVa, kIpccSendOff, 0u);
        return false;
    }
    mmioWr32(gQmpMsgramVa, 0x18u, kQmpStateUp);                   // ucore_ch_ack
    mmioWr32(gQmpIpccVa, kIpccSendOff, 0u);
    if (!qmpWaitWord(0x30u, kQmpStateUp)) {
        mmioWr32(gQmpMsgramVa, 0x2cu, kQmpStateDn);
        mmioWr32(gQmpMsgramVa, 0x24u, kQmpStateDn);
        mmioWr32(gQmpIpccVa, kIpccSendOff, 0u);
        return false;
    }
    gQmpOpen = true;
    return true;
}

static const uint32_t kBaldurGpuPressureCapsMhz[4] = { 0u, 826u, 646u, 422u };
} // namespace

extern "C" {

vm_offset_t baldur_io_map(vm_offset_t phys_addr, vm_size_t size, unsigned int flags) {
    ensureMapLock();
    const uint64_t base = static_cast<uint64_t>(phys_addr) & ~0xfffULL;
    const uint64_t off  = static_cast<uint64_t>(phys_addr) - base;
    const uint64_t len  = ((off + static_cast<uint64_t>(size) + 0xfffULL) & ~0xfffULL);
    IODeviceMemory *m = IODeviceMemory::withRange(base, len);
    if (!m) return 0;
    IOOptionBits opt = kIOMapAnywhere | ((flags == VM_WIMG_WCOMB) ? kIOMapWriteCombineCache : kIOMapInhibitCache);
    IOMemoryMap *map = m->map(opt);
    m->release();
    if (!map) return 0;
    vm_offset_t va = static_cast<vm_offset_t>(map->getVirtualAddress() + off);
    if (gMapLock) IOLockLock(gMapLock);
    for (unsigned i = 0; i < kMaxMaps; ++i) {
        if (!gMaps[i].map) { gMaps[i].map = map; gMaps[i].va = va; break; }
    }
    if (gMapLock) IOLockUnlock(gMapLock);
    return va;
}

void baldur_io_unmap(vm_offset_t addr, vm_size_t sz) {
    (void)sz;
    if (!addr) return;
    IOMemoryMap *found = nullptr;
    if (gMapLock) IOLockLock(gMapLock);
    for (unsigned i = 0; i < kMaxMaps; ++i) {
        if (gMaps[i].va == addr && gMaps[i].map) {
            found = gMaps[i].map;
            gMaps[i].map = nullptr;
            gMaps[i].va = 0;
            break;
        }
    }
    if (gMapLock) IOLockUnlock(gMapLock);
    if (found) found->release();
}

IOReturn armcpu_spi_mask(uint32_t intid, bool masked) {
    if (intid < 32u || intid >= 1020u) return kIOReturnBadArgument;
    ensureGicd();
    if (!gGicd) return kIOReturnNoResources;
    const uint32_t regOff = (masked ? 0x180u : 0x100u) + 4u * (intid / 32u);
    const uint32_t bit = 1u << (intid % 32u);
    gGicd[regOff / 4u] = bit;
    __asm__ volatile("dsb sy" ::: "memory");
    return kIOReturnSuccess;
}

void sm8845_usbcon_register_cmd(int (*fn)(const char *line)) { (void)fn; }
void sm8845_usbcon_printf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char buf[256];
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    IOLog("%s", buf);
}

int opd2515_qmp_send(const char *msg) {
    if (!msg || !msg[0]) return -22;
    const size_t len = strlen(msg);
    if (len >= kQmpMsgBytes) return -7;
    IOLock *lk = ensureLock(&gQmpLock);
    if (lk) IOLockLock(lk);
    int rc = -19;
    if (qmpEnsureOpenLocked()) {
        if (!qmpWaitWord(gQmpMboxOff, 0u)) {
            rc = -16;
        } else {
            uint32_t words[kQmpMsgBytes / 4u] = {};
            for (size_t i = 0; i < len; ++i) {
                words[i / 4u] |= static_cast<uint32_t>(static_cast<uint8_t>(msg[i])) << (8u * (i % 4u));
            }
            for (unsigned i = 0u; i < kQmpMsgBytes / 4u; ++i) {
                mmioWr32(gQmpMsgramVa, gQmpMboxOff + 4u + 4u * i, words[i]);
            }
            mmioWr32(gQmpMsgramVa, gQmpMboxOff, kQmpMsgBytes);
            (void)mmioRd32(gQmpMsgramVa, gQmpMboxOff);
            mmioWr32(gQmpIpccVa, kIpccSendOff, 0u);
            if (qmpWaitWord(gQmpMboxOff, 0u)) {
                rc = 0;
            } else {
                mmioWr32(gQmpMsgramVa, gQmpMboxOff, 0u);
                rc = -110;
            }
        }
    }
    if (lk) IOLockUnlock(lk);
    return rc;
}

int32_t opd2515_thermal_get_gpu_deci(void) {
    IOLock *lk = ensureLock(&gTsensLock);
    if (lk) IOLockLock(lk);
    if (!gTsens5Va && !gTsens5Attempted) {
        gTsens5Attempted = true;
        IODeviceMemory *m = IODeviceMemory::withRange(kTsens5TmPhys, kTsens5TmSize);
        if (m) {
            IOMemoryMap *map = m->map(kIOMapAnywhere | kIOMapInhibitCache);
            m->release();
            if (map) gTsens5Va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
        }
    }
    int32_t maxDeci = opd2515_power::kTsensInvalidDeciC;
    if (gTsens5Va) {
        for (uint32_t ch = 0u; ch < opd2515_power::kTsensGpuSensorCount; ++ch) {
            const uint32_t off = opd2515_power::kTsensTmStatusOff + ch * 4u;
            const uint32_t r0 = mmioRd32(gTsens5Va, off);
            const uint32_t r1 = (r0 & opd2515_power::kTsensTrdyBit) ? r0 : mmioRd32(gTsens5Va, off);
            const uint32_t r2 = ((r0 & opd2515_power::kTsensTrdyBit) ||
                                 (r1 & opd2515_power::kTsensTrdyBit) ||
                                 ((r0 & 0xfffu) == (r1 & 0xfffu)))
                                    ? r1
                                    : mmioRd32(gTsens5Va, off);
            bool valid = false;
            const int32_t d = opd2515_power::tsensResolveReads(r0, r1, r2, &valid);
            if (valid && d > maxDeci) maxDeci = d;
        }
    }
    if (lk) IOLockUnlock(lk);
    if (maxDeci > opd2515_power::kTsensInvalidDeciC) {
        __atomic_store_n(&gLastGpuTempDeciC, maxDeci, __ATOMIC_RELEASE);
    }
    return maxDeci;
}

uint8_t opd2515_thermal_get_pressure(void) {
    const int32_t d = __atomic_load_n(&gLastGpuTempDeciC, __ATOMIC_ACQUIRE);
    return opd2515_power::baldurGpuThermalPressure(d);
}

void opd2515_thermal_get_gpu_policy(uint8_t *outPressure, int32_t *outPassiveDeciC,
                                    int32_t *outCoolDeciC, const uint32_t **outCapTable) {
    const int32_t d = __atomic_load_n(&gLastGpuTempDeciC, __ATOMIC_ACQUIRE);
    if (outPressure)     *outPressure     = opd2515_power::baldurGpuThermalPressure(d);
    if (outPassiveDeciC) *outPassiveDeciC = 850; // 85.0 C passive step-down
    if (outCoolDeciC)    *outCoolDeciC    = 750; // 75.0 C cool recovery
    if (outCapTable)     *outCapTable     = kBaldurGpuPressureCapsMhz;
}

uint32_t opd2515_thermal_get_profile_gen(void) { return 0; }
int opd2515_buttons_is_screen_off(void) { return 0; }
int opd2515_dump_ws_crash(int force) { (void)force; return 0; }
void sm8750_gpu_input_boost(void);

// Shared SM8750/SM8850 cross-kext lock/vote words exported by Sm8750Gpu
volatile uint32_t sm8750_scm_owner = 0;
volatile uint32_t sm8750_wcn_rails_state = 0;
volatile uint32_t sm8750_wcn_pmu_owner = 0;
volatile uint32_t sm8750_mm_votes_owner = 0;
volatile uint32_t sm8750_mm_votes[32] = {};
Sm8750SpmiWords sm8750_spmi_words = {};
volatile uint32_t sm8750_gcc_vote_owner = 0;
volatile uint32_t sm8750_rpmh_drv2_owner = 0;

volatile uint64_t opd2515_ui_swap_abs = 0;
volatile uint64_t opd2515_ui_fast_swap_abs = 0;
volatile uint32_t opd2515_ui_swap_boost = 0;
volatile uint64_t opd2515_ui_touch_abs = 0;
volatile uint64_t opd2515_ui_hid_abs = 0;

uint64_t mach_absolute_time(void);
void sm8750_gpu_input_boost(void) {
    __atomic_store_n(&opd2515_ui_touch_abs, mach_absolute_time(), __ATOMIC_RELEASE);
    baldur_gpu_wake_dcvs();
}

} // extern "C"
