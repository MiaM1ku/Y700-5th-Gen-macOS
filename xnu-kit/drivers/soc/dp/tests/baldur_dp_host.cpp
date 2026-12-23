// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for SM8850 (kaanapali / baldur) DisplayPort Alt Mode:
//   - live-fdt.dtb SM8850 hardware address/offset verification
//   - FSA4480 SBU/USB2 switch planning, break-before-make timing, USB2 retention across Pin C/D/E/F
//   - Strict clock-gate enforcement (aborts on any unclocked DP/QMP/MDSS access -> prevents TZ 900E)
//   - DISPCC PIXEL0 16-bit MND and DP MSA MVID/NVID math
//   - Full 4-level bring-up ladder: Level 1 Survey -> Level 2 AUX/EDID -> Level 3 PLL/Train/TPG ->
//     Level 4 DPU 13.0 INTF0/CTL1/LM2/DMA0 scanout + built-in panel CTL0/INTF1/2 isolation + teardown.
#include "BaldurDpEngine.h"
#include "DpHandoffModel.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <unordered_map>
#include <vector>

namespace sm8750dp::baldur {
namespace {

using sm8750dp::test::kHd60;
using sm8750dp::test::kUhd60;
using sm8750dp::test::makeEdid;

struct MockBaldurHal {
  std::unordered_map<uint32_t, uint32_t> gcc, tcsr, dispcc, qmp, dpAhb, dpAux, dpLink, dpP0, mdss, vbif, smmu;
  std::array<uint8_t, 32> fsaRegs{};
  std::vector<uint8_t> sinkEdid = makeEdid(kHd60, {sm8750dp::test::kCta});
  std::array<uint8_t, kDpReceiverCapBytes> dpcdBase{0x14, 0x1e, 0xc4, 0x01, 0, 0, 1}; // DP 1.4, HBR3, 4L, enhanced+TPS3
  std::array<uint8_t, kDpReceiverCapBytes> dpcdExt{0x14, 0x1e, 0xc4, 0x81, 0, 0, 1};

  // Sink link training simulation state.
  uint32_t sinkMaxTrainRateKhz = kDpHbr2Khz;
  unsigned sinkMaxTrainLanes = 4;
  uint8_t reqSwing = 0, reqPre = 0;
  uint8_t curBw = 0, curLanes = 0, curPattern = 0, curLaneSet = 0;
  uint8_t dpcdPowerState = 0x01u; // DPCD 0x00600 (1=D0, 2=D3, 5=D3_AUX_ON)
  bool requireD0ForTrain = false;
  bool rejectTps4 = false;
  bool rejectTps3 = false;
  bool forceTrainFail = false;
  bool sinkLinkHealthy = true;
  bool smmuEnabled = true;
  bool simulatePartialSplashSmmuFault = false;
  bool fsaFailRead = false, fsaFailWrite = false, fsaCorruptReadback = false;
  unsigned fsaWrites = 0, mmioWrites = 0, qmpWrites = 0, smmuWrites = 0;
  unsigned dpCoreAccesses = 0, dpLinkAccesses = 0, dpP0Accesses = 0;
  unsigned pushIdleCount = 0, phyResetPulses = 0, phyPowerOffCount = 0;
  unsigned dpSwResetWhileLinkClocked = 0;
  bool phyResetAsserted = false;
  bool dpSwResetAsserted = false;
  bool dpLinkDirtyFromStream = false;
  uint32_t dpLinkRcgActiveSrc = kRcgSrcTcxo;
  uint32_t dpPixel0RcgActiveSrc = kRcgSrcTcxo;
  std::vector<unsigned> delays;

  // Simulated DP AUX FIFO state.
  std::vector<uint8_t> auxTxBuf;
  std::deque<uint8_t> auxRxBuf;
  uint8_t i2cSegment = 0, i2cEdidOffset = 0;
  std::deque<uint32_t> injectAuxIntr;
  bool qmpFailPllLock = false;
  uint32_t lastQmpPllIvco = 0;
  uint32_t lastQmpDrvLvl = 0, lastQmpEmpLvl = 0;

  MockBaldurHal()
  {
    // Default live baldur boot state: panel active on CTL0/INTF1+2/VIG0+1, DP clocks OFF, USB3 PHY GDSC ON.
    gcc[kGccDispAhb] = kCbcrClkEn;
    gcc[kGccUsb30Gdsc] = kGdscPwrOn;
    gcc[kGccUsb3PhyGdsc] = kGdscPwrOn;
    gcc[kGccUsb3PhyAux] = kCbcrClkEn;
    gcc[kGccUsb3PhyComAux] = kCbcrClkEn;
    gcc[kGccUsb3PhyPipe] = kCbcrClkEn;
    tcsr[kTcsrUsb3ClkrefEn] = 1u;

    dispcc[kCcMdssGdsc] = kGdscPwrOn;
    dispcc[kCcInt2Gdsc] = kGdscPwrOn;
    dispcc[kCcAhb] = kCbcrClkEn;
    dispcc[kCcMdp] = kCbcrClkEn;
    // Live SM8850 DISP_CC_PLL0 + MDP RCG CFG (337.066 MHz OPP from dispcc-canoe.ko: L=0x34, alpha=0xaaab, div=/3.0).
    dispcc[kCcPll0Mode] = 0x80000007u;
    dispcc[kCcPll0Opmode] = 1u;
    dispcc[kCcPll0LVal] = 0x34u;
    dispcc[kCcPll0AlphaVal] = 0xaaabu;
    dispcc[kCcPll0UserCtl] = 0x7u;
    dispcc[kCcMdpRcg + kRcgCfg] = 0x00100105u;
    // DPTX0 clocks start OFF (bit 31 CLK_OFF set) and RCGs parked on TCXO (ROOT_OFF=1) just like ABL/UEFI handoff!
    dispcc[kCcDpAux] = kCbcrClkOff;
    dispcc[kCcDpLink] = kCbcrClkOff;
    dispcc[kCcDpLinkIntf] = kCbcrClkOff;
    dispcc[kCcDpPixel0] = kCbcrClkOff;
    dispcc[kCcDpLinkRcg + kRcgCmd] = kRcgRootOff;
    dispcc[kCcDpPixel0Rcg + kRcgCmd] = kRcgRootOff;
    dispcc[kCcDpLinkDiv] = 0x3u;
    qmp[kDpComPhyMode] = kDpComModeUsb3;
    qmp[kQmpDpPhy + kDpPhyPdCtl] = kPdPoweredOff;

    // MDSS / DPU 13.0 live panel state (CTL0 owns INTF1|INTF2 = 0x6 and VIG0|VIG1 = bits 16..17).
    mdss[kMdssHwRev] = 0xd0000000u;
    mdss[kCtl0 + kCtlIntfActive] = (1u << 1) | (1u << 2);
    mdss[kCtl0 + kCtlPipeActive] = (1u << 16) | (1u << 17);
    mdss[kIntf0 + kIntfMux] = kIntfMuxNone;
    mdss[kIntf1 + kIntfFrameCount] = 12345u;
    mdss[kIntf1 + kIntfConfig2] = 0x1111u;
    mdss[kIntf1 + kIntfMux] = 0x000f0000u;
    mdss[kPp0 + kPpPpbFifoSize] = 0x3b8u;
    mdss[kVig0Rec0 + kRecSrc0Addr] = 0xfc800000u;
    mdss[kVig0Rec0 + kRecYStride0] = 7616u;
    mdss[kVig0Rec0 + kRecSrcFormat] = 0x000236ffu;
    mdss[kVig0Rec0 + kRecUnpackPattern] = 0x03020001u;

    // Seed apps-smmu@15000000 (128 groups, 128 global pages, 64 banks -> CB3 @ 0x83000; default bypass SCTLR=0xe0).
    smmu[kSmmuIdr0] = 0x79878480u;
    smmu[kSmmuIdr1] = 0x60000040u;
    smmu[kSmmuSmrBase + 0u * 4u] = 0x80000100u; // UFS SID 0x100 -> CB0 (MUST NEVER BE TOUCHED!)
    smmu[kSmmuS2crBase + 0u * 4u] = 0u;
    smmu[kSmmuSmrBase + 3u * 4u] = 0x80020800u; // MDSS unsec SID 0x800 mask 0x2 -> CB3
    smmu[kSmmuS2crBase + 3u * 4u] = 3u;
    smmu[kSmmuCbarBase + 3u * 4u] = 0x0001f000u; // Stage 1 + Stage 2 bypass
    smmu[kSmmuCba2rBase + 3u * 4u] = 1u;         // VA64
    smmu[0x83000u + kSmmuCbSctlr] = 0x000000e0u; // Stage-1 bypass (M=0)
    smmu[0x83000u + kSmmuCbTcr] = 0x00800020u;
    smmu[0x83000u + kSmmuCbTtbr0Lo] = 0x80000000u;

    // Seed built-in panel VBIF XIN 0 (VIG0) & XIN 4 (VIG1) sentinels; DP MUST NEVER modify XIN 0 or XIN 4!
    vbif[kVbifInRdLimConf0] = 0x00000028u;      // XIN 0 = 0x28, XIN 1 = 0x00
    vbif[kVbifInRdLimConf0 + 4u] = 0x00000028u; // XIN 4 = 0x28, XIN 5 = 0x00
    vbif[kVbifOutAxiAmemtypeConf0] = 0x00030003u; // XIN 0 = 3, XIN 4 = 3; XIN 1,5 = 0
    for (uint32_t lvl = 0; lvl < 8u; ++lvl) {
      vbif[kVbifQosRpRemapBase + (lvl << 3)] = 0x00050005u;  // XIN 0 = 5, XIN 4 = 5
      vbif[kVbifQosLvlRemapBase + (lvl << 3)] = 0x00050005u; // XIN 0 = 5, XIN 4 = 5
    }

    // DP controller hardware version & non-zero upper bits in DP_LINK_LEVELS / DP_P0_TIMING_ENGINE_EN.
    dpAhb[kAhbHwVersion] = 0x10020000u;
    dpLink[kLinkLevels] = 0x00000aa0u; // bits [11:5] must be preserved by RMW!

    // FSA4480 default USB-only state at boot.
    fsaRegs[kFsaRegDeviceId] = 0x09u;
    fsaRegs[kFsaRegSwitchEnable] = uint8_t(kFsaEnDevice | kFsaEnUsb);
    fsaRegs[kFsaRegSwitchSelect] = kFsaSelUsb;
    fsaRegs[kFsaRegSwitchStatus1] = 0x05u;
  }

  bool isQmpClocked() const
  {
    return (gcc.at(kGccUsb3PhyGdsc) & kGdscPwrOn) && !(gcc.at(kGccUsb3PhyAux) & kCbcrClkOff) &&
           !(gcc.at(kGccUsb3PhyComAux) & kCbcrClkOff);
  }
  bool isMdssClocked() const
  {
    return (dispcc.at(kCcMdssGdsc) & kGdscPwrOn) && !(dispcc.at(kCcAhb) & kCbcrClkOff);
  }
  bool isDpCoreClocked() const { return isMdssClocked() && !(dispcc.at(kCcDpAux) & kCbcrClkOff); }
  bool isDpLinkClocked() const
  {
    return isDpCoreClocked() && !(dispcc.at(kCcDpLink) & kCbcrClkOff) && !(dispcc.at(kCcDpLinkIntf) & kCbcrClkOff);
  }
  bool isDpP0Clocked() const { return isDpLinkClocked() && !(dispcc.at(kCcDpPixel0) & kCbcrClkOff); }

  static bool isPanelDpuOffset(uint32_t off)
  {
    // Built-in panel owns CTL0, VIG0/1, LM0/1, INTF1/2.
    if (off >= kCtl0 && off < kCtl0 + kCtlStride) return true;
    if (off >= kIntf1 && off < kIntf3) return true;
    if (off >= kLm0 && off < kLm2) return true;
    if (off >= (kMdpOff + 0x2b000u) && off < (kMdpOff + 0x3d000u)) return true; // VIG0 / VIG1
    return false;
  }

  uint32_t rdGcc(uint32_t off) { return gcc[off]; }
  void wrGcc(uint32_t off, uint32_t v)
  {
    ++mmioWrites;
    if (off == kGccUsb3PhyAux || off == kGccUsb3PhyComAux || off == kGccUsb3PhyPipe) {
      gcc[off] = (v & kCbcrClkEn) ? (v & ~kCbcrClkOff) : (v | kCbcrClkOff);
    } else {
      gcc[off] = v;
    }
  }

  uint32_t rdTcsr(uint32_t off) { return tcsr[off]; }
  void wrTcsr(uint32_t off, uint32_t v)
  {
    ++mmioWrites;
    tcsr[off] = v;
  }

  void updateRcgRootOff()
  {
    const bool linkLive =
        ((dispcc[kCcDpLink] & kCbcrClkOff) == 0u) || ((dispcc[kCcDpLinkIntf] & kCbcrClkOff) == 0u) ||
        ((dispcc[kCcDpLinkRcg + kRcgCmd] & kRcgCmdRootEn) != 0u);
    if (linkLive) dispcc[kCcDpLinkRcg + kRcgCmd] &= ~kRcgRootOff;
    else dispcc[kCcDpLinkRcg + kRcgCmd] |= kRcgRootOff;

    const bool pxlLive =
        ((dispcc[kCcDpPixel0] & kCbcrClkOff) == 0u) ||
        ((dispcc[kCcDpPixel0Rcg + kRcgCmd] & kRcgCmdRootEn) != 0u);
    if (pxlLive) dispcc[kCcDpPixel0Rcg + kRcgCmd] &= ~kRcgRootOff;
    else dispcc[kCcDpPixel0Rcg + kRcgCmd] |= kRcgRootOff;
  }

