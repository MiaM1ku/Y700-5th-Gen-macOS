// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/breezeczz/UniXNU-caihong commit 53670d214535f8a69907c4aef3f140197b7024f6
// (package/PadBluetoothHciShim.inc).
// Copyright (c) 2026 breezeczz and yzddmr6.
//
// Kernel H4 compatibility shim between stock unmodified macOS 27.3 BlueTool / bluetoothd
// (transport-encoding = 3, POSIX UART /dev/cu.BLTH) and the Qualcomm WCN7860 controller:
//   - Complete H4 TX frame reassembly up to 2064 bytes so partial client writes on close
//     never reach WCN7860, full-MTU A2DP L2CAP/ACL frames stay intact, and unknown H4
//     indicators or oversized frames are drained and dropped without losing frame sync.
//   - Local Command Complete replies for Broadcom/Apple/SRS vendor commands (OGF 0x3f:
//     0xfc79/0xfc5a identify BCM4388C2 0xb8, 0xfdd0 sub (0x01, 0x17) returns 0x79b8 (matching BCM4388C2 0xb8 / SRS_7932)
//     while echoing 2-byte sub-opcodes for other 0xfdd0 VSCs so bluetoothd's _SRS_SubOpcodeChecker
//     completes immediately instead of timing out, 0xfc01/0xfc1a acknowledge BD_ADDR, 0xfc1c/0xfc1e/0xfc7e
//     acknowledge Broadcom SCO/PCM/WBS setup so HFP proceeds to standard HCI SCO, remaining
//     0xfc00..0xffff return Unknown HCI Command 0x01) and Default Erroneous Data Reporting
//     (0x0c5a -> 0x00 disabled, 0x0c5b -> 0x00 success).
//   - Standard HCI sanitization: strips random Own_Address_Type bit 0 when no random address
//     has been programmed yet (Bluetooth Core Spec Vol 4 Part E 7.8.10/7.8.53/7.8.64; Linux
//     include/net/bluetooth/hci.h), clamps LE_Set_Scan_Enable booleans, and normalizes
//     Enhanced_Setup/Accept_Synchronous_Connection (0x043d/0x043e) Input/Output_Data_Path to
//     0x00 (HCI-over-UART) while preserving CVSD/mSBC coding formats.
//   - Continuous H4 RX stream framer across client sessions: sets Read_Local_Supported_Commands
//     (0x1002) byte 18 bits 2..3 (Linux net/bluetooth/hci_sync.c commands[18] & 0x0c) for
//     0x0c5a/0x0c5b, learns Read_Buffer_Size (0x1005) SCO MTU and LE_Read_Local_Supported_Features
//     (0x2003) capability bits, filters unsupported LE_Set_Event_Mask (0x2001) bits such as BT 5.4
//     PAwR bit 40, tracks active LE handles to normalize LE ACL TX PB=0b10 -> 0b00, and completes
//     passive BLE 5.0 0x3e/0x07 & 0x3e/0x0c link-ready events after 0x3e/0x04.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace sm8750bt {

struct BaldurBtHciShim {
  static constexpr size_t kTxBufBytes = 2064;
  static constexpr size_t kRxBufBytes = 1024;
  // H4 wire frame bound: 1-byte H4 indicator + 4-byte ACL/ISO header + 2064-byte payload (1 + H4Decoder::kMax).
  static constexpr size_t kMaxRxFrameBytes = 5u + kTxBufBytes;
  static constexpr size_t kMaxLeHandles = 32;
  // macOS 27.3 bluetoothd Broadcom/SRS vendor parser accepts 0xb8 (BCM_4388C2) in 0xfc79/0xfc5a/0xfdd0 replies.
  static constexpr uint8_t kBcm4388C2ChipId = 0xb8;
  // Bluetooth Core Spec Vol 4 Part E 7.8.18 / 7.8.31 LE connection parameter bounds (1.25 ms interval, 10 ms timeout).
  // Adapted from K1ym-wuji-macos qca-bluetooth 0002-pr14-ble-le-conn-param-clamp.patch (BSD-2-Clause-Patent).
  static constexpr uint16_t kLeConnIntervalMin = 0x0006u;             // 7.5 ms
  static constexpr uint16_t kLeConnIntervalMax = 0x0C80u;             // 4000 ms
  static constexpr uint16_t kLeConnLatencyMax = 0x01F3u;              // 499
  static constexpr uint16_t kLeConnTimeoutMin = 0x000Au;              // 100 ms
  static constexpr uint16_t kLeConnTimeoutMax = 0x0C80u;              // 32000 ms
  static constexpr uint16_t kDefaultLeConnParamMinInterval = 0x000Cu; // 15 ms (macOS host minimum)

  uint8_t txBuf[kTxBufBytes] = {};
  size_t txHave = 0;
  size_t txNeed = 0;
  size_t txDiscard = 0;
  bool txReady = false;

  uint8_t rxBuf[kRxBufBytes] = {};
  size_t rxHead = 0;
  size_t rxLen = 0;

  struct RxFramer {
    uint8_t hdr[7] = {};
    uint8_t leMeta[16] = {};
    size_t pos = 0;
    size_t total = 0;
    bool patchCmdMask = false;
    bool watchBufSize = false;
    bool watchLeFeat = false;
    bool watchLeMeta = false;
    bool stopAfterFrame = false;
  } rxFramer;

  bool sawLeMaskThisFrame = false;
  bool hasRandomAddress = false;
  bool hasLeFeatures = false;
  uint8_t leFeatures[8] = {};
  uint8_t scoMtu = 0;
  // WCN7860 BTFW.GANGES.2.0.0-00343 HCI_LE_Read_Number_of_Supported_Advertising_Sets (0x203b) reports <= 16 sets.
  static constexpr size_t kMaxAdvSets = 16;
  uint64_t advSetRandomMask = 0;
  uint8_t advSetRandAddr[kMaxAdvSets][6] = {};
  uint16_t advSetCreatedMask = 0;
  uint16_t advSetRandCachedMask = 0;
  uint16_t advSetRandAppliedMask = 0;
  // Bounded 1:1 in-flight command FIFOs sized to kMaxAdvSets (16) so every advertising set can pipeline one command.
  static constexpr size_t kPendingAdvQueueCap = kMaxAdvSets;
  struct PendingSetRand {
    uint8_t handle = 0xffu;
    uint8_t addr[6] = {};
  };
  PendingSetRand pendingSetRandQ[kPendingAdvQueueCap] = {};
  uint8_t pendingSetRandHead = 0;
  uint8_t pendingSetRandCount = 0;
  uint8_t pendingRemoveQ[kPendingAdvQueueCap] = {};
  uint8_t pendingRemoveHead = 0;
  uint8_t pendingRemoveCount = 0;
  enum class AdvRandTrans : uint8_t { Idle = 0, WaitParams, WaitSetRand };
  AdvRandTrans advRandTrans = AdvRandTrans::Idle;
  bool advRandNeedReplay = false;
  uint16_t advRandOp = 0;
  uint8_t advRandHandle = 0;
  uint8_t advRandHold[8] = {};
  size_t advRandHoldLen = 0;
  uint8_t advRandReply[8] = {};
  uint8_t advRandFlush[8] = {};
  size_t advRandFlushPos = 0;
  size_t advRandFlushLen = 0;
  uint64_t advRandReplayed = 0;
  uint16_t leHandles[kMaxLeHandles] = {};
  uint8_t leHandleReadySeen[kMaxLeHandles] = {};
  uint8_t leHandleCount = 0;
  uint64_t leMaskCount = 0;
  uint64_t leMaskPatched = 0;
  uint64_t lastLeMaskFrom = 0;
  uint64_t lastLeMaskTo = 0;
  uint64_t vscCount = 0;
  uint16_t lastVscOp = 0;
  uint8_t lastVscSub1 = 0, lastVscSub2 = 0, lastVscPlen = 0, lastVscStatus = 0;
  uint64_t leAclPbFixed = 0;
  uint64_t leReadySynth = 0;
  // Board-configured stability policies (outlive resetSession / resetController):
  //   vscFce9Ack: ACK 0xfce9 (BD_VSC_LE_META_REMV_MULTIPLE_DUPLICATE_ENTRIE_ADV_MATCHING_RULE) with status 0x00
  //               preserving sub-opcode echo bytes (configured by baldur-bt-vsc-fce9, default 1 in Sm8750Bluetooth).
  //   leConnParamMinInterval: floor for 0x3E/0x06 HCI_LE_Remote_Connection_Parameter_Request in 1.25 ms units
  //                           (configured by baldur-bt-ble-clamp, default 1 -> 12 = 15 ms in Sm8750Bluetooth).
  bool vscFce9Ack = false;
  uint64_t vscFce9Acked = 0;
  uint16_t leConnParamMinInterval = 0;
  uint64_t leConnParamClamps = 0;
  uint8_t leConnHold[14] = {};
  size_t leConnHoldLen = 0;
  uint8_t leConnFlush[14] = {};
  size_t leConnFlushPos = 0;
  size_t leConnFlushLen = 0;

  // Sequenced translation for SRS _SRS_LESetScanEnable (0xfdd0 sub 0x04 0x01), BCM 0xfe29,
  // and standard Legacy LE commands (0x200b/0x200c/0x200d) into BT 5.0 Extended LE commands
  // (0x2041/0x2042/0x2043) so WCN7860 stays in pure Extended LE mode, never returns 0x0c to
  // Extended Advertising (0x2035..0x203c), and respects Num_HCI_Command_Packets == 1.
  enum class ScanTrans : uint8_t { Idle = 0, WaitDisable, WaitParams, WaitFinalEnable, WaitParamsOnly, WaitExtConn };
  ScanTrans scanTrans = ScanTrans::Idle;
  bool leScanActive = false;
  uint16_t scanReplyOpcode = 0xfdd0u;
  uint8_t scanReplySub2 = 0x01u;
  uint8_t scanTargetEnable = 0;
  uint8_t scanTargetFilterDup = 0;
  uint8_t scanParamsCmd[12] = {};
  uint8_t synthTxBuf[16] = {};
  size_t synthTxLen = 0;
  uint8_t scanHold[7] = {};
  size_t scanHoldLen = 0;
  uint8_t scanFlush[7] = {};
  size_t scanFlushPos = 0;
  size_t scanFlushLen = 0;
  uint64_t scanTranslated = 0;

  // Sequenced translation for Broadcom legacy MultiAdv VSCs (_BCM_CreateMultipleAdvInstance 0xfd48
  // through _BCM_UpdateMultipleAdvInstanceAddress 0xfd4e) into standard BT 5.0 Extended Advertising
  // commands (0x2035..0x203c) when macOS 27.3 bluetoothd locks enableBTSpecAdvertisingSets=0 before
  // reporting "Chipset changed to BCM_4388C2".
  enum class BcmAdvTrans : uint8_t { Idle = 0, WaitCmd, WaitSetRand };
  BcmAdvTrans bcmAdvTrans = BcmAdvTrans::Idle;
  uint16_t bcmAdvAllocatedMask = 0;
  uint8_t bcmAdvAddrType[kMaxAdvSets] = {};
  uint8_t bcmAdvAddr[kMaxAdvSets][6] = {};
  uint16_t bcmAdvReplyOp = 0;
  uint16_t bcmAdvExpectOp = 0;
  uint8_t bcmAdvHandle = 0;
  bool bcmAdvNeedRand = false;
  bool bcmAdvExtDisallowed = false;  // Latched on WCN7860 0x0c (Command Disallowed) in Legacy LE mode; cleared on HCI_Reset
  uint8_t bcmAdvHold[8] = {};
  size_t bcmAdvHoldLen = 0;
  uint8_t bcmAdvFlush[8] = {};
  size_t bcmAdvFlushPos = 0;
  size_t bcmAdvFlushLen = 0;
  uint64_t bcmAdvTranslated = 0;

  // Discards client-scoped TX partial state and queued synthetic replies on /dev/cu.BLTH close
  // while keeping rxFramer synchronized with the controller's continuous UART byte stream.
  void resetSession()
  {
    // Advance rxFramer across any controller bytes already pulled from gStream into hold/flush buffers
    // so H4 packet boundaries stay aligned across the next client session.
    for (size_t i = advRandFlushPos; i < advRandFlushLen; ++i) (void)filterRxByte(rxFramer, advRandFlush[i]);
    for (size_t i = 0; i < advRandHoldLen; ++i) (void)filterRxByte(rxFramer, advRandHold[i]);
    for (size_t i = scanFlushPos; i < scanFlushLen; ++i) (void)filterRxByte(rxFramer, scanFlush[i]);
    for (size_t i = 0; i < scanHoldLen; ++i) (void)filterRxByte(rxFramer, scanHold[i]);
    for (size_t i = bcmAdvFlushPos; i < bcmAdvFlushLen; ++i) (void)filterRxByte(rxFramer, bcmAdvFlush[i]);
    for (size_t i = 0; i < bcmAdvHoldLen; ++i) (void)filterRxByte(rxFramer, bcmAdvHold[i]);
    for (size_t i = leConnFlushPos; i < leConnFlushLen; ++i) (void)filterRxByte(rxFramer, leConnFlush[i]);
    for (size_t i = 0; i < leConnHoldLen; ++i) (void)filterRxByte(rxFramer, leConnHold[i]);
    txHave = 0;
    txNeed = 0;
    txDiscard = 0;
    txReady = false;
    rxHead = 0;
    rxLen = 0;
    scanTrans = ScanTrans::Idle;
    synthTxLen = 0;
    scanHoldLen = 0;
    scanFlushPos = 0;
    scanFlushLen = 0;
    bcmAdvTrans = BcmAdvTrans::Idle;
    bcmAdvNeedRand = false;
    bcmAdvExtDisallowed = false;
    bcmAdvHoldLen = 0;
    bcmAdvFlushPos = 0;
    bcmAdvFlushLen = 0;
    advRandTrans = AdvRandTrans::Idle;
    advRandNeedReplay = false;
    advRandHoldLen = 0;
    advRandFlushPos = 0;
    advRandFlushLen = 0;
    pendingSetRandHead = 0;
    pendingSetRandCount = 0;
    pendingRemoveHead = 0;
    pendingRemoveCount = 0;
    leConnHoldLen = 0;
    leConnFlushPos = 0;
    leConnFlushLen = 0;
  }

