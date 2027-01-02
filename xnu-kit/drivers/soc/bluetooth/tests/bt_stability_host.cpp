// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for Task A2 Bluetooth stability fixes in BaldurBtHciShim.h:
//   1. Broadcom VSC 0xfce9 local Command Complete ACK (status 0x00, sub-opcode echo) + opt-out.
//   2. BLE HCI_LE_Remote_Connection_Parameter_Request (0x3E/0x06) interval floor clamping + H4 streaming.
//   3. BaldurBtShutdownState & /dev/cu.BLTH EOF/disconnect state machine (22/22 shutdown_stall fix).
#include "BaldurBtHciShim.h"
#include "Sm8750BtTtyState.h"

#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace sm8750bt;

namespace {

struct Fifo {
  std::vector<uint8_t> data;
  size_t pos = 0;

  void push(std::initializer_list<uint8_t> bytes) { data.insert(data.end(), bytes); }
  void push(const uint8_t *p, size_t n) { data.insert(data.end(), p, p + n); }

  uint32_t take(uint8_t *dst, uint32_t max)
  {
    const size_t avail = data.size() - pos;
    const size_t n = avail < max ? avail : max;
    if (n) std::memcpy(dst, data.data() + pos, n);
    pos += n;
    return uint32_t(n);
  }
};

void drainTx(BaldurBtHciShim &shim, Fifo &txIn, std::vector<std::vector<uint8_t>> &toCtrl,
             std::vector<uint8_t> &toHost)
{
  auto deliver = [&](const uint8_t *p, size_t n) -> size_t {
    toHost.insert(toHost.end(), p, p + n);
    return n;
  };
  for (;;) {
    (void)shim.drainRx(deliver);
    const int action = shim.pullFrame([&](uint8_t *dst, uint32_t max) { return txIn.take(dst, max); });
    if (!action) break;
    if (action == 1) {
      toCtrl.emplace_back(shim.txBuf, shim.txBuf + shim.txHave);
      shim.consumeForwarded();
    } else if (action == 2) {
      (void)shim.drainRx(deliver);
    }
  }
  (void)shim.drainRx(deliver);
}

uint16_t rd16(const uint8_t *p) { return uint16_t(p[0] | (uint16_t(p[1]) << 8)); }
void wr16(uint8_t *p, uint32_t v)
{
  p[0] = uint8_t(v & 0xffu);
  p[1] = uint8_t((v >> 8) & 0xffu);
}

void buildLeConnParamReq(uint8_t out[13], uint16_t handle, uint16_t ivlMin, uint16_t ivlMax,
                         uint16_t latency, uint16_t timeout)
{
  std::memset(out, 0, 13);
  out[0] = 0x3eu;
  out[1] = 0x0bu;
  out[2] = 0x06u;
  wr16(out + 3, handle);
  wr16(out + 5, ivlMin);
  wr16(out + 7, ivlMax);
  wr16(out + 9, latency);
  wr16(out + 11, timeout);
}

uint32_t supervisionMargin(const uint8_t evt[13])
{
  return 4u * uint32_t(rd16(evt + 11)) - (1u + uint32_t(rd16(evt + 9))) * uint32_t(rd16(evt + 7));
}

void testVscFce9AckAndOptOut()
{
  BaldurBtHciShim shim;
  shim.resetController();
  assert(!shim.vscFce9Ack);  // raw struct default preserves existing hci_shim unit tests

  // Enable board policy (Sm8750Bluetooth default: baldur-bt-vsc-fce9=1).
  shim.setVscFce9Ack(true);

  // All 5 real 0xfce9 sub-opcodes captured in tablet_logs/telemetry/ioreg.txt plus short payloads.
  const std::vector<std::vector<uint8_t>> cmds = {
      {0x01, 0xe9, 0xfc, 0x02, 0x1e, 0x00},
      {0x01, 0xe9, 0xfc, 0x04, 0x35, 0x02, 0xaa, 0xbb},
      {0x01, 0xe9, 0xfc, 0x04, 0x32, 0x02, 0x00, 0x01},
      {0x01, 0xe9, 0xfc, 0x0e, 0x01, 0xab, 0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80, 0x90, 0xa0, 0xb0, 0xc0},
      {0x01, 0xe9, 0xfc, 0x02, 0x05, 0x00},
      {0x01, 0xe9, 0xfc, 0x01, 0x77},
      {0x01, 0xe9, 0xfc, 0x00},
  };
  const uint8_t expSub1[7] = {0x1e, 0x35, 0x32, 0x01, 0x05, 0x77, 0x00};
  const uint8_t expSub2[7] = {0x00, 0x02, 0x02, 0xab, 0x00, 0x00, 0x00};

  Fifo txIn;
  for (const auto &c : cmds) txIn.push(c.data(), c.size());
  std::vector<std::vector<uint8_t>> toCtrl;
  std::vector<uint8_t> toHost;
  drainTx(shim, txIn, toCtrl, toHost);
  assert(toCtrl.empty());
  assert(toHost.size() == 7u * 9u);
  assert(shim.vscFce9Acked == 7u);
  for (size_t i = 0; i < 7u; ++i) {
    const uint8_t *ev = toHost.data() + i * 9u;
    assert(ev[0] == 0x04u && ev[1] == 0x0eu && ev[2] == 0x06u && ev[3] == 0x01u);
    assert(ev[4] == 0xe9u && ev[5] == 0xfcu);
    assert(ev[6] == 0x00u);  // Success
    assert(ev[7] == expSub1[i] && ev[8] == expSub2[i]);
  }

  // Board policy survives resetSession() and resetController() (HCI_Reset / reconnect).
  shim.resetSession();
  shim.resetController();
  assert(shim.vscFce9Ack);
  toHost.clear();
  txIn.push({0x01, 0xe9, 0xfc, 0x02, 0x1e, 0x00});
  drainTx(shim, txIn, toCtrl, toHost);
  assert(toHost.size() == 9u && toHost[6] == 0x00u && toHost[7] == 0x1eu && toHost[8] == 0x00u);
  assert(shim.vscFce9Acked == 8u);

  // Opt-out (baldur-bt-vsc-fce9=0) restores Unknown HCI Command (0x01) while keeping sub-opcode echo.
  shim.setVscFce9Ack(false);
  toHost.clear();
  txIn.push({0x01, 0xe9, 0xfc, 0x02, 0x1e, 0x00});
  drainTx(shim, txIn, toCtrl, toHost);
  assert(toHost.size() == 9u && toHost[6] == 0x01u && toHost[7] == 0x1eu && toHost[8] == 0x00u);
  assert(shim.vscFce9Acked == 8u);

  std::puts("PASS: VSC 0xfce9 local ACK, sub-opcode echo, reset persistence, and opt-out");
}

void testBleConnParamClampPure()
{
  // Boot-arg parsing contract.
  assert(BaldurBtHciShim::parseBleClampBootArg(0u) == 0u);
  assert(BaldurBtHciShim::parseBleClampBootArg(1u) == BaldurBtHciShim::kDefaultLeConnParamMinInterval);
  assert(BaldurBtHciShim::parseBleClampBootArg(2u) == 0x0006u);
  assert(BaldurBtHciShim::parseBleClampBootArg(6u) == 0x0006u);
  assert(BaldurBtHciShim::parseBleClampBootArg(12u) == 0x000cu);
  assert(BaldurBtHciShim::parseBleClampBootArg(24u) == 0x0018u);
  assert(BaldurBtHciShim::parseBleClampBootArg(9999u) == 0x0c80u);

  uint8_t evt[13], orig[13];

  // Disabled (0) and low floors 1..5 (sanitized to 6) do not rewrite valid 6..8 requests.
  buildLeConnParamReq(evt, 0x0001u, 6, 8, 5, 500);
  std::memcpy(orig, evt, sizeof(evt));
  assert(!BaldurBtHciShim::clampLeRemoteConnParamReq(evt, 13, 0));
  assert(std::memcmp(evt, orig, sizeof(evt)) == 0);
  for (uint16_t f = 1; f <= 5; ++f) {
    assert(!BaldurBtHciShim::clampLeRemoteConnParamReq(evt, 13, f));
    assert(std::memcmp(evt, orig, sizeof(evt)) == 0);
  }
  assert(!BaldurBtHciShim::clampLeRemoteConnParamReq(nullptr, 13, 12));

  // Classic BLE mouse 7.5-10 ms (6..8) request clamped to 15 ms (12..12), handle/latency/timeout kept.
  buildLeConnParamReq(evt, 0x0abcu, 6, 8, 5, 500);
  assert(BaldurBtHciShim::clampLeRemoteConnParamReq(evt, 13, 12));
  assert(rd16(evt + 3) == 0x0abcu);
  assert(rd16(evt + 5) == 12 && rd16(evt + 7) == 12);
  assert(rd16(evt + 9) == 5 && rd16(evt + 11) == 500);
  assert(supervisionMargin(evt) > 0);
  assert(!BaldurBtHciShim::clampLeRemoteConnParamReq(evt, 13, 12));  // idempotent

  // Partially below floor (8..16 with floor 12) raises only Interval_Min.
  buildLeConnParamReq(evt, 1, 8, 16, 0, 100);
  assert(BaldurBtHciShim::clampLeRemoteConnParamReq(evt, 13, 12));
  assert(rd16(evt + 5) == 12 && rd16(evt + 7) == 16 && rd16(evt + 9) == 0 && rd16(evt + 11) == 100);

  // Tiny timeout raised just enough to satisfy 4 * Timeout > (1 + Latency) * Interval_Max.
  buildLeConnParamReq(evt, 1, 6, 8, 10, 10);
  assert(BaldurBtHciShim::clampLeRemoteConnParamReq(evt, 13, 12));
  assert(rd16(evt + 5) == 12 && rd16(evt + 7) == 12 && rd16(evt + 9) == 10 && rd16(evt + 11) == 34);
  assert(supervisionMargin(evt) == 4);

  // Equality violates strict inequality: 4*10 == (1+1)*20 -> timeout raised to 11.
  buildLeConnParamReq(evt, 1, 6, 20, 1, 10);
  assert(BaldurBtHciShim::clampLeRemoteConnParamReq(evt, 13, 12));
  assert(rd16(evt + 5) == 12 && rd16(evt + 7) == 20 && rd16(evt + 9) == 1 && rd16(evt + 11) == 11);
  assert(supervisionMargin(evt) == 4);

  // Extreme latency at max interval 0x0C80: timeout saturates at 0x0C80, latency reduced to 2.
  buildLeConnParamReq(evt, 1, 6, 8, 0x01f3u, 500);
  assert(BaldurBtHciShim::clampLeRemoteConnParamReq(evt, 13, 0x0c80u));
  assert(rd16(evt + 5) == 0x0c80u && rd16(evt + 7) == 0x0c80u && rd16(evt + 9) == 2u && rd16(evt + 11) == 0x0c80u);
  assert(supervisionMargin(evt) == 0x0c80u);

  // Malformed lengths, wrong subevent, and out-of-spec fields left untouched.
  buildLeConnParamReq(evt, 1, 6, 8, 5, 500);
  std::memcpy(orig, evt, sizeof(evt));
  assert(!BaldurBtHciShim::clampLeRemoteConnParamReq(evt, 12, 12));
  assert(!BaldurBtHciShim::clampLeRemoteConnParamReq(evt, 14, 12));
  evt[2] = 0x04u;
  assert(!BaldurBtHciShim::clampLeRemoteConnParamReq(evt, 13, 12));
  buildLeConnParamReq(evt, 1, 8, 6, 5, 500);  // inverted min > max
  assert(!BaldurBtHciShim::clampLeRemoteConnParamReq(evt, 13, 12));
  buildLeConnParamReq(evt, 1, 6, 8, 0x01f4u, 500);  // latency > 0x01F3
  assert(!BaldurBtHciShim::clampLeRemoteConnParamReq(evt, 13, 12));
  buildLeConnParamReq(evt, 1, 6, 8, 5, 9);  // timeout < 0x000A
  assert(!BaldurBtHciShim::clampLeRemoteConnParamReq(evt, 13, 12));

  std::puts("PASS: BLE LE Remote Connection Parameter Request pure clamping edge cases");
}

void testBleConnParamClampStreaming()
{
  BaldurBtHciShim shim;
  shim.resetController();
  const uint8_t h4Req[14] = {0x04, 0x3e, 0x0b, 0x06, 0x01, 0x00, 6, 0, 8, 0, 5, 0, 0xf4, 0x01};
  const uint8_t h4Clamped[14] = {0x04, 0x3e, 0x0b, 0x06, 0x01, 0x00, 12, 0, 12, 0, 5, 0, 0xf4, 0x01};

  std::vector<uint8_t> out;
  auto deliverAll = [&](const uint8_t *p, size_t n) -> size_t {
    out.insert(out.end(), p, p + n);
    return n;
  };

  // Disabled by default (floor == 0): forwarded verbatim.
  assert(shim.forwardRealRx(h4Req, sizeof(h4Req), deliverAll) == sizeof(h4Req));
  assert(out.size() == sizeof(h4Req) && std::memcmp(out.data(), h4Req, sizeof(h4Req)) == 0);
  assert(shim.leConnParamClamps == 0);

  // Enable 15 ms floor (12): single-shot forward rewrites cleanly.
  shim.setLeConnParamMinInterval(12);
  out.clear();
  assert(shim.forwardRealRx(h4Req, sizeof(h4Req), deliverAll) == sizeof(h4Req));
  assert(out.size() == sizeof(h4Clamped) && std::memcmp(out.data(), h4Clamped, sizeof(h4Clamped)) == 0);
  assert(shim.leConnParamClamps == 1);

  // 1-byte-at-a-time streaming delivery.
  out.clear();
  for (size_t i = 0; i < sizeof(h4Req); ++i)
    assert(shim.forwardRealRx(h4Req + i, 1, deliverAll) == 1);
  assert(out.size() == sizeof(h4Clamped) && std::memcmp(out.data(), h4Clamped, sizeof(h4Clamped)) == 0);
  assert(shim.leConnParamClamps == 2);

  // Two requests back-to-back in one buffer + backpressure (deliver 3 bytes max per call).
  std::vector<uint8_t> pair;
  pair.insert(pair.end(), h4Req, h4Req + sizeof(h4Req));
  pair.insert(pair.end(), h4Req, h4Req + sizeof(h4Req));
  out.clear();
  size_t off = 0;
  auto deliverSlow = [&](const uint8_t *p, size_t n) -> size_t {
    const size_t take = n > 3u ? 3u : n;
    out.insert(out.end(), p, p + take);
    return take;
  };
  while (off < pair.size() || shim.hasDrainableRx()) {
    off += shim.forwardRealRx(pair.data() + off, pair.size() - off, deliverSlow);
    (void)shim.drainHeldRx(deliverSlow);
  }
  assert(out.size() == 2u * sizeof(h4Clamped));
  assert(std::memcmp(out.data(), h4Clamped, sizeof(h4Clamped)) == 0);
  assert(std::memcmp(out.data() + sizeof(h4Clamped), h4Clamped, sizeof(h4Clamped)) == 0);
  assert(shim.leConnParamClamps == 4);

  // Unrelated traffic (Command Complete, LE Conn Update, ACL, LE Data Length Change 0x3e/0x07) untouched.
  const std::vector<std::vector<uint8_t>> untouched = {
      {0x04, 0x0e, 0x04, 0x01, 0x20, 0x20, 0x00},
      {0x04, 0x3e, 0x0a, 0x03, 0x00, 0x01, 0x00, 12, 0, 0, 0, 0xf4, 0x01},
      {0x04, 0x3e, 0x0b, 0x07, 0x01, 0x00, 0x1b, 0x00, 0x48, 0x01, 0x1b, 0x00, 0x48, 0x01},
      {0x02, 0x01, 0x00, 0x04, 0x00, 0xde, 0xad, 0xbe, 0xef},
  };
  for (const auto &pkt : untouched) {
    out.clear();
    assert(shim.forwardRealRx(pkt.data(), pkt.size(), deliverAll) == pkt.size());
    assert(out == pkt);
  }
  assert(shim.leConnParamClamps == 4);

  // Floor persists across resetSession() and resetController(), and clears cleanly when set to 0.
  shim.resetSession();
  shim.resetController();
  assert(shim.leConnParamMinInterval == 12);
  out.clear();
  assert(shim.forwardRealRx(h4Req, sizeof(h4Req), deliverAll) == sizeof(h4Req));
  assert(out.size() == sizeof(h4Clamped) && std::memcmp(out.data(), h4Clamped, sizeof(h4Clamped)) == 0);
  assert(shim.leConnParamClamps == 5);

  shim.setLeConnParamMinInterval(0);
  out.clear();
  assert(shim.forwardRealRx(h4Req, sizeof(h4Req), deliverAll) == sizeof(h4Req));
  assert(out.size() == sizeof(h4Req) && std::memcmp(out.data(), h4Req, sizeof(h4Req)) == 0);
  assert(shim.leConnParamClamps == 5);

  std::puts("PASS: BLE conn-param clamp H4 streaming, backpressure, unrelated traffic, and reset persistence");
}

void testShutdownTeardownStateMachine()
{
  // 1. Clean shutdown (default enabled): quiesce + close H4 transport + stop worker + detach/terminate fRadio.
  {
    BaldurBtShutdownState st;
    assert(st.shutdownCleanEnabled);
    assert(st.allowRadioPublish() && st.allowWakeOrPowerOn());
    const auto p1 = st.onSystemWillShutdown(/*hasLock=*/true, /*hasRadio=*/true);
    assert(p1.runQuiesce && p1.closeTransport && p1.stopWorker && p1.detachAndTerminateRadio);
    assert(!st.allowRadioPublish() && !st.allowWakeOrPowerOn());
    st.noteRadioTerminated();
    assert(st.radioTerminated);

    // Duplicate systemWillShutdown is a safe no-op (prevents double-terminate / lock re-entry).
    const auto p2 = st.onSystemWillShutdown(/*hasLock=*/true, /*hasRadio=*/false);
    assert(!p2.runQuiesce && !p2.closeTransport && !p2.stopWorker && !p2.detachAndTerminateRadio);
    assert(st.shutdownCalls == 2);
  }

  // 2. Early-boot shutdown before fRadio was published: prevents late publishRadio().
  {
    BaldurBtShutdownState st;
    const auto p = st.onSystemWillShutdown(/*hasLock=*/true, /*hasRadio=*/false);
    assert(p.runQuiesce && p.closeTransport && p.stopWorker && !p.detachAndTerminateRadio);
    assert(!st.allowRadioPublish() && !st.allowWakeOrPowerOn());
  }

  // 3. No lock allocated: safe no-op.
  {
    BaldurBtShutdownState st;
    const auto p = st.onSystemWillShutdown(/*hasLock=*/false, /*hasRadio=*/true);
    assert(!p.runQuiesce && !p.closeTransport && !p.stopWorker && !p.detachAndTerminateRadio);
  }

  // 4. Opt-out (baldur-bt-shutdown-clean=0): falls back to legacy quiesce-only path.
  {
    BaldurBtShutdownState st;
    st.shutdownCleanEnabled = false;
    const auto p = st.onSystemWillShutdown(/*hasLock=*/true, /*hasRadio=*/true);
    assert(p.runQuiesce && !p.closeTransport && !p.stopWorker && !p.detachAndTerminateRadio);
  }

  // 5. Verify /dev/cu.BLTH TTY contract wakes select/read/write with EIO when shutdown sets boot=ENETDOWN.
  {
    int err = 0;
    // Active session blocks when RX FIFO is empty.
    assert(sm8750_bt_tty_read_step(true, false, 0, false, 0, &err) == SM8750_BT_TTY_BLOCK);
    assert(!sm8750_bt_tty_select_ready(true, false, 0, false, 0, 0, 32768));

    // After qbt_transport_power_result(false, ENETDOWN, ...), boot=ENETDOWN (>0):
    // read/write return EIO and select returns ready=true so IOUserBluetoothSerialDriver / bluetoothd exits!
    assert(sm8750_bt_tty_io_status(true, false, ENETDOWN) == EIO);
    assert(sm8750_bt_tty_read_step(true, false, ENETDOWN, false, 0, &err) == SM8750_BT_TTY_ERR && err == EIO);
    assert(sm8750_bt_tty_write_step(true, false, ENETDOWN, false, 4, 0, 32768, &err) == SM8750_BT_TTY_ERR &&
           err == EIO);
    assert(sm8750_bt_tty_select_ready(true, false, ENETDOWN, false, 0, 0, 32768));
    assert(sm8750_bt_tty_select_ready(true, false, ENETDOWN, true, 0, 0, 32768));
  }

  std::puts("PASS: Bluetooth shutdown teardown state machine & H4 TTY disconnect semantics");
}

}  // namespace

int main()
{
  testVscFce9AckAndOptOut();
  testBleConnParamClampPure();
  testBleConnParamClampStreaming();
  testShutdownTeardownStateMachine();
  std::puts("PASS: bt_stability_host (all scenarios verified)");
  return 0;
}