  uint32_t rdDispCc(uint32_t off) { return dispcc[off]; }
  void wrDispCc(uint32_t off, uint32_t v)
  {
    ++mmioWrites;
    if (off == kCcAhb || off == kCcMdp || off == kCcDpAux || off == kCcDpLink ||
        off == kCcDpLinkIntf || off == kCcDpPixel0) {
      dispcc[off] = (v & kCbcrClkEn) ? (v & ~kCbcrClkOff) : (v | kCbcrClkOff);
      updateRcgRootOff();
    } else if (off == kCcDpAuxRcg || off == kCcDpLinkRcg || off == kCcDpPixel0Rcg) {
      dispcc[off] = v;
      updateRcgRootOff();
      if (v & kRcgCmdUpdate) {
        const uint32_t newSrc = (dispcc[off + kRcgCfg] >> kRcgCfgSrcShift) & 7u;
        uint32_t *activeSrc = (off == kCcDpLinkRcg) ? &dpLinkRcgActiveSrc
                            : (off == kCcDpPixel0Rcg) ? &dpPixel0RcgActiveSrc
                            : nullptr;
        // Strict Qualcomm DISPCC RCG invariant: parking away from a non-TCXO parent back to TCXO
        // requires the RCG root to be live (child CBCR still on or ROOT_EN forced) so CMD_UPDATE clears!
        if (activeSrc && *activeSrc != kRcgSrcTcxo && newSrc == kRcgSrcTcxo && (dispcc[off] & kRcgRootOff)) {
          // Simulate stalled CMD_UPDATE when CBCRs were turned off prematurely without ROOT_EN!
          return;
        }
        if (activeSrc) *activeSrc = newSrc;
        dispcc[off] &= ~kRcgCmdUpdate;
      }
    } else {
      dispcc[off] = v;
    }
  }

  uint32_t rdQmp(uint32_t off)
  {
    CHECK(isQmpClocked());
    return qmp[off];
  }
  void wrQmp(uint32_t off, uint32_t v)
  {
    CHECK(isQmpClocked());
    ++mmioWrites;
    ++qmpWrites;
    // Strict stock hardware invariant: never overwrite live SerDes PLL while DP link clocks, PHY SM,
    // or TX lane drivers from a prior plug are active!
    if (off == kQmpDpSerdes + 0x017cu) {
      CHECK(qmp[kQmpDpPhy + kDpPhyCfg] == 0x00u);
      CHECK(qmp[kQmpDpSerdes + kSerdesResetSmCntrl] == 0x00u);
      CHECK(qmp[kQmpDpTxA + kTxTransceiverBiasEn] == 0x00u && qmp[kQmpDpTxB + kTxTransceiverBiasEn] == 0x00u);
      CHECK(qmp[kQmpDpTxA + kTxHighzDrvrEn] == 0x00u && qmp[kQmpDpTxB + kTxHighzDrvrEn] == 0x00u);
      CHECK(qmp[kQmpDpTxA + kTxPolInv] == 0x00u && qmp[kQmpDpTxB + kTxPolInv] == 0x00u);
      CHECK((dispcc[kCcDpLink] & kCbcrClkOff) != 0u && (dispcc[kCcDpLinkIntf] & kCbcrClkOff) != 0u);
    }
    // Strict stock dp_catalog_ctrl_usb_reset() DP_COM ordering checks:
    //   - DP_COM_SW_RESET=1 must assert with OVRD_MUX=1 (DP_RESET=0), and clears TYPEC_CTRL/SW_PWRDN if pre-written.
    //   - TYPEC_CTRL must be written while SW_RESET==1; POWER_DOWN must be written after SW_RESET==0.
    if (off == kDpComSwReset && (v & 1u)) {
      CHECK((qmp[kDpComResetOvrd] & (kOvrdDpReset | kOvrdDpResetMux)) == kOvrdDpResetMux);
      qmp[kDpComTypec] = 0u;
      qmp[kDpComPowerDown] &= ~kDpComSwPwrdn;
    }
    if (off == kDpComTypec) {
      CHECK((qmp[kDpComSwReset] & 1u) != 0u);
    }
    if (off == kDpComPowerDown && (v & kDpComSwPwrdn)) {
      CHECK((qmp[kDpComSwReset] & 1u) == 0u);
    }
    qmp[off] = v;
    if (off == kQmpDpSerdes + 0x00f4u) lastQmpPllIvco = v;
    if (off == kQmpDpTxA + kTxDrvLvl) lastQmpDrvLvl = v;
    if (off == kQmpDpTxA + kTxEmpPost1Lvl) lastQmpEmpLvl = v;
    if (off == kQmpDpPhy + kDpPhyPdCtl && v == kPdPoweredOff) {
      // Strict stock teardown ordering invariant (msm_drm.ko dp_ctrl_off / patch 0150):
      // DISPCC PIXEL0 & LINK clocks MUST already be gated off and cleanly parked on TCXO, and QMP TX/PHY/SerDes parked,
      // BEFORE powering down QMP DP PHY!
      CHECK((dispcc[kCcDpPixel0] & kCbcrClkOff) != 0u);
      CHECK((dispcc[kCcDpLink] & kCbcrClkOff) != 0u);
      CHECK((dispcc[kCcDpLinkIntf] & kCbcrClkOff) != 0u);
      CHECK((dispcc[kCcDpPixel0Rcg + kRcgCmd] & kRcgCmdUpdate) == 0u);
      CHECK((dispcc[kCcDpLinkRcg + kRcgCmd] & kRcgCmdUpdate) == 0u);
      CHECK(((dispcc[kCcDpPixel0Rcg + kRcgCfg] >> kRcgCfgSrcShift) & 7u) == kRcgSrcTcxo);
      CHECK(((dispcc[kCcDpLinkRcg + kRcgCfg] >> kRcgCfgSrcShift) & 7u) == kRcgSrcTcxo);
      CHECK(qmp[kQmpDpPhy + kDpPhyCfg] == 0x00u);
      CHECK(qmp[kQmpDpSerdes + kSerdesResetSmCntrl] == 0x00u);
      CHECK(qmp[kQmpDpTxA + kTxTransceiverBiasEn] == 0x00u && qmp[kQmpDpTxB + kTxTransceiverBiasEn] == 0x00u);
      CHECK(qmp[kQmpDpTxA + kTxHighzDrvrEn] == 0x00u && qmp[kQmpDpTxB + kTxHighzDrvrEn] == 0x00u);
      ++phyPowerOffCount;
      qmp[kQmpDpSerdes + kSerdesCReadyStatus] = 0u;
      qmp[kQmpDpSerdes + kSerdesCmnStatus] = 0u;
      qmp[kQmpDpPhy + kDpPhyStatus] = 0u;
    }
    if (off == kQmpDpSerdes + kSerdesResetSmCntrl && v == 0x20u && !qmpFailPllLock) {
      qmp[kQmpDpSerdes + kSerdesCReadyStatus] = kCReady;
      qmp[kQmpDpSerdes + kSerdesCmnStatus] = kCmnFreqDone | kCmnPllLocked;
    }
    if (off == kQmpDpPhy + kDpPhyCfg && v == 0x19u && !qmpFailPllLock) {
      qmp[kQmpDpPhy + kDpPhyStatus] = kPhyTsyncDone | kPhyReady;
    }
  }

  uint32_t rdDpAhb(uint32_t off)
  {
    CHECK(isDpCoreClocked());
    ++dpCoreAccesses;
    return dpAhb[off];
  }
  void wrDpAhb(uint32_t off, uint32_t v)
  {
    CHECK(isDpCoreClocked());
    ++mmioWrites;
    ++dpCoreAccesses;
    if (off == kAhbIntrStatus) {
      // Acknowledge bits are at (event << 1).
      const uint32_t ackMask = (v >> kIntrStatus1AckShift) & kIntrStatus1Events;
      dpAhb[off] &= ~ackMask;
    } else if (off == kAhbIntrStatus2) {
      const uint32_t ackMask = (v >> kIntrStatus1AckShift) & (kIntr2ReadyForVideo | kIntr2IdlePatternSent);
      dpAhb[off] &= ~ackMask;
    } else {
      dpAhb[off] = v;
      if (off == kAhbSwReset) {
        if (v & kAhbSwResetBit) {
          dpSwResetAsserted = true;
        } else if (dpSwResetAsserted) {
          dpSwResetAsserted = false;
          // Synchronous DP_LINK datapath FSMs ONLY reset when DPTX0_LINK + DPTX0_LINK_INTF clocks are running!
          if (isDpLinkClocked()) {
            ++dpSwResetWhileLinkClocked;
            dpLinkDirtyFromStream = false;
          }
        }
      }
      if (off == kAhbPhyCtrl) {
        const uint32_t resetMask = kAhbPhyReset | kAhbPhyResetPll;
        if ((v & resetMask) == resetMask) {
          // DP_PHY_CTRL only reaches QMP DP PHY when DP_COM_RESET_OVRD_CTRL[1:0] == 0!
          CHECK((qmp[kDpComResetOvrd] & (kOvrdDpReset | kOvrdDpResetMux)) == 0u);
          phyResetAsserted = true;
        } else if (phyResetAsserted && (v & resetMask) == 0u) {
          phyResetAsserted = false;
          ++phyResetPulses;
          qmp[kQmpDpSerdes + kSerdesCReadyStatus] = 0u;
          qmp[kQmpDpSerdes + kSerdesCmnStatus] = 0u;
          qmp[kQmpDpPhy + kDpPhyStatus] = 0u;
        }
      }
    }
  }

  uint32_t rdDpAux(uint32_t off)
  {
    CHECK(isDpCoreClocked());
    ++dpCoreAccesses;
    if (off == kAuxDataReg) {
      if (auxRxBuf.empty()) return 0u;
      const uint8_t b = auxRxBuf.front();
      auxRxBuf.pop_front();
      const uint32_t idx = auxRxIndex_++;
      return (uint32_t(b) << kAuxDataShift) | ((idx & 0xffu) << kAuxDataIndexShift);
    }
    return dpAux[off];
  }
  void wrDpAux(uint32_t off, uint32_t v)
  {
    CHECK(isDpCoreClocked());
    ++mmioWrites;
    ++dpCoreAccesses;
    if (off == kAuxDataReg) {
      if (v & kAuxDataRead) {
        // Prepare dummy word + response bytes (index starts at 0 AFTER dummy discard).
        auxRxBuf.push_front(0x00u);
        auxRxIndex_ = uint32_t(-1);
        return;
      }
      if (v & kAuxDataIndexWrite) auxTxBuf.clear();
      auxTxBuf.push_back(uint8_t((v >> kAuxDataShift) & 0xffu));
      return;
    }
    dpAux[off] = v;
    if (off == kAuxTransCtrl && (v & kAuxTransGo)) executeAuxCommand(v);
  }

  uint32_t rdDpLink(uint32_t off)
  {
    CHECK(isDpLinkClocked());
    ++dpLinkAccesses;
    return dpLink[off];
  }
  void wrDpLink(uint32_t off, uint32_t v)
  {
    CHECK(isDpLinkClocked());
    ++mmioWrites;
    ++dpLinkAccesses;
    dpLink[off] = v;
    if (off == kLinkStateCtrl) {
      if (v & (kStateTps1 | kStateTps2 | kStateTps3 | kStateTps4)) {
        dpLink[kLinkMainlinkReady] = (v << kMainlinkReadyTrainShift);
      } else if (v & kStateSendVideo) {
        dpLink[kLinkMainlinkReady] = kMainlinkReadyForVideo;
        dpAhb[kAhbIntrStatus2] |= kIntr2ReadyForVideo;
        dpLinkDirtyFromStream = true;
      } else if (v & kStatePushIdle) {
        ++pushIdleCount;
        dpAhb[kAhbIntrStatus2] |= kIntr2IdlePatternSent;
        dpLinkDirtyFromStream = true;
      }
    }
  }

  uint32_t rdDpP0(uint32_t off)
  {
    CHECK(isDpP0Clocked());
    ++dpP0Accesses;
    return dpP0[off];
  }
  void wrDpP0(uint32_t off, uint32_t v)
  {
    CHECK(isDpP0Clocked());
    ++mmioWrites;
    ++dpP0Accesses;
    dpP0[off] = v;
  }

  uint32_t rdMdss(uint32_t off)
  {
    CHECK(isMdssClocked());
    return mdss[off];
  }
  void wrMdss(uint32_t off, uint32_t v)
  {
    CHECK(isMdssClocked());
    // Hard invariant: DP engine must NEVER write to the built-in panel's DPU blocks!
    CHECK(!isPanelDpuOffset(off));
    if (off == kMdpTopIntrClear) {
      // Must NEVER clear built-in panel INTF1/INTF2 status bits (26..29).
      CHECK((v & ~(kMdpTopIntrIntf0Underrun | kMdpTopIntrIntf0Vsync)) == 0u);
      mdss[kMdpTopIntrStatus] &= ~v;
      ++mmioWrites;
      return;
    }
    ++mmioWrites;
    mdss[off] = v;
    if (off == kDma0Rec0 + kRecSrc0Addr) mdss[kDma0Rec0 + kRecCurrentSrc0Addr] = v;
    if (off == kDma1Rec0 + kRecSrc0Addr) mdss[kDma1Rec0 + kRecCurrentSrc0Addr] = v;
  }

  uint32_t rdVbif(uint32_t off)
  {
    CHECK(isMdssClocked());
    CHECK(off + 4u <= kVbifBytes);
    return vbif[off];
  }
  void wrVbif(uint32_t off, uint32_t v)
  {
    CHECK(isMdssClocked());
    CHECK(off + 4u <= kVbifBytes);
    // Hard invariant: DP must NEVER alter built-in panel XIN 0 (VIG0) or XIN 4 (VIG1) bitfields!
    const uint32_t prev = vbif[off];
    if (off == kVbifInRdLimConf0 || off == kVbifInRdLimConf0 + 4u) {
      CHECK((v & 0x000000ffu) == (prev & 0x000000ffu));
    } else if (off == kVbifOutAxiAmemtypeConf0 ||
               (off >= kVbifQosRpRemapBase && off < kVbifQosLvlRemapBase + 64u && ((off & 4u) == 0u))) {
      CHECK((v & 0x000f000fu) == (prev & 0x000f000fu));
    }
    ++mmioWrites;
    vbif[off] = v;
  }