  void resetControllerState()
  {
    hasRandomAddress = false;
    hasLeFeatures = false;
    for (size_t i = 0; i < sizeof(leFeatures); ++i) leFeatures[i] = 0;
    scoMtu = 0;
    advSetRandomMask = 0;
    advSetCreatedMask = 0;
    advSetRandCachedMask = 0;
    advSetRandAppliedMask = 0;
    bcmAdvAllocatedMask = 0;
    for (size_t h = 0; h < kMaxAdvSets; ++h) {
      bcmAdvAddrType[h] = 0;
      for (size_t i = 0; i < 6; ++i) bcmAdvAddr[h][i] = 0;
    }
    bcmAdvTrans = BcmAdvTrans::Idle;
    bcmAdvNeedRand = false;
    bcmAdvExtDisallowed = false;
    bcmAdvHoldLen = 0;
    bcmAdvFlushPos = 0;
    bcmAdvFlushLen = 0;
    pendingSetRandHead = 0;
    pendingSetRandCount = 0;
    pendingRemoveHead = 0;
    pendingRemoveCount = 0;
    for (size_t h = 0; h < kMaxAdvSets; ++h)
      for (size_t i = 0; i < 6; ++i) advSetRandAddr[h][i] = 0;
    advRandTrans = AdvRandTrans::Idle;
    advRandNeedReplay = false;
    advRandHoldLen = 0;
    advRandFlushPos = 0;
    advRandFlushLen = 0;
    leHandleCount = 0;
    scanTrans = ScanTrans::Idle;
    leScanActive = false;
    synthTxLen = 0;
    scanHoldLen = 0;
    scanFlushPos = 0;
    scanFlushLen = 0;
    leConnHoldLen = 0;
    leConnFlushPos = 0;
    leConnFlushLen = 0;
  }

  void setVscFce9Ack(bool enabled) { vscFce9Ack = enabled; }

  static uint16_t sanitizeLeIntervalFloor(uint16_t minInterval)
  {
    if (minInterval && minInterval < kLeConnIntervalMin) return kLeConnIntervalMin;
    if (minInterval > kLeConnIntervalMax) return kLeConnIntervalMax;
    return minInterval;
  }

  // Decode boot-arg baldur-bt-ble-clamp: 0 disables, 1 selects the safe default 15 ms floor (12),
  // and values >= 2 are clamped into Core Spec bounds [0x0006..0x0C80].
  static uint16_t parseBleClampBootArg(uint32_t raw)
  {
    if (raw == 0u) return 0u;
    if (raw == 1u) return kDefaultLeConnParamMinInterval;
    if (raw > kLeConnIntervalMax) return kLeConnIntervalMax;
    return sanitizeLeIntervalFloor(uint16_t(raw));
  }

  void setLeConnParamMinInterval(uint16_t minInterval)
  {
    leConnParamMinInterval = sanitizeLeIntervalFloor(minInterval);
  }

  // Pure helper on the H4-stripped 13-byte HCI_LE_Remote_Connection_Parameter_Request:
  //   [0x3E, 0x0B, 0x06, handle(2), Interval_Min(2), Interval_Max(2), Max_Latency(2), Timeout(2)].
  // Raises Interval_Min to minInterval (and Interval_Max with it) while preserving Vol 4 Part E 7.8.31:
  //   4 * Timeout > (1 + Max_Latency) * Interval_Max.
  // Malformed requests are left untouched. Returns true only when bytes were rewritten.
  static bool clampLeRemoteConnParamReq(uint8_t *evt, size_t len, uint16_t minInterval)
  {
    minInterval = sanitizeLeIntervalFloor(minInterval);
    if (!evt || !minInterval || len != 13u || evt[0] != 0x3eu || evt[1] != 0x0bu || evt[2] != 0x06u)
      return false;
    uint32_t ivlMin = uint32_t(evt[5]) | (uint32_t(evt[6]) << 8);
    uint32_t ivlMax = uint32_t(evt[7]) | (uint32_t(evt[8]) << 8);
    uint32_t latency = uint32_t(evt[9]) | (uint32_t(evt[10]) << 8);
    uint32_t timeout = uint32_t(evt[11]) | (uint32_t(evt[12]) << 8);
    if (ivlMin < kLeConnIntervalMin || ivlMax < ivlMin || ivlMax > kLeConnIntervalMax ||
        latency > kLeConnLatencyMax || timeout < kLeConnTimeoutMin || timeout > kLeConnTimeoutMax)
      return false;
    if (ivlMin >= minInterval) return false;
    ivlMin = minInterval;
    if (ivlMax < ivlMin) ivlMax = ivlMin;
    if (4u * timeout <= (1u + latency) * ivlMax) {
      timeout = ((1u + latency) * ivlMax) / 4u + 1u;
      if (timeout < kLeConnTimeoutMin) timeout = kLeConnTimeoutMin;
      if (timeout > kLeConnTimeoutMax) {
        timeout = kLeConnTimeoutMax;
        latency = (4u * kLeConnTimeoutMax - 1u) / ivlMax - 1u;
      }
    }
    evt[5] = uint8_t(ivlMin & 0xffu);
    evt[6] = uint8_t((ivlMin >> 8) & 0xffu);
    evt[7] = uint8_t(ivlMax & 0xffu);
    evt[8] = uint8_t((ivlMax >> 8) & 0xffu);
    evt[9] = uint8_t(latency & 0xffu);
    evt[10] = uint8_t((latency >> 8) & 0xffu);
    evt[11] = uint8_t(timeout & 0xffu);
    evt[12] = uint8_t((timeout >> 8) & 0xffu);
    return true;
  }

  void resetController()
  {
    resetSession();
    rxFramer = RxFramer{};
    resetControllerState();
  }

  int findLeHandle(uint16_t handle) const
  {
    handle &= 0x0fffu;
    for (uint8_t i = 0; i < leHandleCount; ++i)
      if (leHandles[i] == handle) return int(i);
    return -1;
  }

  void addLeHandle(uint16_t handle)
  {
    handle &= 0x0fffu;
    const int idx = findLeHandle(handle);
    if (idx >= 0) {
      leHandleReadySeen[idx] = 0;
      return;
    }
    if (leHandleCount < kMaxLeHandles) {
      leHandles[leHandleCount] = handle;
      leHandleReadySeen[leHandleCount] = 0;
      ++leHandleCount;
    }
  }

  void markLeReadySeen(uint16_t handle, uint8_t bit)
  {
    const int idx = findLeHandle(handle);
    if (idx >= 0) leHandleReadySeen[idx] |= bit;
  }

  void removeLeHandle(uint16_t handle)
  {
    const int idx = findLeHandle(handle);
    if (idx >= 0) {
      --leHandleCount;
      leHandles[idx] = leHandles[leHandleCount];
      leHandleReadySeen[idx] = leHandleReadySeen[leHandleCount];
    }
  }

  bool isLeHandle(uint16_t handle) const { return findLeHandle(handle) >= 0; }

  bool txPending() const
  {
    return txReady || txHave != 0 || txDiscard != 0 || synthTxLen != 0 ||
           scanTrans != ScanTrans::Idle || advRandTrans != AdvRandTrans::Idle ||
           bcmAdvTrans != BcmAdvTrans::Idle;
  }
  bool hasTxWork() const { return txReady || synthTxLen != 0; }
  bool hasDrainableRx() const
  {
    return scanFlushLen != 0 || advRandFlushLen != 0 || bcmAdvFlushLen != 0 || leConnFlushLen != 0 ||
           (rxLen != 0 && rxFramer.pos == 0);
  }
  bool hasReadyWork() const { return hasTxWork() || hasDrainableRx(); }
  size_t rxAvailable() const { return rxLen; }

  static void stripRandomOwnAddr(uint8_t &oat, bool haveRand)
  {
    if (!haveRand && (oat == 0x01u || oat == 0x03u)) oat = uint8_t(oat & ~0x01u);
  }

  // Linux include/net/bluetooth/hci.h struct hci_cp_enhanced_setup_sync_conn (0x043d, 59 B, base=0)
  // and hci_cp_enhanced_accept_sync_conn (0x043e, 63 B, base=4): force non-HCI/non-test data paths
  // to 0x00 (HCI Transport) and clear PCM/transport-unit fields per BT Core Spec Vol 4 Part E 7.1.45-7.1.46.
  static void forceHciScoPath(uint8_t *p, size_t base)
  {
    const size_t inPath = base + 50u, outPath = base + 51u;
    const size_t inUnit = base + 52u, outUnit = base + 53u;
    const size_t inFmt = base + 46u, outFmt = base + 47u;
    const size_t inMsb = base + 48u, outMsb = base + 49u;
    if (p[inPath] != 0x00u && p[inPath] != 0xffu) {
      p[inPath] = 0x00u;
      p[inUnit] = 0x00u;
      p[inFmt] = 0x00u;
      p[inMsb] = 0x00u;
    } else if (p[inPath] == 0x00u && p[inUnit] != 0x00u) {
      p[inUnit] = 0x00u;
    }
    if (p[outPath] != 0x00u && p[outPath] != 0xffu) {
      p[outPath] = 0x00u;
      p[outUnit] = 0x00u;
      p[outFmt] = 0x00u;
      p[outMsb] = 0x00u;
    } else if (p[outPath] == 0x00u && p[outUnit] != 0x00u) {
      p[outUnit] = 0x00u;
    }
  }

