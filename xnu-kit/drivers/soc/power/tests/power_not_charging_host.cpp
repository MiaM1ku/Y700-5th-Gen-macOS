// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for PowerSourceMap.h computeNotChargingReason() / evaluateNotChargingReason().
// Verifies macOS 27.3 powerd NotChargingReason mapping across charging, full, charge-limited,
// thermal-suspended, generic weak-source, on-battery, and boot-arg opt-out states.
#include "PowerSourceMap.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>

using namespace baldurpower;

static PbmState makeSample(int32_t status, int32_t capacityCentiPct, int32_t dischargeUa,
                           bool online, int32_t tempCentiC = 2800, int32_t health = 1,
                           int32_t chgEnable = 1) {
    PbmState b = {};
    auto set = [&](int field, int32_t val) {
        b.value[field] = val;
        b.valid |= pagani_bm_bit(field);
    };
    set(PbmStatus, status);
    set(PbmPresent, 1);
    set(PbmCapacity, capacityCentiPct);
    set(PbmVoltage, 4150000);
    set(PbmCurrent, dischargeUa);
    set(PbmHealth, health);
    set(PbmTemperature, tempCentiC);
    set(PbmChargeCounter, 7200000);
    set(PbmDesign, 9000000);
    set(PbmFull, 8900000);
    set(PbmChargeEnable, chgEnable);
    set(PbmUsbOnline, online ? 1 : 0);
    if (online) {
        set(PbmUsbVoltage, 5000000);
        set(PbmUsbCurrent, 2000000);
        set(PbmUsbCurrentMax, 3000000);
        set(PbmUsbInputLimit, 3000000);
        set(PbmUsbAdapter, 17);
    }
    return b;
}

static void testCharging() {
    const uint64_t now = 10000;
    Sm8750ChargeContract c = {};
    ChargeView view;
    view.modelKnown = true;
    view.online = true;
    view.enabled = true;

    // Standard buck charging (negative PbmCurrent = charging inflow in mapPower).
    PbmState b = makeSample(/*status=*/1, /*cap=*/6500, /*ua=*/-2500000, /*online=*/true, 3100, 1, 1);
    PowerValues p = mapPower(b, c, view, now);
    assert(p.valid && p.online && p.charging && !p.full);
    assert(computeNotChargingReason(b, p, view) == kNotChargingReasonNone);
    const auto res = evaluateNotChargingReason(b, p, view, true);
    assert(res.publish && res.reason == kNotChargingReasonNone);

    // Even if temperature is warm while actively charging, IsCharging=Yes -> reason 0.
    PbmState bWarm = makeSample(/*status=*/1, /*cap=*/6500, /*ua=*/-1200000, /*online=*/true, 4600, 8, 1);
    PowerValues pWarm = mapPower(bWarm, c, view, now);
    assert(pWarm.valid && pWarm.online && pWarm.charging);
    assert(computeNotChargingReason(bWarm, pWarm, view) == kNotChargingReasonNone);

    std::puts("charging: NotChargingReason == 0");
}

static void testFullyCharged() {
    const uint64_t now = 10000;
    Sm8750ChargeContract c = {};
    ChargeView view;
    view.modelKnown = true;
    view.online = true;
    view.enabled = true;

    // Matches observed tablet_logs/telemetry/ioreg.txt: 100%, FullyCharged=Yes, IsCharging=No, ExternalConnected=Yes.
    PbmState b = makeSample(/*status=*/4, /*cap=*/10000, /*ua=*/0, /*online=*/true, 2630, 1, 1);
    PowerValues p = mapPower(b, c, view, now);
    assert(p.valid && p.online && p.full && !p.charging);
    assert(computeNotChargingReason(b, p, view) == kNotChargingReasonNone);
    const auto res = evaluateNotChargingReason(b, p, view, true);
    assert(res.publish && res.reason == kNotChargingReasonNone);

    // Supervised full also reports 0 even when charger enable is turned off at 100%.
    view.supervised = true;
    view.full = true;
    view.enabled = false;
    PowerValues pSup = mapPower(b, c, view, now);
    assert(pSup.online && pSup.full && !pSup.charging);
    assert(computeNotChargingReason(b, pSup, view) == kNotChargingReasonNone);

    std::puts("fully charged: NotChargingReason == 0");
}

static void testChargeLimited() {
    const uint64_t now = 10000;
    Sm8750ChargeContract c = {};
    ChargeView view;
    view.modelKnown = true;
    view.online = true;
    view.enabled = false;  // baldur-charge-limit hold (e.g. 80%)

    PbmState b = makeSample(/*status=*/3, /*cap=*/8000, /*ua=*/0, /*online=*/true, 3000, 1, 1);
    PowerValues p = mapPower(b, c, view, now);
    assert(p.valid && p.online && !p.charging && !p.full);
    assert(computeNotChargingReason(b, p, view) == kNotChargingReasonChargeLimit);
    assert(computeNotChargingReason(b, p, view) == 0x01000000u);

    // Firmware PbmChargeEnable == 0 also maps to ChargeLimit hold bit 24.
    view.enabled = true;
    PbmState bFwDis = makeSample(/*status=*/3, /*cap=*/8000, /*ua=*/0, /*online=*/true, 3000, 1, 0);
    PowerValues pFwDis = mapPower(bFwDis, c, view, now);
    assert(pFwDis.valid && pFwDis.online && !pFwDis.charging && !pFwDis.full);
    assert(computeNotChargingReason(bFwDis, pFwDis, view) == kNotChargingReasonChargeLimit);

    std::puts("charge limited: NotChargingReason == 0x01000000 (bit 24)");
}

