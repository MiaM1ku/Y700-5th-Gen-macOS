// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "BatteryWire.h"
#include "ChargeContract.h"
#include "PowerValues.h"
namespace baldurpower {
inline int64_t divRoundSigned(int64_t num, int64_t den) {
    return num >= 0 ? (num + den / 2) / den : (num - den / 2) / den;
}

inline AdapterKind classifyAdapter(const PbmState &b, const Sm8750ChargeContract &c,
                                   const ChargeView &view, uint64_t now, bool contractKnown) {
    if (view.path == PathPump) return AdapterKind::Supervooc;
    if (view.path == PathPps) return AdapterKind::UsbPdPps;
    if (view.path == PathFixed9) return AdapterKind::UsbPd;
    if (view.path == PathQc9) return AdapterKind::QuickCharge;
    if (view.svooc) return AdapterKind::Supervooc;
    if (contractKnown) return c.protocol == SM8750_CONTRACT_PPS ? AdapterKind::UsbPdPps : AdapterKind::UsbPd;
    if (sm8750_contract_status_fresh(&c, now) && c.connected && c.sink && c.pd) return AdapterKind::UsbPd;
    // USB property 7 (USB_ADAP_TYPE) is authoritative on this firmware (ChargeFacts.h);
    // USB property 11 (USB_REAL_TYPE) also reports HVDCP 0x80..0x82; property 6 is fallback.
    const uint32_t adap = pagani_bm_has(&b, PbmUsbAdapter) ? uint32_t(b.value[PbmUsbAdapter]) : 0;
    const uint32_t real = pagani_bm_has(&b, PbmUsbRealType) ? uint32_t(b.value[PbmUsbRealType]) : 0;
    const uint32_t type = adap ? adap : (pagani_bm_has(&b, PbmUsbType) ? uint32_t(b.value[PbmUsbType]) : 0);
    if ((adap >= 0x80u && adap <= 0x82u) || (real >= 0x80u && real <= 0x82u)) return AdapterKind::QuickCharge;
    switch (type) {
        case 8: return AdapterKind::UsbPdPps;
        case 6: case 7: case 17: return AdapterKind::UsbPd;
        case 2: case 9: return AdapterKind::Dedicated;
        case 3: return AdapterKind::UsbCdp;
        case 5: return AdapterKind::TypeC;
        case 1:
        default: return AdapterKind::UsbHost;
    }
}

inline const char *adapterDescription(AdapterKind k) {
    switch (k) {
        case AdapterKind::Supervooc: return "SUPERVOOC";
        case AdapterKind::UsbPdPps: return "PD PPS";
        case AdapterKind::UsbPd: return "PD";
        case AdapterKind::QuickCharge: return "QC";
        case AdapterKind::Dedicated: return "USB DCP";
        case AdapterKind::UsbCdp: return "USB CDP";
        case AdapterKind::TypeC: return "USB-C";
        case AdapterKind::UsbHost: return "USB";
        case AdapterKind::None: default: return nullptr;
    }
}

inline PowerValues mapPower(const PbmState &b, const Sm8750ChargeContract &c, const ChargeView &view, uint64_t now, bool signedCurrent = false) {
    const int32_t *v = b.value;
    PowerValues p = {};
    p.percent = (int64_t(v[PbmCapacity]) + 50) / 100;
    p.fullMah = v[PbmFull] / 1000; p.designMah = v[PbmDesign] / 1000;
    p.rawMah = v[PbmChargeCounter] / 1000; p.voltageMv = v[PbmVoltage] / 1000;
    p.valid = p.percent >= 0 && p.percent <= 100 && p.fullMah >= 1000 && p.fullMah <= 25000 &&
        p.designMah >= 1000 && p.designMah <= 25000 && p.rawMah >= 0 &&
        p.rawMah <= p.fullMah + p.fullMah / 5 && p.voltageMv >= 2500 && p.voltageMv <= 10000;
    if (p.valid && p.rawMah > p.fullMah) p.rawMah = p.fullMah;
    p.online = view.modelKnown ? view.online : v[PbmUsbOnline] != 0;
    const int64_t netUa = signedCurrent ? int64_t(v[PbmCurrent]) : -int64_t(v[PbmCurrent]);
    p.amperageMa = int(netUa / 1000);
    p.full = p.online && (view.supervised ? view.full : v[PbmStatus] == 4 || p.percent >= 100);
    p.charging = p.online && !p.full && view.enabled && (view.holding ||
        (netUa > 0 && (view.supervised || view.pump || v[PbmStatus] == 1)));
    p.toEmpty = p.amperageMa < 0 ? firmwareMinutes(pagani_bm_has(&b, PbmTimeToEmpty), v[PbmTimeToEmpty]) : 65535;
    p.toFull = p.charging ? firmwareMinutes(pagani_bm_has(&b, PbmTimeToFull), v[PbmTimeToFull]) : 65535;
    p.hasCycleCount = pagani_bm_has(&b, PbmCycles) && v[PbmCycles] >= 0;
    p.cycleCount = p.hasCycleCount ? uint32_t(v[PbmCycles]) : 0;
    p.contractKnown = p.online && sm8750_contract_fresh(&c, now);
    if (p.online) {
        p.adapterKind = classifyAdapter(b, c, view, now, p.contractKnown);
        p.description = adapterDescription(p.adapterKind);
    }
    if (p.contractKnown && c.pdos)
        p.hvcCount = decodeUsbHvcMenu(c.source_pdo, c.pdos, p.hvcMenu, c.object, &p.hvcIndex);
    if (p.online && view.pump && view.pumpMv && view.pumpMa) {
        p.mv = view.pumpMv; p.ma = view.pumpMa;
        p.watts = view.pumpW ? view.pumpW : (uint64_t(p.mv) * p.ma + 500000ULL) / 1000000ULL;
        p.systemVoltageInMv = view.pumpMv;
        p.systemCurrentInMa = view.pumpMa;
        p.systemPowerInMw = (uint64_t(p.systemVoltageInMv) * p.systemCurrentInMa + 500ULL) / 1000ULL;
    } else if (p.online && view.raised) {
        p.mv = view.mv; p.ma = view.ma;
        p.watts = (uint64_t(p.mv) * p.ma + 500000ULL) / 1000000ULL;
    } else if (p.online) {
        p.mv = p.contractKnown && c.mv > 0 ? c.mv : v[PbmUsbVoltage] >= 3500000 ? v[PbmUsbVoltage] / 1000 : 5000;
        p.ma = p.contractKnown && c.ma > 0 ? c.ma : v[PbmUsbCurrentMax] > 0 ? v[PbmUsbCurrentMax] / 1000 :
            v[PbmUsbInputLimit] > 0 ? v[PbmUsbInputLimit] / 1000 : 500;
        p.watts = (uint64_t(p.mv) * p.ma + 500000ULL) / 1000000ULL;
    }
    if (p.online && !(view.pump && view.pumpMv && view.pumpMa)) {
        p.systemVoltageInMv = (pagani_bm_has(&b, PbmUsbVoltage) && v[PbmUsbVoltage] > 0)
            ? uint32_t(v[PbmUsbVoltage] / 1000) : 0;
        p.systemCurrentInMa = (pagani_bm_has(&b, PbmUsbCurrent) && v[PbmUsbCurrent] > 0)
            ? uint32_t(v[PbmUsbCurrent] / 1000) : 0;
        p.systemPowerInMw = (uint64_t(p.systemVoltageInMv) * p.systemCurrentInMa + 500ULL) / 1000ULL;
    }
    p.batteryPowerMw = divRoundSigned(int64_t(p.voltageMv) * int64_t(p.amperageMa), 1000);
    const int64_t loadMw = int64_t(p.systemPowerInMw) - p.batteryPowerMw;
    p.systemLoadMw = loadMw > 0 ? uint64_t(loadMw) : 0;
    return p;
}

// macOS 27.3 powerd BatteryChargingStateManager reads ChargerData["NotChargingReason"] (and
// AppleSmartBattery top-level "NotChargingReason"). Omitting it triggers "[powerd] Invalid
// notChargingReason, skip battery charging state update" every 3 s.
// Bit 24 (0x01000000) is Apple's SoC charge-limit hold bit ("Charging On Hold").
static constexpr uint32_t kNotChargingReasonNone        = 0x00000000u;
static constexpr uint32_t kNotChargingReasonGeneric     = 0x00000001u;
static constexpr uint32_t kNotChargingReasonThermal     = 0x00000002u;
static constexpr uint32_t kNotChargingReasonChargeLimit = 0x01000000u;

// Pack temperature safe-charging band in centidegrees C (BatteryBattmgr.c / PackTemperature.h).
static constexpr int32_t kChargeTempMinCentiC = 0;      // 0.0 C
static constexpr int32_t kChargeTempMaxCentiC = 4500;   // 45.0 C

// Linux POWER_SUPPLY_HEALTH_* values (qcom_battmgr.c): 2=Overheat, 6=Cold, 8=Warm, 9=Cool.
inline bool isThermalChargeInhibited(const PbmState &b) {
    if (pagani_bm_has(&b, PbmHealth)) {
        const int32_t h = b.value[PbmHealth];
        if (h == 2 || h == 6 || h == 8 || h == 9) return true;
    }
    if (pagani_bm_has(&b, PbmTemperature)) {
        const int32_t t = b.value[PbmTemperature];
        if (t < kChargeTempMinCentiC || t >= kChargeTempMaxCentiC) return true;
    }
    return false;
}

struct NotChargingReasonResult {
    bool publish = false;
    uint32_t reason = kNotChargingReasonNone;
};

// Map AppleSmartBattery state to a non-negative powerd-compatible NotChargingReason bitmask:
//   - 0 when actively charging, on battery (not connected), or fully charged.
//   - 0x2 when external power is present and charging is thermally inhibited.
//   - 0x01000000 (bit 24) when held by charge-limit / charge-disable policy.
//   - 0x1 when external power is present and not charging for any other reason (e.g. weak source).
inline uint32_t computeNotChargingReason(const PbmState &b, const PowerValues &p, const ChargeView &view) {
    if (!p.online || p.charging || p.full) return kNotChargingReasonNone;
    if (isThermalChargeInhibited(b)) return kNotChargingReasonThermal;
    const bool chargeDisabled = !view.enabled ||
        (pagani_bm_has(&b, PbmChargeEnable) && b.value[PbmChargeEnable] == 0);
    if (chargeDisabled) return kNotChargingReasonChargeLimit;
    return kNotChargingReasonGeneric;
}

inline NotChargingReasonResult evaluateNotChargingReason(const PbmState &b, const PowerValues &p,
                                                         const ChargeView &view, bool enabled = true) {
    if (!enabled) return {false, kNotChargingReasonNone};
    return {true, computeNotChargingReason(b, p, view)};
}
}