  // Offsets from Linux baldur-v0.12.2 include/net/bluetooth/hci.h:
  //   0x2006 hci_cp_le_set_adv_param.own_address_type (5, len 15)
  //   0x200b hci_cp_le_set_scan_param.own_address_type (5, len 7)
  //   0x200c hci_cp_le_set_scan_enable.{enable,filter_dup} (0..1, len 2)
  //   0x200d hci_cp_le_create_conn.own_address_type (12, len 25)
  //   0x2035 hci_cp_le_set_adv_set_rand_addr.handle (0, len 7)
  //   0x2036 hci_cp_le_set_ext_adv_params.own_addr_type (10, len 25)
  //   0x203c hci_cp_le_remove_adv_set.handle (0, len 1)
  //   0x2041 hci_cp_le_set_ext_scan_params.own_addr_type (0, len >= 3)
  //   0x2043 hci_cp_le_ext_create_conn.own_addr_type (1, len >= 10)
  void sanitizeStandardCmd(uint16_t opcode, uint8_t *params, uint8_t plen)
  {
    if (opcode == 0x0c03u) {
      resetControllerState();
    } else if (opcode == 0x043du && plen == 59u) {
      forceHciScoPath(params, 0u);
    } else if (opcode == 0x043eu && plen == 63u) {
      forceHciScoPath(params, 4u);
    } else if (opcode == 0x2005u && plen == 6u) {
      hasRandomAddress = true;
    } else if (opcode == 0x2035u && plen == 7u) {
      // Every forwarded 0x2035 (already-created set or out-of-range handle >= kMaxAdvSets)
      // consumes one controller Command Complete / Command Status event; enqueue 1:1 into
      // pendingSetRandQ (using sentinel handle 0xffu when out of range) so pipelined commands
      // stay synchronized without mutating advSetRandomMask before Command Complete.
      const uint8_t h = params[0];
      const bool created = h < kMaxAdvSets && (advSetCreatedMask & uint16_t(1u << h)) != 0u;
      if (pendingSetRandCount < kPendingAdvQueueCap) {
        PendingSetRand &slot = pendingSetRandQ[(pendingSetRandHead + pendingSetRandCount) % kPendingAdvQueueCap];
        slot.handle = created ? h : 0xffu;
        for (size_t i = 0; i < 6u; ++i) slot.addr[i] = params[1u + i];
        ++pendingSetRandCount;
      }
    } else if (opcode == 0x203cu && plen == 1u) {
      if (pendingRemoveCount < kPendingAdvQueueCap) {
        pendingRemoveQ[(pendingRemoveHead + pendingRemoveCount) % kPendingAdvQueueCap] = params[0];
        ++pendingRemoveCount;
      }
    } else if (opcode == 0x203du && plen == 0u) {
      // Masks are cleared upon Command Complete status == 0x00 in RxFramer.
    } else if (opcode == 0x2001u && plen == 8u) {
      uint64_t from = 0;
      for (size_t i = 0; i < 8u; ++i) from |= uint64_t(params[i]) << (8u * i);
      // Clear bit 40 (LE Enhanced Connection Complete [v2], BT 5.4 PAwR) unless 0x2003
      // reported PAwR advertiser/scanner support (leFeatures[5] bits 3..4 = 0x18).
      // On WCN7860 BTFW.GANGES.2.0.0-00343 (leFeatures[5] = 0x65), setting bit 40 makes the
      // controller silently emit zero Controller->Host LE ACL RX frames over UART.
      if (!hasLeFeatures || (leFeatures[5] & 0x18u) == 0u) {
        params[5] = uint8_t(params[5] & ~0x01u);
      }
      // Keep bit 2 (LE Connection Update Complete) enabled whenever any connection event
      // (LE Connection Complete bit 0, Enhanced v1 bit 9, or Enhanced v2 bit 40) is enabled:
      // bluetoothd's sleep mask (0x61a7b) drops bit 2 and leaves it cleared after wake,
      // stalling reconnected BLE peripherals waiting for connection parameter updates.
      if (((params[0] & 0x01u) | (params[1] & 0x02u) | (params[5] & 0x01u)) != 0u) {
        params[0] = uint8_t(params[0] | 0x04u);
      }
      if ((params[0] & 0x01u) != 0u) {
        if (!hasLeFeatures || (leFeatures[0] & 0x20u) != 0u) params[0] = uint8_t(params[0] | 0x40u);
        if (!hasLeFeatures || (leFeatures[1] & 0x09u) != 0u) params[1] = uint8_t(params[1] | 0x08u);
      }
      // Ensure bit 12 (LE Extended Advertising Report, 0x3e/0x0d) is enabled whenever the host
      // enables LE advertising reports, even if 0x2001 arrives before 0x2003 completes.
      if ((params[0] & 0x02u) != 0u && (!hasLeFeatures || (leFeatures[1] & 0x10u) != 0u)) {
        params[1] = uint8_t(params[1] | 0x10u);
      }
      uint64_t to = 0;
      for (size_t i = 0; i < 8u; ++i) to |= uint64_t(params[i]) << (8u * i);
      ++leMaskCount;
      if (to != from) ++leMaskPatched;
      lastLeMaskFrom = from;
      lastLeMaskTo = to;
      sawLeMaskThisFrame = true;
    } else if (opcode == 0x2006u && plen == 15u) {
      stripRandomOwnAddr(params[5], hasRandomAddress);
    } else if (opcode == 0x200bu && plen == 7u) {
      stripRandomOwnAddr(params[5], hasRandomAddress);
    } else if (opcode == 0x200cu && plen == 2u) {
      if (params[0] > 1u) params[0] = 1u;
      if (params[1] > 1u) params[1] = 1u;
      leScanActive = (params[0] != 0u);
    } else if (opcode == 0x200du && plen == 25u) {
      stripRandomOwnAddr(params[12], hasRandomAddress);
    } else if ((opcode == 0x2036u && plen == 25u) || (opcode == 0x207fu && plen == 27u)) {
      const bool setHasRand =
          (params[0] < 64u && ((advSetRandomMask & (uint64_t(1) << params[0])) != 0)) ||
          (params[0] < kMaxAdvSets && ((advSetRandCachedMask & uint16_t(1u << params[0])) != 0));
      stripRandomOwnAddr(params[10], hasRandomAddress || setHasRand);
      if (params[0] < kMaxAdvSets) {
        const uint8_t h = params[0];
        const bool wantRand = (params[10] == 0x01u || params[10] == 0x03u);
        advRandOp = opcode;
        advRandHandle = h;
        // Only replay 0x2035 when the host explicitly set a per-set random address before creating handle h.
        advRandNeedReplay = wantRand && ((advSetRandAppliedMask & uint16_t(1u << h)) == 0u) &&
                            ((advSetRandCachedMask & uint16_t(1u << h)) != 0u);
        advRandHoldLen = 0;
        advRandTrans = AdvRandTrans::WaitParams;
      }
    } else if (opcode == 0x2041u && plen >= 3u) {
      stripRandomOwnAddr(params[0], hasRandomAddress);
    } else if (opcode == 0x2042u && plen == 6u) {
      if (params[0] > 1u) params[0] = 1u;
      if (params[1] > 2u) params[1] = 1u;
      leScanActive = (params[0] != 0u);
    } else if (opcode == 0x2043u && plen >= 10u) {
      stripRandomOwnAddr(params[1], hasRandomAddress);
    }
  }

  void onLeRemoteFeatures(const uint8_t *m)
  {
    if (m[1] != 0x00u) return;
    const uint16_t handle = uint16_t(m[2]) | (uint16_t(m[3] & 0x0fu) << 8);
    const int idx = findLeHandle(handle);
    if (idx < 0) return;
    const uint8_t lo = uint8_t(handle & 0xffu);
    const uint8_t hi = uint8_t((handle >> 8) & 0x0fu);
    // bluetoothd ReadRemoteUsedFeaturesCB parks LE links indefinitely in
    // LE_READY_WAIT_FOR_LENGTH / LE_READY_WAIT_FOR_PHY when remote features set DLE (feat0 & 0x20)
    // or 2M PHY (feat1 & 0x01) without 0x3e/0x07 or 0x3e/0x0c (#123 passive peers).
    if ((m[4] & 0x20u) != 0u && (!hasLeFeatures || (leFeatures[0] & 0x20u) != 0u) &&
        (leHandleReadySeen[idx] & 0x01u) == 0u) {
      const uint8_t lenEv[14] = {
          0x04u, 0x3eu, 0x0bu, 0x07u, lo, hi,
          0x1bu, 0x00u, 0x48u, 0x01u,  // MaxTxOctets = 27, MaxTxTime = 0x0148 (328 us)
          0x1bu, 0x00u, 0x48u, 0x01u,  // MaxRxOctets = 27, MaxRxTime = 0x0148 (328 us)
      };
      if (enqueueRx(lenEv, sizeof(lenEv))) {
        leHandleReadySeen[idx] |= 0x01u;
        ++leReadySynth;
      }
    }
    if ((m[5] & 0x01u) != 0u && (!hasLeFeatures || (leFeatures[1] & 0x09u) != 0u) &&
        (leHandleReadySeen[idx] & 0x02u) == 0u) {
      const uint8_t phyEv[9] = {
          0x04u, 0x3eu, 0x06u, 0x0cu, 0x00u, lo, hi,
          0x01u, 0x01u,  // TX_PHY = 1M, RX_PHY = 1M
      };
      if (enqueueRx(phyEv, sizeof(phyEv))) {
        leHandleReadySeen[idx] |= 0x02u;
        ++leReadySynth;
      }
    }
  }

  // Tracks active LE handles, local LE features (0x2003), SCO MTU (0x1005), and LE link-ready events
  // across trial/commit passes (state mutates only when self != nullptr; trial sets stopAfterFrame at 0x3e/0x04).
  // When a corrupt ACL/ISO RX header exceeds kMaxRxFrameBytes, immediately reset RxFramer rather than
  // swallowing up to 65 KiB so subsequent connection/disconnection events stay framed.
  static uint8_t filterRxByte(RxFramer &f, uint8_t b, BaldurBtHciShim *self = nullptr)
  {
    if (f.pos == 0) {
      f.hdr[0] = b;
      f.patchCmdMask = false;
      f.watchBufSize = false;
      f.watchLeFeat = false;
      f.watchLeMeta = false;
      f.stopAfterFrame = false;
      switch (b) {
      case 0x04u: f.pos = 1; f.total = 3; break;
      case 0x03u: f.pos = 1; f.total = 4; break;
      case 0x02u:
      case 0x05u: f.pos = 1; f.total = 5; break;
      default:    f.pos = 0; f.total = 0; break;
      }
      return b;
    }
    if (f.pos < sizeof(f.hdr)) f.hdr[f.pos] = b;
    if (f.hdr[0] == 0x04u && f.pos == 2) {
      f.total = 3u + size_t(b);
    } else if (f.hdr[0] == 0x03u && f.pos == 3) {
      f.total = 4u + size_t(b);
    } else if (f.hdr[0] == 0x02u && f.pos == 4) {
      f.total = 5u + (size_t(f.hdr[3]) | (size_t(b) << 8));
      if (f.total > kMaxRxFrameBytes) {
        f.pos = 0;
        f.total = 0;
        return b;
      }
    } else if (f.hdr[0] == 0x05u && f.pos == 4) {
      f.total = 5u + ((size_t(f.hdr[3]) | (size_t(b) << 8)) & 0x3fffu);
      if (f.total > kMaxRxFrameBytes) {
        f.pos = 0;
        f.total = 0;
        return b;
      }
    } else if (f.hdr[0] == 0x04u && f.pos == 5 && self && f.total >= 6u && f.hdr[3] == 0x00u) {
      if (f.hdr[1] == 0x05u || f.hdr[1] == 0x03u || f.hdr[1] == 0x2cu) {
        const uint16_t handle = uint16_t(f.hdr[4]) | (uint16_t(b & 0x0fu) << 8);
        self->removeLeHandle(handle);
      }
    } else if (f.hdr[0] == 0x04u && f.pos == 6) {
      if (self && f.hdr[1] == 0x0eu && f.total >= 7u) {
        const uint16_t ccOp = uint16_t(f.hdr[4]) | (uint16_t(f.hdr[5]) << 8);
        if (ccOp == 0x2035u) {
          if (self->pendingSetRandCount > 0u) {
            const PendingSetRand slot = self->pendingSetRandQ[self->pendingSetRandHead];
            self->pendingSetRandHead = uint8_t((self->pendingSetRandHead + 1u) % kPendingAdvQueueCap);
            --self->pendingSetRandCount;
            if (b == 0x00u && slot.handle < kMaxAdvSets) {
              const uint8_t h = slot.handle;
              self->advSetRandomMask |= (uint64_t(1) << h);
              for (size_t i = 0; i < 6u; ++i) self->advSetRandAddr[h][i] = slot.addr[i];
              self->advSetRandCachedMask |= uint16_t(1u << h);
              self->advSetRandAppliedMask |= uint16_t(1u << h);
            }
          }
        } else if (ccOp == 0x203cu) {
          if (self->pendingRemoveCount > 0u) {
            const uint8_t h = self->pendingRemoveQ[self->pendingRemoveHead];
            self->pendingRemoveHead = uint8_t((self->pendingRemoveHead + 1u) % kPendingAdvQueueCap);
            --self->pendingRemoveCount;
            if (b == 0x00u) {
              if (h < 64u) self->advSetRandomMask &= ~(uint64_t(1) << h);
              if (h < kMaxAdvSets) {
                self->advSetCreatedMask &= ~uint16_t(1u << h);
                self->advSetRandCachedMask &= ~uint16_t(1u << h);
                self->advSetRandAppliedMask &= ~uint16_t(1u << h);
              }
            }
          }
        } else if (ccOp == 0x203du && b == 0x00u) {
          self->advSetRandomMask = 0;
          self->advSetCreatedMask = 0;
          self->advSetRandCachedMask = 0;
          self->advSetRandAppliedMask = 0;
        }
      } else if (self && f.hdr[1] == 0x0fu && f.total >= 7u) {
        const uint16_t csOp = uint16_t(f.hdr[5]) | (uint16_t(b) << 8);
        if (csOp == 0x2035u && self->pendingSetRandCount > 0u) {
          self->pendingSetRandHead = uint8_t((self->pendingSetRandHead + 1u) % kPendingAdvQueueCap);
          --self->pendingSetRandCount;
        } else if (csOp == 0x203cu && self->pendingRemoveCount > 0u) {
          self->pendingRemoveHead = uint8_t((self->pendingRemoveHead + 1u) % kPendingAdvQueueCap);
          --self->pendingRemoveCount;
        }
      }
      if (f.hdr[1] == 0x0eu && f.hdr[2] == 0x44u && f.hdr[4] == 0x02u && f.hdr[5] == 0x10u && b == 0x00u)
        f.patchCmdMask = true;
      else if (f.hdr[1] == 0x0eu && f.hdr[2] == 0x0bu && f.hdr[4] == 0x05u && f.hdr[5] == 0x10u && b == 0x00u)
        f.watchBufSize = true;
      else if (f.hdr[1] == 0x0eu && f.hdr[2] == 0x0cu && f.hdr[4] == 0x03u && f.hdr[5] == 0x20u && b == 0x00u)
        f.watchLeFeat = true;
      else if (self && f.hdr[1] == 0x3eu && f.total >= 7u && f.hdr[4] == 0x00u &&
               (f.hdr[3] == 0x01u || f.hdr[3] == 0x0au || f.hdr[3] == 0x29u)) {
        const uint16_t handle = uint16_t(f.hdr[5]) | (uint16_t(b & 0x0fu) << 8);
        self->addLeHandle(handle);
      }
    } else if (f.patchCmdMask && f.pos == 25) {
      b = uint8_t(b | 0x0cu);
    } else if (f.watchLeFeat && f.pos == 11) {
      // Mask Connection Subrating (LE feature bit 37 = byte 4 bit 5): a peripheral that
      // changes connection parameters while a subrate factor is active is lost one supervision
      // timeout later (HCI reason 8). Without bit 37 bluetoothd keeps plain intervals.
      b = uint8_t(b & ~0x20u);
    } else if (f.watchBufSize && f.pos == 9 && self) {
      self->scoMtu = b;
    }

    if (f.hdr[0] == 0x04u && f.hdr[1] == 0x3eu && f.pos >= 3u) {
      if (f.pos == 3u && (b == 0x04u || b == 0x07u || b == 0x0cu)) {
        f.watchLeMeta = true;
        f.leMeta[0] = b;
      } else if (f.watchLeMeta && (f.pos - 3u) < sizeof(f.leMeta)) {
        f.leMeta[f.pos - 3u] = b;
      }
    } else if (f.watchLeFeat && f.pos >= 7u && f.pos < 15u) {
      f.leMeta[f.pos - 7u] = b;
    }

    ++f.pos;
    if (f.pos >= f.total) {
      if (f.watchLeFeat && self && f.total == 15u) {
        for (size_t i = 0; i < 8u; ++i) self->leFeatures[i] = f.leMeta[i];
        self->hasLeFeatures = true;
      } else if (f.watchLeMeta) {
        if (f.leMeta[0] == 0x04u && f.total == 15u) {
          f.stopAfterFrame = true;
          if (self) self->onLeRemoteFeatures(f.leMeta);
        } else if (f.leMeta[0] == 0x07u && f.total == 14u) {
          if (self) {
            const uint16_t handle = uint16_t(f.leMeta[1]) | (uint16_t(f.leMeta[2] & 0x0fu) << 8);
            self->markLeReadySeen(handle, 0x01u);
          }
        } else if (f.leMeta[0] == 0x0cu && f.total == 9u && f.leMeta[1] == 0x00u) {
          if (self) {
            const uint16_t handle = uint16_t(f.leMeta[2]) | (uint16_t(f.leMeta[3] & 0x0fu) << 8);
            self->markLeReadySeen(handle, 0x02u);
          }
        }
      }
      f.pos = 0;
      f.total = 0;
      f.patchCmdMask = false;
      f.watchBufSize = false;
      f.watchLeFeat = false;
      f.watchLeMeta = false;
    }
    return b;
  }