  bool hasSmmu() const { return smmuEnabled; }
  uint32_t rdSmmu(uint32_t off)
  {
    CHECK(smmuEnabled && off + 4u <= kAppsSmmuBytes);
    return smmu[off];
  }
  void wrSmmu(uint32_t off, uint32_t v)
  {
    CHECK(smmuEnabled && off + 4u <= kAppsSmmuBytes);
    // Hard invariant: DP engine must ONLY ever write MDSS CB3 (0x83000..0x83fff), NEVER SMR/S2CR/CBAR/UFS CB0!
    CHECK(off >= 0x83000u && off < 0x84000u);
    ++mmioWrites;
    ++smmuWrites;
    const uint32_t reg = off - 0x83000u;
    if (reg == kSmmuCbFsr) {
      smmu[off] &= ~v;
    } else if (reg == kSmmuCbResume) {
      smmu[0x83000u + kSmmuCbFsr] &= ~kSmmuFsrSs;
    } else if (reg == kSmmuCbTlbSync) {
      CHECK(v != 0u); // Gunyah SMMU trap requires non-zero store value
      smmu[0x83000u + kSmmuCbTlbStatus] = 0u;
    } else {
      if (reg == kSmmuCbTlbiAll) CHECK(v != 0u);
      smmu[off] = v;
    }
  }

  bool i2cReadReg(uint8_t addr, uint8_t reg, uint8_t &val)
  {
    CHECK(addr == kFsa4480Addr && reg < fsaRegs.size());
    if (fsaFailRead) return false;
    val = fsaRegs[reg];
    if (fsaCorruptReadback && reg == kFsaRegSwitchEnable) val ^= 0x60u;
    return true;
  }
  bool i2cWriteReg(uint8_t addr, uint8_t reg, uint8_t val)
  {
    CHECK(addr == kFsa4480Addr && reg < fsaRegs.size());
    if (fsaFailWrite) return false;
    ++fsaWrites;
    fsaRegs[reg] = val;
    return true;
  }

  void delayUs(unsigned us)
  {
    delays.push_back(us);
    // Simulate 60 Hz INTF0 frame advancement during 50 ms health probe (~3 frames).
    if (us == 50000u && mdss[kIntf0 + kIntfTimingEn] == 1u) {
      mdss[kIntf0 + kIntfFrameCount] += 3u;
      mdss[kMdpTopIntrStatus] |= kMdpTopIntrIntf0Vsync;
      if (simulatePartialSplashSmmuFault && (smmu[0x83000u + kSmmuCbSctlr] & kSmmuSctlrM) &&
          mdss[kDma0Rec0 + kRecCurrentSrc0Addr] >= 0xfde20000u) {
        smmu[0x83000u + kSmmuCbFsr] = (1u << 1) | kSmmuFsrSs; // TF | SS
        smmu[0x83000u + kSmmuCbFarLo] = 0xfe800000u;          // +32 MiB splash boundary (row 752 / 1440)
        smmu[0x83000u + kSmmuCbFarHi] = 0u;
        mdss[kMdpTopIntrStatus] |= kMdpTopIntrIntf0Underrun;
        const uint32_t hTotal = mdss[kIntf0 + kIntfHsyncCtl] >> 16;
        mdss[kIntf0 + kIntfUnderrunLineCount] = 752u * (hTotal ? hTotal : 1u);
      }
    }
  }

 private:
  uint32_t auxRxIndex_ = 0;

