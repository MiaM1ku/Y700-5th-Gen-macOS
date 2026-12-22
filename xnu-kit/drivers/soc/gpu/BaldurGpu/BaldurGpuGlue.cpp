// SPDX-License-Identifier: BSD-2-Clause-Patent
// Kext-safe MMIO mapping, GICD SPI mask, and optional telemetry stubs for BaldurGpu (SM8850 Adreno 840v2).
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <stdint.h>
#include <stdarg.h>
#include "Sm8750Spmi.h"

#ifndef VM_WIMG_WCOMB
#define VM_WIMG_WCOMB 0x6
#endif

namespace {
struct IoSlot {
    IOMemoryMap *map;
    vm_offset_t va;
};
constexpr unsigned kMaxMaps = 24;
IoSlot gMaps[kMaxMaps] = {};
IOLock *gMapLock = nullptr;

IOMemoryMap *gGicdMap = nullptr;
volatile uint32_t *gGicd = nullptr;
constexpr uint64_t kGicdPhys = 0x17000000ULL;
constexpr uint32_t kGicdSize = 0x10000u;

void ensureMapLock() {
    if (!gMapLock) gMapLock = IOLockAlloc();
}

void ensureGicd() {
    if (gGicd) return;
    IODeviceMemory *m = IODeviceMemory::withRange(kGicdPhys, kGicdSize);
    if (!m) return;
    gGicdMap = m->map(kIOMapAnywhere | kIOMapInhibitCache);
    m->release();
    if (gGicdMap) gGicd = reinterpret_cast<volatile uint32_t *>(gGicdMap->getVirtualAddress());
}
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
int opd2515_qmp_send(const char *msg) { (void)msg; return -1; }
uint8_t opd2515_thermal_get_pressure(void) { return 0; }
void opd2515_thermal_get_gpu_policy(uint8_t *outPressure, int32_t *outPassiveDeciC,
                                    int32_t *outCoolDeciC, const uint32_t **outCapTable) {
    if (outPressure) *outPressure = 0;
    if (outPassiveDeciC) *outPassiveDeciC = 850;
    if (outCoolDeciC) *outCoolDeciC = 750;
    if (outCapTable) *outCapTable = nullptr;
}
uint32_t opd2515_thermal_get_profile_gen(void) { return 0; }
int32_t opd2515_thermal_get_gpu_deci(void) { return -9999; }
int opd2515_buttons_is_screen_off(void) { return 0; }
int opd2515_dump_ws_crash(int force) { (void)force; return 0; }
uint32_t baldur_gpu_levels_khz(uint32_t *khz, uint32_t capacity) { (void)khz; (void)capacity; return 0; }
void adreno830_dcvs_park(void) {}
void adreno830_dcvs_park_if_above(uint32_t requiredKhz) { (void)requiredKhz; }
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
    opd2515_ui_touch_abs = mach_absolute_time();
}

} // extern "C"