  static void buildExtScanEnable(uint8_t out[10], uint8_t enable, uint8_t filterDup)
  {
    out[0] = 0x01u;
    out[1] = 0x42u;
    out[2] = 0x20u;
    out[3] = 0x06u;
    out[4] = enable ? 0x01u : 0x00u;
    out[5] = enable ? (filterDup > 2u ? 1u : filterDup) : 0x00u;
    out[6] = 0x00u;
    out[7] = 0x00u;
    out[8] = 0x00u;
    out[9] = 0x00u;
  }

  bool hasExtAdvFeature() const
  {
    return hasLeFeatures && (leFeatures[1] & 0x10u) != 0u;
  }

  uint16_t expectedScanOpcode() const
  {
    if (scanTrans == ScanTrans::WaitParams || scanTrans == ScanTrans::WaitParamsOnly) return 0x2041u;
    if (scanTrans == ScanTrans::WaitExtConn) return 0x2043u;
    return 0x2042u;
  }

  void stageSynthTx(const uint8_t *cmd, size_t len)
  {
    for (size_t i = 0; i < len; ++i) synthTxBuf[i] = cmd[i];
    synthTxLen = len;
  }

  void completeScanReply(uint8_t ncmd, uint8_t status)
  {
    const bool srs = scanReplyOpcode == 0xfdd0u;
    const uint8_t ev[9] = {0x04u, 0x0eu, uint8_t(srs ? 0x06u : 0x04u), ncmd, uint8_t(scanReplyOpcode & 0xffu),
                           uint8_t(scanReplyOpcode >> 8), status, 0x04u, scanReplySub2};
    (void)enqueueRx(ev, srs ? 9u : 7u);
    scanTrans = ScanTrans::Idle;
  }

  void onScanTransComplete(uint8_t ncmd, uint8_t status)
  {
    if (scanTrans == ScanTrans::WaitDisable) {
      if (status != 0x00u) {
        // Still scanning with the old parameters; do not clear leScanActive or stage 0x2041.
        completeScanReply(ncmd, status);
        return;
      }
      leScanActive = false;
      scanTrans = ScanTrans::WaitParams;
      stageSynthTx(scanParamsCmd, sizeof(scanParamsCmd));
    } else if (scanTrans == ScanTrans::WaitParams) {
      if (status != 0x00u) {
        leScanActive = false;
        completeScanReply(ncmd, status);
      } else {
        uint8_t enCmd[10];
        buildExtScanEnable(enCmd, 1u, scanTargetFilterDup);
        scanTrans = ScanTrans::WaitFinalEnable;
        stageSynthTx(enCmd, sizeof(enCmd));
      }
    } else if (scanTrans == ScanTrans::WaitFinalEnable) {
      if (status == 0x00u) leScanActive = (scanTargetEnable != 0u);
      completeScanReply(ncmd, status);
    } else if (scanTrans == ScanTrans::WaitParamsOnly) {
      completeScanReply(ncmd, status);
    } else if (scanTrans == ScanTrans::WaitExtConn) {
      const uint8_t ev[7] = {0x04u, 0x0fu, 0x04u, status, ncmd,
                             uint8_t(scanReplyOpcode & 0xffu), uint8_t(scanReplyOpcode >> 8)};
      (void)enqueueRx(ev, sizeof(ev));
      scanTrans = ScanTrans::Idle;
    }
  }

  void sendFinalScanEnable(uint8_t enable, uint8_t filterDup)
  {
    buildExtScanEnable(txBuf, enable, filterDup);
    txHave = 10u;
    txNeed = 10u;
    txReady = true;
    scanTrans = ScanTrans::WaitFinalEnable;
  }

  // Translates standard Legacy LE Scan / Create Connection commands (0x200b/0x200c/0x200d)
  // into BT 5.0 Extended LE commands (0x2041/0x2042/0x2043) when the controller advertises
  // LE Extended Advertising support (0x2003 leFeatures[1] bit 4), preventing WCN7860 from
  // locking into Legacy LE mode and rejecting 0x2035..0x203c with 0x0c (Command Disallowed).
  void startLegacyScanParamsTranslation(const uint8_t *params)
  {
    // Copy before overwriting txBuf (params aliases txBuf + 4).
    const uint8_t scanType = params[0] ? 1u : 0u;
    uint16_t interval = uint16_t(params[1]) | (uint16_t(params[2]) << 8);
    uint16_t window = uint16_t(params[3]) | (uint16_t(params[4]) << 8);
    uint8_t oat = params[5];
    stripRandomOwnAddr(oat, hasRandomAddress);
    const uint8_t filterPolicy = uint8_t(params[6] & 0x03u);
    if (interval < 0x0004u) interval = 0x0010u;
    if (window < 0x0004u) window = 0x0010u;
    if (window > interval) window = interval;

    txBuf[0] = 0x01u;
    txBuf[1] = 0x41u;
    txBuf[2] = 0x20u;
    txBuf[3] = 0x08u;
    txBuf[4] = oat;
    txBuf[5] = filterPolicy;
    txBuf[6] = 0x01u;  // LE 1M PHY
    txBuf[7] = scanType;
    txBuf[8] = uint8_t(interval & 0xffu);
    txBuf[9] = uint8_t((interval >> 8) & 0xffu);
    txBuf[10] = uint8_t(window & 0xffu);
    txBuf[11] = uint8_t((window >> 8) & 0xffu);
    txHave = 12u;
    txNeed = 12u;
    txReady = true;
    scanReplyOpcode = 0x200bu;
    scanTrans = ScanTrans::WaitParamsOnly;
    ++scanTranslated;
  }

  void startLegacyScanEnableTranslation(const uint8_t *params)
  {
    const uint8_t enable = params[0] ? 1u : 0u;
    const uint8_t filterDup = params[1] > 1u ? 1u : params[1];
    scanReplyOpcode = 0x200cu;
    scanTargetEnable = enable;
    ++scanTranslated;
    sendFinalScanEnable(enable, filterDup);
  }

  void startLegacyCreateConnTranslation(const uint8_t *params)
  {
    uint8_t p[25];
    for (size_t i = 0; i < sizeof(p); ++i) p[i] = params[i];
    uint8_t oat = p[12];
    stripRandomOwnAddr(oat, hasRandomAddress);

    txBuf[0] = 0x01u;
    txBuf[1] = 0x43u;
    txBuf[2] = 0x20u;
    txBuf[3] = 26u;
    txBuf[4u + 0] = p[4];          // Initiator_Filter_Policy
    txBuf[4u + 1] = oat;           // Own_Address_Type
    txBuf[4u + 2] = p[5];          // Peer_Address_Type
    for (size_t i = 0; i < 6u; ++i) txBuf[4u + 3u + i] = p[6u + i];  // Peer_Address
    txBuf[4u + 9] = 0x01u;         // Initiating_PHYs = LE 1M
    txBuf[4u + 10] = p[0];         // Scan_Interval
    txBuf[4u + 11] = p[1];
    txBuf[4u + 12] = p[2];         // Scan_Window
    txBuf[4u + 13] = p[3];
    for (size_t i = 0; i < 12u; ++i) txBuf[4u + 14u + i] = p[13u + i];  // Conn_Int/Latency/Timeout/CE
    txHave = 30u;
    txNeed = 30u;
    txReady = true;
    scanReplyOpcode = 0x200du;
    scanTrans = ScanTrans::WaitExtConn;
    ++scanTranslated;
  }

  // _BCM_OlympicLESetScanEnable (0xfe29), which bluetoothd uses from the second power-on of one process on,
  // when it has read the chip: enable and its cores, 1 legacy or 2 extended, filter duplicates.
  void startBcmScanTranslation(const uint8_t *params)
  {
    scanReplyOpcode = 0xfe29u;
    scanTargetEnable = params[0] ? 1u : 0u;
    ++scanTranslated;
    ++vscCount;
    sendFinalScanEnable(scanTargetEnable, params[2]);
  }

  // Translates SRS _SRS_LESetScanEnable (0xfdd0 sub 0x04 0x01, plen=11) and
  // _SRS_LESetScanEnableWithParametersMultiCore (0xfdd0 sub 0x04 0x39, plen>=20)
  // into standard BT 5.0 Extended Scan commands (0x2041 + 0x2042).
  void startSrsScanTranslation(uint8_t sub2, uint8_t enable, uint8_t filterDup, uint8_t scanType,
                               uint8_t oat, uint8_t filterPolicy, uint16_t interval, uint16_t window)
  {
    enable = enable ? 1u : 0u;
    filterDup = filterDup > 2u ? 1u : filterDup;
    scanType = scanType ? 1u : 0u;
    stripRandomOwnAddr(oat, hasRandomAddress);
    filterPolicy = uint8_t(filterPolicy & 0x03u);
    // BT Core Spec Vol 4 Part E 7.8.64: minimum LE Extended Scan interval/window is 0x0004 (2.5 ms);
    // fall back to 0x0010 (10 ms) when the SRS VSC leaves either field below spec minimum.
    if (interval < 0x0004u) interval = 0x0010u;
    if (window < 0x0004u) window = 0x0010u;
    if (window > interval) window = interval;

    scanReplyOpcode = 0xfdd0u;
    scanReplySub2 = sub2;
    scanTargetEnable = enable;
    scanTargetFilterDup = filterDup;
    ++scanTranslated;
    ++vscCount;

    if (!enable) {
      sendFinalScanEnable(0u, 0u);
      return;
    }

    scanParamsCmd[0] = 0x01u;
    scanParamsCmd[1] = 0x41u;
    scanParamsCmd[2] = 0x20u;
    scanParamsCmd[3] = 0x08u;
    scanParamsCmd[4] = oat;
    scanParamsCmd[5] = filterPolicy;
    scanParamsCmd[6] = 0x01u;  // LE 1M PHY
    scanParamsCmd[7] = scanType;
    scanParamsCmd[8] = uint8_t(interval & 0xffu);
    scanParamsCmd[9] = uint8_t((interval >> 8) & 0xffu);
    scanParamsCmd[10] = uint8_t(window & 0xffu);
    scanParamsCmd[11] = uint8_t((window >> 8) & 0xffu);

    if (leScanActive) {
      buildExtScanEnable(txBuf, 0u, 0u);
      txHave = 10u;
      txNeed = 10u;
      txReady = true;
      scanTrans = ScanTrans::WaitDisable;
    } else {
      for (size_t i = 0; i < sizeof(scanParamsCmd); ++i) txBuf[i] = scanParamsCmd[i];
      txHave = sizeof(scanParamsCmd);
      txNeed = sizeof(scanParamsCmd);
      txReady = true;
      scanTrans = ScanTrans::WaitParams;
    }
  }

