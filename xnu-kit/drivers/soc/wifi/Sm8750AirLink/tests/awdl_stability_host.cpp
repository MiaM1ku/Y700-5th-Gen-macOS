// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for Sm8750AirLink AWDL AW-Start stability state machine,
// sleep/wake reset, teardown drain, medium policy, and sm8750-airlink-aw-fix=0 opt-out.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "Sm8750AirLinkState.h"

namespace {

using namespace sm8750_airlink;

State makeConfiguredState()
{
  State s{};
  AwdlBssidWire bssid{1u, {0x00, 0x25, 0x00, 0xff, 0x94, 0x73}, {}};
  assert(handleSetBssid(s, &bssid));
  AwdlChannelU32Wire mch{1u, 149u};
  assert(handleSetMasterChannel(s, &mch));
  AwdlPresenceModeWire pres{1u, 4u};
  assert(handleSetPresenceMode(s, &pres));
  AwdlSyncEnabledWire sen{1u, 0u, 1u};
  assert(handleSetSyncEnabled(s, &sen));
  uint8_t tpl[24]{0x06u, 0x15u, 0x00u};
  AwdlSyncFrameTemplateWire tplWire{1u, sizeof(tpl), tpl};
  assert(handleSetSyncFrameTemplate(s, &tplWire));
  AwdlOobRequestWire mifWire{};
  memcpy(mifWire.dst_mac, kBroadcastMac, 6u);
  mifWire.payload_len = sizeof(tpl);
  mifWire.payload = tpl;
  assert(handleSetOobAutoRequest(s, &mifWire));
  return s;
}

void testBootArgAndWifiMediumPolicy()
{
  // Default (arg omitted) and explicit =1 enable the fix and select IEEE 802.11 Auto medium.
  assert(parseAwFixBootArg(false, 0u));
  assert(parseAwFixBootArg(true, 1u));
  assert(parseAwFixBootArg(true, 2u));
  assert(selectedWifiMedium(true) == kMediaWifiAuto);
  assert(kMediaWifiAuto == 0x80u);

  // Explicit sm8750-airlink-aw-fix=0 opts out cleanly.
  assert(!parseAwFixBootArg(true, 0u));
  assert(selectedWifiMedium(false) == 0u);
}

void testAwCadenceAndProgressReset()
{
  State s = makeConfiguredState();
  awConfigure(s, true);
  assert(s.aw.phase == AwPhase::Idle);

  // Enable interface + radio ready + syncEnabled=1 -> transitions Idle -> Active and arms 250 ms keepalive.
  uint64_t now = 10000u;
  AwAction act = awOnStateChange(s, true, true, now);
  assert(s.aw.phase == AwPhase::Active);
  assert(act.armTimer && act.nextDelayMs == kAwKeepaliveIntervalMs);
  assert(act.pushRadioUp && act.pushSync && act.pushMif && act.emitAwStart && act.refreshDiag);
  assert(s.aw.slotIdx == 0u && s.aw.awCount == 1u && s.aw.activeChannel == 149u);

  // Re-entering awOnStateChange while already Active is a no-op (does not churn radio config).
  act = awOnStateChange(s, true, true, now + 10u);
  assert(!act.armTimer && !act.cancelTimer && !act.pushRadioUp && !act.pushRadioDown);

  // Run 16 keepalive ticks (4 seconds total) with periodic RX progress -> wraps slots cleanly, zero stalls.
  for (uint32_t i = 1u; i <= kAwSlotCount; ++i) {
    now += kAwKeepaliveIntervalMs;
    if (i % 3u == 0u) {
      AwAction p = awOnProgress(s, true, true, 149u, now - 50u);
      assert(!p.pushRadioDown && !p.cancelTimer);
    }
    act = awOnTimerTick(s, true, true, now);
    assert(act.armTimer && act.emitAwStart && !act.pushRadioDown && !act.cancelTimer);
    assert(act.slotIdx == (i % kAwSlotCount));
    assert(s.aw.consecutiveStalls == 0u && s.aw.stallRecoveries == 0u && s.aw.quiesceCount == 0u);
  }
  assert(s.aw.slotIdx == 0u);
  assert(s.aw.keepalives == kAwSlotCount);
  assert(s.aw.awCount == kAwSlotCount + 1u);
}

void testStallRecoveryBeforeCoreCaptureThresholdAndQuiesce()
{
  State s = makeConfiguredState();
  awConfigure(s, true);
  uint64_t now = 50000u;
  (void)awOnStateChange(s, true, true, now);
  assert(s.aw.phase == AwPhase::Active);

  // Verify recovery triggers strictly before 4,000 ms (at kAwStallThresholdMs = 3,500 ms).
  static_assert(kAwStallThresholdMs < 4000u, "stall recovery must precede 4000 ms CoreCapture trigger");
  for (uint32_t attempt = 1u; attempt <= kAwMaxConsecutiveStalls; ++attempt) {
    bool recoveredThisRound = false;
    for (uint32_t step = 0u; step < 14u; ++step) {
      now += kAwKeepaliveIntervalMs;
      AwAction act = awOnTimerTick(s, true, true, now);
      if (step < 13u) {
        assert(act.armTimer && !act.pushRadioUp && !act.pushRadioDown);
      } else {
        // 14 * 250 ms = 3,500 ms -> bounded recovery re-pushes radio/PSF/MIF cleanly.
        assert(act.armTimer && act.pushRadioUp && act.pushSync && act.pushMif && act.emitAwStart && act.refreshDiag);
        recoveredThisRound = true;
      }
    }
    assert(recoveredThisRound);
    assert(s.aw.phase == AwPhase::Active);
    assert(s.aw.stallRecoveries == attempt);
    assert(s.aw.consecutiveStalls == attempt);
  }
  assert(s.aw.stallWarnings > 0u);

  // One more stall window beyond kAwMaxConsecutiveStalls -> transitions to Quiesced & shuts down VDEV 1
  // so awdl0 cannot spin at 100% duty cycle and starve en0.
  for (uint32_t step = 0u; step < 13u; ++step) {
    now += kAwKeepaliveIntervalMs;
    AwAction act = awOnTimerTick(s, true, true, now);
    assert(act.armTimer && !act.pushRadioDown);
  }
  now += kAwKeepaliveIntervalMs;
  AwAction q = awOnTimerTick(s, true, true, now);
  assert(s.aw.phase == AwPhase::Quiesced);
  assert(q.cancelTimer && q.pushRadioDown && !q.emitAwStart && !q.armTimer && q.refreshDiag);
  assert(s.aw.quiesceCount == 1u);

  // Further timer ticks while Quiesced stay quiet and keep timer canceled.
  AwAction late = awOnTimerTick(s, true, true, now + kAwKeepaliveIntervalMs);
  assert(late.cancelTimer && !late.armTimer && !late.pushRadioUp);

  // Fresh peer/control progress wakes cleanly from Quiesced -> Active and resets stall count.
  now += 500u;
  AwAction wake = awOnProgress(s, true, true, 44u, now);
  assert(s.aw.phase == AwPhase::Active);
  assert(s.aw.consecutiveStalls == 0u && s.aw.activeChannel == 44u);
  assert(wake.armTimer && wake.pushRadioUp && wake.pushSync && wake.pushMif && wake.emitAwStart);
}

void testSleepWakeResetAndDisabledGuard()
{
  State s = makeConfiguredState();
  awConfigure(s, true);
  uint64_t now = 100000u;
  (void)awOnStateChange(s, true, true, now);
  // Accumulate partial stall before sleep.
  now += 3500u;
  (void)awOnTimerTick(s, true, true, now);
  assert(s.aw.consecutiveStalls == 1u);

  // s2idle suspend (radio down): cancels timer, resets stall streak & slot, clears peers.
  now += 100u;
  AwAction slp = awOnRadioState(s, false, true, now);
  assert(s.aw.phase == AwPhase::Suspended);
  assert(s.aw.consecutiveStalls == 0u && s.aw.slotIdx == 0u && s.aw.sleepResets == 1u);
  assert(slp.cancelTimer && slp.clearPeers && slp.refreshDiag && !slp.armTimer);

  // s2idle resume while interface & sync remain enabled: restores Active and re-pushes templates.
  now += 60000u;
  AwAction wk = awOnRadioState(s, true, true, now);
  assert(s.aw.phase == AwPhase::Active);
  assert(s.aw.wakeRestores == 1u && s.aw.lastProgressMs == now);
  assert(wk.armTimer && wk.pushRadioUp && wk.pushSync && wk.pushMif && wk.emitAwStart);

  // Sleep again, then disable interface before resume -> resume MUST NOT re-enable AWDL VDEV 1.
  now += 1000u;
  (void)awOnRadioState(s, false, true, now);
  now += 5000u;
  AwAction wkDisabled = awOnRadioState(s, true, false, now);
  assert(s.aw.phase == AwPhase::Idle);
  assert(wkDisabled.cancelTimer && wkDisabled.pushRadioDown && !wkDisabled.pushRadioUp && !wkDisabled.armTimer);

  // Disable syncEnabled=0 while active -> transitions Idle and pushes radio down.
  (void)awOnStateChange(s, true, true, now + 100u);
  assert(s.aw.phase == AwPhase::Active);
  AwdlSyncEnabledWire senOff{1u, 0u, 0u};
  assert(handleSetSyncEnabled(s, &senOff));
  AwAction off = awOnStateChange(s, true, true, now + 200u);
  assert(s.aw.phase == AwPhase::Idle);
  assert(off.cancelTimer && off.pushRadioDown && !off.armTimer && !off.clearTemplates);

  // Interface disable -> clears templates on radio too.
  AwdlSyncEnabledWire senOn{1u, 0u, 1u};
  assert(handleSetSyncEnabled(s, &senOn));
  (void)awOnStateChange(s, true, true, now + 300u);
  AwAction ifDown = awOnStateChange(s, false, true, now + 400u);
  assert(s.aw.phase == AwPhase::Idle && s.aw.activeChannel == 0u);
  assert(ifDown.cancelTimer && ifDown.pushRadioDown && ifDown.clearTemplates);
}

void testTeardownDrainIsTerminal()
{
  State s = makeConfiguredState();
  awConfigure(s, true);
  uint64_t now = 200000u;
  (void)awOnStateChange(s, true, true, now);
  assert(s.aw.phase == AwPhase::Active);

  // Teardown cancels timer, pushes radio down, clears peers and templates, and latches Draining.
  AwAction td = awOnTeardown(s, now + 50u);
  assert(s.aw.phase == AwPhase::Draining);
  assert(td.cancelTimer && td.pushRadioDown && td.clearPeers && td.clearTemplates && !td.armTimer);

  // No subsequent state change, radio wake, progress, or timer tick may re-arm a draining interface.
  AwAction afterState = awOnStateChange(s, true, true, now + 100u);
  assert(!afterState.armTimer && !afterState.pushRadioUp);
  AwAction afterRadio = awOnRadioState(s, true, true, now + 200u);
  assert(!afterRadio.armTimer && !afterRadio.pushRadioUp);
  AwAction afterProg = awOnProgress(s, true, true, 149u, now + 300u);
  assert(!afterProg.armTimer && !afterProg.pushRadioUp);
  AwAction afterTick = awOnTimerTick(s, true, true, now + 400u);
  assert(afterTick.cancelTimer && !afterTick.armTimer && !afterTick.pushRadioUp);
  assert(s.aw.phase == AwPhase::Draining);
}

void testOptOutDisablesAwStateMachine()
{
  State s = makeConfiguredState();
  awConfigure(s, false);
  assert(!s.aw.fixEnabled && s.aw.phase == AwPhase::Idle);

  uint64_t now = 300000u;
  AwAction a1 = awOnStateChange(s, true, true, now);
  assert(!a1.armTimer && !a1.pushRadioUp && !a1.pushRadioDown && !a1.emitAwStart);
  AwAction a2 = awOnRadioState(s, false, true, now + 100u);
  assert(!a2.cancelTimer && !a2.clearPeers);
  AwAction a3 = awOnRadioState(s, true, true, now + 200u);
  assert(!a3.armTimer && !a3.pushRadioUp);
  AwAction a4 = awOnTimerTick(s, true, true, now + 300u);
  assert(a4.cancelTimer && !a4.armTimer && !a4.emitAwStart);
  AwAction a5 = awOnProgress(s, true, true, 149u, now + 400u);
  assert(!a5.armTimer && !a5.pushRadioUp);
  assert(s.aw.awCount == 0u && s.aw.keepalives == 0u);
}

void testSanitizedAwHealthFormatting()
{
  State s = makeConfiguredState();
  awConfigure(s, true);
  (void)awOnStateChange(s, true, true, 1000u);
  (void)awOnTimerTick(s, true, true, 1250u);

  char buf[192]{};
  const size_t n = formatAwHealth(s, buf, sizeof(buf));
  assert(n > 0u && n < sizeof(buf));
  assert(strstr(buf, "fix=1") != nullptr);
  assert(strstr(buf, "phase=active") != nullptr);
  assert(strstr(buf, "slot=1") != nullptr);
  assert(strstr(buf, "ch=149") != nullptr);
  assert(strstr(buf, "ka=1") != nullptr);
  // Ensure no raw MAC/BSSID hex patterns leak into health string.
  assert(strstr(buf, "94:73") == nullptr && strstr(buf, "00:25") == nullptr);
  assert(formatAwHealth(s, nullptr, 16u) == 0u);
  assert(formatAwHealth(s, buf, 0u) == 0u);
}

}  // namespace

int main()
{
  testBootArgAndWifiMediumPolicy();
  testAwCadenceAndProgressReset();
  testStallRecoveryBeforeCoreCaptureThresholdAndQuiesce();
  testSleepWakeResetAndDisabledGuard();
  testTeardownDrainIsTerminal();
  testOptOutDisablesAwStateMachine();
  testSanitizedAwHealthFormatting();
  printf("awdl_stability_host: PASS\n");
  return 0;
}