static void testThermalSuspended() {
    const uint64_t now = 10000;
    Sm8750ChargeContract c = {};
    ChargeView view;
    view.modelKnown = true;
    view.online = true;
    view.enabled = true;

    // 1. Overheat health (2), Cold (6), Warm (8), Cool (9) with normal temp field.
    for (int32_t h : {2, 6, 8, 9}) {
        PbmState b = makeSample(/*status=*/3, /*cap=*/5000, /*ua=*/0, /*online=*/true, 3000, h, 1);
        PowerValues p = mapPower(b, c, view, now);
        assert(p.valid && p.online && !p.charging && !p.full);
        assert(computeNotChargingReason(b, p, view) == kNotChargingReasonThermal);
    }

    // 2. Temperature >= 45.0 C (4500 centi-C) with health=Good (1).
    {
        PbmState b = makeSample(/*status=*/3, /*cap=*/5000, /*ua=*/0, /*online=*/true, 4500, 1, 1);
        PowerValues p = mapPower(b, c, view, now);
        assert(computeNotChargingReason(b, p, view) == kNotChargingReasonThermal);
    }

    // 3. Temperature < 0.0 C (-100 centi-C) with health=Good (1).
    {
        PbmState b = makeSample(/*status=*/3, /*cap=*/5000, /*ua=*/0, /*online=*/true, -100, 1, 1);
        PowerValues p = mapPower(b, c, view, now);
        assert(computeNotChargingReason(b, p, view) == kNotChargingReasonThermal);
    }

    // 4. Thermal suspend takes precedence over view.enabled == false when overheating.
    {
        ChargeView heldView = view;
        heldView.enabled = false;
        PbmState b = makeSample(/*status=*/3, /*cap=*/7000, /*ua=*/0, /*online=*/true, 4700, 2, 0);
        PowerValues p = mapPower(b, c, heldView, now);
        assert(computeNotChargingReason(b, p, heldView) == kNotChargingReasonThermal);
    }

    std::puts("thermal suspended: NotChargingReason == 0x2");
}

static void testGenericOnlineNotCharging() {
    const uint64_t now = 10000;
    Sm8750ChargeContract c = {};
    ChargeView view;
    view.modelKnown = true;
    view.online = true;
    view.enabled = true;

    // Online, not full, enabled, good temp (30.0 C), discharging on weak USB host port.
    PbmState b = makeSample(/*status=*/2, /*cap=*/5500, /*ua=*/800000, /*online=*/true, 3000, 1, 1);
    PowerValues p = mapPower(b, c, view, now);
    assert(p.valid && p.online && !p.charging && !p.full);
    assert(computeNotChargingReason(b, p, view) == kNotChargingReasonGeneric);

    // Boundary temperatures inside safe window (0.0 C and 44.99 C) are not thermal inhibits.
    for (int32_t t : {0, 4499}) {
        PbmState bOk = makeSample(/*status=*/3, /*cap=*/5500, /*ua=*/0, /*online=*/true, t, 1, 1);
        PowerValues pOk = mapPower(bOk, c, view, now);
        assert(computeNotChargingReason(bOk, pOk, view) == kNotChargingReasonGeneric);
    }

    std::puts("online not charging (weak source/generic): NotChargingReason == 0x1");
}

static void testOnBattery() {
    const uint64_t now = 10000;
    Sm8750ChargeContract c = {};
    ChargeView view;
    view.modelKnown = true;
    view.online = false;
    view.enabled = false;

    // Discharging on battery always reports 0, even if temp is high or view.enabled is false.
    PbmState b = makeSample(/*status=*/2, /*cap=*/4000, /*ua=*/1500000, /*online=*/false, 4800, 2, 0);
    PowerValues p = mapPower(b, c, view, now);
    assert(p.valid && !p.online && !p.charging && !p.full);
    assert(computeNotChargingReason(b, p, view) == kNotChargingReasonNone);
    const auto res = evaluateNotChargingReason(b, p, view, true);
    assert(res.publish && res.reason == kNotChargingReasonNone);

    std::puts("on battery: NotChargingReason == 0");
}

static void testOptOutDisabled() {
    const uint64_t now = 10000;
    Sm8750ChargeContract c = {};
    ChargeView view;
    view.modelKnown = true;
    view.online = true;
    view.enabled = false;

    PbmState b = makeSample(/*status=*/3, /*cap=*/8000, /*ua=*/0, /*online=*/true, 3000, 1, 0);
    PowerValues p = mapPower(b, c, view, now);
    assert(computeNotChargingReason(b, p, view) == kNotChargingReasonChargeLimit);

    // Boot-arg opt-out baldur-power-not-charging-reason=0 suppresses publication cleanly.
    const auto disabled = evaluateNotChargingReason(b, p, view, /*enabled=*/false);
    assert(!disabled.publish && disabled.reason == kNotChargingReasonNone);

    // Verify thermal state also suppressed when opt-out is active.
    PbmState bHot = makeSample(/*status=*/3, /*cap=*/5000, /*ua=*/0, /*online=*/true, 5000, 2, 1);
    PowerValues pHot = mapPower(bHot, c, view, now);
    const auto disabledHot = evaluateNotChargingReason(bHot, pHot, view, /*enabled=*/false);
    assert(!disabledHot.publish && disabledHot.reason == kNotChargingReasonNone);

    std::puts("opt-out disabled: publish == false");
}

int main() {
    testCharging();
    testFullyCharged();
    testChargeLimited();
    testThermalSuspended();
    testGenericOnlineNotCharging();
    testOnBattery();
    testOptOutDisabled();
    std::puts("PASS: power_not_charging_host (all scenarios verified)");
    return 0;
}