  bool tryStartSrsScanTranslation(const uint8_t *params, uint8_t plen)
  {
    if (plen == 11u && params[0] == 0x04u && params[1] == 0x01u) {
      const uint16_t interval = uint16_t(params[7]) | (uint16_t(params[8]) << 8);
      const uint16_t window = uint16_t(params[9]) | (uint16_t(params[10]) << 8);
      startSrsScanTranslation(0x01u, params[2], params[3], params[4], params[5], params[6], interval, window);
      return true;
    }
    if (plen >= 20u && params[0] == 0x04u && params[1] == 0x39u) {
      // MultiCore wire layout: [0..1]=04 39, [3]=dup_filter, [9]=core0_en, [13]=scan_priority,
      // [16]=own_addr_type, [17]=filter_policy, [18]=scanning_phys, [19]=0,
      // [20]=scan_type, [21..22]=interval, [23..24]=window, [25]=flags (when scanning_phys != 0).
      const bool core0On = (params[9] != 0u) && (params[18] != 0u) && (plen >= 26u);
      if (!core0On) {
        startSrsScanTranslation(0x39u, 0u, 0u, 0u, 0u, 0u, 0u, 0u);
      } else {
        const uint16_t interval = uint16_t(params[21]) | (uint16_t(params[22]) << 8);
        const uint16_t window = uint16_t(params[23]) | (uint16_t(params[24]) << 8);
        startSrsScanTranslation(0x39u, 1u, params[3], params[20], params[16], params[17], interval, window);
      }
      return true;
    }
    return false;
  }

  void completeBcmAdvReply(uint8_t ncmd, uint8_t status)
  {
    const uint8_t ev[7] = {0x04u, 0x0eu, 0x04u, ncmd, uint8_t(bcmAdvReplyOp & 0xffu),
                           uint8_t(bcmAdvReplyOp >> 8), status};
    (void)enqueueRx(ev, sizeof(ev));
    bcmAdvTrans = BcmAdvTrans::Idle;
    bcmAdvNeedRand = false;
  }

  void onBcmAdvTransComplete(uint8_t ncmd, uint8_t status)
  {
    const uint8_t h = bcmAdvHandle;
    // WCN7860 returns 0x0c (Command Disallowed) to Extended Advertising commands (0x2035..0x203c)
    // once any Legacy LE command was issued since HCI_Reset. Latch and return 0x00 so bluetoothd
    // does not enter a tight 0xfd4d -> 0x2039=0x0c retry storm (burning ~14% CPU and 240k+ IRQs).
    if (status == 0x0cu && bcmAdvExpectOp >= 0x2035u && bcmAdvExpectOp <= 0x203cu) {
      bcmAdvExtDisallowed = true;
      completeBcmAdvReply(ncmd, 0x00u);
      return;
    }
    if (bcmAdvTrans == BcmAdvTrans::WaitCmd) {
      if (bcmAdvExpectOp == 0x2036u) {
        if (status == 0x00u && h < kMaxAdvSets) {
          advSetCreatedMask |= uint16_t(1u << h);
          if (bcmAdvNeedRand) {
            const uint8_t *addr = bcmAdvAddr[h];
            uint8_t cmd[11] = {0x01u, 0x35u, 0x20u, 0x07u, h,
                               addr[0], addr[1], addr[2], addr[3], addr[4], addr[5]};
            bcmAdvTrans = BcmAdvTrans::WaitSetRand;
            bcmAdvExpectOp = 0x2035u;
            bcmAdvNeedRand = false;
            stageSynthTx(cmd, sizeof(cmd));
            return;
          }
        }
        completeBcmAdvReply(ncmd, status);
      } else if (bcmAdvExpectOp == 0x2035u) {
        if (status == 0x00u && h < kMaxAdvSets) {
          advSetRandomMask |= (uint64_t(1) << h);
          for (size_t i = 0; i < 6u; ++i) advSetRandAddr[h][i] = bcmAdvAddr[h][i];
          advSetRandCachedMask |= uint16_t(1u << h);
          advSetRandAppliedMask |= uint16_t(1u << h);
        }
        completeBcmAdvReply(ncmd, status);
      } else if (bcmAdvExpectOp == 0x203cu) {
        if (status == 0x00u && h < kMaxAdvSets) {
          advSetRandomMask &= ~(uint64_t(1) << h);
          advSetCreatedMask &= ~uint16_t(1u << h);
          advSetRandCachedMask &= ~uint16_t(1u << h);
          advSetRandAppliedMask &= ~uint16_t(1u << h);
        }
        completeBcmAdvReply(ncmd, status);
      } else {
        completeBcmAdvReply(ncmd, status);
      }
    } else if (bcmAdvTrans == BcmAdvTrans::WaitSetRand) {
      if (status == 0x00u && h < kMaxAdvSets) {
        advSetRandomMask |= (uint64_t(1) << h);
        for (size_t i = 0; i < 6u; ++i) advSetRandAddr[h][i] = bcmAdvAddr[h][i];
        advSetRandCachedMask |= uint16_t(1u << h);
        advSetRandAppliedMask |= uint16_t(1u << h);
      }
      completeBcmAdvReply(ncmd, status);
    }
  }

  // Translates Broadcom MultiAdv VSCs (0xfd48..0xfd4e) into standard BT 5.0 Extended Advertising
  // commands (0x2035..0x203c). Returns:
  //   0 = not a BCM MultiAdv VSC,
  //   1 = txBuf holds translated HCI command to forward to WCN7860,
  //   2 = handled locally with immediate Command Complete queued in rxBuf.
  int tryHandleBcmMultiAdv(uint16_t opcode, const uint8_t *params, uint8_t plen)
  {
    if (opcode < 0xfd48u || opcode > 0xfd4eu) return 0;

    auto replySimple = [&](uint8_t status) -> int {
      const uint8_t ev[7] = {0x04u, 0x0eu, 0x04u, 0x01u, uint8_t(opcode & 0xffu),
                             uint8_t(opcode >> 8), status};
      if (!enqueueRx(ev, sizeof(ev))) return 0;
      lastVscOp = opcode;
      lastVscSub1 = plen >= 1u ? params[0] : 0u;
      lastVscSub2 = plen >= 2u ? params[1] : 0u;
      lastVscPlen = plen;
      lastVscStatus = status;
      ++vscCount;
      ++bcmAdvTranslated;
      return 2;
    };

    if (opcode == 0xfd48u) {  // _BCM_CreateMultipleAdvInstance(addr_type[1], addr[6])
      if (plen != 7u) {
        const uint8_t ev[8] = {0x04u, 0x0eu, 0x05u, 0x01u, 0x48u, 0xfdu, 0x12u, 0xffu};
        if (!enqueueRx(ev, sizeof(ev))) return 0;
        ++vscCount;
        ++bcmAdvTranslated;
        return 2;
      }
      int freeIdx = -1;
      for (size_t i = 0; i < kMaxAdvSets; ++i) {
        if ((bcmAdvAllocatedMask & uint16_t(1u << i)) == 0u) {
          freeIdx = int(i);
          break;
        }
      }
      if (freeIdx < 0) {
        const uint8_t ev[8] = {0x04u, 0x0eu, 0x05u, 0x01u, 0x48u, 0xfdu, 0x07u, 0xffu};
        if (!enqueueRx(ev, sizeof(ev))) return 0;
        lastVscOp = opcode;
        lastVscStatus = 0x07u;
        ++vscCount;
        ++bcmAdvTranslated;
        return 2;
      }
      const uint8_t h = uint8_t(freeIdx);
      const uint8_t ev[8] = {0x04u, 0x0eu, 0x05u, 0x01u, 0x48u, 0xfdu, 0x00u, h};
      if (!enqueueRx(ev, sizeof(ev))) return 0;
      bcmAdvAllocatedMask |= uint16_t(1u << h);
      bcmAdvAddrType[h] = params[0] ? 0x01u : 0x00u;
      for (size_t i = 0; i < 6u; ++i) bcmAdvAddr[h][i] = params[1u + i];
      if (bcmAdvAddrType[h] == 0x01u) {
        advSetRandomMask |= (uint64_t(1) << h);
        for (size_t i = 0; i < 6u; ++i) advSetRandAddr[h][i] = params[1u + i];
        advSetRandCachedMask |= uint16_t(1u << h);
        advSetRandAppliedMask &= ~uint16_t(1u << h);
      }
      lastVscOp = opcode;
      lastVscSub1 = params[0];
      lastVscSub2 = h;
      lastVscPlen = plen;
      lastVscStatus = 0x00u;
      ++vscCount;
      ++bcmAdvTranslated;
      return 2;
    }

    if (opcode == 0xfd49u) {  // _BCM_RemoveMultipleAdvInstance(inst[1])
      if (plen != 1u) return replySimple(0x12u);
      const uint8_t h = params[0];
      if (h >= kMaxAdvSets) return replySimple(0x42u);
      bcmAdvAllocatedMask &= ~uint16_t(1u << h);
      bcmAdvAddrType[h] = 0;
      if (bcmAdvExtDisallowed || (advSetCreatedMask & uint16_t(1u << h)) == 0u) {
        advSetRandomMask &= ~(uint64_t(1) << h);
        advSetCreatedMask &= ~uint16_t(1u << h);
        advSetRandCachedMask &= ~uint16_t(1u << h);
        advSetRandAppliedMask &= ~uint16_t(1u << h);
        return replySimple(0x00u);
      }
      txBuf[0] = 0x01u;
      txBuf[1] = 0x3cu;
      txBuf[2] = 0x20u;
      txBuf[3] = 0x01u;
      txBuf[4] = h;
      txHave = 5u;
      txNeed = 5u;
      txReady = true;
      bcmAdvReplyOp = opcode;
      bcmAdvExpectOp = 0x203cu;
      bcmAdvHandle = h;
      bcmAdvNeedRand = false;
      bcmAdvTrans = BcmAdvTrans::WaitCmd;
      ++vscCount;
      ++bcmAdvTranslated;
      return 1;
    }

    if (opcode == 0xfd4au) {  // _BCM_SetMultipleAdvInstanceParams(inst[1], min[2], max[2], type[1], ch[1], fp[1], ...)
      if (plen < 8u) return replySimple(0x12u);
      const uint8_t h = params[0];
      if (h >= kMaxAdvSets) return replySimple(0x42u);
      if (bcmAdvExtDisallowed) return replySimple(0x00u);
      // Copy all parameter bytes before overwriting txBuf (params aliases txBuf + 4).
      uint16_t minInt = uint16_t(params[1]) | (uint16_t(params[2]) << 8);
      uint16_t maxInt = uint16_t(params[3]) | (uint16_t(params[4]) << 8);
      if (minInt < 0x0020u) minInt = 0x0020u;
      if (maxInt < minInt) maxInt = minInt;
      const uint8_t minLo = uint8_t(minInt & 0xffu);
      const uint8_t minHi = uint8_t(minInt >> 8);
      const uint8_t maxLo = uint8_t(maxInt & 0xffu);
      const uint8_t maxHi = uint8_t(maxInt >> 8);
      const uint8_t advType = params[5];
      const uint8_t chRaw = params[6];
      const uint8_t filterPolicy = uint8_t(params[7] & 0x03u);
      uint16_t props = 0x0010u;  // ADV_NONCONN_IND (Legacy)
      switch (advType) {
      case 0u: props = 0x0013u; break;  // ADV_IND (Connectable | Scannable | Legacy)
      case 1u: props = 0x001du; break;  // ADV_DIRECT_IND high duty
      case 2u: props = 0x0012u; break;  // ADV_SCAN_IND (Scannable | Legacy)
      case 3u: props = 0x0010u; break;  // ADV_NONCONN_IND (Legacy)
      case 4u: props = 0x0015u; break;  // ADV_DIRECT_IND low duty
      default: props = 0x0010u; break;
      }
      const bool useRand = (bcmAdvAddrType[h] == 0x01u);
      const uint8_t chMap = chRaw ? uint8_t(chRaw & 0x07u) : 0x07u;
      txBuf[0] = 0x01u;
      txBuf[1] = 0x36u;
      txBuf[2] = 0x20u;
      txBuf[3] = 25u;
      for (size_t i = 0; i < 25u; ++i) txBuf[4u + i] = 0x00u;
      txBuf[4u + 0] = h;
      txBuf[4u + 1] = uint8_t(props & 0xffu);
      txBuf[4u + 2] = uint8_t(props >> 8);
      txBuf[4u + 3] = minLo;
      txBuf[4u + 4] = minHi;
      txBuf[4u + 5] = 0x00u;
      txBuf[4u + 6] = maxLo;
      txBuf[4u + 7] = maxHi;
      txBuf[4u + 8] = 0x00u;
      txBuf[4u + 9] = chMap;
      txBuf[4u + 10] = useRand ? 0x01u : 0x00u;  // Own_Address_Type
      txBuf[4u + 18] = filterPolicy;
      txBuf[4u + 19] = 0x7fu;  // Tx_Power: no preference
      txBuf[4u + 20] = 0x01u;  // Primary_Advertising_PHY = LE 1M
      txBuf[4u + 22] = 0x01u;  // Secondary_Advertising_PHY = LE 1M
      txBuf[4u + 23] = uint8_t(h & 0x0fu);  // Advertising_SID
      txHave = 29u;
      txNeed = 29u;
      txReady = true;
      bcmAdvReplyOp = opcode;
      bcmAdvExpectOp = 0x2036u;
      bcmAdvHandle = h;
      bcmAdvNeedRand = useRand;
      bcmAdvTrans = BcmAdvTrans::WaitCmd;
      ++vscCount;
      ++bcmAdvTranslated;
      return 1;
    }

    if (opcode == 0xfd4bu || opcode == 0xfd4cu) {  // SetData / SetScanRspData (inst[1], len[1], data[31])
      if (plen < 2u || plen > 33u) return replySimple(0x12u);
      const uint8_t h = params[0];
      if (h >= kMaxAdvSets) return replySimple(0x42u);
      if (bcmAdvExtDisallowed) return replySimple(0x00u);
      uint8_t dlen = params[1];
      if (dlen > 31u) dlen = 31u;
      if (size_t(dlen) > size_t(plen - 2u)) dlen = uint8_t(plen - 2u);
      // Copy payload out before writing txBuf (params aliases txBuf + 4).
      uint8_t data[31] = {};
      for (size_t i = 0; i < dlen; ++i) data[i] = params[2u + i];
      const uint16_t stdOp = (opcode == 0xfd4bu) ? 0x2037u : 0x2038u;
      txBuf[0] = 0x01u;
      txBuf[1] = uint8_t(stdOp & 0xffu);
      txBuf[2] = uint8_t(stdOp >> 8);
      txBuf[3] = uint8_t(4u + dlen);
      txBuf[4] = h;
      txBuf[5] = 0x03u;  // Operation: Complete extended advertising / scan response data
      txBuf[6] = 0x01u;  // Fragment_Preference: Controller should not fragment
      txBuf[7] = dlen;
      for (size_t i = 0; i < dlen; ++i) txBuf[8u + i] = data[i];
      txHave = 8u + size_t(dlen);
      txNeed = txHave;
      txReady = true;
      bcmAdvReplyOp = opcode;
      bcmAdvExpectOp = stdOp;
      bcmAdvHandle = h;
      bcmAdvNeedRand = false;
      bcmAdvTrans = BcmAdvTrans::WaitCmd;
      ++vscCount;
      ++bcmAdvTranslated;
      return 1;
    }

    if (opcode == 0xfd4du) {  // _BCM_SetMultipleAdvInstanceEnable(inst[1], en[1], [dur_ms[4], restart[1]])
      if (plen < 2u) return replySimple(0x12u);
      const uint8_t h = params[0];
      if (h >= kMaxAdvSets) return replySimple(0x42u);
      if (bcmAdvExtDisallowed) return replySimple(0x00u);
      const uint8_t en = params[1] ? 0x01u : 0x00u;
      const uint32_t durMs = (plen >= 6u)
                                 ? (uint32_t(params[2]) | (uint32_t(params[3]) << 8) |
                                    (uint32_t(params[4]) << 16) | (uint32_t(params[5]) << 24))
                                 : 0u;
      uint32_t dur10 = durMs ? ((durMs + 9u) / 10u) : 0u;
      if (dur10 > 0xffffu) dur10 = 0xffffu;
      txBuf[0] = 0x01u;
      txBuf[1] = 0x39u;
      txBuf[2] = 0x20u;
      txBuf[3] = 0x06u;
      txBuf[4] = en;
      txBuf[5] = 0x01u;  // Number_of_Sets = 1
      txBuf[6] = h;
      txBuf[7] = uint8_t(dur10 & 0xffu);
      txBuf[8] = uint8_t((dur10 >> 8) & 0xffu);
      txBuf[9] = 0x00u;  // Max_Extended_Advertising_Events = 0 (unlimited)
      txHave = 10u;
      txNeed = 10u;
      txReady = true;
      bcmAdvReplyOp = opcode;
      bcmAdvExpectOp = 0x2039u;
      bcmAdvHandle = h;
      bcmAdvNeedRand = false;
      bcmAdvTrans = BcmAdvTrans::WaitCmd;
      ++vscCount;
      ++bcmAdvTranslated;
      return 1;
    }

    // 0xfd4e: _BCM_UpdateMultipleAdvInstanceAddress(inst[1], addr_type[1], addr[6])
    if (plen != 8u) return replySimple(0x12u);
    const uint8_t h = params[0];
    if (h >= kMaxAdvSets) return replySimple(0x42u);
    bcmAdvAddrType[h] = params[1] ? 0x01u : 0x00u;
    for (size_t i = 0; i < 6u; ++i) bcmAdvAddr[h][i] = params[2u + i];
    if (bcmAdvAddrType[h] == 0x00u || (advSetCreatedMask & uint16_t(1u << h)) == 0u) {
      if (bcmAdvAddrType[h] == 0x01u) {
        advSetRandomMask |= (uint64_t(1) << h);
        for (size_t i = 0; i < 6u; ++i) advSetRandAddr[h][i] = params[2u + i];
        advSetRandCachedMask |= uint16_t(1u << h);
        advSetRandAppliedMask &= ~uint16_t(1u << h);
      } else {
        advSetRandomMask &= ~(uint64_t(1) << h);
        advSetRandCachedMask &= ~uint16_t(1u << h);
        advSetRandAppliedMask &= ~uint16_t(1u << h);
      }
      return replySimple(0x00u);
    }
    txBuf[0] = 0x01u;
    txBuf[1] = 0x35u;
    txBuf[2] = 0x20u;
    txBuf[3] = 0x07u;
    txBuf[4] = h;
    for (size_t i = 0; i < 6u; ++i) txBuf[5u + i] = params[2u + i];
    txHave = 11u;
    txNeed = 11u;
    txReady = true;
    bcmAdvReplyOp = opcode;
    bcmAdvExpectOp = 0x2035u;
    bcmAdvHandle = h;
    bcmAdvNeedRand = false;
    bcmAdvTrans = BcmAdvTrans::WaitCmd;
    ++vscCount;
    ++bcmAdvTranslated;
    return 1;
  }

