// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit test for BaldurStandardCharge (baldurMode standard qcom_battmgr
// charge-limit bypass and input-suspend state machine).
#include <assert.h>
#include <stdio.h>
#include "../BaldurStandardCharge.h"

using namespace baldurpower;

int main() {
    BaldurStandardCharge sc;
    StandardFacts f = {};
    f.online = true;
    f.capacityKnown = true;
    f.capacity = 7500; // 75%
    f.fccKnown = true;
    f.fccUA = 4000000;
    f.fccMaxKnown = true;
    f.fccMaxUA = 6000000;
    f.limit = 80;

    // Below 80%: no write, not held, saves fccMaxUA.
    StandardWrite w = sc.decide(f, 1000);
    assert(!w.valid && !sc.held && sc.fccSavedUA == 6000000);

    // Reaches 80%: enters held state and writes FCC = 0 uA (bypass).
    f.capacity = 8000;
    w = sc.decide(f, 2000);
    assert(w.valid && sc.held && sc.inFlight);
    assert(w.opcode == PBM_OP_BATTERY_SET && w.property == PbmPropChargeControlLimit && w.value == 0);
    sc.ack(0, 2100);
    assert(!sc.inFlight && sc.fccTouched && sc.held);

    // Hysteresis: drops to 76% (> 80 - 5 = 75%): stays held, no write when FCC=0.
    f.capacity = 7600;
    f.fccUA = 0;
    w = sc.decide(f, 3000);
    assert(!w.valid && sc.held);

    // Drops to 74% (< 75%): exits held and restores fccMaxUA (6000000 uA).
    f.capacity = 7400;
    w = sc.decide(f, 4000);
    assert(w.valid && !sc.held);
    assert(w.opcode == PBM_OP_BATTERY_SET && w.property == PbmPropChargeControlLimit && w.value == 6000000);
    sc.ack(0, 4100);
    assert(!sc.fccTouched);

    // Back to 85%, held again, then driver stop() restores FCC safely.
    f.capacity = 8500;
    f.fccUA = 6000000;
    w = sc.decide(f, 5000);
    assert(w.valid && w.value == 0);
    sc.ack(0, 5100);
    assert(sc.fccTouched);

    f.stop = true;
    w = sc.decide(f, 6000);
    assert(w.valid && !sc.held && w.value == 6000000);
    sc.ack(0, 6100);
    assert(!sc.fccTouched);

    // Write refusal respects kRetryMs backoff.
    f.stop = false;
    f.capacity = 8500;
    w = sc.decide(f, 7000);
    assert(w.valid && w.value == 0);
    sc.ack(-5, 7100);
    assert(!sc.fccTouched);
    assert(!sc.decide(f, 9000).valid);
    w = sc.decide(f, 11100);
    assert(w.valid && w.value == 0);
    sc.ack(0, 11200);

    // Input suspend (0 uA) and release (0xffffffffu).
    f.inputSuspend = true;
    w = sc.decide(f, 12000);
    assert(w.valid && w.opcode == PBM_OP_USB_SET && w.property == PbmPropUsbInputLimit && w.value == 0);
    sc.ack(0, 12100);
    assert(sc.inputSuspended && sc.iclTouched);

    f.inputSuspend = false;
    w = sc.decide(f, 13000);
    assert(w.valid && w.opcode == PBM_OP_USB_SET && w.property == PbmPropUsbInputLimit && w.value == BaldurStandardCharge::kLiftVote);
    sc.ack(0, 13100);
    assert(!sc.inputSuspended && !sc.iclTouched);

    // Verify BatteryBattmgr set_allowed accepts every write with no_vendor = 1!
    PbmState bm;
    pagani_bm_init(&bm);
    bm.no_vendor = 1;
    assert(pagani_bm_set(&bm, PBM_OP_BATTERY_SET, PbmPropChargeControlLimit, 0, 1) == 0);
    assert(pagani_bm_set(&bm, PBM_OP_USB_SET, PbmPropUsbInputLimit, 0, 2) == 0);

    printf("PASS baldur_standard_charge\n");
    return 0;
}