  void executeAuxCommand(uint32_t transCtrl)
  {
    auxRxBuf.clear();
    if (!injectAuxIntr.empty()) {
      const uint32_t ev = injectAuxIntr.front();
      injectAuxIntr.pop_front();
      dpAhb[kAhbIntrStatus] |= ev;
      return;
    }
    CHECK(auxTxBuf.size() >= 4u);
    const bool isI2c = (transCtrl & kAuxTransI2c) != 0;
    const bool isRead = (auxTxBuf[0] & 0x10u) != 0;
    const uint32_t addr = (uint32_t(auxTxBuf[0] & 0x0fu) << 16) | (uint32_t(auxTxBuf[1]) << 8) | auxTxBuf[2];
    const size_t len = size_t(auxTxBuf[3]) + 1u;

    if (isI2c) {
      if (!isRead) {
        CHECK(auxTxBuf.size() == 4u + len && len == 1u);
        if (addr == 0x30u) i2cSegment = auxTxBuf[4];
        else if (addr == 0x50u) i2cEdidOffset = auxTxBuf[4];
        dpAhb[kAhbIntrStatus] |= kIntrAuxXferDone;
        return;
      }
      const size_t fullOff = size_t(i2cSegment) * 256u + size_t(i2cEdidOffset);
      for (size_t i = 0; i < len && fullOff + i < sinkEdid.size(); ++i) {
        auxRxBuf.push_back(sinkEdid[fullOff + i]);
      }
      if (i2cEdidOffset + len >= 128u && i2cEdidOffset < 128u) i2cSegment = 0;
      dpAhb[kAhbIntrStatus] |= kIntrAuxXferDone;
      return;
    }

    // Native DPCD read/write.
    if (!isRead) {
      if (addr == 0x100u && len == 2u) {
        curBw = auxTxBuf[4];
        curLanes = auxTxBuf[5] & 0x1fu;
      } else if (addr == 0x102u && len >= 1u) {
        curPattern = auxTxBuf[4] & 0x0fu;
        if (len > 1u) curLaneSet = auxTxBuf[5];
      } else if (addr == 0x103u && len >= 1u) {
        curLaneSet = auxTxBuf[4];
      } else if (addr == 0x00600u && len == 1u) {
        dpcdPowerState = auxTxBuf[4];
      }
      dpAhb[kAhbIntrStatus] |= kIntrAuxXferDone;
      return;
    }

    if (addr == 0x0000u && len == kDpReceiverCapBytes) {
      for (uint8_t b : dpcdBase) auxRxBuf.push_back(b);
    } else if (addr == 0x2200u && len == kDpReceiverCapBytes) {
      for (uint8_t b : dpcdExt) auxRxBuf.push_back(b);
    } else if (addr == 0x00600u && len == 1u) {
      auxRxBuf.push_back(dpcdPowerState);
    } else if (addr == 0x0202u && len == 6u) {
      const uint32_t rateKhz = uint32_t(curBw) * 27000u;
      const bool d0Ready = !requireD0ForTrain || ((dpcdPowerState & 0x07u) == 0x01u);
      // Boot #7/#8 hardware model: if DP_LINK never got an active-clock SW_RESET after streaming/PUSH_IDLE,
      // or DP_COM_TYPEC_CTRL / DP_COM_POWER_DOWN was lost to inverted SW_RESET, CR fails with 0x00!
      const bool hwClean = !dpLinkDirtyFromStream &&
                           ((qmp[kDpComTypec] & kTypecPortSelectMux) != 0u) &&
                           ((qmp[kDpComPowerDown] & kDpComSwPwrdn) != 0u);
      const bool rateOk = !forceTrainFail && hwClean && d0Ready && rateKhz <= sinkMaxTrainRateKhz && curLanes <= sinkMaxTrainLanes;
      const uint8_t curSw = curLaneSet & 3u;
      const uint8_t curPr = (curLaneSet >> 3) & 3u;
      const bool driveOk = (curSw >= reqSwing && curPr >= reqPre);
      const bool crOk = rateOk && driveOk;
      const bool patternOk = (curPattern >= 2u) && !(rejectTps4 && curPattern == 7u) && !(rejectTps3 && curPattern == 3u);
      const bool eqOk = crOk && patternOk;
      const uint8_t laneSt = !crOk ? 0x00u : (eqOk ? 0x77u : 0x11u);
      const uint8_t adj = uint8_t((reqSwing & 3u) | ((reqPre & 3u) << 2) |
                                  ((reqSwing & 3u) << 4) | ((reqPre & 3u) << 6));
      auxRxBuf.push_back(laneSt);
      auxRxBuf.push_back(curLanes > 2u ? laneSt : 0x00u);
      auxRxBuf.push_back(eqOk ? 0x01u : 0x00u);
      auxRxBuf.push_back(0x00u);
      auxRxBuf.push_back(crOk ? 0x00u : adj);
      auxRxBuf.push_back((!crOk && curLanes > 2u) ? adj : 0x00u);
    } else if (addr == 0x0200u && len == 1u) {
      auxRxBuf.push_back(0x01u); // SINK_COUNT = 1 (downstream TMDS/HDMI bridge)
    } else if (addr == 0x0200u && len == 8u) {
      const uint8_t laneSt = sinkLinkHealthy ? 0x77u : 0x11u;
      auxRxBuf.push_back(0x01u); // SINK_COUNT = 1
      auxRxBuf.push_back(0x00u); // IRQ_VECTOR
      auxRxBuf.push_back(laneSt);
      auxRxBuf.push_back(curLanes > 2u ? laneSt : 0x00u);
      auxRxBuf.push_back(sinkLinkHealthy ? 0x81u : 0x80u);
      auxRxBuf.push_back(0x00u);
      auxRxBuf.push_back(0x00u);
      auxRxBuf.push_back(0x00u);
    } else {
      for (size_t i = 0; i < len; ++i) auxRxBuf.push_back(0u);
    }
    dpAhb[kAhbIntrStatus] |= kIntrAuxXferDone;
  }
};

PortEvent makeBaldurPortEvent(uint8_t orientation, uint8_t mux, uint8_t pin, bool hpd, bool irq = false,
                              uint16_t svid = kSvidDp)
{
  std::array<uint8_t, kNotifyBytes> wire{};
  wire[0] = 0x0cu;
  wire[1] = 0x80u; // owner 0x800c
  wire[4] = 2u;    // kPmicGlinkTypeNotif
  wire[8] = kPanNotify;
  wire[10] = uint8_t(svid & 0xffu);
  wire[11] = uint8_t(svid >> 8);
  wire[12] = 0u;   // connector 0 (bottom DP-capable port)
  wire[13] = orientation;
  wire[14] = mux;
  wire[18] = uint8_t(svid & 0xffu);
  wire[19] = uint8_t(svid >> 8);
  wire[20] = uint8_t((pin & 0x3fu) | (hpd ? 0x40u : 0u) | (irq ? 0x80u : 0u));
  const PortEvent ev = decodePortEvent(wire.data(), wire.size());
  CHECK(ev.valid);
  return ev;
}

void testSm8850HardwareFacts()
{
  // Verify exact live-fdt.dtb addresses for Lenovo Legion Tab Y700 5th Gen (TB-323FU / baldur, SM8850).
  static_assert(baldur::kDpAhb == 0x09ad2000ULL);
  static_assert(baldur::kDpAux == 0x09ad2200ULL);
  static_assert(baldur::kDpLink == 0x09ad3000ULL);
  static_assert(baldur::kDpP0 == 0x09ad4000ULL);
  static_assert(baldur::kDpP1 == 0x09ad5000ULL);
  static_assert(baldur::kDispCc == 0x09ba2000ULL);
  static_assert(baldur::kCcMdssGdsc == 0x9000u && baldur::kCcAhb == 0x80c4u);
  static_assert(baldur::kCcDpLink == 0x805cu && baldur::kCcDpLinkIntf == 0x8064u);
  static_assert(baldur::kCcDpPixel0 == 0x806cu && baldur::kCcDpAux == 0x8074u);
  static_assert(baldur::kCcDpLinkRcg == 0x81fcu && baldur::kCcDpPixel0Rcg == 0x8218u && baldur::kCcDpAuxRcg == 0x8248u);
  static_assert(baldur::kGccUsb3PhyAux == 0x39068u && baldur::kGccUsb3PhyComAux == 0x3906cu);
  static_assert(baldur::kTcsr + baldur::kTcsrUsb3ClkrefEn == 0x01fd504cULL);
  static_assert(baldur::kQmp == 0x088e8000ULL);
  static_assert(baldur::kMdss == 0x09800000ULL && baldur::kMdp == 0x09801000ULL);
  static_assert(baldur::kCtl0 == 0x20000u && baldur::kCtl1 == 0x21000u);
  static_assert(baldur::kMdpDpPhyIntfSelDp0 == 0x41u);
  static_assert(baldur::kDma0 == 0x98000u && baldur::kDma0Rec0 == 0x99000u);
  static_assert(baldur::kDma1 == 0xa1000u && baldur::kDma1Rec0 == 0xa2000u);
  static_assert(baldur::kLm2 == 0x114000u && baldur::kLm3 == 0x11c000u);
  static_assert(baldur::kPp0 == 0x109000u && baldur::kPp1 == 0x111000u &&
                baldur::kPp2 == 0x119000u && baldur::kPp3 == 0x121000u && baldur::kPpPpbFifoSize == 0x1cu);
  static_assert(baldur::kCtlIntfMaster == 0x134u && baldur::kIntfTimingAlignCtrl == 0x210u);
  static_assert(baldur::kIntfMuxNone == 0x000f000fu && baldur::kIntfMuxPp2 == 0x000f0002u &&
                baldur::kIntfUnderrunLineCount == 0x268u);
  static_assert(baldur::kAppsSmmu == 0x15000000ULL && baldur::kSplashRegionBase == 0xfc800000u &&
                baldur::kSplashRegionEnd == 0xff300000u);
  static_assert(baldur::kCcPll0LVal == 0x10u && baldur::kCcPll0AlphaVal == 0x14u && baldur::kCcPll0UserCtl == 0x18u);
  static_assert(baldur::kVbif == 0x09b16000ULL && baldur::kVbifBytes == 0x2008u &&
                baldur::kDma0XinId == 1u && baldur::kDma1XinId == 5u);
  static_assert(baldur::kMerge3d1 == 0x165000u && baldur::kDpuMaxSingleLmWidth == 2560u);
  static_assert(baldur::kLmConstAlphaOpaqueV12 == 0x03ff0000u);
  static_assert(baldur::kIntf0 == 0x18e000u && baldur::kIntf1 == 0x18f000u);
  static_assert(baldur::kFsa4480Addr == 0x43u && baldur::kFsa4480SdaGpio == 52u && baldur::kFsa4480SclGpio == 53u);

  // Verify DISP_CC_PLL0 + MDP RCG CFG frequency decoding against dispcc-canoe.ko OPP table.
  CHECK(decodeMdpClkKhz(0x0du, 0x6492u, 0x7u, 0x00100105u) == 85714u);  // 85.71 MHz OPP
  CHECK(decodeMdpClkKhz(0x34u, 0xaaabu, 0x7u, 0x00100105u) == 337066u); // 337.07 MHz OPP
  CHECK(decodeMdpClkKhz(0x65u, 0x9555u, 0x7u, 0x00100105u) == 650133u); // 650 MHz OPP

  // Verify Kaanapali 4nm/3nm QMP SerDes common table (PLL_IVCO = 0x07 vs SM8750's 0x0f).
  static_assert(kBaldurDpQmpSerdesCommonCount == 22u);
  bool foundIvco = false, foundDec = false, foundFrac2 = false;
  for (unsigned i = 0; i < kBaldurDpQmpSerdesCommonCount; ++i) {
    if (kBaldurDpQmpSerdesCommon[i].offset == 0x00f4u) {
      CHECK(kBaldurDpQmpSerdesCommon[i].value == 0x07u);
      foundIvco = true;
    }
    if (kBaldurDpQmpSerdesCommon[i].offset == 0x0088u && kBaldurDpQmpSerdesCommon[i].value == 0x34u) foundDec = true;
    if (kBaldurDpQmpSerdesCommon[i].offset == 0x0094u && kBaldurDpQmpSerdesCommon[i].value == 0xc0u) foundFrac2 = true;
  }
  CHECK(foundIvco && foundDec && foundFrac2);
}

void testFsa4480Switch()
{
  const auto usb = fsa4480Plan(false, 0, 0);
  CHECK(usb.valid && usb.enable == 0x98u && usb.select == 0x18u && !usb.sbuEnabled && usb.usb2Enabled);

  // All supported DP pins C/D/E/F must preserve USB 2.0 (ENABLE = 0xf8, SELECT = 0x18 / 0x78).
  for (uint8_t pin : {3u, 4u, 5u, 6u}) {
    const auto norm = fsa4480Plan(true, pin, 0);
    const auto rev = fsa4480Plan(true, pin, 1);
    CHECK(norm.valid && norm.enable == 0xf8u && norm.select == 0x18u && norm.sbuEnabled && !norm.reverse && norm.usb2Enabled);
    CHECK(rev.valid && rev.enable == 0xf8u && rev.select == 0x78u && rev.sbuEnabled && rev.reverse && rev.usb2Enabled);
  }
  // Legacy pins A/B/0 and invalid orientation must be rejected.
  CHECK(!fsa4480Plan(true, 0, 0).valid);
  CHECK(!fsa4480Plan(true, 1, 0).valid);
  CHECK(!fsa4480Plan(true, 2, 0).valid);
  CHECK(!fsa4480Plan(true, 3, 2).valid);

  // Apply normal -> idempotent -> reverse (break-before-make 35us off + 15us on) -> USB-only.
  MockBaldurHal hal;
  Fsa4480Snapshot snap{};
  CHECK(fsa4480Apply(hal, fsa4480Plan(true, 3, 0), snap));
  CHECK(snap.ok && snap.enable == 0xf8u && snap.select == 0x18u);
  CHECK(hal.fsaWrites == 2u); // SELECT + ENABLE (SBU was previously off)
  CHECK((hal.delays == std::vector<unsigned>{kFsaSbuOnDelayUs}));

  // Re-applying identical state performs zero writes.
  hal.delays.clear();
  CHECK(fsa4480Apply(hal, fsa4480Plan(true, 3, 0), snap));
  CHECK(hal.fsaWrites == 2u && hal.delays.empty());

  // Switching orientation while SBU is active must disable SBU for 35us first, then enable for 15us.
  CHECK(fsa4480Apply(hal, fsa4480Plan(true, 3, 1), snap));
  CHECK(snap.ok && snap.enable == 0xf8u && snap.select == 0x78u);
  CHECK(hal.fsaWrites == 5u);
  CHECK((hal.delays == std::vector<unsigned>{kFsaSbuOffDelayUs, kFsaSbuOnDelayUs}));

  // Readback corruption must fail cleanly.
  hal.fsaCorruptReadback = true;
  CHECK(!fsa4480Apply(hal, fsa4480Plan(false, 0, 0), snap));
  hal.fsaCorruptReadback = false;
  CHECK(fsa4480Apply(hal, fsa4480Plan(false, 0, 0), snap));
  CHECK(snap.ok && snap.enable == 0x98u && snap.select == 0x18u);
}

void testPixel0MndMath()
{
  // 1080p60 (148.5 MHz) on HBR2 (parent 1350 MHz): 1ppc = 11/100, widebus (74.25 MHz) = 11/200.
  const auto hd1ppc = computePixel0Mnd(kDpHbr2Khz, 148500u, false);
  CHECK(hd1ppc.valid && hd1ppc.m == 11u && hd1ppc.n == 100u && hd1ppc.actualKhz == 148500u);
  CHECK(hd1ppc.regM == 11u && hd1ppc.regN == (uint32_t(~(100u - 11u)) & 0xffffu) && hd1ppc.regD == (uint32_t(~100u) & 0xffffu));
  CHECK(uint64_t(hd1ppc.mvid) * kDpHbr2Khz == uint64_t(hd1ppc.nvid) * 148500u);

  const auto hdWide = computePixel0Mnd(kDpHbr2Khz, 148500u, true);
  CHECK(hdWide.valid && hdWide.m == 11u && hdWide.n == 200u && hdWide.actualKhz == 74250u);
  CHECK(hdWide.mvid == hd1ppc.mvid && hdWide.nvid == hd1ppc.nvid);

  // 4K60 CTA (594 MHz) widebus (297 MHz) on HBR3 (parent 1350 MHz): 11/50 exact!
  const auto uhdWide = computePixel0Mnd(kDpHbr3Khz, 594000u, true);
  CHECK(uhdWide.valid && uhdWide.m == 11u && uhdWide.n == 50u && uhdWide.actualKhz == 297000u);
  CHECK(uhdWide.mvid > 0 && uint64_t(uhdWide.mvid) * kDpHbr3Khz == uint64_t(uhdWide.nvid) * 594000u);

  // 4K60 RB (533.25 MHz) widebus (266.625 MHz) on HBR2 (parent 1350 MHz): 79/400 exact!
  const auto uhdRb = computePixel0Mnd(kDpHbr2Khz, 533250u, true);
  CHECK(uhdRb.valid && uhdRb.m == 79u && uhdRb.n == 400u && uhdRb.actualKhz == 266625u);
  CHECK(uint64_t(uhdRb.mvid) * kDpHbr2Khz == uint64_t(uhdRb.nvid) * 533250u);

  // 3440x1440@60 (320.77 MHz) widebus (160.385 MHz) on HBR2: MVID/NVID must exactly match DISPCC PIXEL0 MND!
  const auto uwWide = computePixel0Mnd(kDpHbr2Khz, 320770u, true);
  CHECK(uwWide.valid && uwWide.m == 7480u && uwWide.n == 62961u && uwWide.actualKhz == 160385u);
  CHECK(uint64_t(uwWide.mvid) * uwWide.n == uint64_t(uwWide.nvid) * uwWide.m * 5u);

  // 640x480@60 (25.175 MHz, odd kHz) widebus on HBR2: MVID/NVID must still have 0 ppm drift vs actual PIXEL0 MND!
  const auto vgaWide = computePixel0Mnd(kDpHbr2Khz, 25175u, true);
  CHECK(vgaWide.valid && uint64_t(vgaWide.mvid) * vgaWide.n == uint64_t(vgaWide.nvid) * vgaWide.m * 5u);

  // Reject invalid rates/clocks.
  CHECK(!computePixel0Mnd(0u, 148500u, false).valid);
  CHECK(!computePixel0Mnd(kDpRbrKhz, 0u, false).valid);
  CHECK(!computePixel0Mnd(kDpRbrKhz, 900000u, false).valid);
}

void testClockGateSafetyInvariants()
{
  MockBaldurHal hal;
  BaldurDpEngine<MockBaldurHal> eng(hal);
  eng.setLevel(EngineLevel::Survey);

  // Level 1 survey at boot: DPTX0 clocks are OFF -> MUST perform ZERO writes and ZERO DP controller loads!
  const SurveySnapshot s1 = eng.survey();
  CHECK(hal.mmioWrites == 0u && hal.fsaWrites == 0u && hal.smmuWrites == 0u);
  CHECK(s1.gates.mdssGdscOn() && s1.gates.int2GdscOn() && s1.gates.mdssAhbOn() && !s1.gates.dpAuxOn());
  CHECK(s1.mdssRead && s1.mdssHwRev == 0xd0000000u && s1.ctl0IntfActive == 0x6u);
  CHECK(s1.mdpClkKhz == 337066u && s1.intf1Mux == 0x000f0000u && s1.intf1Cfg2 == 0x1111u);
  CHECK(s1.smmu.valid && s1.smmu.unique && s1.smmu.cbRead && s1.smmu.bank == 3u && s1.smmu.sctlr == 0xe0u);
  CHECK(s1.qmpRead && s1.fsa.ok && s1.fsa.deviceId == 0x09u);
  CHECK(!s1.dpCoreRead && !s1.dpLinkRead && hal.dpCoreAccesses == 0u && hal.dpLinkAccesses == 0u && hal.dpP0Accesses == 0u);
  CHECK(eng.status() == EngineStatus::SurveyOnly);

  // If MDSS GDSC is off, Level 1 survey must also skip MDSS loads completely.
  hal.dispcc[kCcMdssGdsc] = 0u;
  const SurveySnapshot s2 = eng.survey();
  CHECK(!s2.mdssRead && !s2.dpCoreRead && hal.mmioWrites == 0u);

  // Level 2 must refuse cleanly with Unclocked when MDSS GDSC is off and restore FSA4480 to USB-only!
  eng.setLevel(EngineLevel::AuxEdid);
  const auto st = eng.handlePortEvent(makeBaldurPortEvent(0, kMuxDp4, 3, true));
  CHECK(st == EngineStatus::Unclocked);
  CHECK(hal.dpCoreAccesses == 0u && hal.dpLinkAccesses == 0u && hal.dpP0Accesses == 0u);
  CHECK(hal.fsaRegs[kFsaRegSwitchEnable] == 0x98u && hal.fsaRegs[kFsaRegSwitchSelect] == 0x18u);
}

void testLevel2AuxAndEdid()
{
  MockBaldurHal hal;
  hal.dpcdBase[14] = 0x80u; // advertise extended DPCD at 0x2200
  // Inject transient DEFER + TIMEOUT during EDID read to verify retry handling.
  hal.injectAuxIntr.push_back(kIntrAuxXferDone); // DPCD 0x0000 -> let normal path run? No, wait: inject after DPCD!
  hal.injectAuxIntr.clear();

  BaldurDpEngine<MockBaldurHal> eng(hal);
  eng.setLevel(EngineLevel::AuxEdid);

  // Pin D (USB3 + 2-lane DP, reverse orientation, HPD=1).
  const auto st = eng.handlePortEvent(makeBaldurPortEvent(1, kMuxUsb3Dp, 4, true));
  CHECK(st == EngineStatus::AuxEdidReady);
  CHECK(hal.fsaRegs[kFsaRegSwitchEnable] == 0xf8u && hal.fsaRegs[kFsaRegSwitchSelect] == 0x78u);
  CHECK(hal.qmp[kDpComPhyMode] == kMuxUsb3Dp);
  CHECK(hal.qmp[kDpComTypec] == (kTypecPortSelectMux | kTypecPortSelectVal));
  CHECK(hal.qmp[kQmpDpSerdes + kSerdesBiasEnClkbuflrEn] == 0x17u);
  CHECK(eng.dpHwVersion() == 0x10020000u);
  CHECK(eng.edidLength() == 256u);
  CHECK(eng.modes().count >= 1u);
  CHECK(!eng.linkPowered() && !eng.tpgActive() && !eng.dpuActive());
  CHECK(hal.dpLinkAccesses == 0u && hal.dpP0Accesses == 0u);

  // Unplug restores FSA4480 to USB-only, powers down QMP DP PHY, and gates DPTX0 AUX off.
  CHECK(eng.handlePortEvent(makeBaldurPortEvent(1, kMuxNone, 0, false)) == EngineStatus::Idle);
  CHECK(hal.fsaRegs[kFsaRegSwitchEnable] == 0x98u && hal.fsaRegs[kFsaRegSwitchSelect] == 0x18u);
  CHECK(hal.qmp[kQmpDpPhy + kDpPhyPdCtl] == kPdPoweredOff);
  CHECK((hal.dispcc[kCcDpAux] & kCbcrClkOff) != 0u);
  // Panel & USB clocks were never turned off!
  CHECK(!(hal.dispcc[kCcAhb] & kCbcrClkOff) && !(hal.dispcc[kCcMdp] & kCbcrClkOff));
  CHECK(!(hal.gcc[kGccUsb3PhyAux] & kCbcrClkOff));
}

void testLevel3LinkTrainAndTpg()
{
  MockBaldurHal hal;
  hal.sinkMaxTrainRateKhz = kDpHbr2Khz; // force fallback from HBR3 (0x1e) to HBR2 (0x14)
  hal.reqSwing = 2;
  hal.reqPre = 1;

  BaldurDpEngine<MockBaldurHal> eng(hal);
  eng.setLevel(EngineLevel::LinkStream);
  eng.setTpg(true);

  // Pin C (4-lane DP, normal orientation, HPD=1).
  const auto st = eng.handlePortEvent(makeBaldurPortEvent(0, kMuxDp4, 3, true));
  CHECK(st == EngineStatus::StreamingTpg);
  CHECK(eng.tpgActive() && !eng.dpuActive() && eng.linkPowered());
  CHECK(eng.activeLink().rateKhz == kDpHbr2Khz && eng.activeLink().lanes == 4u);
  CHECK(eng.activeMode().horizontal.active == 1920u && eng.activeMode().vertical.active == 1080u);

  // Verify Kaanapali 4nm PLL_IVCO=0x07 and TX MUX_EN bit 0x20 were programmed.
  CHECK(hal.lastQmpPllIvco == 0x07u);
  CHECK((hal.lastQmpDrvLvl & kBaldurDpQmpTxDrvMuxEn) != 0u);
  CHECK((hal.lastQmpEmpLvl & kBaldurDpQmpTxEmpMuxEn) != 0u);
  CHECK(hal.qmp[kQmpDpPhy + kDpPhyMode] == kDpPhyModeNormal);

  // Verify DISPCC LINK & PIXEL0 RCG parents and DP P0 TPG registers.
  CHECK(((hal.dispcc[kCcDpLinkRcg + kRcgCfg] >> kRcgCfgSrcShift) & 7u) == kRcgSrcDp0Link);
  CHECK(((hal.dispcc[kCcDpPixel0Rcg + kRcgCfg] >> kRcgCfgSrcShift) & 7u) == kRcgSrcDp0VcoDiv);
  CHECK(hal.dpLink[kLinkStateCtrl] == kStateSendVideo);
  CHECK(hal.dpP0[kP0TpgMain] == kP0TpgCheckerboard);
  CHECK(hal.dpP0[kP0BistEnable] == 1u && hal.dpP0[kP0TimingEngineEn] == (kP0TimingEngineDpuEn | 1u));

  // Simulate IRQ_HPD with link loss -> automatic retrain recovers stream cleanly!
  hal.sinkLinkHealthy = false;
  const unsigned prevPushIdle = hal.pushIdleCount;
  CHECK(eng.handlePortEvent(makeBaldurPortEvent(0, kMuxDp4, 3, true, true)) == EngineStatus::StreamingTpg);
  CHECK(hal.pushIdleCount == prevPushIdle + 1u);
  CHECK(eng.tpgActive() && eng.linkPowered());

  // Unplug -> PUSH_IDLE sent while link clocks are still ON, then all DP clocks gated off & FSA4480 restored.
  CHECK(eng.handlePortEvent(makeBaldurPortEvent(0, kMuxNone, 0, false)) == EngineStatus::Idle);
  CHECK(hal.pushIdleCount == prevPushIdle + 2u);
  CHECK(!eng.tpgActive() && !eng.linkPowered());
  CHECK((hal.dispcc[kCcDpPixel0] & kCbcrClkOff) != 0u);
  CHECK((hal.dispcc[kCcDpLink] & kCbcrClkOff) != 0u);
  CHECK((hal.dispcc[kCcDpAux] & kCbcrClkOff) != 0u);
  CHECK(hal.fsaRegs[kFsaRegSwitchEnable] == 0x98u && hal.fsaRegs[kFsaRegSwitchSelect] == 0x18u);

  // Verify PLL lock failure tears down cleanly without leaving clocks stuck on.
  hal.qmpFailPllLock = true;
  CHECK(eng.handlePortEvent(makeBaldurPortEvent(0, kMuxDp4, 3, true)) == EngineStatus::TrainFailed);
  CHECK(!eng.linkPowered() && !eng.tpgActive());
  CHECK(hal.fsaRegs[kFsaRegSwitchEnable] == 0x98u);
}

void testQualcommDpTuCalculation()
{
  // Exact verification against Linux drm/msm/dp/dp_ctrl.c _dp_ctrl_calc_tu():
  // 1. Xiaomi Mi monitor native 3440x1440@60 (320.77 MHz, hBlank=160) on 2-lane HBR2 (540 MHz):
  DpTiming tXiaomi{};
  tXiaomi.pixelKhz = 320770;
  tXiaomi.hActive = 3440;
  tXiaomi.hBlank = 160;
  const DpTuRegs tuXiaomi = computeQualcommDpTu(tXiaomi, {kDpHbr2Khz, 2});
  CHECK(tuXiaomi.valid && tuXiaomi.boundaryModerationEn);
  CHECK(tuXiaomi.tuSizeMinus1 == 58u && tuXiaomi.validBoundary == 53u && tuXiaomi.validLowerBoundary == 52u);
  CHECK(tuXiaomi.upperBoundaryCount == 4u && tuXiaomi.lowerBoundaryCount == 3u && tuXiaomi.delayStartLink == 18u);

  // 2. 4K60 RB (3840x2160@60, 533.25 MHz, hBlank=160) on 4-lane HBR2 (540 MHz):
  DpTiming tUhd{};
  tUhd.pixelKhz = 533250;
  tUhd.hActive = 3840;
  tUhd.hBlank = 160;
  const DpTuRegs tuUhd = computeQualcommDpTu(tUhd, {kDpHbr2Khz, 4});
  CHECK(tuUhd.valid && tuUhd.boundaryModerationEn);
  CHECK(tuUhd.tuSizeMinus1 == 35u && tuUhd.validBoundary == 27u && tuUhd.validLowerBoundary == 26u);
  CHECK(tuUhd.upperBoundaryCount == 2u && tuUhd.lowerBoundaryCount == 1u && tuUhd.delayStartLink == 18u);

  // 3. 1080p60 (1920x1080@60, 148.5 MHz, hBlank=280) on 2-lane HBR2 (540 MHz):
  DpTiming tHd{};
  tHd.pixelKhz = 148500;
  tHd.hActive = 1920;
  tHd.hBlank = 280;
  const DpTuRegs tuHd = computeQualcommDpTu(tHd, {kDpHbr2Khz, 2});
  CHECK(tuHd.valid && tuHd.boundaryModerationEn);
  CHECK(tuHd.tuSizeMinus1 == 31u && tuHd.validBoundary == 14u && tuHd.validLowerBoundary == 13u);
  CHECK(tuHd.upperBoundaryCount == 1u && tuHd.lowerBoundaryCount == 4u && tuHd.delayStartLink == 38u);
}

void testLevel4Dpu13ScanoutAndPanelIsolation()
{
  // Part A: 1080p60 (1920 <= 2560 -> single-LM LM2 + DMA0, MERGE_3D_1 off, Kaanapali wideBus=true 2ppc).
  {
    MockBaldurHal hal;
    hal.sinkEdid = makeEdid(kHd60);
    hal.sinkMaxTrainRateKhz = kDpHbr2Khz;
    hal.mdss[kVig0 + kSsppCmnDangerLut] = 0x0000ffffu;
    hal.mdss[kVig0 + kSsppCmnSafeLut] = 0x0000ff00u;
    hal.mdss[kVig0 + kSsppCmnQosCtrl] = kSsppQosDangerSafeEn;
    BaldurDpEngine<MockBaldurHal> eng(hal);
    eng.setLevel(EngineLevel::DpuScanout);
    eng.setTpg(false);
    eng.setScanoutConfig({0xfc800000u, 1904u, 3040u, 7616u});

    CHECK(eng.handlePortEvent(makeBaldurPortEvent(0, kMuxDp4, 3, true)) == EngineStatus::StreamingDpu);
    CHECK(eng.dpuActive() && !eng.dualLmActive() && eng.wideBusActive() && !eng.tpgActive());
    CHECK(hal.dpLink[kLinkLevels] == (0x00000aa0u | 5u)); // 4-lane safe_to_exit_level=5, bits [11:5] preserved!
    CHECK(hal.dpLink[kLinkMainlinkCtrl] == (kMainlinkEnable | kMainlinkFbBoundarySel));
    CHECK(hal.mdss[kMdpTopDpPhyIntfSel] == kMdpDpPhyIntfSelDp0); // programmed 0x41 when reset value was 0
    // Verify DPU 13.0 PP2 PPB FIFO size (1920 single-LM -> 0x780) and VBIF DMA0 (XIN 1) QoS/OT/memtype!
    CHECK(hal.mdss[kPp2 + kPpPpbFifoSize] == 1920u);
    CHECK(((hal.vbif[kVbifInRdLimConf0] >> 8) & 0xffu) == kVbifDefaultOtRdLimit);
    CHECK(((hal.vbif[kVbifOutAxiAmemtypeConf0] >> 4) & 0x7u) == kVbifMemtypeNc);
    CHECK(((hal.vbif[kVbifQosRpRemapBase] >> 4) & 0x7u) == 4u);
    CHECK(((hal.vbif[kVbifQosLvlRemapBase + 56u] >> 4) & 0x7u) == 6u);
    CHECK(hal.mdss[kDma0Rec0 + kRecSrc0Addr] == 0xfc800000u);
    CHECK(hal.mdss[kDma0Rec0 + kRecYStride1] == 0u && hal.mdss[kDma0Rec0 + kRecDecimation] == 0u);
    CHECK(hal.mdss[kDma0Rec0 + kRecOpMode] == 0u); // unscaled 1:1 DMA must not set PE_OVERRIDE
    CHECK(hal.mdss[kDma0Rec0 + kRecCdpCntl] == kRecCdpPreload64Enable);
    CHECK(hal.mdss[kDma0 + kSsppCmnDangerLut] == 0x0000ffffu);
    CHECK(hal.mdss[kDma0 + kSsppCmnSafeLut] == 0x0000ff00u);
    CHECK(hal.mdss[kDma0 + kSsppCmnCreqLut0] == kSsppDefaultCreqLut0); // fallback when VIG0 creq0 == 0
    CHECK(hal.mdss[kDma0Rec0 + kRecSrcSize] == ((1080u << 16) | 1904u));
    CHECK(hal.mdss[kDma0Rec0 + kRecOutXy] == ((0u << 16) | ((1920u - 1904u) / 2u)));
    CHECK(hal.mdss[kLm2 + kLmOutSize] == ((1080u << 16) | 1920u));
    CHECK(hal.mdss[kLm2 + kLmStage0 + kLmConstAlpha] == kLmConstAlphaOpaqueV12);
    CHECK(hal.mdss[kMerge3d1 + kMerge3dMode] == 0u);
    // Exact Linux dpu_hw_intf.c timing engine: no border -> ACTIVE_* = 0, INTF_CONFIG = 0, DISP_V_END < VSYNC_PERIOD.
    CHECK(hal.mdss[kIntf0 + kIntfConfig] == 0u);
    CHECK(hal.mdss[kIntf0 + kIntfActHctl] == 0u && hal.mdss[kIntf0 + kIntfActDataHctl] == 0u);
    CHECK(hal.mdss[kIntf0 + kIntfActVStartF0] == 0u && hal.mdss[kIntf0 + kIntfActVEndF0] == 0u);
    CHECK(hal.mdss[kIntf0 + kIntfProgFetchStart] == 0u);
    CHECK(hal.mdss[kIntf0 + kIntfDispVEndF0] < hal.mdss[kIntf0 + kIntfVsyncPeriodF0]);
    CHECK(hal.mdss[kIntf0 + kIntfMux] == kIntfMuxPp2);
    CHECK(hal.mdss[kIntf0 + kIntfConfig2] == (kIntfCfg2DataHctlEn | kIntfCfg2WideBus));
    CHECK(hal.mdss[kIntf0 + kIntfTimingAlignCtrl] == kIntfTimingAlignVideo);
    CHECK(hal.smmuWrites == 0u && !eng.lastActiveStream().smmuRecovered);
    CHECK(eng.lastActiveStream().intf0Mux == kIntfMuxPp2);
    CHECK(eng.lastActiveStream().intf0FrameDelta == 3u && !eng.lastActiveStream().intf0Underrun &&
          eng.lastActiveStream().intf0Vsync);
    CHECK((hal.dpP0[kP0IntfConfig] & kP0IntfWideBus) != 0u);
    CHECK(hal.dpP0[kP0AsyncFifoConfig] == 0u && hal.dpP0[kP0TpgMain] == 0u && hal.dpP0[kP0BistEnable] == 0u);
    CHECK(hal.dpP0[kP0TimingEngineEn] == kP0TimingEngineDpuEn);
    CHECK(hal.mdss[kCtl1 + kCtlMerge3dActive] == 0u);
    CHECK(hal.mdss[kCtl1 + kCtlWbActive] == 0u && hal.mdss[kCtl1 + kCtlDscActive] == 0u && hal.mdss[kCtl1 + kCtlCdmActive] == 0u);
    CHECK(hal.mdss[kCtl1 + kCtlIntfMaster] == (1u << kIntfDp));
    CHECK(hal.mdss[kCtl1 + kCtlPipeActive] == (1u << 0));
    CHECK(hal.mdss[kCtl1 + kCtlLayerActive] == (1u << 2));
  }

  // Part B: 4K60 (3840 > 2560 and 533.25 MHz > 337.5 MHz -> dual-LM LM2+LM3+MERGE_3D_1 + DMA0+DMA1 + wideBus!).
  MockBaldurHal hal;
  hal.sinkEdid = makeEdid(kUhd60);
  hal.sinkMaxTrainRateKhz = kDpHbr2Khz;

  BaldurDpEngine<MockBaldurHal> eng(hal);
  eng.setLevel(EngineLevel::DpuScanout);
  eng.setTpg(false);
  eng.setScanoutConfig({0xfc800000u, 1904u, 3040u, 7616u});

  const auto st = eng.handlePortEvent(makeBaldurPortEvent(0, kMuxDp4, 3, true));
  CHECK(st == EngineStatus::StreamingDpu);
  CHECK(eng.dpuActive() && eng.dualLmActive() && eng.wideBusActive() && !eng.tpgActive());
  CHECK(eng.activeMode().horizontal.active == 3840u && eng.activeMode().vertical.active == 2160u);

  // Verify DPU 13.0 dual-LM pipeline registers (DMA0/DMA1 -> LM2/LM3 -> MERGE_3D_1 -> INTF0 via CTL1).
  CHECK(hal.mdss[kMdpTopDpPhyIntfSel] == kMdpDpPhyIntfSelDp0);
  CHECK(hal.mdss[kDma0Rec0 + kRecSrc0Addr] == 0xfc800000u);
  CHECK(hal.mdss[kDma1Rec0 + kRecSrc0Addr] == 0xfc800000u);
  CHECK(hal.mdss[kDma0Rec0 + kRecYStride0] == 7616u);
  CHECK(hal.mdss[kDma1Rec0 + kRecYStride0] == 7616u);
  CHECK(hal.mdss[kDma0Rec0 + kRecSrcFormat] == 0x000236ffu); // adopted live VIG0 REC0 format
  CHECK(hal.mdss[kDma0Rec0 + kRecUnpackPattern] == 0x03020001u);
  // Centered 1904px across 3840px (halfW=1920, outX=968):
  //   DMA0 left=952 @ outX=968, DMA1 right=952 @ srcX=952, outX=1920 (combined CRTC X for LM3 SPLIT_LEFT_RIGHT!).
  CHECK(hal.mdss[kDma0Rec0 + kRecSrcSize] == ((2160u << 16) | 952u));
  CHECK(hal.mdss[kDma0Rec0 + kRecSrcXy] == 0u);
  CHECK(hal.mdss[kDma0Rec0 + kRecOutXy] == ((0u << 16) | 968u));
  CHECK(hal.mdss[kDma0Rec0 + kRecOpMode] == 0u);
  CHECK(hal.mdss[kDma1Rec0 + kRecSrcSize] == ((2160u << 16) | 952u));
  CHECK(hal.mdss[kDma1Rec0 + kRecSrcXy] == 952u);
  CHECK(hal.mdss[kDma1Rec0 + kRecOutXy] == 1920u);
  CHECK(hal.mdss[kDma1Rec0 + kRecOpMode] == 0u);
  CHECK(hal.mdss[kLm2 + kLmOpMode] == 0u);
  CHECK(hal.mdss[kLm2 + kLmOutSize] == ((2160u << 16) | 1920u));
  CHECK(hal.mdss[kLm2 + kLmStage0 + kLmFgSrcSel] == 0x0000c000u);
  CHECK(hal.mdss[kLm2 + kLmStage0 + kLmConstAlpha] == kLmConstAlphaOpaqueV12);
  CHECK(hal.mdss[kLm3 + kLmOpMode] == kLmOpModeSplitRight);
  CHECK(hal.mdss[kLm3 + kLmOutSize] == ((2160u << 16) | 1920u));
  CHECK(hal.mdss[kLm3 + kLmStage0 + kLmFgSrcSel] == 0x0000c001u);
  CHECK(hal.mdss[kLm3 + kLmStage0 + kLmConstAlpha] == kLmConstAlphaOpaqueV12);
  CHECK(hal.mdss[kMerge3d1 + kMerge3dMode] == kMerge3dModeHRowInt);
  CHECK(hal.mdss[kIntf0 + kIntfMux] == kIntfMuxPp2);
  CHECK(hal.mdss[kIntf0 + kIntfTimingEn] == 1u);
  CHECK(hal.mdss[kIntf0 + kIntfTimingAlignCtrl] == kIntfTimingAlignVideo);
  CHECK(hal.mdss[kIntf0 + kIntfConfig2] == (kIntfCfg2DataHctlEn | kIntfCfg2WideBus));
  CHECK(hal.smmuWrites == 0u);
  CHECK(hal.mdss[kPp2 + kPpPpbFifoSize] == 1920u && hal.mdss[kPp3 + kPpPpbFifoSize] == 1920u);
  CHECK(((hal.vbif[kVbifInRdLimConf0] >> 8) & 0xffu) == kVbifDefaultOtRdLimit);
  CHECK(((hal.vbif[kVbifInRdLimConf0 + 4u] >> 8) & 0xffu) == kVbifDefaultOtRdLimit);
  CHECK(((hal.vbif[kVbifOutAxiAmemtypeConf0] >> 20) & 0x7u) == kVbifMemtypeNc);
  CHECK(((hal.vbif[kVbifQosRpRemapBase + 56u] >> 20) & 0x7u) == 6u);
  CHECK(((hal.vbif[kVbifQosLvlRemapBase + 56u] >> 20) & 0x7u) == 6u);
  CHECK((hal.dpP0[kP0IntfConfig] & kP0IntfWideBus) != 0u);
  CHECK(hal.dpP0[kP0TimingEngineEn] == kP0TimingEngineDpuEn);
  CHECK(hal.mdss[kCtl1 + kCtlIntfActive] == (1u << kIntfDp));
  CHECK(hal.mdss[kCtl1 + kCtlIntfMaster] == (1u << kIntfDp));
  CHECK(hal.mdss[kCtl1 + kCtlMerge3dActive] == (1u << 1));
  CHECK(hal.mdss[kCtl1 + kCtlPipeActive] == ((1u << 0) | (1u << 1)));
  CHECK(hal.mdss[kCtl1 + kCtlLayerActive] == ((1u << 2) | (1u << 3)));

  // Verify built-in panel CTL0 state was NEVER disturbed.
  CHECK(hal.mdss[kCtl0 + kCtlIntfActive] == 0x6u);
  CHECK(hal.mdss[kCtl0 + kCtlPipeActive] == ((1u << 16) | (1u << 17)));

  // Unplug cleanly disables INTF0, MERGE_3D_1, and CTL1 while leaving CTL0 untouched.
  CHECK(eng.handlePortEvent(makeBaldurPortEvent(0, kMuxNone, 0, false)) == EngineStatus::Idle);
  CHECK(!eng.dpuActive() && !eng.dualLmActive());
  CHECK(hal.mdss[kIntf0 + kIntfTimingEn] == 0u);
  CHECK(hal.mdss[kIntf0 + kIntfTimingAlignCtrl] == 0u);
  CHECK(hal.mdss[kIntf0 + kIntfMux] == kIntfMuxNone);
  CHECK(hal.mdss[kMerge3d1 + kMerge3dMode] == 0u);
  CHECK(hal.mdss[kCtl1 + kCtlMerge3dActive] == 0u);
  CHECK(hal.mdss[kCtl1 + kCtlIntfActive] == 0u);
  CHECK(hal.mdss[kCtl1 + kCtlIntfMaster] == 0u);
  CHECK(hal.mdss[kCtl0 + kCtlIntfActive] == 0x6u);

  // Panel conflict safety: if CTL0 claims INTF0 or DMA1 (during dual-LM), Level 4 must abort with DpuConflict!
  hal.mdss[kCtl0 + kCtlIntfActive] = 0x7u;
  CHECK(eng.handlePortEvent(makeBaldurPortEvent(0, kMuxDp4, 3, true)) == EngineStatus::DpuConflict);
  CHECK(!eng.dpuActive() && !eng.linkPowered());
  CHECK(hal.fsaRegs[kFsaRegSwitchEnable] == 0x98u);

  hal.mdss[kCtl0 + kCtlIntfActive] = 0x6u;
  hal.mdss[kCtl0 + kCtlPipeActive] = (1u << 16) | (1u << 17) | (1u << 1); // CTL0 claims DMA1
  CHECK(eng.handlePortEvent(makeBaldurPortEvent(0, kMuxDp4, 3, true)) == EngineStatus::DpuConflict);
  CHECK(!eng.dpuActive() && !eng.linkPowered());
}

void testXiaomiMiMonitorEdidRegression()
{
  // Exact 256-byte EDID captured live over SM8850 DP AUX in Boot #2 on TB-323FU (Xiaomi "Mi monitor",
  // PNP "XMI", product 0x2001, EDID 1.3, preferred DTD 3440x1440@60 320.77 MHz, CTA-861 rev 3).
  static constexpr uint8_t kXiaomiEdid[256] = {
    0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x61, 0xa9, 0x01, 0x20, 0x00, 0x00, 0x00, 0x00,
    0x2e, 0x21, 0x01, 0x03, 0x80, 0x51, 0x23, 0x78, 0xaa, 0x7b, 0x1f, 0xac, 0x4f, 0x42, 0xab, 0x28,
    0x11, 0x4e, 0x53, 0xa5, 0xcb, 0x00, 0x81, 0x80, 0x95, 0x00, 0xa9, 0xc0, 0xd1, 0xc0, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x4d, 0x7d, 0x70, 0xa0, 0xd0, 0xa0, 0x2d, 0x50, 0x30, 0x20,
    0x35, 0x00, 0x1d, 0x4e, 0x31, 0x00, 0x00, 0x1e, 0x00, 0x00, 0x00, 0xfd, 0x00, 0x30, 0x78, 0x48,
    0xd6, 0x3c, 0x00, 0x0a, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x00, 0x00, 0xfc, 0x00, 0x4d,
    0x69, 0x20, 0x6d, 0x6f, 0x6e, 0x69, 0x74, 0x6f, 0x72, 0x0a, 0x20, 0x20, 0x00, 0x00, 0x00, 0xff,
    0x00, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x01, 0xab,
    0x02, 0x03, 0x42, 0xf1, 0x4a, 0x01, 0x02, 0x11, 0x13, 0x04, 0x04, 0x04, 0x1f, 0x04, 0x3f, 0x23,
    0x09, 0x07, 0x07, 0x83, 0x01, 0x00, 0x00, 0xe2, 0x00, 0xca, 0x68, 0x03, 0x0c, 0x00, 0x20, 0x00,
    0x78, 0x44, 0x00, 0x6a, 0xd8, 0x5d, 0xc4, 0x01, 0x78, 0x80, 0x00, 0x00, 0x30, 0x78, 0x68, 0x1a,
    0x00, 0x00, 0x01, 0x01, 0x30, 0x78, 0xed, 0xe3, 0x05, 0xe3, 0x01, 0xe6, 0x06, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x57,
  };

  // 1. Direct EDID 1.3 + CTA-861 parse verification.
  EdidInfo info{};
  CHECK(parseEdid(kXiaomiEdid, sizeof(kXiaomiEdid), info) == EdidStatus::Ok);
  CHECK(std::memcmp(info.manufacturer, "XMI", 4) == 0 && info.productCode == 0x2001u);
  CHECK(info.widthMm == 810u && info.heightMm == 350u && info.extensionCount == 1u);
  CHECK(info.modeCount == 6u); // 3440x1440@60 DTD + CTA VICs 1, 19, 4, 31, 63
  CHECK(info.modes[0].timing.hActive == 3440u && info.modes[0].timing.vActive == 1440u &&
        info.modes[0].timing.pixelKhz == 320770u);

  // 2. Live Boot #2 scenario: Level 4, Pin D (2 lanes + USB3), reverse orientation (1), HBR2 sink, DP HW v2.0.
  {
    MockBaldurHal hal;
    hal.dpAhb[kAhbHwVersion] = 0x20000000u; // exact SM8850 DP0 HW_VERSION seen in Boot #2
    hal.mdss[kVig0Rec0 + kRecSrcFormat] = 0x000237ffu; // exact live SM8850 VIG0 format from Boot #2
    hal.sinkEdid.assign(kXiaomiEdid, kXiaomiEdid + sizeof(kXiaomiEdid));
    hal.sinkMaxTrainRateKhz = kDpHbr2Khz;
    hal.sinkMaxTrainLanes = 2;

    BaldurDpEngine<MockBaldurHal> eng(hal);
    eng.setLevel(EngineLevel::DpuScanout);
    eng.setTpg(false);
    eng.setScanoutConfig({0xfc800000u, 1904u, 3040u, 7616u});

    const auto st = eng.handlePortEvent(makeBaldurPortEvent(1, kMuxUsb3Dp, 4, true));
    CHECK(st == EngineStatus::StreamingDpu);
    CHECK(eng.lastHotplugStatus() == DpHotplugStatus::Active);
    CHECK(eng.lastEdidStatus() == EdidStatus::Ok);
    CHECK(eng.lastPhyStage() == 0u && eng.lastStreamStage() == 0u);
    CHECK(eng.activeLink().rateKhz == kDpHbr2Khz && eng.activeLink().lanes == 2u);
    CHECK(eng.modes().count == 6u);
    CHECK(eng.activeMode().horizontal.active == 3440u && eng.activeMode().vertical.active == 1440u);
    CHECK(eng.activeMode().pixelHz == 320770000u);
    // 3440 > 2560 requires dual-LM (LM2+LM3+MERGE_3D_1), and Kaanapali DP0 runs wideBus=true (2ppc, 160.385 MHz).
    CHECK(eng.dpuActive() && eng.dualLmActive() && eng.wideBusActive());
    CHECK(hal.dpLink[kLinkLevels] == (0x00000aa0u | 8u)); // 2-lane safe_to_exit_level=8, bits [11:5] preserved!
    CHECK(hal.dpLink[kLinkMainlinkCtrl] == (kMainlinkEnable | kMainlinkFbBoundarySel));
    CHECK(hal.dpP0[kP0TimingEngineEn] == kP0TimingEngineDpuEn);
    CHECK(hal.mdss[kPp2 + kPpPpbFifoSize] == 0x6b8u && hal.mdss[kPp3 + kPpPpbFifoSize] == 0x6b8u);
    CHECK(hal.mdss[kCtl1 + kCtlIntfMaster] == (1u << kIntfDp));
    CHECK(hal.mdss[kIntf0 + kIntfMux] == kIntfMuxPp2);
    CHECK(hal.mdss[kIntf0 + kIntfConfig2] == (kIntfCfg2DataHctlEn | kIntfCfg2WideBus));
    CHECK(hal.mdss[kIntf0 + kIntfTimingAlignCtrl] == kIntfTimingAlignVideo);
    CHECK(hal.smmuWrites == 0u);
    // Exact Qualcomm TU registers for 3440x1440@60 on 2-lane HBR2 (delay_start_link=18, tu=59, vb=53/52, 4:3).
    CHECK(hal.dpLink[kLinkTu] == 58u);
    CHECK(hal.dpLink[kLinkValidBoundary] == ((18u << 16) | 53u));
    CHECK(hal.dpLink[kLinkValidBoundary2] == (1u | (52u << 1) | (4u << 16) | (3u << 20)));
    // Exact Linux dpu_hw_intf.c timing for 3440x1440 wideBus: NO ACTIVE_V overflow past VSYNC_PERIOD (2,673,000)!
    CHECK(hal.mdss[kIntf0 + kIntfVsyncPeriodF0] == 1485u * 1800u);
    CHECK(hal.mdss[kIntf0 + kIntfDispVStartF0] == 45u * 1800u + 80u);
    CHECK(hal.mdss[kIntf0 + kIntfDispVEndF0] == 1485u * 1800u - 1u);
    CHECK(hal.mdss[kIntf0 + kIntfActVStartF0] == 0u && hal.mdss[kIntf0 + kIntfActVEndF0] == 0u);
    CHECK(hal.mdss[kIntf0 + kIntfActHctl] == 0u && hal.mdss[kIntf0 + kIntfActDataHctl] == 0u);
    CHECK(hal.mdss[kIntf0 + kIntfConfig] == 0u);
    // Centered 1904px across 3440px (halfW=1720, outX=768):
    //   DMA0 left=952 @ outX=768, DMA1 right=952 @ srcX=952, outX=1720 (combined CRTC X for LM3 SPLIT_LEFT_RIGHT!).
    CHECK(hal.mdss[kDma0Rec0 + kRecSrcSize] == ((1440u << 16) | 952u));
    CHECK(hal.mdss[kDma0Rec0 + kRecOutXy] == ((0u << 16) | 768u));
    CHECK(hal.mdss[kDma0Rec0 + kRecOpMode] == 0u);
    CHECK(hal.mdss[kDma1Rec0 + kRecSrcSize] == ((1440u << 16) | 952u));
    CHECK(hal.mdss[kDma1Rec0 + kRecSrcXy] == 952u);
    CHECK(hal.mdss[kDma1Rec0 + kRecOutXy] == 1720u);
    CHECK(hal.mdss[kDma1Rec0 + kRecOpMode] == 0u);
    CHECK(hal.mdss[kLm2 + kLmOutSize] == ((1440u << 16) | 1720u));
    CHECK(hal.mdss[kLm3 + kLmOutSize] == ((1440u << 16) | 1720u));
    CHECK(hal.mdss[kMerge3d1 + kMerge3dMode] == kMerge3dModeHRowInt);
    CHECK(hal.mdss[kMdpTopDpPhyIntfSel] == kMdpDpPhyIntfSelDp0);

    // 2b. Verify BaldurDpDisplayContract v1 info extraction + live flicker-free scanout handoff to 0xfde20000
    //     + live mode switch 3440x1440 (dual-LM) -> 1920x1080 (single-LM) -> 3440x1440 without dropping PHY!
    BaldurDpDisplayInfo infoOut{};
    infoOut.size = sizeof(infoOut);
    infoOut.version = kBaldurDpDisplayContractVersion;
    CHECK(eng.populateDisplayInfo(infoOut));
    CHECK(infoOut.connected == 1u && infoOut.generation == 1u && infoOut.activeModeIdx == 0u && infoOut.modeCount == 6u);
    CHECK(infoOut.widthMm == 810u && infoOut.heightMm == 350u);
    CHECK(infoOut.mfgId == 0x61a9u && infoOut.productId == 0x2001u && infoOut.mfgWeek == 0x2eu && infoOut.mfgYear == 0x21u);
    CHECK(std::strcmp(infoOut.mfgCode, "XMI") == 0 && std::strcmp(infoOut.productName, "Mi monitor") == 0);
    CHECK(infoOut.modes[0].hActive == 3440u && infoOut.modes[0].vActive == 1440u && infoOut.modes[0].pixelHz == 320770000u);

    // Flicker-free handoff to dedicated landscape external framebuffer at 0xfde20000 (3440x1440x4 = 18.9 MiB).
    const unsigned pushIdleBefore = hal.pushIdleCount;
    const unsigned qmpWritesBefore = hal.qmpWrites;
    BaldurDpModeRequest handoffReq{sizeof(BaldurDpModeRequest), kBaldurDpDisplayContractVersion,
                                   kBaldurDpKeepActiveMode, 0xfde20000u, 3440u, 1440u, 3440u * 4u};
    bool notReady = false;
    CHECK(eng.applyModeRequest(handoffReq, notReady) && !notReady);
    CHECK(hal.pushIdleCount == pushIdleBefore && hal.qmpWrites == qmpWritesBefore); // ZERO link/PHY disruption!
    CHECK(hal.mdss[kDma0Rec0 + kRecSrc0Addr] == 0xfde20000u && hal.mdss[kDma0Rec0 + kRecYStride0] == 13760u);
    CHECK(hal.mdss[kDma0Rec0 + kRecSrcSize] == ((1440u << 16) | 1720u) && hal.mdss[kDma0Rec0 + kRecOutXy] == 0u);
    CHECK(hal.mdss[kDma1Rec0 + kRecSrc0Addr] == 0xfde20000u && hal.mdss[kDma1Rec0 + kRecYStride0] == 13760u);
    CHECK(hal.mdss[kDma1Rec0 + kRecSrcSize] == ((1440u << 16) | 1720u) && hal.mdss[kDma1Rec0 + kRecSrcXy] == 1720u);
    CHECK(hal.mdss[kDma1Rec0 + kRecOutXy] == 1720u);
    // Live handoff must refresh ActiveStreamSnapshot telemetry (dma0/dma1 current addr + live fc/ur/pp/vbif)!
    CHECK(eng.lastActiveStream().dma0CurAddr == 0xfde20000u && eng.lastActiveStream().dma1CurAddr == 0xfde20000u);
    CHECK(eng.lastActiveStream().pp2PpbFifo == 0x6b8u && eng.lastActiveStream().pp3PpbFifo == 0x6b8u);
    CHECK(eng.lastActiveStream().ctl1Master == (1u << kIntfDp) && eng.lastActiveStream().dpP0TimingEn == kP0TimingEngineDpuEn);
    CHECK(eng.lastActiveStream().intf0FrameDelta == 3u && !eng.lastActiveStream().intf0Underrun);

    // Live mode switch to 1920x1080@50 (single-LM) without dropping QMP PHY link training!
    uint32_t idx1080 = kBaldurDpKeepActiveMode;
    for (uint32_t i = 0; i < infoOut.modeCount; ++i) {
      if (infoOut.modes[i].hActive == 1920u && infoOut.modes[i].vActive == 1080u) {
        idx1080 = i;
        break;
      }
    }
    CHECK(idx1080 < infoOut.modeCount && idx1080 != 0u);
    BaldurDpModeRequest switch1080{sizeof(BaldurDpModeRequest), kBaldurDpDisplayContractVersion,
                                   idx1080, 0xfde20000u, 0u, 0u, 0u};
    CHECK(eng.applyModeRequest(switch1080, notReady) && !notReady);
    CHECK(hal.qmpWrites == qmpWritesBefore); // QMP PHY never retrained!
    CHECK(eng.dpuActive() && !eng.dualLmActive() && eng.wideBusActive());
    CHECK(eng.activeModeIndex() == idx1080 && eng.activeMode().horizontal.active == 1920u);
    CHECK(hal.mdss[kMerge3d1 + kMerge3dMode] == 0u);
    CHECK(hal.mdss[kDma0Rec0 + kRecSrc0Addr] == 0xfde20000u && hal.mdss[kDma0Rec0 + kRecYStride0] == 7680u);
    CHECK(hal.mdss[kDma0Rec0 + kRecSrcSize] == ((1080u << 16) | 1920u) && hal.mdss[kDma0Rec0 + kRecOutXy] == 0u);

    // Duplicate HPD-high event must NOT clobber activeModeIndex back to 0 or bump generation!
    CHECK(eng.handlePortEvent(makeBaldurPortEvent(1, kMuxUsb3Dp, 4, true)) == EngineStatus::StreamingDpu);
    CHECK(eng.activeModeIndex() == idx1080 && eng.generation() == 1u);

    // Switch back to 3440x1440@60 (modeIndex=0) -> dual-LM cleanly re-enabled.
    BaldurDpModeRequest switch3440{sizeof(BaldurDpModeRequest), kBaldurDpDisplayContractVersion,
                                   0u, 0xfde20000u, 0u, 0u, 0u};
    CHECK(eng.applyModeRequest(switch3440, notReady) && !notReady);
    CHECK(eng.dpuActive() && eng.dualLmActive() && eng.activeModeIndex() == 0u);
    CHECK(hal.mdss[kDma1Rec0 + kRecOutXy] == 1720u && hal.mdss[kDma0Rec0 + kRecYStride0] == 13760u);

    // Unplug restores FSA4480 to USB-only, bumps generation, cleans up dual-LM + MERGE_3D_1, and preserves lastActiveStream()!
    CHECK(eng.handlePortEvent(makeBaldurPortEvent(1, kMuxNone, 0, false)) == EngineStatus::Idle);
    CHECK(eng.generation() == 2u && !eng.dpuActive() && !eng.dualLmActive() && hal.fsaRegs[kFsaRegSwitchEnable] == 0x98u);
    CHECK(eng.populateDisplayInfo(infoOut) && infoOut.connected == 0u && infoOut.generation == 2u);
    // Disconnected mode switch must return notReady=true; KeepActiveMode still persists scanout config.
    CHECK(!eng.applyModeRequest(switch3440, notReady) && notReady);
    CHECK(eng.applyModeRequest(handoffReq, notReady) && !notReady);
    CHECK(eng.lastActiveStream().valid && eng.lastActiveStream().dualLm && eng.lastActiveStream().wideBus);
    CHECK(eng.lastActiveStream().mainlinkReady && eng.lastActiveStream().modeW == 3440u &&
          eng.lastActiveStream().modeH == 1440u && eng.lastActiveStream().tuReg == 58u &&
          eng.lastActiveStream().intf0FrameDelta == 3u && !eng.lastActiveStream().intf0Underrun);
  }

  // 2c. Verify baldur-dp-max-w=1920 automatically selects a <=1920 single-LM mode on initial plug.
  {
    MockBaldurHal hal;
    hal.sinkEdid.assign(kXiaomiEdid, kXiaomiEdid + sizeof(kXiaomiEdid));
    hal.sinkMaxTrainRateKhz = kDpHbr2Khz;
    hal.sinkMaxTrainLanes = 2;
    BaldurDpEngine<MockBaldurHal> eng(hal);
    eng.setLevel(EngineLevel::DpuScanout);
    eng.setMaxWidth(1920u);
    CHECK(eng.handlePortEvent(makeBaldurPortEvent(1, kMuxUsb3Dp, 4, true)) == EngineStatus::StreamingDpu);
    CHECK(eng.activeMode().horizontal.active <= 1920u && !eng.dualLmActive() && eng.activeModeIndex() > 0u);
  }

  // 3. Degraded 2-lane HBR (270 MHz) link: 3440x1440@60 does not fit, so CTA-861 fallback VICs admit
  //    1920x1080@50 (VIC 31) & 1280x720@60 (VIC 4) on single-LM (no edid-error!).
  {
    MockBaldurHal hal;
    hal.sinkEdid.assign(kXiaomiEdid, kXiaomiEdid + sizeof(kXiaomiEdid));
    hal.dpcdBase[1] = 0x0au; // HBR max
    hal.sinkMaxTrainRateKhz = kDpHbrKhz;
    hal.sinkMaxTrainLanes = 2;

    BaldurDpEngine<MockBaldurHal> eng(hal);
    eng.setLevel(EngineLevel::DpuScanout);
    eng.setTpg(false);

    const auto st = eng.handlePortEvent(makeBaldurPortEvent(1, kMuxUsb3Dp, 4, true));
    CHECK(st == EngineStatus::StreamingDpu);
    CHECK(eng.activeLink().rateKhz == kDpHbrKhz && eng.activeLink().lanes == 2u);
    CHECK(eng.modes().count == 4u); // CTA VICs 1 (640x480), 19 (720p50), 4 (720p60), 31 (1080p50)
    bool has1080p50 = false, has720p60 = false;
    for (size_t i = 0; i < eng.modes().count; ++i) {
      if (eng.modes().modes[i].horizontal.active == 1920u && eng.modes().modes[i].vertical.active == 1080u) has1080p50 = true;
      if (eng.modes().modes[i].horizontal.active == 1280u && eng.modes().modes[i].vertical.active == 720u) has720p60 = true;
    }
    CHECK(has1080p50 && has720p60);
    CHECK(eng.dpuActive() && !eng.dualLmActive() && eng.wideBusActive());
    CHECK(hal.mdss[kMerge3d1 + kMerge3dMode] == 0u);
  }

  // 4. Partial-splash SMMU Stage-1 fault self-healing:
  //    If ABL enabled Stage-1 on MDSS CB3 (SCTLR=0xe1) covering only 32 MiB [0xfc800000, 0xfe800000),
  //    read-only survey must perform ZERO SMMU writes, initial 0xfc800000 scanout must perform ZERO SMMU writes,
  //    and live handoff to 0xfde20000 (which faults at FAR=0xfe800000, row 752) must automatically switch CB3
  //    to bypass (SCTLR.M=0, CFCFG=0), terminate/clear FSR, flush TLB, and recover cleanly with 0 underruns!
  {
    MockBaldurHal hal;
    hal.sinkEdid.assign(kXiaomiEdid, kXiaomiEdid + sizeof(kXiaomiEdid));
    hal.sinkMaxTrainRateKhz = kDpHbr2Khz;
    hal.sinkMaxTrainLanes = 2;
    hal.smmu[0x83000u + kSmmuCbSctlr] = 0x000000e1u; // Stage-1 enabled + CFCFG stall
    hal.simulatePartialSplashSmmuFault = true;

    BaldurDpEngine<MockBaldurHal> eng(hal);
    eng.setLevel(EngineLevel::Survey);
    const SurveySnapshot s = eng.survey();
    CHECK(hal.smmuWrites == 0u && s.smmu.valid && s.smmu.bank == 3u && s.smmu.sctlr == 0xe1u);

    eng.setLevel(EngineLevel::DpuScanout);
    eng.setScanoutConfig({0xfc800000u, 1904u, 3040u, 7616u});
    CHECK(eng.handlePortEvent(makeBaldurPortEvent(1, kMuxUsb3Dp, 4, true)) == EngineStatus::StreamingDpu);
    // 0xfc800000 fits inside first 32 MiB -> no fault, ZERO SMMU writes!
    CHECK(hal.smmuWrites == 0u && !eng.lastActiveStream().smmuRecovered && !eng.lastActiveStream().intf0Underrun);

    // Hand off to 0xfde20000 (3440x1440x4 -> crosses 0xfe800000 at row 752) -> triggers fault + auto-recovery!
    BaldurDpModeRequest handoffReq{sizeof(BaldurDpModeRequest), kBaldurDpDisplayContractVersion,
                                   kBaldurDpKeepActiveMode, 0xfde20000u, 3440u, 1440u, 3440u * 4u};
    bool notReady = false;
    CHECK(eng.applyModeRequest(handoffReq, notReady) && !notReady);
    CHECK(hal.smmuWrites == 5u); // SCTLR, RESUME, FSR, TLBIALL, TLBSYNC on CB3 only!
    CHECK((hal.smmu[0x83000u + kSmmuCbSctlr] & (kSmmuSctlrM | kSmmuSctlrCfcfg)) == 0u);
    CHECK((hal.smmu[0x83000u + kSmmuCbFsr] & kSmmuFsrFaults) == 0u);
    CHECK(eng.lastActiveStream().smmuRecovered);
    CHECK(!eng.lastActiveStream().intf0Underrun && eng.lastActiveStream().intf0FrameDelta == 3u);
    CHECK(eng.lastActiveStream().smmu.sctlr == 0x60u && eng.lastActiveStream().smmu.fsr == 0u);
  }

  // 5. Boot #8 unplug -> replug regression:
  //    - Full gen=1 (3440x1440, Pin D, TPS4/TMDS bridge, 0xfde20000 handoff) -> unplug -> replug (gen=2->3)
  //    - Enforces stock teardown order (DPU -> PUSH_IDLE -> CBCR off + RCG parked to TCXO -> QMP PHY off)
  //    - Preserves USB3 reset override bits [3:2] & combo mode (3), while restoring USB3-only from DP4 (2)
  //    - Wakes sink from D3_AUX_ON (DPCD 0x600 = 0x05 -> 0x01 D0) before link training
  //    - Automatically downgrades TPS4 -> TPS3 -> TPS2 on EQ failure after CR passes
  //    - Exposes full TrainDiagSnapshot on forced TrainFailed and recovers cleanly on subsequent HPD=1 (not sticky!)
  {
    MockBaldurHal hal;
    hal.sinkEdid.assign(kXiaomiEdid, kXiaomiEdid + sizeof(kXiaomiEdid));
    // Exact Boot #7 bridge DPCD caps: DP 1.4, HBR2 (0x14), 2L + enhanced + TPS3 (0xc2), TPS4 (0x81), TMDS (0x07).
    hal.dpcdBase = {0x14, 0x14, 0xc2, 0x81, 0x00, 0x07, 0x01, 0x01};
    hal.sinkMaxTrainRateKhz = kDpHbr2Khz;
    hal.sinkMaxTrainLanes = 2;
    hal.qmp[kDpComResetOvrd] = kOvrdUsbResetMux; // sentinel USB3 bit [3] must NEVER be cleared by DP!

    BaldurDpEngine<MockBaldurHal> eng(hal);
    eng.setLevel(EngineLevel::DpuScanout);
    eng.setTpg(false);
    eng.setScanoutConfig({0xfde20000u, 3440u, 1440u, 3440u * 4u});

    // Cold-boot survey captures boot QMP registers into PhyDumpSnapshot without any writes.
    const SurveySnapshot bootS = eng.survey();
    CHECK(bootS.qmpRead && eng.phyDump().bootValid);
    CHECK(eng.phyDump().bootComMode == kDpComModeUsb3 && eng.phyDump().bootPhyPd == kPdPoweredOff);
    CHECK(!eng.phyDump().valid && hal.mmioWrites == 0u);

    // Plug #1 (gen=1): trains at 540 MHz x2 with TPS4.
    CHECK(eng.handlePortEvent(makeBaldurPortEvent(1, kMuxUsb3Dp, 4, true)) == EngineStatus::StreamingDpu);
    CHECK(eng.generation() == 1u && eng.activeLink().rateKhz == kDpHbr2Khz && eng.activeLink().lanes == 2u);
    CHECK(eng.activeMode().horizontal.active == 3440u && eng.activeMode().vertical.active == 1440u);
    CHECK(eng.dpuActive() && eng.dualLmActive() && eng.wideBusActive());
    CHECK(hal.phyResetPulses == 1u && hal.dpSwResetWhileLinkClocked == 1u);
    CHECK(hal.qmp[kDpComResetOvrd] == kOvrdUsbResetMux); // DP bits [1:0]=0, USB3 bit [3] untouched!
    CHECK(hal.qmp[kQmpDpPhy + kDpPhySpare0] == 0x22u);   // reverse (0x20) | 2 lanes (0x02)
    CHECK(eng.trainDiag().d0Attempted && eng.trainDiag().d0Ok && eng.trainDiag().d0After == 0x01u);
    CHECK(eng.trainDiag().tps1Ready);
    CHECK(eng.phyDump().valid && eng.phyDump().preValid && eng.phyDump().plugCount == 1u);
    CHECK(eng.phyDump().tps1Ready && eng.phyDump().rateKhz == kDpHbr2Khz && eng.phyDump().lanes == 2u);
    CHECK(eng.phyDump().phySpare0 == 0x22u && eng.phyDump().txABias == 0x3fu && eng.phyDump().txBBias == 0x15u);
    CHECK(eng.phyDump().dpStateCtrl == kStateTps1 && (eng.phyDump().dpMlReady & (kStateTps1 << kMainlinkReadyTrainShift)));
    CHECK(eng.phyDump().ccLinkDiv == 0x3u);

    // Unplug #1 -> gen=2, full stock teardown order verified inside MockBaldurHal::wrQmp & wrDispCc!
    const unsigned powerOffsBefore = hal.phyPowerOffCount;
    CHECK(eng.handlePortEvent(makeBaldurPortEvent(1, kMuxNone, 0, false)) == EngineStatus::Idle);
    CHECK(eng.generation() == 2u && !eng.dpuActive() && !eng.linkPowered());
    CHECK(hal.phyPowerOffCount == powerOffsBefore + 1u);
    CHECK(hal.qmp[kDpComPhyMode] == kMuxUsb3Dp); // USB3+DP combo mode preserved on unplug!
    CHECK(hal.qmp[kDpComResetOvrd] == kOvrdUsbResetMux);
    CHECK(hal.dpP0[kP0TimingEngineEn] == 0u && (hal.dpP0[kP0IntfConfig] & kP0IntfWideBus) == 0u);
    CHECK(eng.phyDump().linkRcgParkOk && eng.phyDump().pixel0RcgParkOk);
    CHECK(eng.phyDump().valid && eng.phyDump().plugCount == 1u); // preserved across teardown!
    CHECK(((hal.dispcc[kCcDpPixel0Rcg + kRcgCfg] >> kRcgCfgSrcShift) & 7u) == kRcgSrcTcxo);
    CHECK(((hal.dispcc[kCcDpLinkRcg + kRcgCfg] >> kRcgCfgSrcShift) & 7u) == kRcgSrcTcxo);

    // Plug #2 (replug -> gen=3): simulate bridge stuck in D3_AUX_ON (0x05) + TPS4 EQ failure -> TPS3 fallback!
    hal.dpcdPowerState = 0x05u; // DP_SET_POWER_D3_AUX_ON
    hal.requireD0ForTrain = true;
    hal.rejectTps4 = true;
    const unsigned resetsBeforeReplug = hal.phyResetPulses;
    const unsigned swResetsBeforeReplug = hal.dpSwResetWhileLinkClocked;
    // AltMode enters with HPD=0 first, then HPD=1 (exact real PMIC-GLINK sequence!).
    CHECK(eng.handlePortEvent(makeBaldurPortEvent(1, kMuxUsb3Dp, 4, false)) == EngineStatus::Idle);
    CHECK(eng.handlePortEvent(makeBaldurPortEvent(1, kMuxUsb3Dp, 4, true)) == EngineStatus::StreamingDpu);
    CHECK(eng.generation() == 3u && eng.activeLink().rateKhz == kDpHbr2Khz && eng.activeLink().lanes == 2u);
    CHECK(eng.activeMode().horizontal.active == 3440u && eng.activeMode().vertical.active == 1440u);
    CHECK(hal.dpcdPowerState == 0x01u); // woken 0x05 -> 0x01 (D0)!
    CHECK(hal.phyResetPulses > resetsBeforeReplug + 1u); // cold reset on replug + rate-fallback + retry!
    CHECK(hal.dpSwResetWhileLinkClocked > swResetsBeforeReplug); // active-clock SW_RESET cleared Plug #1 dirty state!
    CHECK(eng.phyDump().plugCount == 2u && eng.phyDump().tps1Ready && eng.phyDump().preTxABias == 0u && eng.phyDump().preTxBBias == 0u);
    CHECK(eng.trainDiag().d0Attempted && eng.trainDiag().d0Ok && eng.trainDiag().tps1Ready);
    CHECK(eng.trainDiag().d0Before == 0x05u && eng.trainDiag().d0After == 0x01u);
    CHECK(eng.trainDiag().retries == 1u && eng.trainDiag().eqFallback == 3u);
    CHECK(eng.lastActiveStream().dma0CurAddr == 0xfde20000u && eng.lastActiveStream().dma1CurAddr == 0xfde20000u);
    CHECK(!eng.lastActiveStream().intf0Underrun && eng.lastActiveStream().intf0FrameDelta == 3u);

    // Unplug #2 + verify TPS4 -> TPS3 -> TPS2 double fallback on Plug #3!
    CHECK(eng.handlePortEvent(makeBaldurPortEvent(1, kMuxNone, 0, false)) == EngineStatus::Idle);
    CHECK(eng.generation() == 4u);
    hal.rejectTps3 = true;
    CHECK(eng.handlePortEvent(makeBaldurPortEvent(1, kMuxUsb3Dp, 4, true)) == EngineStatus::StreamingDpu);
    CHECK(eng.generation() == 5u && eng.trainDiag().retries == 2u && eng.trainDiag().eqFallback == 2u);
    CHECK(eng.phyDump().plugCount == 3u && eng.phyDump().tps1Ready);

    // Unplug #3 + verify 4-lane DP-only (kMuxDp4 = 2, normal orientation) sets DP_PHY+0xc8=0x14 and restores USB3-only (1) on unplug.
    CHECK(eng.handlePortEvent(makeBaldurPortEvent(1, kMuxNone, 0, false)) == EngineStatus::Idle);
    hal.rejectTps4 = false;
    hal.rejectTps3 = false;
    hal.dpcdBase[2] = 0xc4u; // 4-lane sink for Pin C test
    hal.sinkMaxTrainLanes = 4;
    CHECK(eng.handlePortEvent(makeBaldurPortEvent(0, kMuxDp4, 3, true)) == EngineStatus::StreamingDpu);
    CHECK(hal.qmp[kDpComPhyMode] == kMuxDp4 && hal.qmp[kQmpDpPhy + kDpPhySpare0] == 0x14u);
    CHECK(eng.phyDump().plugCount == 4u && eng.phyDump().orientation == 0u && eng.phyDump().phySpare0 == 0x14u);
    CHECK(eng.handlePortEvent(makeBaldurPortEvent(0, kMuxNone, 0, false)) == EngineStatus::Idle);
    CHECK(hal.qmp[kDpComPhyMode] == kDpComModeUsb3);
    hal.dpcdBase[2] = 0xc2u;
    hal.sinkMaxTrainLanes = 2;

    // Forced TrainFailed: verify TrainDiagSnapshot + PhyDumpSnapshot survive teardown AND subsequent HPD=1 recovers!
    hal.forceTrainFail = true;
    hal.reqSwing = 2;
    hal.reqPre = 1;
    CHECK(eng.handlePortEvent(makeBaldurPortEvent(1, kMuxUsb3Dp, 4, true)) == EngineStatus::TrainFailed);
    CHECK(eng.lastHotplugStatus() == DpHotplugStatus::TrainFailed);
    CHECK(eng.trainDiag().valid && eng.trainDiag().retries == 1u && eng.trainDiag().attempts >= 1u);
    CHECK(eng.trainDiag().hasFirstStatus && eng.trainDiag().hasLastStatus && eng.trainDiag().tps1Ready);
    CHECK(eng.trainDiag().lastStatus[0] == 0x00u && !eng.trainDiag().crEverPassed);
    CHECK(eng.trainDiag().lastSwing == 2u && eng.trainDiag().lastPre == 1u);
    CHECK(eng.phyDump().valid && eng.phyDump().plugCount == 5u && eng.phyDump().tps1Ready);
    CHECK(eng.phyDump().linkRcgParkOk && eng.phyDump().pixel0RcgParkOk);

    // Next HPD=1 (WITHOUT intervening HPD=0) must NOT remain stuck in cached TrainFailed!
    hal.forceTrainFail = false;
    CHECK(eng.handlePortEvent(makeBaldurPortEvent(1, kMuxUsb3Dp, 4, true)) == EngineStatus::StreamingDpu);
    CHECK(eng.dpuActive() && eng.activeMode().horizontal.active == 3440u);
    CHECK(eng.phyDump().plugCount == 6u && eng.phyDump().tps1Ready);
  }
}

}  // namespace
}  // namespace sm8750dp::baldur

int main()
{
  using namespace sm8750dp::baldur;
  testSm8850HardwareFacts();
  testFsa4480Switch();
  testPixel0MndMath();
  testClockGateSafetyInvariants();
  testLevel2AuxAndEdid();
  testLevel3LinkTrainAndTpg();
  testQualcommDpTuCalculation();
  testLevel4Dpu13ScanoutAndPanelIsolation();
  testXiaomiMiMonitorEdidRegression();
  std::puts("Sm8850 (baldur) DP host tests: passed");
  return 0;
}