  template <class Deliver>
  bool flushBcmAdvHeld(Deliver &&deliver)
  {
    while (bcmAdvFlushPos < bcmAdvFlushLen) {
      uint8_t tmp[8];
      const size_t rem = bcmAdvFlushLen - bcmAdvFlushPos;
      RxFramer trial = rxFramer;
      trial.stopAfterFrame = false;
      for (size_t i = 0; i < rem; ++i) tmp[i] = filterRxByte(trial, bcmAdvFlush[bcmAdvFlushPos + i]);
      const size_t took = deliver(tmp, rem);
      for (size_t i = 0; i < took; ++i)
        (void)filterRxByte(rxFramer, bcmAdvFlush[bcmAdvFlushPos + i], this);
      bcmAdvFlushPos += took;
      if (took < rem) return false;
    }
    bcmAdvFlushPos = 0;
    bcmAdvFlushLen = 0;
    return true;
  }

  template <class Deliver>
  bool flushScanHeld(Deliver &&deliver)
  {
    while (scanFlushPos < scanFlushLen) {
      uint8_t tmp[7];
      const size_t rem = scanFlushLen - scanFlushPos;
      RxFramer trial = rxFramer;
      trial.stopAfterFrame = false;
      for (size_t i = 0; i < rem; ++i) tmp[i] = filterRxByte(trial, scanFlush[scanFlushPos + i]);
      const size_t took = deliver(tmp, rem);
      for (size_t i = 0; i < took; ++i)
        (void)filterRxByte(rxFramer, scanFlush[scanFlushPos + i], this);
      scanFlushPos += took;
      if (took < rem) return false;
    }
    scanFlushPos = 0;
    scanFlushLen = 0;
    return true;
  }

  template <class Deliver>
  bool flushAdvRandHeld(Deliver &&deliver)
  {
    while (advRandFlushPos < advRandFlushLen) {
      uint8_t tmp[8];
      const size_t rem = advRandFlushLen - advRandFlushPos;
      RxFramer trial = rxFramer;
      trial.stopAfterFrame = false;
      for (size_t i = 0; i < rem; ++i) tmp[i] = filterRxByte(trial, advRandFlush[advRandFlushPos + i]);
      const size_t took = deliver(tmp, rem);
      for (size_t i = 0; i < took; ++i)
        (void)filterRxByte(rxFramer, advRandFlush[advRandFlushPos + i], this);
      advRandFlushPos += took;
      if (took < rem) return false;
    }
    advRandFlushPos = 0;
    advRandFlushLen = 0;
    return true;
  }

  template <class Deliver>
  bool flushLeConnHeld(Deliver &&deliver)
  {
    while (leConnFlushPos < leConnFlushLen) {
      uint8_t tmp[14];
      const size_t rem = leConnFlushLen - leConnFlushPos;
      RxFramer trial = rxFramer;
      trial.stopAfterFrame = false;
      for (size_t i = 0; i < rem; ++i) tmp[i] = filterRxByte(trial, leConnFlush[leConnFlushPos + i]);
      const size_t took = deliver(tmp, rem);
      for (size_t i = 0; i < took; ++i)
        (void)filterRxByte(rxFramer, leConnFlush[leConnFlushPos + i], this);
      leConnFlushPos += took;
      if (took < rem) return false;
    }
    leConnFlushPos = 0;
    leConnFlushLen = 0;
    return true;
  }

  template <class Deliver>
  bool drainHeldRx(Deliver &&deliver)
  {
    if (scanFlushPos < scanFlushLen && !flushScanHeld(deliver)) return false;
    if (advRandFlushPos < advRandFlushLen && !flushAdvRandHeld(deliver)) return false;
    if (bcmAdvFlushPos < bcmAdvFlushLen && !flushBcmAdvHeld(deliver)) return false;
    if (leConnFlushPos < leConnFlushLen && !flushLeConnHeld(deliver)) return false;
    return true;
  }

  template <class Deliver>
  size_t forwardRealRx(const uint8_t *p, size_t n, Deliver &&deliver)
  {
    if (!drainHeldRx(deliver)) return 0;
    size_t totalAccepted = 0;
    while (totalAccepted < n) {
      if (!drainHeldRx(deliver)) break;
      if (rxLen != 0 && rxFramer.pos == 0 && scanHoldLen == 0 && advRandHoldLen == 0 &&
          bcmAdvHoldLen == 0 && leConnHoldLen == 0)
        break;

      if (advRandTrans != AdvRandTrans::Idle && rxFramer.pos == 0 &&
          (advRandHoldLen > 0 || p[totalAccepted] == 0x04u)) {
        const uint8_t b = p[totalAccepted++];
        advRandHold[advRandHoldLen++] = b;
        const bool isWaitParams = (advRandTrans == AdvRandTrans::WaitParams);
        const uint16_t expectOp = isWaitParams ? advRandOp : 0x2035u;
        const bool isCmdStatus = (advRandHoldLen >= 2u && advRandHold[1] == 0x0fu);
        bool mismatch = false;
        if (advRandHoldLen == 2u && advRandHold[1] != 0x0eu && advRandHold[1] != 0x0fu) {
          mismatch = true;
        } else if (advRandHoldLen == 3u) {
          // 0x2036/0x207f return 5-byte CC (status + tx_power) on supported commands, or a 4-byte
          // error CC / Command Status (0x0f, plen=4) on unsupported/rejected commands.
          const bool plenOk = isCmdStatus
                                  ? (advRandHold[2] == 0x04u)
                                  : (isWaitParams ? (advRandHold[2] == 0x04u || advRandHold[2] == 0x05u)
                                                  : (advRandHold[2] == 0x04u));
          if (!plenOk) mismatch = true;
        } else if (!isCmdStatus && advRandHoldLen == 6u) {
          const uint16_t ccOp = uint16_t(advRandHold[4]) | (uint16_t(advRandHold[5]) << 8);
          if (ccOp != expectOp) mismatch = true;
        } else if (isCmdStatus && advRandHoldLen == 7u) {
          const uint16_t csOp = uint16_t(advRandHold[5]) | (uint16_t(advRandHold[6]) << 8);
          if (csOp != expectOp) mismatch = true;
        }
        const size_t expectLen = (advRandHoldLen >= 3u) ? (3u + size_t(advRandHold[2])) : 8u;
        if (mismatch) {
          for (size_t i = 0; i < advRandHoldLen; ++i) advRandFlush[i] = advRandHold[i];
          advRandFlushPos = 0;
          advRandFlushLen = advRandHoldLen;
          advRandHoldLen = 0;
          if (!flushAdvRandHeld(deliver)) break;
        } else if (advRandHoldLen >= 7u && advRandHoldLen == expectLen) {
          if (isCmdStatus) {
            if (isWaitParams) {
              // Firmware rejected 0x2036/0x207f via Command Status: forward verbatim and clear transaction.
              for (size_t i = 0; i < advRandHoldLen; ++i) advRandFlush[i] = advRandHold[i];
              advRandFlushPos = 0;
              advRandFlushLen = advRandHoldLen;
              advRandHoldLen = 0;
              advRandTrans = AdvRandTrans::Idle;
              if (!flushAdvRandHeld(deliver)) break;
            } else {
              // Firmware answered synthetic 0x2035 with Command Status: propagate non-zero status into held 0x2036 CC.
              const uint8_t status = advRandHold[3];
              const uint8_t ncmd = advRandHold[4];
              advRandReply[3] = ncmd;
              advRandReply[6] = status ? status : 0x01u;
              for (size_t i = 0; i < 8u; ++i) advRandFlush[i] = advRandReply[i];
              advRandFlushPos = 0;
              advRandFlushLen = 8u;
              advRandHoldLen = 0;
              advRandTrans = AdvRandTrans::Idle;
              if (!flushAdvRandHeld(deliver)) break;
            }
          } else if (isWaitParams) {
            const uint8_t status = advRandHold[6];
            if (expectLen == 8u && status == 0x00u && advRandHandle < kMaxAdvSets) {
              advSetCreatedMask |= uint16_t(1u << advRandHandle);
              if (advRandNeedReplay && ((advSetRandCachedMask & uint16_t(1u << advRandHandle)) != 0u)) {
                for (size_t i = 0; i < 8u; ++i) advRandReply[i] = advRandHold[i];
                const uint8_t *addr = advSetRandAddr[advRandHandle];
                uint8_t cmd[11] = {0x01u, 0x35u, 0x20u, 0x07u, advRandHandle,
                                   addr[0], addr[1], addr[2], addr[3], addr[4], addr[5]};
                advRandHoldLen = 0;
                advRandTrans = AdvRandTrans::WaitSetRand;
                ++advRandReplayed;
                stageSynthTx(cmd, sizeof(cmd));
                continue;
              }
            }
            for (size_t i = 0; i < advRandHoldLen; ++i) advRandFlush[i] = advRandHold[i];
            advRandFlushPos = 0;
            advRandFlushLen = advRandHoldLen;
            advRandHoldLen = 0;
            advRandTrans = AdvRandTrans::Idle;
            if (!flushAdvRandHeld(deliver)) break;
          } else {
            const uint8_t ncmd = advRandHold[3];
            const uint8_t status = advRandHold[6];
            if (status == 0x00u && advRandHandle < kMaxAdvSets) {
              advSetRandAppliedMask |= uint16_t(1u << advRandHandle);
            } else if (status != 0x00u) {
              advRandReply[6] = status;
            }
            advRandReply[3] = ncmd;
            for (size_t i = 0; i < 8u; ++i) advRandFlush[i] = advRandReply[i];
            advRandFlushPos = 0;
            advRandFlushLen = 8u;
            advRandHoldLen = 0;
            advRandTrans = AdvRandTrans::Idle;
            if (!flushAdvRandHeld(deliver)) break;
          }
        }
        continue;
      }

      if (scanTrans != ScanTrans::Idle && rxFramer.pos == 0 &&
          (scanHoldLen > 0 || p[totalAccepted] == 0x04u)) {
        const uint8_t b = p[totalAccepted++];
        scanHold[scanHoldLen++] = b;
        const bool isCmdStatus = (scanHoldLen >= 2u && scanHold[1] == 0x0fu);
        bool mismatch = false;
        if (scanHoldLen == 2u && scanHold[1] != 0x0eu && scanHold[1] != 0x0fu) {
          mismatch = true;
        } else if (scanHoldLen == 3u && scanHold[2] != 0x04u) {
          mismatch = true;
        } else if (!isCmdStatus && scanHoldLen == 6u) {
          const uint16_t ccOp = uint16_t(scanHold[4]) | (uint16_t(scanHold[5]) << 8);
          if (ccOp != expectedScanOpcode()) mismatch = true;
        } else if (isCmdStatus && scanHoldLen == 7u) {
          const uint16_t csOp = uint16_t(scanHold[5]) | (uint16_t(scanHold[6]) << 8);
          if (csOp != expectedScanOpcode()) mismatch = true;
        }
        if (mismatch) {
          for (size_t i = 0; i < scanHoldLen; ++i) scanFlush[i] = scanHold[i];
          scanFlushPos = 0;
          scanFlushLen = scanHoldLen;
          scanHoldLen = 0;
          if (!flushScanHeld(deliver)) break;
        } else if (scanHoldLen == 7u) {
          const uint8_t ncmd = isCmdStatus ? scanHold[4] : scanHold[3];
          const uint8_t status =
              isCmdStatus ? (scanTrans == ScanTrans::WaitExtConn ? scanHold[3] : (scanHold[3] ? scanHold[3] : 0x01u))
                          : scanHold[6];
          scanHoldLen = 0;
          onScanTransComplete(ncmd, status);
        }
        continue;
      }

      if (bcmAdvTrans != BcmAdvTrans::Idle && rxFramer.pos == 0 &&
          (bcmAdvHoldLen > 0 || p[totalAccepted] == 0x04u)) {
        const uint8_t b = p[totalAccepted++];
        bcmAdvHold[bcmAdvHoldLen++] = b;
        const bool isCmdStatus = (bcmAdvHoldLen >= 2u && bcmAdvHold[1] == 0x0fu);
        const bool allow5 = (!isCmdStatus && bcmAdvExpectOp == 0x2036u);
        bool mismatch = false;
        if (bcmAdvHoldLen == 2u && bcmAdvHold[1] != 0x0eu && bcmAdvHold[1] != 0x0fu) {
          mismatch = true;
        } else if (bcmAdvHoldLen == 3u) {
          const bool plenOk = isCmdStatus
                                  ? (bcmAdvHold[2] == 0x04u)
                                  : (allow5 ? (bcmAdvHold[2] == 0x04u || bcmAdvHold[2] == 0x05u)
                                            : (bcmAdvHold[2] == 0x04u));
          if (!plenOk) mismatch = true;
        } else if (!isCmdStatus && bcmAdvHoldLen == 6u) {
          const uint16_t ccOp = uint16_t(bcmAdvHold[4]) | (uint16_t(bcmAdvHold[5]) << 8);
          if (ccOp != bcmAdvExpectOp) mismatch = true;
        } else if (isCmdStatus && bcmAdvHoldLen == 7u) {
          const uint16_t csOp = uint16_t(bcmAdvHold[5]) | (uint16_t(bcmAdvHold[6]) << 8);
          if (csOp != bcmAdvExpectOp) mismatch = true;
        }
        const size_t expectLen = (bcmAdvHoldLen >= 3u) ? (3u + size_t(bcmAdvHold[2])) : 8u;
        if (mismatch) {
          for (size_t i = 0; i < bcmAdvHoldLen; ++i) bcmAdvFlush[i] = bcmAdvHold[i];
          bcmAdvFlushPos = 0;
          bcmAdvFlushLen = bcmAdvHoldLen;
          bcmAdvHoldLen = 0;
          if (!flushBcmAdvHeld(deliver)) break;
        } else if (bcmAdvHoldLen >= 7u && bcmAdvHoldLen == expectLen) {
          const uint8_t ncmd = isCmdStatus ? bcmAdvHold[4] : bcmAdvHold[3];
          const uint8_t status = isCmdStatus ? (bcmAdvHold[3] ? bcmAdvHold[3] : 0x01u) : bcmAdvHold[6];
          bcmAdvHoldLen = 0;
          onBcmAdvTransComplete(ncmd, status);
        }
        continue;
      }

      if (leConnParamMinInterval != 0u && rxFramer.pos == 0 &&
          (leConnHoldLen > 0 || p[totalAccepted] == 0x04u)) {
        const uint8_t b = p[totalAccepted++];
        leConnHold[leConnHoldLen++] = b;
        bool mismatch = false;
        if (leConnHoldLen == 2u && leConnHold[1] != 0x3eu) {
          mismatch = true;
        } else if (leConnHoldLen == 3u && leConnHold[2] != 0x0bu) {
          mismatch = true;
        } else if (leConnHoldLen == 4u && leConnHold[3] != 0x06u) {
          mismatch = true;
        }
        if (mismatch) {
          for (size_t i = 0; i < leConnHoldLen; ++i) leConnFlush[i] = leConnHold[i];
          leConnFlushPos = 0;
          leConnFlushLen = leConnHoldLen;
          leConnHoldLen = 0;
          if (!flushLeConnHeld(deliver)) break;
        } else if (leConnHoldLen == 14u) {
          if (clampLeRemoteConnParamReq(leConnHold + 1, 13u, leConnParamMinInterval)) ++leConnParamClamps;
          for (size_t i = 0; i < 14u; ++i) leConnFlush[i] = leConnHold[i];
          leConnFlushPos = 0;
          leConnFlushLen = 14u;
          leConnHoldLen = 0;
          if (!flushLeConnHeld(deliver)) break;
        }
        continue;
      }

      uint8_t tmp[256];
      const size_t rem = n - totalAccepted;
      const size_t limit = rem < sizeof(tmp) ? rem : sizeof(tmp);
      size_t chunk = limit;
      RxFramer trial = rxFramer;
      trial.stopAfterFrame = false;
      for (size_t i = 0; i < limit; ++i) {
        tmp[i] = filterRxByte(trial, p[totalAccepted + i]);
        if (trial.stopAfterFrame || (rxLen != 0 && trial.pos == 0) ||
            (scanTrans != ScanTrans::Idle && trial.pos == 0) ||
            (advRandTrans != AdvRandTrans::Idle && trial.pos == 0) ||
            (bcmAdvTrans != BcmAdvTrans::Idle && trial.pos == 0) ||
            (leConnParamMinInterval != 0u && trial.pos == 0)) {
          chunk = i + 1u;
          break;
        }
      }
      const size_t took = deliver(tmp, chunk);
      for (size_t i = 0; i < took; ++i)
        (void)filterRxByte(rxFramer, p[totalAccepted + i], this);
      totalAccepted += took;
      if (took < chunk) break;
    }
    return totalAccepted;
  }

  bool enqueueRx(const uint8_t *data, size_t len)
  {
    if (len > kRxBufBytes - rxLen) return false;
    for (size_t i = 0; i < len; ++i)
      rxBuf[(rxHead + rxLen + i) % kRxBufBytes] = data[i];
    rxLen += len;
    return true;
  }

  template <class Deliver>
  size_t drainRx(Deliver &&deliver)
  {
    size_t drained = 0;
    while (rxLen) {
      const size_t contig = kRxBufBytes - rxHead;
      const size_t chunk = rxLen < contig ? rxLen : contig;
      const size_t took = deliver(rxBuf + rxHead, chunk);
      if (!took) break;
      rxHead = (rxHead + took) % kRxBufBytes;
      rxLen -= took;
      drained += took;
    }
    return drained;
  }

  // Unknown HCI Command, then the command's first two parameters: _SRS_SubOpcodeChecker and
  // _BCM_ByteStreamEventParser drop a reply without them, and the command then waits 15 s for its timeout.
  static void unknownVsc(const uint8_t *params, uint8_t plen, uint8_t *ev, size_t &evLen)
  {
    ev[2] = 6u;
    ev[6] = 0x01u;
    ev[7] = plen > 0u ? params[0] : 0u;
    ev[8] = plen > 1u ? params[1] : 0u;
    evLen = 9u;
  }

  bool handleVsc(uint16_t opcode, const uint8_t *params, uint8_t plen)
  {
    uint8_t ev[16] = {};
    size_t evLen = 0;
    ev[0] = 0x04u;
    ev[1] = 0x0eu;
    ev[3] = 0x01u;
    ev[4] = uint8_t(opcode & 0xffu);
    ev[5] = uint8_t((opcode >> 8) & 0xffu);
    ev[6] = 0x00u;

    switch (opcode) {
    case 0x0c5au:
      ev[2] = 5u;
      ev[7] = 0x00u;  // Erroneous Data Reporting disabled on WCN7860
      evLen = 8u;
      break;
    case 0x0c5bu:
    case 0xfc01u:
    case 0xfc1au:  // SRS Write_BD_ADDR (_SRS_WriteBDAddr, 6 B)
      ev[2] = 4u;
      evLen = 7u;
      break;
    case 0xfc1cu:  // Broadcom Write_SCO_PCM_INT_Param (Linux drivers/bluetooth/btbcm.c, 5 B)
    case 0xfc1eu:  // Broadcom Write_PCM_Data_Format_Param (CYW43xx / Android libbt-vendor, 5 B)
      ev[2] = 4u;
      if (plen != 5u) ev[6] = 0x12u;  // Invalid HCI Command Parameters
      evLen = 7u;
      break;
    case 0xfc7eu:  // Broadcom Enable_WBS (CYW43xx / Android libbt-vendor, 1..3 B)
      ev[2] = 4u;
      if (plen < 1u || plen > 3u) ev[6] = 0x12u;
      evLen = 7u;
      break;
    case 0xfc79u:
      ev[2] = 10u;
      ev[7] = kBcm4388C2ChipId;
      ev[8] = 0x01u;
      ev[9] = 0x00u;
      ev[10] = 0x01u;
      ev[11] = 0x01u;
      ev[12] = 0x00u;
      evLen = 13u;
      break;
    case 0xfc5au:
      ev[2] = 12u;
      ev[7] = kBcm4388C2ChipId;
      ev[8] = 0x01u;
      evLen = 15u;
      break;
    case 0xfce2u:  // Broadcom subopcode VSC (0x2a host-wake report, 0x42 config, etc.)
    case 0xfe6eu:  // Broadcom BD_VSC_SCO_BUFFER_SIZE_CONTROL (subopcode in params[0])
      // macOS 27.3 bluetoothd validates subopcode echo (ev[7] = params[0]) and payload size >= 1
      // on these Broadcom VSCs; returning 7-byte 0x01 triggers "Invalid data size 0 (status=65535)"
      // on 0xfce2(0x42) and stalls bluetoothd's HCI command queue until the 15 s watchdog kills it.
      ev[2] = 0x0du;
      ev[6] = 0x00u;
      ev[7] = plen >= 1u ? params[0] : 0x00u;
      evLen = 16u;
      break;
    case 0xfce9u:  // Broadcom BD_VSC_LE_META_REMV_MULTIPLE_DUPLICATE_ENTRIE_ADV_MATCHING_RULE / adv filter VSC
      if (vscFce9Ack) {
        // Return Command Complete status 0x00 while echoing the sub-opcode bytes expected by
        // _SRS_SubOpcodeChecker / _BCM_ByteStreamEventParser (eliminates 486x Stack.VSC status 701).
        ev[2] = 6u;
        ev[6] = 0x00u;
        ev[7] = plen > 0u ? params[0] : 0u;
        ev[8] = plen > 1u ? params[1] : 0u;
        evLen = 9u;
      } else {
        unknownVsc(params, plen, ev, evLen);
      }
      break;
    case 0xfdd0u:  // SRS multiplexed VSC: _SRS_SubOpcodeChecker requires echoing [sub1, sub2] after status.
      if (plen >= 2u && params[0] == 0x01u && params[1] == 0x17u) {
        // _SRS_ReadVerboseConfigVersionInfo: ev[9] = kBcm4388C2ChipId (0xb8) satisfies the
        // Broadcom callback (w1 -> chipset 0x18 BCM_4388C2 when customization falls back on UART)
        // while w3 = 0x79b8 satisfies the SRS callback (keeps SRS_7932 0x1389).
        ev[2] = 9u;
        ev[7] = 0x01u;
        ev[8] = 0x17u;
        ev[9] = kBcm4388C2ChipId;
        ev[10] = 0x79u;
        ev[11] = 0x01u;
        evLen = 12u;
      } else {
        unknownVsc(params, plen, ev, evLen);
      }
      break;
    default:
      unknownVsc(params, plen, ev, evLen);
      break;
    }
    if (!enqueueRx(ev, evLen)) return false;
    if (opcode == 0xfce9u && ev[6] == 0x00u) ++vscFce9Acked;
    lastVscOp = opcode;
    lastVscSub1 = plen >= 1u ? params[0] : 0u;
    lastVscSub2 = plen >= 2u ? params[1] : 0u;
    lastVscPlen = plen;
    lastVscStatus = ev[6];
    ++vscCount;
    return true;
  }

  static size_t headerSize(uint8_t type)
  {
    switch (type) {
    case 0x01u:
    case 0x03u: return 4u;
    case 0x02u:
    case 0x05u: return 5u;
    default:    return 0u;
    }
  }

  static size_t frameTotal(const uint8_t *hdr)
  {
    switch (hdr[0]) {
    case 0x01u:
    case 0x03u: return 4u + size_t(hdr[3]);
    case 0x02u: return 5u + (size_t(hdr[3]) | (size_t(hdr[4]) << 8));
    case 0x05u: return 5u + ((size_t(hdr[3]) | (size_t(hdr[4]) << 8)) & 0x3fffu);
    default:    return 0u;
    }
  }

  // Pulls bytes from the host TX FIFO into one complete H4 frame:
  //   0 = FIFO empty or incomplete frame (or oversized payload still draining),
  //   1 = forward txBuf[0..txHave) to WCN7860,
  //   2 = intercepted VSC / Erroneous Data Reporting command (reply queued in rxBuf).
  template <class Take>
  int pullFrame(Take &&take)
  {
    if (txReady) return 1;
    if (synthTxLen > 0) {
      for (size_t i = 0; i < synthTxLen; ++i) txBuf[i] = synthTxBuf[i];
      txHave = synthTxLen;
      txNeed = synthTxLen;
      synthTxLen = 0;
      txReady = true;
      return 1;
    }
    if (scanTrans != ScanTrans::Idle || advRandTrans != AdvRandTrans::Idle ||
        bcmAdvTrans != BcmAdvTrans::Idle)
      return 0;
    for (;;) {
      while (txDiscard > 0) {
        const uint32_t want = txDiscard < kTxBufBytes ? uint32_t(txDiscard) : uint32_t(kTxBufBytes);
        const size_t got = take(txBuf, want);
        txDiscard -= got;
        if (got < want) return 0;
      }
      if (txHave == 0) {
        uint8_t type = 0;
        if (!take(&type, 1u)) return 0;
        const size_t hdr = headerSize(type);
        if (!hdr) continue;  // Drop unknown H4 indicator instead of forwarding to WCN7860.
        txBuf[0] = type;
        txHave = 1;
        txNeed = hdr;
      }
      const size_t hdr = headerSize(txBuf[0]);
      if (txHave < hdr) {
        const size_t got = take(txBuf + txHave, uint32_t(hdr - txHave));
        txHave += got;
        if (txHave < hdr) return 0;
        txNeed = frameTotal(txBuf);
        if (!txNeed || txNeed > kTxBufBytes) {
          txDiscard = txNeed > txHave ? (txNeed - txHave) : 0;
          txHave = 0;
          txNeed = 0;
          continue;  // Drain and drop oversized frame completely so payload never desyncs framing.
        }
      }
      if (txHave < txNeed) {
        const size_t got = take(txBuf + txHave, uint32_t(txNeed - txHave));
        txHave += got;
        if (txHave < txNeed) return 0;
      }
      sawLeMaskThisFrame = false;
      if (txBuf[0] == 0x01u && txNeed >= 4u) {
        const uint16_t opcode = uint16_t(txBuf[1]) | (uint16_t(txBuf[2]) << 8);
        if (opcode == 0xfdd0u && tryStartSrsScanTranslation(txBuf + 4, txBuf[3])) {
          return 1;
        }
        if (opcode == 0xfe29u && txBuf[3] == 9u) {
          startBcmScanTranslation(txBuf + 4);
          return 1;
        }
        if (opcode >= 0xfd48u && opcode <= 0xfd4eu) {
          const int rc = tryHandleBcmMultiAdv(opcode, txBuf + 4, txBuf[3]);
          if (rc == 1) return 1;
          if (rc == 2) {
            txHave = 0;
            txNeed = 0;
            return 2;
          }
          return 0;
        }
        if ((opcode >> 10) == 0x3fu || opcode == 0x0c5au || opcode == 0x0c5bu) {
          if (handleVsc(opcode, txBuf + 4, txBuf[3])) {
            txHave = 0;
            txNeed = 0;
            return 2;
          }
          return 0;
        }
        if (opcode == 0x2035u && txBuf[3] == 7u && txBuf[4] < kMaxAdvSets &&
            (advSetCreatedMask & uint16_t(1u << txBuf[4])) == 0u) {
          // Apple bluetoothd pre-programs per-set random addresses (0x2035) before creating
          // the advertising set with 0x2036/0x207f. WCN7860 follows BT Core Spec §7.8.52
          // strictly and rejects 0x2035 with 0x42 (Unknown Advertising Identifier) until the
          // set exists, causing subsequent 0x2039 Enable to fail with 0x12. Cache the address
          // locally and replay 0x2035 automatically after 0x2036/0x207f creates the set.
          const uint8_t h = txBuf[4];
          const uint8_t ev[7] = {0x04u, 0x0eu, 0x04u, 0x01u, 0x35u, 0x20u, 0x00u};
          if (!enqueueRx(ev, sizeof(ev))) return 0;
          advSetRandomMask |= (uint64_t(1) << h);
          for (size_t i = 0; i < 6u; ++i) advSetRandAddr[h][i] = txBuf[5u + i];
          advSetRandCachedMask |= uint16_t(1u << h);
          advSetRandAppliedMask &= ~uint16_t(1u << h);
          lastVscOp = 0x2035u;
          lastVscSub1 = h;
          lastVscSub2 = 0u;
          lastVscPlen = 7u;
          lastVscStatus = 0u;
          txHave = 0;
          txNeed = 0;
          return 2;
        }
        if (hasExtAdvFeature() && !bcmAdvExtDisallowed) {
          // Intercept all Legacy LE Advertising commands (0x2006..0x200a) before they can reach
          // WCN7860 and lock the controller into Legacy LE mode per BT 5.0 Core Spec §3.1.1.
          if (opcode == 0x2007u && txBuf[3] == 0u) {
            const uint8_t ev[8] = {0x04u, 0x0eu, 0x05u, 0x01u, 0x07u, 0x20u, 0x00u, 0x04u};
            if (!enqueueRx(ev, sizeof(ev))) return 0;
            lastVscOp = opcode;
            lastVscSub1 = 0u;
            lastVscSub2 = 0u;
            lastVscPlen = 0u;
            lastVscStatus = 0u;
            txHave = 0;
            txNeed = 0;
            return 2;
          }
          if ((opcode == 0x2006u && txBuf[3] == 15u) || (opcode == 0x2008u && txBuf[3] == 32u) ||
              (opcode == 0x2009u && txBuf[3] == 32u) || (opcode == 0x200au && txBuf[3] == 1u)) {
            const uint8_t ev[7] = {0x04u, 0x0eu, 0x04u, 0x01u, uint8_t(opcode & 0xffu),
                                   uint8_t(opcode >> 8), 0x00u};
            if (!enqueueRx(ev, sizeof(ev))) return 0;
            lastVscOp = opcode;
            lastVscSub1 = txBuf[3] >= 1u ? txBuf[4] : 0u;
            lastVscSub2 = 0u;
            lastVscPlen = txBuf[3];
            lastVscStatus = 0u;
            txHave = 0;
            txNeed = 0;
            return 2;
          }
          if (opcode == 0x200bu && txBuf[3] == 7u) {
            startLegacyScanParamsTranslation(txBuf + 4);
            return 1;
          }
          if (opcode == 0x200cu && txBuf[3] == 2u) {
            startLegacyScanEnableTranslation(txBuf + 4);
            return 1;
          }
          if (opcode == 0x200du && txBuf[3] == 25u) {
            startLegacyCreateConnTranslation(txBuf + 4);
            return 1;
          }
        }
        sanitizeStandardCmd(opcode, txBuf + 4, txBuf[3]);
      } else if (txBuf[0] == 0x02u && txNeed >= 5u) {
        // Bluetooth Core Spec Vol 4 Part E 5.4.2: Host-to-Controller ACL on an LE-U logical link
        // allows only PB = 0b00 (start non-auto-flushable) and 0b01 (continuation), never PB = 0b10.
        const uint16_t handle = uint16_t(txBuf[1]) | (uint16_t(txBuf[2] & 0x0fu) << 8);
        if (isLeHandle(handle) && (txBuf[2] & 0x30u) == 0x20u) {
          txBuf[2] = uint8_t(txBuf[2] & ~0x30u);
          ++leAclPbFixed;
        }
      } else if (txBuf[0] == 0x03u && (txBuf[3] == 0u || (scoMtu != 0u && txBuf[3] > scoMtu))) {
        txHave = 0;
        txNeed = 0;
        continue;
      }
      txReady = true;
      return 1;
    }
  }

  void consumeForwarded()
  {
    txHave = 0;
    txNeed = 0;
    txReady = false;
  }
};

// Portable shutdown teardown state machine for Sm8750Bluetooth::systemWillShutdown() and stop().
// Coordinates H4 endpoint closure, radio hardware teardown, worker exit, and lock-free synchronous
// termination of fRadio so IOUserBluetoothSerialDriver exits cleanly instead of stalling shutdown.
struct BaldurBtShutdownState {
  bool shutdownCleanEnabled = true;  // boot-arg baldur-bt-shutdown-clean (default 1; 0 = legacy quiesce only)
  bool shutdownStarted = false;
  bool transportClosed = false;
  bool radioTeardownRequested = false;
  bool radioTerminated = false;
  bool workerStopRequested = false;
  uint32_t shutdownCalls = 0;

  struct Plan {
    bool runQuiesce = false;
    bool closeTransport = false;
    bool stopWorker = false;
    bool detachAndTerminateRadio = false;
  };

  Plan onSystemWillShutdown(bool hasLock, bool hasRadio)
  {
    ++shutdownCalls;
    Plan p{};
    if (!hasLock) return p;
    if (!shutdownCleanEnabled) {
      p.runQuiesce = true;
      return p;
    }
    if (shutdownStarted) return p;
    shutdownStarted = true;
    p.runQuiesce = true;
    p.closeTransport = !transportClosed;
    p.stopWorker = !workerStopRequested;
    p.detachAndTerminateRadio = hasRadio && !radioTerminated;
    if (p.closeTransport) transportClosed = true;
    if (p.stopWorker) workerStopRequested = true;
    if (p.detachAndTerminateRadio) radioTeardownRequested = true;
    return p;
  }

  void noteWorkerStopRequested() { workerStopRequested = true; }
  void noteRadioTerminated() { radioTerminated = true; }
  bool allowRadioPublish() const { return !shutdownStarted && !workerStopRequested; }
  bool allowWakeOrPowerOn() const { return !shutdownStarted && !workerStopRequested; }
};

}  // namespace sm8750bt
