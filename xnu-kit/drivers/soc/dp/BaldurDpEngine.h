// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable SM8850 (kaanapali / baldur) DisplayPort Alt Mode hardware engine.
// Implements a 4-level safe bring-up ladder gated behind strict live clock/GDSC checks:
//   Level 1: Read-only hardware survey (GCC, TCSR, DISPCC, QMP v8, MDSS/DPU13, clock-gated DP0, FSA4480).
//   Level 2: FSA4480 SBU mux (USB2 preserved) + QMP v8 DP AUX init + DISPCC AUX + DP AUX DPCD/EDID probe.
//   Level 3: Full QMP v8 DP PLL (qmp_v6_n4_dp_serdes_tbl, PLL_IVCO=0x07) + DISPCC LINK/PIXEL0 + DpHotplug
//            TPS1..4 link training + DP Mainlink MSA/TU + optional DP P0 checkerboard TPG.
//   Level 4: DPU 13.0 INTF0 + CTL1 + LM2 + DMA0 REC0 external framebuffer scanout (strictly isolated from
//            built-in panel CTL0 / INTF1 / INTF2 / LM0 / LM1 / VIG0 / VIG1).
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "BaldurDpDisplayContract.h"
#include "DpEdid.h"
#include "DpExternalModes.h"
#include "DpHotplug.h"
#include "DpHw.h"
#include "DpLinkTrain.h"
#include "DpPort.h"
#include "DpQmpPhy.h"
#include "Fsa4480.h"

namespace sm8750dp::baldur {

enum class EngineLevel : uint32_t {
  Disabled = 0,
  Survey = 1,
  AuxEdid = 2,
  LinkStream = 3,
  DpuScanout = 4,
};

enum class EngineStatus : uint8_t {
  Idle = 0,
  SurveyOnly,
  Unclocked,
  UnsupportedPin,
  Fsa4480Error,
  ClockError,
  QmpError,
  AuxError,
  EdidError,
  TrainFailed,
  StreamFailed,
  DpuConflict,
  AuxEdidReady,
  StreamingTpg,
  StreamingDpu,
};

inline const char *engineStatusName(EngineStatus s)
{
  switch (s) {
    case EngineStatus::Idle: return "idle";
    case EngineStatus::SurveyOnly: return "survey-only";
    case EngineStatus::Unclocked: return "unclocked";
    case EngineStatus::UnsupportedPin: return "unsupported-pin";
    case EngineStatus::Fsa4480Error: return "fsa4480-error";
    case EngineStatus::ClockError: return "clock-error";
    case EngineStatus::QmpError: return "qmp-error";
    case EngineStatus::AuxError: return "aux-error";
    case EngineStatus::EdidError: return "edid-error";
    case EngineStatus::TrainFailed: return "train-failed";
    case EngineStatus::StreamFailed: return "stream-failed";
    case EngineStatus::DpuConflict: return "dpu-panel-conflict";
    case EngineStatus::AuxEdidReady: return "aux-edid-ready";
    case EngineStatus::StreamingTpg: return "streaming-tpg";
    case EngineStatus::StreamingDpu: return "streaming-dpu";
  }
  return "?";
}

struct ClockGates {
  uint32_t gccDispAhb = 0, gccUsb30Gdsc = 0, gccUsb3PhyGdsc = 0;
  uint32_t gccUsb3PhyAux = 0, gccUsb3PhyComAux = 0, gccUsb3PhyPipe = 0;
  uint32_t tcsrUsb3Clkref = 0;
  uint32_t dispMdssGdsc = 0, dispInt2Gdsc = 0, dispAhb = 0, dispMdp = 0;
  uint32_t dispDpAux = 0, dispDpLink = 0, dispDpLinkIntf = 0, dispDpPixel0 = 0;

  bool mdssGdscOn() const { return (dispMdssGdsc & kGdscPwrOn) != 0; }
  bool int2GdscOn() const { return (dispInt2Gdsc & kGdscPwrOn) != 0; }
  bool mdssAhbOn() const { return (dispAhb & kCbcrClkOff) == 0; }
  bool mdssMdpOn() const { return (dispMdp & kCbcrClkOff) == 0; }
  bool dpAuxOn() const { return (dispDpAux & kCbcrClkOff) == 0; }
  bool dpLinkOn() const { return (dispDpLink & kCbcrClkOff) == 0; }
  bool dpLinkIntfOn() const { return (dispDpLinkIntf & kCbcrClkOff) == 0; }
  bool dpPixel0On() const { return (dispDpPixel0 & kCbcrClkOff) == 0; }
  bool usb3PhyGdscOn() const { return (gccUsb3PhyGdsc & kGdscPwrOn) != 0; }
  bool usb3PhyAuxOn() const { return (gccUsb3PhyAux & kCbcrClkOff) == 0; }
  bool usb3PhyComAuxOn() const { return (gccUsb3PhyComAux & kCbcrClkOff) == 0; }
  bool usb3ClkrefOn() const { return (tcsrUsb3Clkref & 1u) != 0; }

  bool canAccessQmp() const { return usb3PhyGdscOn() && usb3PhyAuxOn() && usb3PhyComAuxOn(); }
  bool canAccessMdss() const { return mdssGdscOn() && mdssAhbOn(); }
  bool canAccessDpCore() const { return mdssGdscOn() && mdssAhbOn() && dpAuxOn(); }
  bool canAccessDpLink() const { return canAccessDpCore() && dpLinkOn() && dpLinkIntfOn(); }
  bool canAccessDpP0() const { return canAccessDpLink() && dpPixel0On(); }
};

struct DisplaySmmuSnapshot {
  bool valid = false;
  bool unique = false;
  bool cbRead = false;
  uint32_t smrIdx = 0, smr = 0, s2cr = 0;
  uint32_t bank = 0, cbOff = 0, cbar = 0, cba2r = 0;
  uint32_t sctlr = 0, tcr = 0, fsr = 0;
  uint64_t ttbr0 = 0, far = 0;
};

// Decode live SM8850 DISP_CC_MDSS_MDP_CLK frequency (kHz) from DISP_CC_PLL0 + MDP RCG CFG.
inline uint32_t decodeMdpClkKhz(uint32_t pllLVal, uint32_t pllAlphaVal, uint32_t pllUserCtl, uint32_t mdpRcgCfg)
{
  const uint32_t src = (mdpRcgCfg >> 8) & 7u;
  const uint32_t hid = mdpRcgCfg & 0x1fu;
  const uint32_t div2 = hid ? (hid + 1u) : 2u; // half-integer divider * 2 (hid=5 -> /3.0 -> div2=6)
  if (src == 0u) return uint32_t((19200ULL * 2ULL) / div2);
  if (src != 1u) return 0u;
  const uint32_t l = pllLVal & 0xffffu;
  const uint32_t alpha = pllAlphaVal & 0xffffu;
  if (!l) return 0u;
  const uint32_t postDiv = ((pllUserCtl >> 8) & 0xfu) + 1u;
  const uint64_t vcoKhz = (((uint64_t(l) << 16) | uint64_t(alpha)) * 19200ULL) >> 16;
  return uint32_t((vcoKhz * 2ULL) / (uint64_t(postDiv) * div2));
}

struct SurveySnapshot {
  ClockGates gates{};
  bool qmpRead = false;
  uint32_t qmpPhyMode = 0, qmpTypecCtrl = 0, qmpResetOvrd = 0;
  uint32_t qmpDpPhyPdCtl = 0, qmpDpPhyMode = 0, qmpDpPhyStatus = 0;
  uint32_t qmpSerdesCmn = 0, qmpSerdesCReady = 0;

  bool mdssRead = false;
  uint32_t mdssHwRev = 0, mdpDpPhyIntfSel = 0, mdpRcgCfg = 0;
  uint32_t pll0Mode = 0, pll0Opmode = 0, pll0LVal = 0, pll0AlphaVal = 0, pll0UserCtl = 0, mdpClkKhz = 0;
  uint32_t ctl0IntfActive = 0, ctl0PipeActive = 0;
  uint32_t ctl1IntfActive = 0, ctl1PipeActive = 0;
  uint32_t intf0TimingEn = 0, intf1FrameCount = 0, intf1Cfg2 = 0, intf1Mux = 0, pp0PpbFifo = 0;
  uint32_t vig0Addr = 0, vig0Stride = 0, vig0Format = 0, vig0Unpack = 0;
  uint32_t vig0OpMode = 0, vig1OutXy = 0, lm1OpMode = 0;
  uint32_t vig0DangerLut = 0, vig0SafeLut = 0, vig0Creq0 = 0, vig0Creq1 = 0, vig0QosCtrl = 0;
  uint32_t vbifRdLim0 = 0, vbifRdLim1 = 0, vbifMem0 = 0, vbifQosRp0 = 0;
  DisplaySmmuSnapshot smmu{};

  bool dpCoreRead = false;
  uint32_t dpHwVersion = 0, dpIntrStatus = 0, dpHpdIntStatus = 0, dpAuxStatus = 0;

  bool dpLinkRead = false;
  uint32_t dpMainlinkCtrl = 0, dpMainlinkReady = 0;

  Fsa4480Snapshot fsa{};
};

// Exact 16-bit MND RCG programming parameters for DISP_CC_MDSS_DPTX0_PIXEL0_CLK_SRC (0x8218).
struct Pixel0Mnd {
  bool valid = false;
  uint16_t m = 0, n = 0;
  uint32_t regM = 0, regN = 0, regD = 0;
  uint32_t actualKhz = 0;
  uint32_t mvid = 0, nvid = 0;
};

struct ScanoutConfig {
  uint32_t fbIova = uint32_t(kDefaultSplashFb);
  uint32_t fbWidth = 1904u;
  uint32_t fbHeight = 3040u;
  uint32_t fbStride = 7616u;
};

// Exact Qualcomm Transfer Unit register values matching Linux drm/msm/dp/dp_ctrl.c (_dp_ctrl_calc_tu).
struct DpTuRegs {
  bool valid = false;
  uint8_t tuSizeMinus1 = 63;
  uint8_t validBoundary = 0;
  uint8_t validLowerBoundary = 0;
  uint8_t upperBoundaryCount = 0;
  uint8_t lowerBoundaryCount = 0;
  uint16_t delayStartLink = 0;
  bool boundaryModerationEn = false;

  uint32_t regValidBoundary() const { return uint32_t(validBoundary) | (uint32_t(delayStartLink) << 16); }
  uint32_t regTu() const { return uint32_t(tuSizeMinus1); }
  uint32_t regValidBoundary2() const
  {
    return (boundaryModerationEn ? 1u : 0u) | (uint32_t(validLowerBoundary & 0x7fu) << 1) |
           (uint32_t(upperBoundaryCount & 0xfu) << 16) | (uint32_t(lowerBoundaryCount & 0xfu) << 20);
  }
};

// Persistent snapshot captured right after active stream bring-up (survives subsequent HDMI unplug).
struct ActiveStreamSnapshot {
  bool valid = false;
  bool dualLm = false;
  bool wideBus = false;
  bool tpg = false;
  bool mainlinkReady = false;
  bool intf0Underrun = false;
  bool intf0Vsync = false;
  uint32_t linkRateKhz = 0;
  uint32_t lanes = 0;
  uint32_t modeW = 0, modeH = 0, modePixelHz = 0;
  uint32_t fbIova = 0, fbW = 0, fbH = 0, fbStride = 0;
  uint32_t tuReg = 0, vbReg = 0, vb2Reg = 0;
  uint32_t pxl0Cfg = 0, pxl0M = 0, pxl0N = 0, linkDiv = 0;
  uint32_t dpPhySel = 0, intf0Status = 0, intf0FrameCount = 0, intf0FrameDelta = 0, intf0LineCount = 0;
  uint32_t intf0Cfg2 = 0, intf0AlignCtrl = 0, intf0Mux = 0, intf0UrLine = 0, pp2PpbFifo = 0, pp3PpbFifo = 0;
  uint32_t ctl1Flush = 0, ctl1Master = 0, dma0CurAddr = 0, dma1CurAddr = 0, vig0OpMode = 0;
  uint32_t dpMainlinkCtrl = 0, dpP0TimingEn = 0;
  uint32_t vbifRdLim0 = 0, vbifRdLim1 = 0, vbifMem0 = 0, vbifQosRp0 = 0;
  DisplaySmmuSnapshot smmu{};
  bool smmuRecovered = false;
};

// Compact link training trace captured during EngineSink callbacks so any train-failed exposes
// exact DPCD 0x00600 power wake state and 0x202..0x207 lane status bytes in BaldurDpDetail / IOLog.
struct TrainDiagSnapshot {
  bool valid = false;
  bool d0Attempted = false;
  bool d0Ok = false;
  uint8_t d0Before = 0xff;
  uint8_t d0After = 0xff;
  uint8_t retries = 0;
  uint8_t eqFallback = 0; // 0=none, 3=downgraded from TPS4, 2=forced TPS2
  uint8_t attempts = 0;
  uint8_t auxErrors = 0;
  uint8_t lastAuxStatus = 0;
  uint8_t lastPattern = 0;
  bool sawTps1 = false;
  bool sawEq = false;
  bool crEverPassed = false;
  uint32_t firstRateKhz = 0;
  uint32_t lastRateKhz = 0;
  uint8_t firstLanes = 0;
  uint8_t lastLanes = 0;
  uint8_t lastSwing = 0;
  uint8_t lastPre = 0;
  uint8_t firstStatus[6] = {};
  uint8_t lastStatus[6] = {};
  bool hasFirstStatus = false;
  bool hasLastStatus = false;
  bool tps1Ready = false;

  void resetForRetry(uint8_t nextEqFallback)
  {
    if (retries < 255u) ++retries;
    eqFallback = nextEqFallback;
    attempts = 0;
    auxErrors = 0;
    lastAuxStatus = 0;
    lastPattern = 0;
    sawTps1 = false;
    sawEq = false;
    crEverPassed = false;
    tps1Ready = false;
    firstRateKhz = 0;
    lastRateKhz = 0;
    firstLanes = 0;
    lastLanes = 0;
    lastSwing = 0;
    lastPre = 0;
    memset(firstStatus, 0, sizeof(firstStatus));
    memset(lastStatus, 0, sizeof(lastStatus));
    hasFirstStatus = false;
    hasLastStatus = false;
  }
};

// Compact QMP v8 / DISPCC / DP0 register dump captured at cold boot (survey), pre-plug
// (right before prepareAuxHardware), and post-PHY / post-TPS1 on the first attempt of each plug.
// Preserved across teardownHardware() so IOReg "BaldurDpPhyDump" & IOLog always expose exact
// live hardware registers from the last plug attempt.
struct PhyDumpSnapshot {
  bool bootValid = false;
  uint32_t bootComMode = 0, bootComSwReset = 0, bootComPd = 0, bootComTypec = 0, bootComOvrd = 0;
  uint32_t bootPhyCfg = 0, bootPhyPd = 0, bootPhyMode = 0, bootPhySt = 0;
  uint32_t bootSdCmn = 0, bootSdCReady = 0;

  bool preValid = false;
  uint32_t preComMode = 0, preComPd = 0, preComOvrd = 0, prePhyPd = 0, preTxABias = 0, preTxBBias = 0;

  bool valid = false;
  uint32_t plugCount = 0;
  uint8_t orientation = 0, pin = 0, lanes = 0;
  uint32_t rateKhz = 0;
  bool tps1Ready = false;
  bool linkRcgParkOk = true;
  bool pixel0RcgParkOk = true;

  uint32_t comMode = 0, comSwReset = 0, comPd = 0, comSwi = 0, comTypec = 0, comOvrd = 0;
  uint32_t phyCfg = 0, phyCfg1 = 0, phyPd = 0, phyMode = 0, phyVcoDiv = 0, phySt = 0, phySpare0 = 0;
  uint32_t sdCmn = 0, sdCReady = 0, sdResetSm = 0, sdBiasEn = 0;
  uint32_t txADrv = 0, txAEmp = 0, txABias = 0, txAHz = 0, txAPol = 0;
  uint32_t txBDrv = 0, txBEmp = 0, txBBias = 0, txBHz = 0, txBPol = 0;
  uint32_t ccLinkRcgCmd = 0, ccLinkRcgCfg = 0, ccLinkDiv = 0, ccLinkCbcr = 0, ccLinkIntfCbcr = 0;
  uint32_t ccPxlRcgCmd = 0, ccPxlRcgCfg = 0, tcsrUsb3Ref = 0;
  uint32_t dpMlCtrl = 0, dpStateCtrl = 0, dpCfgCtrl = 0, dpLaneMap = 0, dpMlReady = 0;
  uint32_t dpAhbPhyCtrl = 0, dpAhbClkCtrl = 0, dpAhbClkActive = 0;
};

// Exact 32.32 fixed-point arithmetic (matching Linux drm_fixp_* without libgcc __divti3 calls in XNU).
namespace fixp {
inline uint64_t u128DivU64(uint64_t hi, uint64_t lo, uint64_t den)
{
  if (!den) return 0;
  uint64_t rem = hi % den;
  uint64_t q = 0;
  for (int i = 63; i >= 0; --i) {
    const uint64_t carry = rem >> 63;
    rem = (rem << 1) | ((lo >> i) & 1ULL);
    if (carry || rem >= den) {
      rem -= den;
      q |= (1ULL << i);
    }
  }
  return q;
}

inline int64_t fromFrac(int64_t a, int64_t b)
{
  if (!b) return 0;
  const bool neg = (a < 0) != (b < 0);
  const uint64_t ua = a < 0 ? uint64_t(-a) : uint64_t(a);
  const uint64_t ub = b < 0 ? uint64_t(-b) : uint64_t(b);
  const uint64_t q = u128DivU64(ua >> 32, ua << 32, ub);
  return neg ? -int64_t(q) : int64_t(q);
}

inline int64_t mul(int64_t a, int64_t b)
{
  const bool neg = (a < 0) != (b < 0);
  const uint64_t ua = a < 0 ? uint64_t(-a) : uint64_t(a);
  const uint64_t ub = b < 0 ? uint64_t(-b) : uint64_t(b);
  const unsigned __int128 prod = (unsigned __int128)(ua) * (unsigned __int128)(ub);
  const uint64_t res = uint64_t(prod >> 32);
  return neg ? -int64_t(res) : int64_t(res);
}

inline int64_t div(int64_t a, int64_t b)
{
  if (!b) return 0;
  const bool neg = (a < 0) != (b < 0);
  const uint64_t ua = a < 0 ? uint64_t(-a) : uint64_t(a);
  const uint64_t ub = b < 0 ? uint64_t(-b) : uint64_t(b);
  const uint64_t q = u128DivU64(ua >> 32, ua << 32, ub);
  return neg ? -int64_t(q) : int64_t(q);
}

inline int64_t toInt(int64_t fp) { return fp >= 0 ? (fp >> 32) : -((-fp) >> 32); }

inline int64_t toIntCeil(int64_t fp)
{
  if (fp <= 0) return toInt(fp);
  const uint64_t u = uint64_t(fp);
  return int64_t((u >> 32) + ((u & 0xffffffffULL) ? 1ULL : 0ULL));
}
}  // namespace fixp

// Port of Linux drm/msm/dp/dp_ctrl.c _dp_ctrl_calc_tu() for RGB888 SST (no floats, no heap allocation).
inline DpTuRegs computeQualcommDpTu(const DpTiming &timing, DpLink link)
{
  DpTuRegs out{};
  if (!timing.pixelKhz || !timing.hActive || !timing.hBlank || !link.rateKhz || !link.lanes) return out;

  const int nlanes = int(link.lanes);
  constexpr int bpp = 24;
  const int64_t lclkFp = fixp::fromFrac(int64_t(link.rateKhz), 1000);
  const int64_t pclkFp = fixp::fromFrac(int64_t(timing.pixelKhz), 1000);
  const int64_t lwidthFp = fixp::fromFrac(int64_t(timing.hActive), 1);
  const int64_t hbpFp = fixp::fromFrac(int64_t(timing.hBlank), 1);
  const int64_t bppOver8Fp = fixp::fromFrac(bpp, 8);
  const int64_t eightOverBppFp = fixp::fromFrac(8, bpp);
  const int64_t lclkOverPclkFp = fixp::div(lclkFp, pclkFp);

  int64_t ratioFp = fixp::div(fixp::div(fixp::mul(pclkFp, bppOver8Fp), fixp::fromFrac(nlanes, 1)), lclkFp);
  const int64_t origRatioFp = ratioFp;
  if (ratioFp <= 0 || ratioFp > fixp::fromFrac(1, 1)) return out;

  const int64_t ratioInt = fixp::toInt(ratioFp);
  if ((timing.hActive % link.lanes) != 0 && !ratioInt) {
    ratioFp = fixp::mul(ratioFp, fixp::fromFrac(1001, 1000));
    if (fixp::toInt(ratioFp) >= 1) ratioFp = fixp::fromFrac(1, 1);
  }

  // Legacy TU size selection (32..64) minimizing ceiling error.
  int64_t bestLegacyErr = fixp::fromFrac(1000, 1);
  int tuDesired = 64;
  for (int ts = 32; ts <= 64; ++ts) {
    const int64_t t2 = fixp::mul(ratioFp, fixp::fromFrac(ts, 1));
    const int64_t nErr = fixp::fromFrac(fixp::toIntCeil(t2), 1) - t2;
    if (nErr < bestLegacyErr) {
      bestLegacyErr = nErr;
      tuDesired = ts;
    }
  }

  int validBoundary = int(fixp::toIntCeil(fixp::mul(ratioFp, fixp::fromFrac(tuDesired, 1))));
  if (validBoundary <= 0 || validBoundary > 64) return out;

  const int64_t nTusFp = fixp::div(fixp::mul(lwidthFp, bppOver8Fp), fixp::fromFrac(validBoundary, 1));
  int nTus = int(fixp::toInt(nTusFp));
  if ((uint64_t(nTusFp) & 0xffffffffULL) > 0xfffff000ULL) ++nTus;
  const bool evenLegacy = (nTus % nlanes) == 0;

  const int64_t extraBytesFp =
      fixp::mul(fixp::fromFrac(nTus + 1, 1),
                fixp::fromFrac(validBoundary, 1) - fixp::mul(origRatioFp, fixp::fromFrac(tuDesired, 1)));
  const int64_t extraBytes = fixp::toInt(extraBytesFp) ? fixp::toIntCeil(extraBytesFp) : 0;
  const int64_t extraPclkFp = fixp::mul(fixp::fromFrac(extraBytes, 1), eightOverBppFp);
  const int64_t extraPclk = (extraBytes && extraPclkFp) ? fixp::toIntCeil(extraPclkFp) : fixp::toInt(extraPclkFp);
  const int64_t extraLclkFp = fixp::mul(fixp::fromFrac(extraPclk, 1), lclkOverPclkFp);
  const int extraLclk = extraLclkFp ? int(fixp::toIntCeil(extraLclkFp)) : 0;
  const int extraBufMargin = int(fixp::toIntCeil(fixp::mul(fixp::fromFrac(4, 1), lclkOverPclkFp)));
  int delayStart = extraLclk + (tuDesired - validBoundary) + extraBufMargin;

  const int64_t hbpTimeFp = fixp::div(hbpFp - fixp::fromFrac(4, 1), pclkFp);
  const int64_t hactTimeFp = fixp::div(lwidthFp, pclkFp);
  const int64_t dsTimeFp = fixp::div(fixp::fromFrac(delayStart, 1), lclkFp);
  const bool minHblankViolated = (hbpTimeFp < dsTimeFp) || (hactTimeFp < dsTimeFp);

  const int64_t ratioByTuFp = fixp::mul(ratioFp, fixp::fromFrac(tuDesired, 1));
  int64_t diffAbsFp = fixp::fromFrac(validBoundary, 1) - ratioByTuFp;
  if (diffAbsFp < 0) diffAbsFp = -diffAbsFp;
  if (!fixp::toInt(diffAbsFp) && diffAbsFp <= 0xffffLL) diffAbsFp = 0;

  bool bmEn = false;
  int upperCnt = 0, lowerCnt = 0;
  bool evenBf = false;
  const int nSymbols = int(fixp::toIntCeil(fixp::mul(lwidthFp, bppOver8Fp)));

  // Brute-force boundary moderation search matching Linux DP_BRUTE_FORCE == 1.
  if (diffAbsFp != 0 || minHblankViolated) {
    for (int extraDelay = 4; extraDelay >= 1 && !bmEn; --extraDelay) {
      const int eb = int(fixp::toIntCeil(fixp::mul(fixp::fromFrac(extraDelay, 1), lclkOverPclkFp)));
      int64_t bestErr = fixp::fromFrac(1000, 1);
      bool lowerErrSeen = false;
      for (int ts = 32; ts <= 64; ++ts) {
        const int64_t rByTsFp = fixp::mul(ratioFp, fixp::fromFrac(ts, 1));
        const int64_t origRByTsFp = fixp::mul(origRatioFp, fixp::fromFrac(ts, 1));
        const int nvb = int(fixp::toIntCeil(rByTsFp));
        if (nvb <= 1) continue;
        for (int u = 1; u <= 15; ++u) {
          for (int l = 1; l <= 15; ++l) {
            const int64_t avgFp = fixp::fromFrac(int64_t(u * nvb + l * (nvb - 1)), int64_t(u + l));
            const int64_t nErrFp = avgFp - rByTsFp;
            if (nErrFp < 0) continue;

            const int64_t ntFp = fixp::div(fixp::mul(lwidthFp, bppOver8Fp), avgFp);
            int nt = int(fixp::toInt(ntFp));
            if ((uint64_t(ntFp) & 0xffffffffULL) > 0xfffff000ULL) ++nt;
            const int ntPerLane = nt / nlanes;
            if (ntPerLane <= 0) continue;

            const int64_t remSymPlFp =
                fixp::div(fixp::fromFrac(nSymbols, 1) - fixp::mul(fixp::fromFrac(nt, 1), avgFp),
                          fixp::fromFrac(nlanes, 1));
            const int paired = ntPerLane / (u + l);
            const int remT = ntPerLane - paired * (u + l);
            const int remU = remT > u ? u : remT;
            const int remL = remT > u ? (remT - u) : 0;
            const int64_t totValidFp =
                fixp::fromFrac(int64_t(paired * (u * nvb + l * (nvb - 1)) + remU * nvb + remL * (nvb - 1)), 1);
            int64_t effValidFp = 0;
            if (remSymPlFp != 0) {
              const int64_t lastPartialFp = fixp::div(remSymPlFp, fixp::fromFrac(ts, 1));
              effValidFp = fixp::div(totValidFp + remSymPlFp, fixp::fromFrac(ntPerLane, 1) + lastPartialFp);
            } else {
              effValidFp = fixp::div(totValidFp, fixp::fromFrac(ntPerLane, 1));
            }
            const int64_t nnErrFp = effValidFp - rByTsFp;
            if (nnErrFp < 0) continue;

            const int ntIncl = int(fixp::toIntCeil(ntFp));
            const int64_t t1Fp = fixp::mul(fixp::fromFrac(ntIncl, 1), avgFp - origRByTsFp);
            const int64_t t1 = t1Fp > 0 ? fixp::toIntCeil(t1Fp) : 0;
            const int64_t t2Fp = fixp::mul(fixp::fromFrac(u * nlanes, 1), fixp::fromFrac(nvb, 1) - origRByTsFp);
            const int64_t t2 = t2Fp > 0 ? fixp::toIntCeil(t2Fp) : 0;
            const int64_t epFp = fixp::mul(fixp::fromFrac(t1 + t2, 1), eightOverBppFp);
            const int64_t ep = epFp > 0 ? fixp::toIntCeil(epFp) : 0;
            const int64_t elFp = fixp::mul(fixp::fromFrac(ep, 1), lclkOverPclkFp);
            const int el = elFp > 0 ? int(fixp::toIntCeil(elFp)) : 0;
            const int dsTmp = el + (ts - nvb + 1) + eb;
            const int64_t dsTmpTimeFp = fixp::div(fixp::fromFrac(dsTmp, 1), lclkFp);
            const bool even = (nt % nlanes) == 0;

            if ((even || (!evenBf && !evenLegacy)) && nnErrFp < bestErr &&
                (nnErrFp < diffAbsFp || minHblankViolated) && (hbpTimeFp >= dsTmpTimeFp) && dsTmp <= 1023) {
              bestErr = nnErrFp;
              bmEn = true;
              tuDesired = ts;
              validBoundary = nvb;
              upperCnt = u;
              lowerCnt = l;
              delayStart = dsTmp;
              evenBf = true;
            } else if (!lowerErrSeen && nnErrFp < diffAbsFp) {
              lowerErrSeen = true;
            }
          }
        }
      }
      if (!lowerErrSeen) break;
    }
  }

  if (delayStart < 0) delayStart = 0;
  if (delayStart > 1023) delayStart = 1023;
  out.valid = true;
  out.tuSizeMinus1 = uint8_t(tuDesired - 1);
  out.validBoundary = uint8_t(validBoundary);
  out.validLowerBoundary = bmEn ? uint8_t(validBoundary - 1) : 0u;
  out.upperBoundaryCount = bmEn ? uint8_t(upperCnt) : 0u;
  out.lowerBoundaryCount = bmEn ? uint8_t(lowerCnt) : 0u;
  out.delayStartLink = uint16_t(delayStart);
  out.boundaryModerationEn = bmEn;
  return out;
}

// Continued-fraction best rational approximation num/den ~= target/parent with num,den <= maxDen.
inline void bestRational16(uint64_t target, uint64_t parent, uint32_t maxDen, uint32_t &outNum, uint32_t &outDen)
{
  outNum = 0;
  outDen = 1;
  if (!target || !parent || !maxDen) return;
  if (target >= parent) {
    outNum = 1;
    outDen = 1;
    return;
  }
  uint64_t n0 = 0, d0 = 1, n1 = 1, d1 = 0;
  uint64_t x = target, y = parent;
  while (y) {
    const uint64_t a = x / y;
    const uint64_t n2 = a * n1 + n0;
    const uint64_t d2 = a * d1 + d0;
    if (n2 > maxDen || d2 > maxDen) {
      uint64_t k = maxDen;
      if (n1) {
        const uint64_t kn = (maxDen - n0) / n1;
        if (kn < k) k = kn;
      }
      if (d1) {
        const uint64_t kd = (maxDen - d0) / d1;
        if (kd < k) k = kd;
      }
      if (k) {
        const uint64_t semiN = k * n1 + n0;
        const uint64_t semiD = k * d1 + d0;
        const uint64_t err1 = (n1 * parent > target * d1) ? (n1 * parent - target * d1) : (target * d1 - n1 * parent);
        const uint64_t err2 = (semiN * parent > target * semiD) ? (semiN * parent - target * semiD)
                                                                : (target * semiD - semiN * parent);
        if (err2 * d1 < err1 * semiD) {
          outNum = uint32_t(semiN);
          outDen = uint32_t(semiD);
          return;
        }
      }
      break;
    }
    n0 = n1;
    d0 = d1;
    n1 = n2;
    d1 = d2;
    const uint64_t rem = x - a * y;
    x = y;
    y = rem;
  }
  outNum = uint32_t(n1);
  outDen = uint32_t(d1 ? d1 : 1);
}

// Compute DISPCC PIXEL0 16-bit MND registers and DP MSA MVID/NVID (matching msm_dp_ctrl_config_msa).
inline Pixel0Mnd computePixel0Mnd(uint32_t linkRateKhz, uint32_t modePixelKhz, bool wideBus)
{
  Pixel0Mnd out{};
  if (!modePixelKhz) return out;

  uint32_t vcoDivisor = 0;
  switch (linkRateKhz) {
    case kDpRbrKhz: vcoDivisor = 2; break;
    case kDpHbrKhz: vcoDivisor = 2; break;
    case kDpHbr2Khz: vcoDivisor = 4; break;
    case kDpHbr3Khz: vcoDivisor = 6; break;
    default: return out;
  }
  const uint32_t parentKhz = uint32_t((uint64_t(linkRateKhz) * 10u) / vcoDivisor);
  const uint32_t targetPclkKhz = wideBus ? (modePixelKhz >> 1) : modePixelKhz;
  if (!targetPclkKhz || targetPclkKhz > parentKhz) return out;

  // DISPCC PIXEL0 RCG MND for targetPclkKhz / parentKhz.
  uint32_t pNum = 0, pDen = 1;
  bestRational16(targetPclkKhz, parentKhz, 0xffffu, pNum, pDen);
  if (!pNum || !pDen) return out;

  out.m = uint16_t(pNum);
  out.n = uint16_t(pDen);
  out.regM = uint32_t(pNum) & 0xffffu;
  out.regN = uint32_t(~(pDen - pNum)) & 0xffffu;
  out.regD = uint32_t(~pDen) & 0xffffu;
  out.actualKhz = uint32_t((uint64_t(parentKhz) * pNum) / pDen);

  // Derive DP MSA MVID / NVID directly from the actual DISPCC PIXEL0 MND fraction (pNum/pDen) so
  // MVID/NVID matches the live hardware pixel clock / link clock ratio with 0 ppm quantization drift.
  uint32_t mNum = pNum;
  uint32_t mDen = pDen;
  if (wideBus) {
    if ((mDen & 1u) == 0u) mDen >>= 1;
    else mNum *= 2u;
  }
  uint32_t mvid = mNum * 5u;
  uint32_t nvid = mDen;
  if (nvid < kDpNvid) {
    const uint32_t mult = kDpNvid / nvid;
    mvid *= mult;
    nvid *= mult;
  }
  if (linkRateKhz == kDpHbr2Khz) nvid *= 2u;
  if (linkRateKhz == kDpHbr3Khz) nvid *= 3u;
  out.mvid = mvid;
  out.nvid = nvid;
  out.valid = true;
  return out;
}

// Convert DpExternalTiming back to DpTiming for MSA/TU calculations.
inline DpTiming externalToTiming(const DpExternalTiming &ext)
{
  DpTiming t{};
  t.pixelKhz = ext.pixelHz / 1000u;
  t.hActive = uint16_t(ext.horizontal.active);
  t.hBlank = uint16_t(ext.horizontal.total - ext.horizontal.active);
  t.hSyncOffset = uint16_t(ext.horizontal.frontPorch);
  t.hSyncWidth = uint16_t(ext.horizontal.syncWidth);
  t.vActive = uint16_t(ext.vertical.active);
  t.vBlank = uint16_t(ext.vertical.total - ext.vertical.active);
  t.vSyncOffset = uint16_t(ext.vertical.frontPorch);
  t.vSyncWidth = uint16_t(ext.vertical.syncWidth);
  t.hSyncPositive = ext.horizontal.positiveSync;
  t.vSyncPositive = ext.vertical.positiveSync;
  t.separateSync = true;
  t.interlaced = false;
  return t;
}

template <typename Hal>
class BaldurDpEngine {
 public:
  BaldurDpEngine() = default;
  explicit BaldurDpEngine(Hal &hal) : hal_(&hal) {}
  void attach(Hal &hal) { hal_ = &hal; }

  void setLevel(EngineLevel level) { level_ = level; }
  void setTpg(bool enable) { tpg_ = enable; }
  void setMaxWidth(uint32_t maxW) { maxWidth_ = maxW; }
  void setScanoutConfig(const ScanoutConfig &cfg) { scanout_ = cfg; }
  bool applyScanoutConfig(const ScanoutConfig &cfg)
  {
    scanout_ = cfg;
    if (!dpuActive_) return true;
    return updateDpu13ScanoutLive();
  }

  EngineLevel level() const { return level_; }
  bool tpgEnabled() const { return tpg_; }
  uint32_t maxWidth() const { return maxWidth_; }
  EngineStatus status() const { return status_; }
  bool isStreaming() const { return status_ == EngineStatus::StreamingDpu || status_ == EngineStatus::StreamingTpg; }
  uint32_t generation() const { return generation_; }
  uint32_t activeModeIndex() const { return activeModeIndex_; }
  const ScanoutConfig &scanoutConfig() const { return scanout_; }
  const SurveySnapshot &lastSurvey() const { return survey_; }
  const Fsa4480Snapshot &lastFsa() const { return fsa_; }
  const PortState &portState() const { return port_; }
  const DpHotplug &hotplug() const { return hotplug_; }
  const EdidInfo &edidInfo() const { return edid_; }
  const DpExternalModes &modes() const { return modes_; }
  const DpReceiverCaps &receiverCaps() const { return caps_; }
  DpLink activeLink() const { return activeLink_; }
  const DpExternalTiming &activeMode() const { return activeMode_; }
  const ActiveStreamSnapshot &lastActiveStream() const { return lastActive_; }
  const TrainDiagSnapshot &trainDiag() const { return trainDiag_; }
  const PhyDumpSnapshot &phyDump() const { return phyDump_; }
  uint32_t dpHwVersion() const { return dpHwVersion_; }
  uint32_t edidLength() const { return edidBytes_; }
  const uint8_t *edidRaw() const { return edidRaw_; }
  bool dpuActive() const { return dpuActive_; }
  bool dualLmActive() const { return dualLmActive_; }
  bool wideBusActive() const { return wideBusActive_; }
  bool tpgActive() const { return tpgActive_; }
  bool linkPowered() const { return linkPowered_; }
  DpHotplugStatus lastHotplugStatus() const { return lastHotplugStatus_; }
  EdidStatus lastEdidStatus() const { return lastEdidStatus_; }
  uint8_t lastPhyStage() const { return lastPhyStage_; }
  uint8_t lastStreamStage() const { return lastStreamStage_; }

  bool populateDisplayInfo(BaldurDpDisplayInfo &out) const
  {
    if (out.size < sizeof(BaldurDpDisplayInfo) || out.version != kBaldurDpDisplayContractVersion) return false;
    fillDisplayInfo(out, generation_, isStreaming(), activeModeIndex_, modes_, edid_, edidRaw_, edidBytes_);
    return true;
  }

  // Apply an external display mode and/or scanout buffer request without dropping the trained DP link.
  // Returns false with notReady=true if a mode switch was requested while disconnected.
  bool applyModeRequest(const BaldurDpModeRequest &req, bool &notReady)
  {
    notReady = false;
    if (req.size < sizeof(BaldurDpModeRequest) || req.version != kBaldurDpDisplayContractVersion) return false;

    const bool keepMode = (req.modeIndex == kBaldurDpKeepActiveMode);
    if (!keepMode) {
      if (!isStreaming()) {
        notReady = true;
        return false;
      }
      if (req.modeIndex >= modes_.count) return false;
    }

    DpExternalTiming targetMode{};
    if (!keepMode) {
      targetMode = modes_.modes[req.modeIndex];
    } else if (isStreaming()) {
      targetMode = activeMode_;
    }

    ScanoutConfig nextScan = scanout_;
    if (req.fbIova) nextScan.fbIova = req.fbIova;
    if (req.fbWidth) nextScan.fbWidth = req.fbWidth;
    else if (targetMode.horizontal.active) nextScan.fbWidth = targetMode.horizontal.active;
    if (req.fbHeight) nextScan.fbHeight = req.fbHeight;
    else if (targetMode.vertical.active) nextScan.fbHeight = targetMode.vertical.active;
    if (req.fbStride) nextScan.fbStride = req.fbStride;
    else if (nextScan.fbWidth) nextScan.fbStride = nextScan.fbWidth * 4u;

    if (keepMode || (isStreaming() && req.modeIndex == activeModeIndex_)) {
      return applyScanoutConfig(nextScan);
    }
    return switchStreamMode(req.modeIndex, nextScan);
  }

  // Read live clock/GDSC state without performing a single write.
  ClockGates readClockGates() const
  {
    ClockGates g{};
    if (!hal_) return g;
    g.gccDispAhb = hal_->rdGcc(kGccDispAhb);
    g.gccUsb30Gdsc = hal_->rdGcc(kGccUsb30Gdsc);
    g.gccUsb3PhyGdsc = hal_->rdGcc(kGccUsb3PhyGdsc);
    g.gccUsb3PhyAux = hal_->rdGcc(kGccUsb3PhyAux);
    g.gccUsb3PhyComAux = hal_->rdGcc(kGccUsb3PhyComAux);
    g.gccUsb3PhyPipe = hal_->rdGcc(kGccUsb3PhyPipe);
    g.tcsrUsb3Clkref = hal_->rdTcsr(kTcsrUsb3ClkrefEn);
    g.dispMdssGdsc = hal_->rdDispCc(kCcMdssGdsc);
    g.dispInt2Gdsc = hal_->rdDispCc(kCcInt2Gdsc);
    g.dispAhb = hal_->rdDispCc(kCcAhb);
    g.dispMdp = hal_->rdDispCc(kCcMdp);
    g.dispDpAux = hal_->rdDispCc(kCcDpAux);
    g.dispDpLink = hal_->rdDispCc(kCcDpLink);
    g.dispDpLinkIntf = hal_->rdDispCc(kCcDpLinkIntf);
    g.dispDpPixel0 = hal_->rdDispCc(kCcDpPixel0);
    return g;
  }

  // Level 1: strictly read-only hardware survey. Never writes MMIO or I2C and never loads unclocked blocks.
  SurveySnapshot survey()
  {
    SurveySnapshot s{};
    if (!hal_) return s;
    s.gates = readClockGates();

    if (s.gates.canAccessQmp()) {
      s.qmpRead = true;
      s.qmpPhyMode = hal_->rdQmp(kDpComPhyMode);
      s.qmpTypecCtrl = hal_->rdQmp(kDpComTypec);
      s.qmpResetOvrd = hal_->rdQmp(kDpComResetOvrd);
      s.qmpDpPhyPdCtl = hal_->rdQmp(kQmpDpPhy + kDpPhyPdCtl);
      s.qmpDpPhyMode = hal_->rdQmp(kQmpDpPhy + kDpPhyMode);
      s.qmpDpPhyStatus = hal_->rdQmp(kQmpDpPhy + kDpPhyStatus);
      s.qmpSerdesCmn = hal_->rdQmp(kQmpDpSerdes + kSerdesCmnStatus);
      s.qmpSerdesCReady = hal_->rdQmp(kQmpDpSerdes + kSerdesCReadyStatus);
      if (!phyDump_.bootValid) {
        phyDump_.bootValid = true;
        phyDump_.bootComMode = s.qmpPhyMode;
        phyDump_.bootComSwReset = hal_->rdQmp(kDpComSwReset);
        phyDump_.bootComPd = hal_->rdQmp(kDpComPowerDown);
        phyDump_.bootComTypec = s.qmpTypecCtrl;
        phyDump_.bootComOvrd = s.qmpResetOvrd;
        phyDump_.bootPhyCfg = hal_->rdQmp(kQmpDpPhy + kDpPhyCfg);
        phyDump_.bootPhyPd = s.qmpDpPhyPdCtl;
        phyDump_.bootPhyMode = s.qmpDpPhyMode;
        phyDump_.bootPhySt = s.qmpDpPhyStatus;
        phyDump_.bootSdCmn = s.qmpSerdesCmn;
        phyDump_.bootSdCReady = s.qmpSerdesCReady;
      }
    }

    if (s.gates.canAccessMdss()) {
      s.mdssRead = true;
      s.mdssHwRev = hal_->rdMdss(kMdssHwRev);
      s.mdpDpPhyIntfSel = hal_->rdMdss(kMdpTopDpPhyIntfSel);
      s.mdpRcgCfg = hal_->rdDispCc(kCcMdpRcg + kRcgCfg);
      s.pll0Mode = hal_->rdDispCc(kCcPll0Mode);
      s.pll0Opmode = hal_->rdDispCc(kCcPll0Opmode);
      s.pll0LVal = hal_->rdDispCc(kCcPll0LVal);
      s.pll0AlphaVal = hal_->rdDispCc(kCcPll0AlphaVal);
      s.pll0UserCtl = hal_->rdDispCc(kCcPll0UserCtl);
      s.mdpClkKhz = decodeMdpClkKhz(s.pll0LVal, s.pll0AlphaVal, s.pll0UserCtl, s.mdpRcgCfg);
      s.ctl0IntfActive = hal_->rdMdss(kCtl0 + kCtlIntfActive);
      s.ctl0PipeActive = hal_->rdMdss(kCtl0 + kCtlPipeActive);
      s.ctl1IntfActive = hal_->rdMdss(kCtl1 + kCtlIntfActive);
      s.ctl1PipeActive = hal_->rdMdss(kCtl1 + kCtlPipeActive);
      s.intf0TimingEn = hal_->rdMdss(kIntf0 + kIntfTimingEn);
      s.intf1FrameCount = hal_->rdMdss(kIntf1 + kIntfFrameCount);
      s.intf1Cfg2 = hal_->rdMdss(kIntf1 + kIntfConfig2);
      s.intf1Mux = hal_->rdMdss(kIntf1 + kIntfMux);
      s.pp0PpbFifo = hal_->rdMdss(kPp0 + kPpPpbFifoSize);
      s.vig0Addr = hal_->rdMdss(kVig0Rec0 + kRecSrc0Addr);
      s.vig0Stride = hal_->rdMdss(kVig0Rec0 + kRecYStride0) & 0xffffu;
      s.vig0Format = hal_->rdMdss(kVig0Rec0 + kRecSrcFormat);
      s.vig0Unpack = hal_->rdMdss(kVig0Rec0 + kRecUnpackPattern);
      s.vig0OpMode = hal_->rdMdss(kVig0Rec0 + kRecOpMode);
      s.vig1OutXy = hal_->rdMdss(kVig1Rec0 + kRecOutXy);
      s.lm1OpMode = hal_->rdMdss(kLm1 + kLmOpMode);
      s.vig0DangerLut = hal_->rdMdss(kVig0 + kSsppCmnDangerLut);
      s.vig0SafeLut = hal_->rdMdss(kVig0 + kSsppCmnSafeLut);
      s.vig0Creq0 = hal_->rdMdss(kVig0 + kSsppCmnCreqLut0);
      s.vig0Creq1 = hal_->rdMdss(kVig0 + kSsppCmnCreqLut1);
      s.vig0QosCtrl = hal_->rdMdss(kVig0 + kSsppCmnQosCtrl);
      s.vbifRdLim0 = hal_->rdVbif(kVbifInRdLimConf0);
      s.vbifRdLim1 = hal_->rdVbif(kVbifInRdLimConf0 + 4u);
      s.vbifMem0 = hal_->rdVbif(kVbifOutAxiAmemtypeConf0);
      s.vbifQosRp0 = hal_->rdVbif(kVbifQosRpRemapBase);
    }
    s.smmu = probeDisplaySmmu();

    if (s.gates.canAccessDpCore()) {
      s.dpCoreRead = true;
      s.dpHwVersion = hal_->rdDpAhb(kAhbHwVersion);
      s.dpIntrStatus = hal_->rdDpAhb(kAhbIntrStatus);
      s.dpHpdIntStatus = hal_->rdDpAux(kAuxHpdIntStatus);
      s.dpAuxStatus = hal_->rdDpAux(kAuxStatus);
    }

    if (s.gates.canAccessDpLink()) {
      s.dpLinkRead = true;
      s.dpMainlinkCtrl = hal_->rdDpLink(kLinkMainlinkCtrl);
      s.dpMainlinkReady = hal_->rdDpLink(kLinkMainlinkReady);
    }

    fsa4480Probe(*hal_, s.fsa);
    survey_ = s;
    fsa_ = s.fsa;
    if (level_ == EngineLevel::Survey) status_ = EngineStatus::SurveyOnly;
    return s;
  }

  // Handle one decoded PMIC-GLINK 0x800c/0x16 port notification on connector 0.
  EngineStatus handlePortEvent(const PortEvent &ev)
  {
    if (!ev.valid || ev.port != 0) return status_;
    const bool wasStreaming = isStreaming();
    const uint32_t prevStarts = streamStartCount_;
    const PortStep step = portStep(port_, ev);

    if (level_ == EngineLevel::Disabled) return EngineStatus::Idle;
    if (level_ == EngineLevel::Survey) {
      survey();
      return status_;
    }

    // Unplug, DP altmode exit, or pin change: tear down cleanly first.
    const bool leavingDp = !port_.dp || !port_.hpd || (step.changes & (kChDpExit | kChDetach | kChHpdDown));
    const bool pinOrOrientChanged = (step.changes & (kChPin | kChOrientation)) != 0;
    if (leavingDp) {
      teardownHardware(true);
      if (level_ >= EngineLevel::LinkStream) {
        EngineSink sink(*this);
        hotplug_.hpd(sink, false, false, 0);
      }
      status_ = EngineStatus::Idle;
      if (wasStreaming) ++generation_;
      return status_;
    }
    if (pinOrOrientChanged && (auxReady_ || linkPowered_)) {
      teardownHardware(false);
      if (level_ >= EngineLevel::LinkStream) {
        EngineSink sink(*this);
        hotplug_.hpd(sink, false, false, 0);
      }
    }

    const PinInfo pin = pinInfo(port_.pin);
    if (!pin.supported || port_.orientation > 1 || ((pin.lanes == 4) != (port_.mux == kMuxDp4))) {
      status_ = EngineStatus::UnsupportedPin;
      if (wasStreaming) ++generation_;
      return status_;
    }

    // Level 2: FSA4480 SBU + QMP AUX + DP AUX DPCD/EDID read-only bring-up.
    if (level_ == EngineLevel::AuxEdid) {
      if (auxReady_ && !(step.changes & (kChHpdUp | kChIrqHpd | kChPin | kChOrientation))) return status_;
      return bringupAuxAndEdid(pin);
    }

    // Level 3 / Level 4: full link training + stream (+ TPG or DPU 13.0 INTF0).
    if (!auxReady_) {
      const EngineStatus auxSt = prepareAuxHardware(pin);
      if (auxSt != EngineStatus::AuxEdidReady) {
        teardownHardware(true);
        status_ = auxSt;
        if (wasStreaming) ++generation_;
        return status_;
      }
    }

    EngineSink sink(*this);
    const bool isIrq = (step.changes & kChIrqHpd) != 0 && !(step.changes & (kChHpdUp | kChPin | kChOrientation));
    if (!wasStreaming || pinOrOrientChanged) {
      trainDiag_ = {};
    }
    DpHotplugStatus hp = DpHotplugStatus::Disconnected;
    inTrainRetry_ = false;
    for (unsigned attempt = 0;; ++attempt) {
      lastPhyStage_ = 0;
      lastStreamStage_ = 0;
      hp = hotplug_.hpd(sink, true, attempt == 0 ? isIrq : false, pin.lanes);
      if (hp == DpHotplugStatus::Active) break;
      // Auto-retry TrainFailed on non-IRQ plug when QMP PLL itself locked cleanly (lastPhyStage_ == 0).
      // Downgrade EQ pattern TPS4 -> TPS3 -> TPS2 if CR passed and EQ failed (matches stock dp_ctrl_on).
      if (hp != DpHotplugStatus::TrainFailed || isIrq || lastPhyStage_ != 0) break;
      uint8_t nextEqFallback = trainDiag_.eqFallback;
      unsigned maxRetries = 1u;
      if (trainDiag_.sawEq) {
        if (caps_.eqPattern == DpTrainingPattern::Tps4 && nextEqFallback == 0u) {
          nextEqFallback = 3u;
          maxRetries = 2u;
        } else if (caps_.eqPattern == DpTrainingPattern::Tps3 && nextEqFallback != 2u) {
          nextEqFallback = 2u;
          maxRetries = 2u;
        }
      }
      if (attempt >= maxRetries) break;
      teardownHardware(false);
      hotplug_.hpd(sink, false, false, 0);
      trainDiag_.resetForRetry(nextEqFallback);
      inTrainRetry_ = true;
      hal_->delayUs(50000);
      const EngineStatus retryAux = prepareAuxHardware(pin);
      if (retryAux != EngineStatus::AuxEdidReady) {
        inTrainRetry_ = false;
        teardownHardware(true);
        status_ = retryAux;
        if (wasStreaming) ++generation_;
        return status_;
      }
    }
    inTrainRetry_ = false;
    lastHotplugStatus_ = hp;
    lastEdidStatus_ = edidBytes_ ? parseEdid(edidRaw_, edidBytes_, edid_) : EdidStatus::InvalidSize;
    if (hp != DpHotplugStatus::Active) {
      teardownHardware(true);
      // Reset DpHotplug to Disconnected so a subsequent HPD=1 retries cleanly instead of staying stuck in TrainFailed.
      hotplug_.hpd(sink, false, false, 0);
      switch (hp) {
        case DpHotplugStatus::EdidAuxError: status_ = EngineStatus::AuxError; break;
        case DpHotplugStatus::BadEdid:
        case DpHotplugStatus::NoMode: status_ = EngineStatus::EdidError; break;
        case DpHotplugStatus::StreamFailed:
          if (status_ != EngineStatus::DpuConflict) status_ = EngineStatus::StreamFailed;
          break;
        default: status_ = EngineStatus::TrainFailed; break;
      }
      if (wasStreaming) ++generation_;
      return status_;
    }

    if (!wasStreaming || streamStartCount_ != prevStarts) {
      activeLink_ = hotplug_.link();
      modes_ = hotplug_.modes();
      activeModeIndex_ = 0;
      if (modes_.count) activeMode_ = modes_.modes[0];
      if (maxWidth_ > 0 && modes_.count > 1 && activeMode_.horizontal.active > maxWidth_) {
        for (size_t i = 1; i < modes_.count; ++i) {
          if (modes_.modes[i].horizontal.active <= maxWidth_) {
            (void)switchStreamMode(uint32_t(i), scanout_);
            break;
          }
        }
      }
      ++generation_;
    }
    return status_;
  }

  // Explicitly tear down all DP hardware (safe on shutdown, unplug, or error recovery).
  void teardownHardware(bool restoreFsaToUsb)
  {
    if (!hal_) return;
    disableDpu13Scanout();

    const ClockGates g = readClockGates();
    if (g.canAccessDpP0()) {
      hal_->wrDpP0(kP0TpgMain, 0u);
      hal_->wrDpP0(kP0BistEnable, 0u);
      if (restoreFsaToUsb) {
        // Full unplug: clear DP_P0 TIMING_ENGINE_EN (incl. BIT 8) and widebus back to cold-boot 0.
        hal_->wrDpP0(kP0TimingEngineEn, 0u);
        const uint32_t intfCfg = hal_->rdDpP0(kP0IntfConfig);
        hal_->wrDpP0(kP0IntfConfig, intfCfg & ~kP0IntfWideBus);
      } else {
        // Retry / interim teardown: clear only TPG/BIST bit 0; preserve BIT(8) matching stock msm_drm.ko.
        const uint32_t te = hal_->rdDpP0(kP0TimingEngineEn);
        hal_->wrDpP0(kP0TimingEngineEn, te & ~1u);
      }
    }
    tpgActive_ = false;

    if (g.canAccessDpLink()) {
      if (linkPowered_) {
        // Only send PUSH_IDLE while link clocks are confirmed active (patch 0051 TZ safety rule).
        hal_->wrDpLink(kLinkStateCtrl, kStatePushIdle);
        for (unsigned i = 0; i < 100; ++i) {
          if (hal_->rdDpAhb(kAhbIntrStatus2) & kIntr2IdlePatternSent) break;
          hal_->delayUs(100);
        }
      }
      hal_->wrDpLink(kLinkStateCtrl, 0u);
      const uint32_t ml = hal_->rdDpLink(kLinkMainlinkCtrl);
      hal_->wrDpLink(kLinkMainlinkCtrl, ml & ~kMainlinkEnable);
    }

    if (g.canAccessDpCore()) {
      const uint32_t auxCtrl = hal_->rdDpAux(kAuxCtrl);
      hal_->wrDpAux(kAuxCtrl, auxCtrl & ~kAuxCtrlEnable);
      hal_->wrDpAhb(kAhbIntrStatus, 0u);
      hal_->wrDpAhb(kAhbIntrStatus2, 0u);
    }

    // Park PIXEL0 and LINK RCGs back onto BI_TCXO BEFORE disabling child CBCRs and BEFORE powering off
    // QMP DP PHY (matches Linux clk_rcg2_shared_disable & stock dp_power_park_clocks so CMD_UPDATE
    // handshakes while both old PLL and branch clocks are live; never touch MDSS/MDP or USB clocks).
    if (g.mdssGdscOn()) {
      if (enabledPixel0Clk_ || g.dpPixel0On()) {
        phyDump_.pixel0RcgParkOk = parkDispRcgToTcxo(kCcDpPixel0Rcg);
        disableDispCbcr(kCcDpPixel0);
        enabledPixel0Clk_ = false;
      }
      if (enabledLinkClks_ || g.dpLinkIntfOn() || g.dpLinkOn()) {
        phyDump_.linkRcgParkOk = parkDispRcgToTcxo(kCcDpLinkRcg);
        disableDispCbcr(kCcDpLinkIntf);
        disableDispCbcr(kCcDpLink);
        enabledLinkClks_ = false;
      }
      if (enabledAuxClk_) {
        disableDispCbcr(kCcDpAux);
        enabledAuxClk_ = false;
      }
    }

    if (g.canAccessQmp() && qmpDpPowered_) {
      // Park QMP DP TX lane drivers & PHY/SerDes reset state machines BEFORE powering down so
      // subsequent replugs start with identical cold-boot TX/PHY state.
      parkQmpDpTxLanes();
      hal_->wrQmp(kQmpDpPhy + kDpPhyCfg, 0x00u);
      hal_->wrQmp(kQmpDpSerdes + kSerdesResetSmCntrl, 0x00u);
      hal_->wrQmp(kQmpDpPhy + kDpPhyPdCtl, kPdPoweredOff);
      // Release DP reset override mux back to DP0 DP_PHY_CTRL (preserve USB3 bits [3:2]).
      const uint32_t ovrd = hal_->rdQmp(kDpComResetOvrd);
      hal_->wrQmp(kDpComResetOvrd, ovrd & ~(kOvrdDpReset | kOvrdDpResetMux));
      qmpDpPowered_ = false;
    }
    // On full unplug or failure from 4-lane DP-only mode (2), restore USB3-only (1); keep USB3+DP combo (3) untouched.
    if (restoreFsaToUsb && g.canAccessQmp() && hal_->rdQmp(kDpComPhyMode) == kMuxDp4) {
      hal_->wrQmp(kDpComPhyMode, kDpComModeUsb3);
    }

    if (restoreFsaToUsb && fsaSwitchedToDp_) {
      const Fsa4480Plan usbPlan = fsa4480Plan(false, 0, 0);
      Fsa4480Snapshot after{};
      fsa4480Apply(*hal_, usbPlan, after);
      fsa_ = after;
      fsaSwitchedToDp_ = false;
    }

    auxReady_ = false;
    sinkD0Woken_ = false;
    linkPowered_ = false;
    trainedPhyRateKhz_ = 0;
    trainedPhyLanes_ = 0;
    activeLink_ = {};
    activeMode_ = {};
    activeModeIndex_ = 0;
  }

  // Hardware DP AUX transaction (native or I2C-over-AUX) with live clock-gate enforcement.
  DpAuxStatus dpAuxTransfer(bool native, bool isRead, uint32_t address, uint8_t *buf, size_t size,
                            bool noSendAddr = false, bool noSendStop = false)
  {
    if (!hal_ || !buf || !size || (native && size > 16) || (!native && size > 128)) return DpAuxStatus::IoError;
    if (!readClockGates().canAccessDpCore()) return DpAuxStatus::IoError;

    // Pack 4-byte command header + optional write payload into AUX FIFO.
    uint8_t hdr[4];
    hdr[0] = uint8_t(((address >> 16) & 0x0fu) | (isRead ? 0x10u : 0x00u));
    hdr[1] = uint8_t((address >> 8) & 0xffu);
    hdr[2] = uint8_t(address & 0xffu);
    hdr[3] = uint8_t((size - 1u) & 0xffu);

    const size_t txBytes = isRead ? 4u : (4u + size);
    for (size_t i = 0; i < txBytes; ++i) {
      const uint8_t byte = i < 4u ? hdr[i] : buf[i - 4u];
      uint32_t word = (uint32_t(byte) << kAuxDataShift) & kAuxDataMask;
      word |= kAuxDataWrite;
      if (i == 0) word |= kAuxDataIndexWrite;
      hal_->wrDpAux(kAuxDataReg, word);
    }

    hal_->wrDpAux(kAuxTransCtrl, 0u);
    clearAuxPhyInterrupts();

    // Clear any stale AUX status bits before launching GO.
    const uint32_t stale = hal_->rdDpAhb(kAhbIntrStatus) & kIntrStatus1Events;
    if (stale) hal_->wrDpAhb(kAhbIntrStatus, stale << kIntrStatus1AckShift);

    uint32_t trans = kAuxTransGo;
    if (!native) {
      trans |= kAuxTransI2c;
      if (noSendAddr) trans |= kAuxTransNoSendAddr;
      if (noSendStop) trans |= kAuxTransNoSendStop;
    }
    hal_->wrDpAux(kAuxTransCtrl, trans);

    // Poll REG_DP_INTR_STATUS for completion (up to 25 ms in 50 us increments).
    uint32_t intr = 0;
    for (unsigned poll = 0; poll < 500; ++poll) {
      intr = hal_->rdDpAhb(kAhbIntrStatus) & kIntrStatus1Events;
      if (intr) break;
      hal_->delayUs(50);
    }
    if (!intr) {
      resetDpAuxController();
      return DpAuxStatus::Timeout;
    }
    hal_->wrDpAhb(kAhbIntrStatus, intr << kIntrStatus1AckShift);

    if (intr & kIntrAuxError) {
      clearAuxPhyInterrupts();
      return DpAuxStatus::IoError;
    }
    if (intr & kIntrTimeout) {
      resetDpAuxController();
      return DpAuxStatus::Timeout;
    }
    if (intr & (kIntrNackDefer | kIntrWrongAddr)) return DpAuxStatus::Nack;
    if (!native && (intr & kIntrI2cNack)) return DpAuxStatus::Nack;
    if (!native && (intr & kIntrI2cDefer)) {
      return (intr & kIntrAuxXferDone) ? DpAuxStatus::Nack : DpAuxStatus::Defer;
    }
    if (!(intr & kIntrAuxXferDone)) return DpAuxStatus::IoError;

    if (!isRead) return DpAuxStatus::Ack;

    // Drain reply FIFO.
    const uint32_t tc = hal_->rdDpAux(kAuxTransCtrl);
    hal_->wrDpAux(kAuxTransCtrl, tc & ~kAuxTransGo);
    hal_->wrDpAux(kAuxDataReg, kAuxDataIndexWrite | kAuxDataRead);
    (void)hal_->rdDpAux(kAuxDataReg); // discard dummy header word

    size_t got = 0;
    for (size_t i = 0; i < size; ++i) {
      const uint32_t word = hal_->rdDpAux(kAuxDataReg);
      buf[i] = uint8_t((word >> kAuxDataShift) & 0xffu);
      const uint32_t idx = (word >> kAuxDataIndexShift) & 0xffu;
      if (idx != i) break;
      ++got;
    }
    return got == size ? DpAuxStatus::Ack : DpAuxStatus::ShortTransfer;
  }

  // Read one 16-byte EDID chunk via E-DDC I2C-over-AUX (segment 0x30 when offset >= 256, address 0x50).
  DpAuxStatus readEdidChunk(size_t offset, uint8_t *buf, size_t size)
  {
    if (!buf || !size || size > 16 || offset + size > kEdidMaxBlocks * kEdidBlockBytes) return DpAuxStatus::IoError;
    const uint8_t seg = uint8_t(offset / 256u);
    uint8_t offByte = uint8_t(offset & 0xffu);
    if (seg) {
      uint8_t segByte = seg;
      const DpAuxStatus st = dpAuxTransfer(false, false, 0x30u, &segByte, 1, true, true);
      if (st != DpAuxStatus::Ack) return st;
    }
    const DpAuxStatus wrSt = dpAuxTransfer(false, false, 0x50u, &offByte, 1, true, true);
    if (wrSt != DpAuxStatus::Ack) return wrSt;
    return dpAuxTransfer(false, true, 0x50u, buf, size, true, false);
  }

 private:
  // Adapter connecting BaldurDpEngine hardware operations into the verified DpHotplug state machine.
  struct EngineSink {
    BaldurDpEngine &eng;
    explicit EngineSink(BaldurDpEngine &e) : eng(e) {}

    DpAuxStatus auxRead(uint32_t address, uint8_t *bytes, size_t size)
    {
      if (address == 0 && !eng.inTrainRetry_ && eng.trainDiag_.attempts > 0u) {
        eng.trainDiag_ = {};
      }
      if (address == 0 && !eng.auxReady_) {
        const PinInfo pin = pinInfo(eng.port_.pin);
        if (!pin.supported || eng.prepareAuxHardware(pin) != EngineStatus::AuxEdidReady) return DpAuxStatus::IoError;
      }
      const DpAuxStatus st = eng.dpAuxTransfer(true, true, address, bytes, size);
      if (st != DpAuxStatus::Ack) {
        if (eng.trainDiag_.auxErrors < 255u) ++eng.trainDiag_.auxErrors;
        eng.trainDiag_.lastAuxStatus = uint8_t(st);
        return st;
      }
      if (size == kDpReceiverCapBytes && (address == 0x0000u || address == 0x2200u)) {
        if (eng.trainDiag_.eqFallback == 3u) {
          bytes[3] &= static_cast<uint8_t>(~0x80u); // downgrade TPS4 -> TPS3 (or TPS2)
        } else if (eng.trainDiag_.eqFallback == 2u) {
          bytes[3] &= static_cast<uint8_t>(~0x80u);
          bytes[2] &= static_cast<uint8_t>(~0x40u); // force TPS2
        }
        DpReceiverCaps parsed{};
        if (parseDpReceiverCaps(bytes, size, parsed)) eng.caps_ = parsed;
        const bool hasExt = (address == 0x0000u) && ((bytes[14] & 0x80u) != 0u);
        if (!hasExt && !eng.sinkD0Woken_ && eng.caps_.revision >= 0x11u) {
          eng.wakeSinkD0();
        }
      } else if (address == 0x0202u && size == 6u) {
        if (!eng.trainDiag_.hasFirstStatus) {
          memcpy(eng.trainDiag_.firstStatus, bytes, 6u);
          eng.trainDiag_.hasFirstStatus = true;
        }
        memcpy(eng.trainDiag_.lastStatus, bytes, 6u);
        eng.trainDiag_.hasLastStatus = true;
        if (eng.trainDiag_.lastLanes &&
            dp_train_detail::allLanesHaveStatus(bytes, eng.trainDiag_.lastLanes, dp_train_detail::kCrDone)) {
          eng.trainDiag_.crEverPassed = true;
        }
      }
      return st;
    }
    DpAuxStatus auxWrite(uint32_t address, const uint8_t *bytes, size_t size)
    {
      const DpAuxStatus st = eng.dpAuxTransfer(true, false, address, const_cast<uint8_t *>(bytes), size);
      if (st != DpAuxStatus::Ack) {
        if (eng.trainDiag_.auxErrors < 255u) ++eng.trainDiag_.auxErrors;
        eng.trainDiag_.lastAuxStatus = uint8_t(st);
      }
      return st;
    }
    DpAuxStatus readEdid(size_t offset, uint8_t *bytes, size_t size)
    {
      if (offset == 0) {
        memset(eng.edidRaw_, 0, sizeof(eng.edidRaw_));
        eng.edidBytes_ = 0;
      }
      const DpAuxStatus st = eng.readEdidChunk(offset, bytes, size);
      if (st == DpAuxStatus::Ack && offset + size <= sizeof(eng.edidRaw_)) {
        memcpy(eng.edidRaw_ + offset, bytes, size);
        if (offset + size > eng.edidBytes_) eng.edidBytes_ = uint32_t(offset + size);
      }
      return st;
    }
    bool setPhy(uint32_t rateKhz, unsigned lanes, unsigned swing, unsigned preemphasis)
    {
      eng.trainDiag_.valid = true;
      if (eng.trainDiag_.firstRateKhz == 0u) {
        eng.trainDiag_.firstRateKhz = rateKhz;
        eng.trainDiag_.firstLanes = uint8_t(lanes);
      }
      if (eng.trainDiag_.lastRateKhz != rateKhz || eng.trainDiag_.lastLanes != lanes) {
        if (eng.trainDiag_.attempts < 255u) ++eng.trainDiag_.attempts;
      }
      eng.trainDiag_.lastRateKhz = rateKhz;
      eng.trainDiag_.lastLanes = uint8_t(lanes);
      eng.trainDiag_.lastSwing = uint8_t(swing);
      eng.trainDiag_.lastPre = uint8_t(preemphasis);
      return eng.configurePhyAndLinkClocks(rateKhz, lanes, {swing, preemphasis});
    }
    void setPattern(DpTrainingPattern pattern)
    {
      eng.trainDiag_.lastPattern = uint8_t(pattern);
      if (pattern == DpTrainingPattern::Tps1) eng.trainDiag_.sawTps1 = true;
      if (pattern >= DpTrainingPattern::Tps2) eng.trainDiag_.sawEq = true;
      eng.setTrainingPattern(pattern);
    }
    void delayUs(unsigned us) { eng.hal_->delayUs(us); }
    bool startStream(DpLink link, const DpExternalTiming &mode) { return eng.startVideoStream(link, mode); }
    void teardown() { eng.teardownHardware(false); }
  };

  bool enableDispCbcr(uint32_t reg)
  {
    const uint32_t v = hal_->rdDispCc(reg);
    hal_->wrDispCc(reg, v | kCbcrClkEn);
    for (unsigned i = 0; i < 200; ++i) {
      if ((hal_->rdDispCc(reg) & kCbcrClkOff) == 0) return true;
      hal_->delayUs(5);
    }
    return false;
  }

  void disableDispCbcr(uint32_t reg)
  {
    const uint32_t v = hal_->rdDispCc(reg);
    hal_->wrDispCc(reg, v & ~kCbcrClkEn);
    for (unsigned i = 0; i < 100; ++i) {
      if (hal_->rdDispCc(reg) & kCbcrClkOff) break;
      hal_->delayUs(5);
    }
  }

  bool enableGccCbcr(uint32_t reg)
  {
    const uint32_t v = hal_->rdGcc(reg);
    hal_->wrGcc(reg, v | kCbcrClkEn);
    for (unsigned i = 0; i < 200; ++i) {
      if ((hal_->rdGcc(reg) & kCbcrClkOff) == 0) return true;
      hal_->delayUs(5);
    }
    return false;
  }

  bool configureDispRcg(uint32_t rcgOff, uint32_t srcSel, uint32_t hidDiv, bool useMnd,
                        uint32_t regM = 0, uint32_t regN = 0, uint32_t regD = 0)
  {
    uint32_t cfg = ((srcSel & 0x7u) << kRcgCfgSrcShift) | (hidDiv & 0x1fu);
    if (useMnd) {
      cfg |= kRcgCfgModeDualEdge;
      hal_->wrDispCc(rcgOff + kRcgM, regM);
      hal_->wrDispCc(rcgOff + kRcgN, regN);
      hal_->wrDispCc(rcgOff + kRcgD, regD);
    }
    hal_->wrDispCc(rcgOff + kRcgCfg, cfg);
    const uint32_t cmd = hal_->rdDispCc(rcgOff + kRcgCmd);
    hal_->wrDispCc(rcgOff + kRcgCmd, cmd | kRcgCmdUpdate);
    for (unsigned i = 0; i < 200; ++i) {
      if ((hal_->rdDispCc(rcgOff + kRcgCmd) & kRcgCmdUpdate) == 0) return true;
      hal_->delayUs(5);
    }
    return false;
  }

  // Park a DISPCC RCG back onto BI_TCXO (src=0, bypass) BEFORE disabling its child CBCRs
  // (matches Linux clk_rcg2_shared_disable / stock dp_power_park_clocks). If ROOT_OFF is already set,
  // temporarily assert ROOT_EN during CMD_UPDATE so the glitch-free mux handshake always completes.
  bool parkDispRcgToTcxo(uint32_t rcgOff)
  {
    const uint32_t cmdBefore = hal_->rdDispCc(rcgOff + kRcgCmd);
    const bool needForceRoot = (cmdBefore & kRcgRootOff) != 0u && (cmdBefore & kRcgCmdRootEn) == 0u;
    if (needForceRoot) {
      hal_->wrDispCc(rcgOff + kRcgCmd, cmdBefore | kRcgCmdRootEn);
      for (unsigned i = 0; i < 100u; ++i) {
        if ((hal_->rdDispCc(rcgOff + kRcgCmd) & kRcgRootOff) == 0u) break;
        hal_->delayUs(5);
      }
    }
    hal_->wrDispCc(rcgOff + kRcgCfg, 0u);
    const uint32_t cmd = hal_->rdDispCc(rcgOff + kRcgCmd);
    hal_->wrDispCc(rcgOff + kRcgCmd, cmd | kRcgCmdUpdate);
    bool ok = false;
    for (unsigned i = 0; i < 200u; ++i) {
      if ((hal_->rdDispCc(rcgOff + kRcgCmd) & kRcgCmdUpdate) == 0u) {
        ok = true;
        break;
      }
      hal_->delayUs(5);
    }
    if (needForceRoot) {
      const uint32_t cur = hal_->rdDispCc(rcgOff + kRcgCmd);
      hal_->wrDispCc(rcgOff + kRcgCmd, cur & ~kRcgCmdRootEn);
    }
    return ok;
  }

  void parkQmpDpTxLanes()
  {
    hal_->wrQmp(kQmpDpTxA + kTxHighzDrvrEn, 0x00u);
    hal_->wrQmp(kQmpDpTxA + kTxTransceiverBiasEn, 0x00u);
    hal_->wrQmp(kQmpDpTxA + kTxPolInv, 0x00u);
    hal_->wrQmp(kQmpDpTxB + kTxHighzDrvrEn, 0x00u);
    hal_->wrQmp(kQmpDpTxB + kTxTransceiverBiasEn, 0x00u);
    hal_->wrQmp(kQmpDpTxB + kTxPolInv, 0x00u);
  }

  void pulseDpControllerSwReset()
  {
    const uint32_t swReset = hal_->rdDpAhb(kAhbSwReset);
    hal_->wrDpAhb(kAhbSwReset, swReset | kAhbSwResetBit);
    hal_->delayUs(1000);
    hal_->wrDpAhb(kAhbSwReset, swReset & ~kAhbSwResetBit);
  }

  void capturePhyDump(uint32_t rateKhz, unsigned lanes, bool tps1Ready)
  {
    if (!hal_) return;
    const ClockGates g = readClockGates();
    phyDump_.valid = true;
    phyDump_.orientation = port_.orientation;
    phyDump_.pin = port_.pin;
    phyDump_.lanes = uint8_t(lanes);
    phyDump_.rateKhz = rateKhz;
    phyDump_.tps1Ready = tps1Ready;
    phyDump_.tcsrUsb3Ref = g.tcsrUsb3Clkref;
    if (g.canAccessQmp()) {
      phyDump_.comMode = hal_->rdQmp(kDpComPhyMode);
      phyDump_.comSwReset = hal_->rdQmp(kDpComSwReset);
      phyDump_.comPd = hal_->rdQmp(kDpComPowerDown);
      phyDump_.comSwi = hal_->rdQmp(kDpComSwi);
      phyDump_.comTypec = hal_->rdQmp(kDpComTypec);
      phyDump_.comOvrd = hal_->rdQmp(kDpComResetOvrd);

      phyDump_.phyCfg = hal_->rdQmp(kQmpDpPhy + kDpPhyCfg);
      phyDump_.phyCfg1 = hal_->rdQmp(kQmpDpPhy + kDpPhyCfg1);
      phyDump_.phyPd = hal_->rdQmp(kQmpDpPhy + kDpPhyPdCtl);
      phyDump_.phyMode = hal_->rdQmp(kQmpDpPhy + kDpPhyMode);
      phyDump_.phyVcoDiv = hal_->rdQmp(kQmpDpPhy + kDpPhyVcoDiv);
      phyDump_.phySt = hal_->rdQmp(kQmpDpPhy + kDpPhyStatus);
      phyDump_.phySpare0 = hal_->rdQmp(kQmpDpPhy + kDpPhySpare0);

      phyDump_.sdCmn = hal_->rdQmp(kQmpDpSerdes + kSerdesCmnStatus);
      phyDump_.sdCReady = hal_->rdQmp(kQmpDpSerdes + kSerdesCReadyStatus);
      phyDump_.sdResetSm = hal_->rdQmp(kQmpDpSerdes + kSerdesResetSmCntrl);
      phyDump_.sdBiasEn = hal_->rdQmp(kQmpDpSerdes + kSerdesBiasEnClkbuflrEn);

      phyDump_.txADrv = hal_->rdQmp(kQmpDpTxA + kTxDrvLvl);
      phyDump_.txAEmp = hal_->rdQmp(kQmpDpTxA + kTxEmpPost1Lvl);
      phyDump_.txABias = hal_->rdQmp(kQmpDpTxA + kTxTransceiverBiasEn);
      phyDump_.txAHz = hal_->rdQmp(kQmpDpTxA + kTxHighzDrvrEn);
      phyDump_.txAPol = hal_->rdQmp(kQmpDpTxA + kTxPolInv);

      phyDump_.txBDrv = hal_->rdQmp(kQmpDpTxB + kTxDrvLvl);
      phyDump_.txBEmp = hal_->rdQmp(kQmpDpTxB + kTxEmpPost1Lvl);
      phyDump_.txBBias = hal_->rdQmp(kQmpDpTxB + kTxTransceiverBiasEn);
      phyDump_.txBHz = hal_->rdQmp(kQmpDpTxB + kTxHighzDrvrEn);
      phyDump_.txBPol = hal_->rdQmp(kQmpDpTxB + kTxPolInv);
    }
    if (g.mdssGdscOn()) {
      phyDump_.ccLinkRcgCmd = hal_->rdDispCc(kCcDpLinkRcg + kRcgCmd);
      phyDump_.ccLinkRcgCfg = hal_->rdDispCc(kCcDpLinkRcg + kRcgCfg);
      phyDump_.ccLinkDiv = hal_->rdDispCc(kCcDpLinkDiv);
      phyDump_.ccLinkCbcr = hal_->rdDispCc(kCcDpLink);
      phyDump_.ccLinkIntfCbcr = hal_->rdDispCc(kCcDpLinkIntf);
      phyDump_.ccPxlRcgCmd = hal_->rdDispCc(kCcDpPixel0Rcg + kRcgCmd);
      phyDump_.ccPxlRcgCfg = hal_->rdDispCc(kCcDpPixel0Rcg + kRcgCfg);
    }
    if (g.canAccessDpCore()) {
      phyDump_.dpAhbPhyCtrl = hal_->rdDpAhb(kAhbPhyCtrl);
      phyDump_.dpAhbClkCtrl = hal_->rdDpAhb(kAhbClkCtrl);
      phyDump_.dpAhbClkActive = hal_->rdDpAhb(kAhbClkActive);
    }
    if (g.canAccessDpLink()) {
      phyDump_.dpMlCtrl = hal_->rdDpLink(kLinkMainlinkCtrl);
      phyDump_.dpStateCtrl = hal_->rdDpLink(kLinkStateCtrl);
      phyDump_.dpCfgCtrl = hal_->rdDpLink(kLinkConfigCtrl);
      phyDump_.dpLaneMap = hal_->rdDpLink(kLinkLaneMap);
      phyDump_.dpMlReady = hal_->rdDpLink(kLinkMainlinkReady);
    } else {
      phyDump_.dpMlCtrl = 0u;
      phyDump_.dpStateCtrl = 0u;
      phyDump_.dpCfgCtrl = 0u;
      phyDump_.dpLaneMap = 0u;
      phyDump_.dpMlReady = 0u;
    }
  }
  void clearAuxPhyInterrupts()
  {
    (void)hal_->rdDpAux(kAuxPhyIntStatus);
    hal_->wrDpAux(kAuxPhyIntClear, 0x1fu);
    hal_->wrDpAux(kAuxPhyIntClear, 0x9fu);
    hal_->wrDpAux(kAuxPhyIntClear, 0x00u);
  }

  void resetDpAuxController()
  {
    if (!readClockGates().canAccessDpCore()) return;
    uint32_t ctrl = hal_->rdDpAux(kAuxCtrl);
    hal_->wrDpAux(kAuxCtrl, ctrl | kAuxCtrlReset);
    hal_->delayUs(1000);
    hal_->wrDpAux(kAuxCtrl, ctrl & ~kAuxCtrlReset);
  }

  // DP 1.4 / stock msm_drm.ko dp_link_power_up(): wake sink/bridge from D3/D3_AUX_ON into D0 (DPCD 0x00600 = 0x01).
  void wakeSinkD0()
  {
    if (!hal_ || sinkD0Woken_ || caps_.revision < 0x11u) return;
    sinkD0Woken_ = true;
    const bool firstD0 = !trainDiag_.d0Attempted;
    trainDiag_.d0Attempted = true;

    uint8_t val = 0;
    DpAuxStatus st = DpAuxStatus::Timeout;
    for (unsigned i = 0; i < 3u; ++i) {
      st = dpAuxTransfer(true, true, 0x00600u, &val, 1u);
      if (st == DpAuxStatus::Ack) break;
      if (st != DpAuxStatus::Defer && st != DpAuxStatus::Timeout) break;
      hal_->delayUs(1000);
    }
    if (st != DpAuxStatus::Ack) {
      trainDiag_.d0Ok = false;
      return;
    }
    if (firstD0) trainDiag_.d0Before = val;
    uint8_t next = static_cast<uint8_t>((val & ~0x07u) | 0x01u); // DP_SET_POWER_MASK (0x7) -> DP_SET_POWER_D0 (0x1)
    for (unsigned i = 0; i < 3u; ++i) {
      st = dpAuxTransfer(true, false, 0x00600u, &next, 1u);
      if (st == DpAuxStatus::Ack) break;
      if (st != DpAuxStatus::Defer && st != DpAuxStatus::Timeout) break;
      hal_->delayUs(1000);
    }
    trainDiag_.d0After = next;
    trainDiag_.d0Ok = (st == DpAuxStatus::Ack);
    if (trainDiag_.d0Ok) {
      hal_->delayUs(2000);
    }
  }

  void initQmpDpAuxPhy()
  {
    qmpDpPowered_ = true;
    hal_->wrQmp(kQmpDpPhy + kDpPhyCfg, 0x00u);
    hal_->wrQmp(kQmpDpSerdes + kSerdesResetSmCntrl, 0x00u);
    hal_->wrQmp(kQmpDpPhy + kDpPhyPdCtl, kPdPwrdn | kPdPsr | kPdAux | kPdPll | kPdClamp);
    hal_->wrQmp(kQmpDpSerdes + kSerdesBiasEnClkbuflrEn, 0x17u);
    for (const auto &w : sm8750_dp_qmp_aux_dp_phy) {
      hal_->wrQmp(kQmpDpPhy + w.offset, w.value);
    }
    hal_->wrQmp(kQmpDpPhy + kDpPhyAuxIntMask, kDpPhyAuxIntErrMask);
  }

  void pulseDpControllerPhyReset()
  {
    // Stock msm_drm.ko dp_catalog_ctrl_phy_reset(): requires DP_COM_RESET_OVRD_CTRL[1:0] == 0 so
    // DP0's DP_PHY_CTRL (+0x14) hardware reset reaches QMP DP PHY & PLL without disturbing USB3 PHY.
    hal_->wrDpAhb(kAhbPhyCtrl, kAhbPhyReset | kAhbPhyResetPll);
    hal_->delayUs(1000);
    hal_->wrDpAhb(kAhbPhyCtrl, 0u);
    hal_->delayUs(1000);
  }

  // Enable clocks, switch FSA4480 SBU (USB2 kept ON), initialize QMP v8 AUX + DP AUX controller.
  EngineStatus prepareAuxHardware(const PinInfo &pin)
  {
    if (!hal_) return EngineStatus::Unclocked;
    // 1. Switch FSA4480 SBU lines (keeping USB 2.0 DN/DP enabled in all pin assignments C/D/E/F).
    const Fsa4480Plan plan = fsa4480Plan(true, port_.pin, port_.orientation);
    if (!plan.valid) return EngineStatus::UnsupportedPin;
    if (!fsa4480Apply(*hal_, plan, fsa_)) return EngineStatus::Fsa4480Error;
    fsaSwitchedToDp_ = true;

    // 2. Verify MDSS GDSC and USB3 PHY GDSC are powered (never force-toggle GDSC while panel/USB are live).
    ClockGates g = readClockGates();
    if (!g.mdssGdscOn() || !g.usb3PhyGdscOn()) return EngineStatus::Unclocked;

    // Ensure USB3 clkref + QMP AUX clocks are active.
    if (!g.usb3ClkrefOn()) hal_->wrTcsr(kTcsrUsb3ClkrefEn, g.tcsrUsb3Clkref | 1u);
    if (!g.usb3PhyAuxOn() && !enableGccCbcr(kGccUsb3PhyAux)) return EngineStatus::ClockError;
    if (!g.usb3PhyComAuxOn() && !enableGccCbcr(kGccUsb3PhyComAux)) return EngineStatus::ClockError;

    // Ensure DISPCC AHB + DPTX0 AUX clock (19.2 MHz TCXO) are active before touching DP0 controller.
    if (!g.mdssAhbOn() && !enableDispCbcr(kCcAhb)) return EngineStatus::ClockError;
    if (!configureDispRcg(kCcDpAuxRcg, kRcgSrcTcxo, 0u, false)) return EngineStatus::ClockError;
    if (!g.dpAuxOn()) {
      if (!enableDispCbcr(kCcDpAux)) return EngineStatus::ClockError;
      enabledAuxClk_ = true;
    }

    g = readClockGates();
    if (!g.canAccessQmp() || !g.canAccessDpCore()) return EngineStatus::Unclocked;

    if (!inTrainRetry_) {
      ++phyDump_.plugCount;
      phyDumpCapturedThisPlug_ = false;
      phyDump_.preValid = true;
      phyDump_.preComMode = hal_->rdQmp(kDpComPhyMode);
      phyDump_.preComPd = hal_->rdQmp(kDpComPowerDown);
      phyDump_.preComOvrd = hal_->rdQmp(kDpComResetOvrd);
      phyDump_.prePhyPd = hal_->rdQmp(kQmpDpPhy + kDpPhyPdCtl);
      phyDump_.preTxABias = hal_->rdQmp(kQmpDpTxA + kTxTransceiverBiasEn);
      phyDump_.preTxBBias = hal_->rdQmp(kQmpDpTxB + kTxTransceiverBiasEn);
    }

    // 3. Configure QMP Combo PHY v8 DP_COM in exact stock SM8850 dp_catalog_ctrl_usb_reset() order
    //    (preserving USB3 reset bits [3:2] in RESET_OVRD_CTRL):
    //    OVRD_MUX=1 -> PHY_MODE -> SW_RESET=1 -> TYPEC_CTRL -> SWI_CTRL -> SW_RESET=0 -> POWER_DOWN=1 -> OVRD[1:0]=0.
    const bool reverse = (port_.orientation == 1);
    const uint32_t ovrd = hal_->rdQmp(kDpComResetOvrd);
    hal_->wrQmp(kDpComResetOvrd, (ovrd & ~(kOvrdDpReset | kOvrdDpResetMux)) | kOvrdDpResetMux);
    hal_->wrQmp(kDpComPhyMode, pin.qmpMode);
    hal_->wrQmp(kDpComSwReset, 1u);
    hal_->delayUs(10);
    const uint32_t typec = kTypecPortSelectMux | (reverse ? kTypecPortSelectVal : 0u);
    hal_->wrQmp(kDpComTypec, typec);
    const uint32_t swi = hal_->rdQmp(kDpComSwi);
    hal_->wrQmp(kDpComSwi, swi & ~0x3u);
    hal_->wrQmp(kDpComSwReset, 0u);
    const uint32_t pd = hal_->rdQmp(kDpComPowerDown);
    hal_->wrQmp(kDpComPowerDown, pd | kDpComSwPwrdn);
    // Clear both DP reset & DP reset override mux (bits [1:0]) so DP0 DP_PHY_CTRL (+0x14) reaches QMP DP PHY!
    hal_->wrQmp(kDpComResetOvrd, ovrd & ~(kOvrdDpReset | kOvrdDpResetMux));

    // 4. Reset DP0 controller and pulse DP_PHY_CTRL cold-reset BEFORE QMP AUX init so replug starts identical to boot.
    pulseDpControllerSwReset();
    dpHwVersion_ = hal_->rdDpAhb(kAhbHwVersion);
    pulseDpControllerPhyReset();

    // 5. QMP v4/v8 DP AUX init (kaanapali_usb3dpphy_cfg uses qmp_v4_dp_aux_init).
    initQmpDpAuxPhy();

    // 6. Reset & enable DP AUX channel.
    resetDpAuxController();
    hal_->wrDpAux(kAuxTimeoutCount, 0xffffu);
    hal_->wrDpAux(kAuxLimits, 0xffffu);
    const uint32_t auxCtrl = hal_->rdDpAux(kAuxCtrl);
    hal_->wrDpAux(kAuxCtrl, auxCtrl | kAuxCtrlEnable);
    hal_->wrDpAhb(kAhbIntrStatus, kIntrStatus1Events << kIntrStatus1AckShift);
    hal_->wrDpAhb(kAhbIntrStatus2, (kIntr2ReadyForVideo | kIntr2IdlePatternSent) << kIntrStatus1AckShift);

    auxReady_ = true;
    sinkD0Woken_ = false;
    return EngineStatus::AuxEdidReady;
  }

  // Level 2: bring up AUX, probe DPCD 0x0000 (+0x2200), read & parse EDID, compute fitting modes.
  EngineStatus bringupAuxAndEdid(const PinInfo &pin)
  {
    const EngineStatus st = prepareAuxHardware(pin);
    if (st != EngineStatus::AuxEdidReady) {
      teardownHardware(true);
      status_ = st;
      return status_;
    }

    uint8_t rawCaps[kDpReceiverCapBytes] = {};
    if (dpAuxTransfer(true, true, 0x0000u, rawCaps, sizeof(rawCaps)) != DpAuxStatus::Ack) {
      teardownHardware(true);
      status_ = EngineStatus::AuxError;
      return status_;
    }
    if (!parseDpReceiverCaps(rawCaps, sizeof(rawCaps), caps_)) {
      teardownHardware(true);
      status_ = EngineStatus::AuxError;
      return status_;
    }
    if (caps_.extendedCapsPresent) {
      uint8_t extCaps[kDpReceiverCapBytes] = {};
      if (dpAuxTransfer(true, true, 0x2200u, extCaps, sizeof(extCaps)) == DpAuxStatus::Ack) {
        DpReceiverCaps parsedExt{};
        if (parseDpReceiverCaps(extCaps, sizeof(extCaps), parsedExt)) caps_ = parsedExt;
      }
    }
    wakeSinkD0();

    // Read base EDID block (128 bytes) + advertised extension blocks (up to kEdidMaxBlocks).
    memset(edidRaw_, 0, sizeof(edidRaw_));
    edidBytes_ = 0;
    size_t totalBlocks = 1;
    for (size_t block = 0; block < totalBlocks; ++block) {
      for (size_t off = 0; off < kEdidBlockBytes; off += kDpEdidAuxChunk) {
        DpAuxStatus auxSt = DpAuxStatus::Timeout;
        for (unsigned attempt = 0; attempt < kDpEdidAuxAttempts; ++attempt) {
          auxSt = readEdidChunk(block * kEdidBlockBytes + off, edidRaw_ + block * kEdidBlockBytes + off,
                                kDpEdidAuxChunk);
          if (auxSt == DpAuxStatus::Ack) break;
          if (auxSt != DpAuxStatus::Defer && auxSt != DpAuxStatus::Timeout) break;
          hal_->delayUs(kDpEdidAuxRetryDelayUs);
        }
        if (auxSt != DpAuxStatus::Ack) {
          teardownHardware(true);
          status_ = EngineStatus::AuxError;
          return status_;
        }
      }
      edidBytes_ = uint32_t((block + 1) * kEdidBlockBytes);
      if (block == 0) {
        const size_t extCount = edidRaw_[126];
        if (extCount >= kEdidMaxBlocks) {
          teardownHardware(true);
          status_ = EngineStatus::EdidError;
          return status_;
        }
        totalBlocks = 1 + extCount;
      }
    }

    lastEdidStatus_ = parseEdid(edidRaw_, edidBytes_, edid_);
    if (lastEdidStatus_ != EdidStatus::Ok) {
      teardownHardware(true);
      status_ = EngineStatus::EdidError;
      return status_;
    }
    const DpLink capLink{caps_.maxRateKhz < kSm8750DpMaxRateKhz ? caps_.maxRateKhz : kSm8750DpMaxRateKhz,
                         pin.lanes < caps_.maxLanes ? pin.lanes : caps_.maxLanes};
    modes_ = buildDpExternalModes(edid_, capLink, DpPixelFormat::Rgb8);
    status_ = EngineStatus::AuxEdidReady;
    return status_;
  }

  // QMP Combo PHY v8 DP PLL/TX init & live swing/pre-emphasis programming (kaanapali_usb3dpphy_cfg).
  bool configurePhyAndLinkClocks(uint32_t rateKhz, unsigned lanes, DpDrive drive)
  {
    DpQmpPhySettings settings{};
    if (!hal_ || !lookupDpQmpPhy(rateKhz, drive, settings) || !settings.rate) {
      lastPhyStage_ = 1;
      return false;
    }
    if (!readClockGates().canAccessQmp()) {
      lastPhyStage_ = 1;
      return false;
    }

    const uint32_t drvReg = uint32_t(settings.swing | kBaldurDpQmpTxDrvMuxEn);
    const uint32_t empReg = uint32_t(settings.preemphasis | kBaldurDpQmpTxEmpMuxEn);

    // Fast path during active link training: update swing/pre-emphasis without resetting the PLL.
    if (linkPowered_ && trainedPhyRateKhz_ == rateKhz && trainedPhyLanes_ == lanes) {
      hal_->wrQmp(kQmpDpTxA + kTxDrvLvl, drvReg);
      hal_->wrQmp(kQmpDpTxA + kTxEmpPost1Lvl, empReg);
      hal_->wrQmp(kQmpDpTxB + kTxDrvLvl, drvReg);
      hal_->wrQmp(kQmpDpTxB + kTxEmpPost1Lvl, empReg);
      return true;
    }

    // Re-configuring rate or lane count during link-training fallback: cleanly stop mainlink,
    // park DISPCC LINK RCG onto TCXO BEFORE disabling CBCRs, park TX/PHY/SerDes, power-cycle &
    // cold-reset QMP DP PHY (20 ms settle), and restore AUX PD bits BEFORE reprogramming SerDes PLL.
    if (linkPowered_ || enabledLinkClks_) {
      const ClockGates g = readClockGates();
      if (g.canAccessDpLink()) {
        hal_->wrDpLink(kLinkStateCtrl, 0u);
        const uint32_t ml = hal_->rdDpLink(kLinkMainlinkCtrl);
        hal_->wrDpLink(kLinkMainlinkCtrl, ml & ~kMainlinkEnable);
      }
      if (g.mdssGdscOn() && (enabledLinkClks_ || g.dpLinkOn() || g.dpLinkIntfOn())) {
        phyDump_.linkRcgParkOk = parkDispRcgToTcxo(kCcDpLinkRcg);
        disableDispCbcr(kCcDpLinkIntf);
        disableDispCbcr(kCcDpLink);
        enabledLinkClks_ = false;
      }
      parkQmpDpTxLanes();
      hal_->wrQmp(kQmpDpPhy + kDpPhyCfg, 0x00u);
      hal_->wrQmp(kQmpDpSerdes + kSerdesResetSmCntrl, 0x00u);
      hal_->wrQmp(kQmpDpPhy + kDpPhyPdCtl, kPdPoweredOff);
      hal_->delayUs(20000);
      if (g.canAccessDpCore()) {
        pulseDpControllerPhyReset();
      }
      initQmpDpAuxPhy();
      linkPowered_ = false;
      trainedPhyRateKhz_ = 0;
      trainedPhyLanes_ = 0;
    }

    // Ensure TX lane drivers, PHY SM, and SerDes reset SM are parked identical to cold boot before SerDes tables.
    const bool reverse = (port_.orientation == 1);
    parkQmpDpTxLanes();
    hal_->wrQmp(kQmpDpPhy + kDpPhyCfg, 0x00u);
    hal_->wrQmp(kQmpDpSerdes + kSerdesResetSmCntrl, 0x00u);
    // Match stock SM8850 msm_drm.ko dp_catalog_ctrl_phy_lane_cfg_v420 (DP_PHY + 0xc8).
    hal_->wrQmp(kQmpDpPhy + kDpPhySpare0, (0x10u << (reverse ? 1u : 0u)) | (lanes & 0xfu));

    // Full QMP PHY v8 DP PLL bring-up with SM8850 qmp_v6_n4_dp_serdes_tbl (PLL_IVCO = 0x07).
    for (unsigned i = 0; i < kBaldurDpQmpSerdesCommonCount; ++i) {
      hal_->wrQmp(kQmpDpSerdes + kBaldurDpQmpSerdesCommon[i].offset, kBaldurDpQmpSerdesCommon[i].value);
    }
    for (unsigned i = 0; i < settings.rate->serdes_count; ++i) {
      hal_->wrQmp(kQmpDpSerdes + settings.rate->serdes[i].offset, settings.rate->serdes[i].value);
    }
    for (const auto &w : sm8750_dp_qmp_tx_shared) {
      hal_->wrQmp(kQmpDpTxA + w.offset, w.value);
      hal_->wrQmp(kQmpDpTxB + w.offset, w.value);
    }

    // Initial TX defaults then requested cursor values (qmp_v4_configure_dp_tx).
    hal_->wrQmp(kQmpDpTxA + kTxDrvLvl, 0x27u);
    hal_->wrQmp(kQmpDpTxB + kTxDrvLvl, 0x27u);
    hal_->wrQmp(kQmpDpTxA + kTxEmpPost1Lvl, 0x20u);
    hal_->wrQmp(kQmpDpTxB + kTxEmpPost1Lvl, 0x20u);
    hal_->wrQmp(kQmpDpTxA + kTxDrvLvl, drvReg);
    hal_->wrQmp(kQmpDpTxA + kTxEmpPost1Lvl, empReg);
    hal_->wrQmp(kQmpDpTxB + kTxDrvLvl, drvReg);
    hal_->wrQmp(kQmpDpTxB + kTxEmpPost1Lvl, empReg);

    // qmp_v456_configure_dp_phy
    hal_->wrQmp(kQmpDpPhy + kDpPhyCfg1, 0x0fu);

    uint32_t pdCtl = kPdPwrdn | kPdAux | kPdPll | kPdClamp;
    if (lanes == 4 || reverse) pdCtl |= kPdLane01;
    if (lanes == 4 || !reverse) pdCtl |= kPdLane23;
    hal_->wrQmp(kQmpDpPhy + kDpPhyPdCtl, pdCtl);
    hal_->wrQmp(kQmpDpPhy + kDpPhyMode, reverse ? kDpPhyModeReverse : kDpPhyModeNormal);
    hal_->wrQmp(kQmpDpPhy + kDpPhyAuxCfg0 + 4u, 0x13u);
    hal_->wrQmp(kQmpDpPhy + kDpPhyAuxCfg0 + 8u, 0xa4u);
    hal_->wrQmp(kQmpDpPhy + kDpPhyTx0Tx1LaneCtl, 0x05u);
    hal_->wrQmp(kQmpDpPhy + kDpPhyTx2Tx3LaneCtl, 0x05u);
    hal_->wrQmp(kQmpDpPhy + kDpPhyVcoDiv, settings.rate->vco_div);

    hal_->wrQmp(kQmpDpPhy + kDpPhyCfg, 0x01u);
    hal_->wrQmp(kQmpDpPhy + kDpPhyCfg, 0x05u);
    hal_->wrQmp(kQmpDpPhy + kDpPhyCfg, 0x01u);
    hal_->wrQmp(kQmpDpPhy + kDpPhyCfg, 0x09u);
    hal_->wrQmp(kQmpDpSerdes + kSerdesResetSmCntrl, 0x20u);

    if (!pollQmpMask(kQmpDpSerdes + kSerdesCReadyStatus, kCReady)) {
      lastPhyStage_ = 2;
      capturePhyDump(rateKhz, lanes, false);
      return false;
    }
    if (!pollQmpMask(kQmpDpSerdes + kSerdesCmnStatus, kCmnFreqDone)) {
      lastPhyStage_ = 3;
      capturePhyDump(rateKhz, lanes, false);
      return false;
    }
    if (!pollQmpMask(kQmpDpSerdes + kSerdesCmnStatus, kCmnPllLocked)) {
      lastPhyStage_ = 4;
      capturePhyDump(rateKhz, lanes, false);
      return false;
    }

    hal_->wrQmp(kQmpDpPhy + kDpPhyCfg, 0x19u);
    if (!pollQmpMask(kQmpDpPhy + kDpPhyStatus, kPhyTsyncDone)) {
      lastPhyStage_ = 5;
      capturePhyDump(rateKhz, lanes, false);
      return false;
    }
    if (!pollQmpMask(kQmpDpPhy + kDpPhyStatus, kPhyReady)) {
      lastPhyStage_ = 6;
      capturePhyDump(rateKhz, lanes, false);
      return false;
    }

    // qmp_v4_configure_dp_phy lane bias / high-Z / polarity
    uint32_t bias0 = 0x3fu, bias1 = 0x3fu, drvr0 = 0x10u, drvr1 = 0x10u;
    if (lanes == 1) {
      bias0 = reverse ? 0x3eu : 0x15u;
      bias1 = reverse ? 0x15u : 0x3eu;
      drvr0 = reverse ? 0x13u : 0x10u;
      drvr1 = reverse ? 0x10u : 0x13u;
    } else if (lanes == 2) {
      bias0 = reverse ? 0x3fu : 0x15u;
      bias1 = reverse ? 0x15u : 0x3fu;
    }
    hal_->wrQmp(kQmpDpTxA + kTxHighzDrvrEn, drvr0);
    hal_->wrQmp(kQmpDpTxA + kTxTransceiverBiasEn, bias0);
    hal_->wrQmp(kQmpDpTxB + kTxHighzDrvrEn, drvr1);
    hal_->wrQmp(kQmpDpTxB + kTxTransceiverBiasEn, bias1);

    hal_->wrQmp(kQmpDpPhy + kDpPhyCfg, 0x18u);
    hal_->delayUs(2000);
    hal_->wrQmp(kQmpDpPhy + kDpPhyCfg, 0x19u);
    if (!pollQmpMask(kQmpDpPhy + kDpPhyStatus, kPhyReady)) {
      lastPhyStage_ = 7;
      capturePhyDump(rateKhz, lanes, false);
      return false;
    }

    hal_->wrQmp(kQmpDpTxA + kTxPolInv, 0x0au);
    hal_->wrQmp(kQmpDpTxB + kTxPolInv, 0x0au);
    hal_->wrQmp(kQmpDpTxA + kTxDrvLvl, drvReg);
    hal_->wrQmp(kQmpDpTxB + kTxDrvLvl, drvReg);
    hal_->wrQmp(kQmpDpTxA + kTxEmpPost1Lvl, empReg);
    hal_->wrQmp(kQmpDpTxB + kTxEmpPost1Lvl, empReg);

    // Enable DISPCC DPTX0 link clocks sourced from DP0_PHY_PLL_LINK_CLK (parent map 8: src 1).
    if (!configureDispRcg(kCcDpLinkRcg, kRcgSrcDp0Link, 0u, false)) {
      lastPhyStage_ = 8;
      capturePhyDump(rateKhz, lanes, false);
      return false;
    }
    if (!enableDispCbcr(kCcDpLink)) {
      lastPhyStage_ = 8;
      capturePhyDump(rateKhz, lanes, false);
      return false;
    }
    enabledLinkClks_ = true;
    if (!enableDispCbcr(kCcDpLinkIntf)) {
      lastPhyStage_ = 8;
      capturePhyDump(rateKhz, lanes, false);
      return false;
    }

    if (!readClockGates().canAccessDpLink()) {
      lastPhyStage_ = 8;
      capturePhyDump(rateKhz, lanes, false);
      return false;
    }
    lastPhyStage_ = 0;

    // Pulse DP_SW_RESET (DP_AHB + 0x10) WHILE DPTX0_LINK + DPTX0_LINK_INTF clocks are running
    // (matches stock SM8850 msm_drm.ko dp_ctrl_setup_main_link -> dp_catalog_ctrl_reset) so
    // synchronous link-domain datapath FSMs reset cleanly from prior Plug #1 stream/PUSH_IDLE state.
    pulseDpControllerSwReset();
    if ((hal_->rdDpAux(kAuxCtrl) & kAuxCtrlEnable) == 0u) {
      hal_->wrDpAux(kAuxTimeoutCount, 0xffffu);
      hal_->wrDpAux(kAuxLimits, 0xffffu);
      hal_->wrDpAux(kAuxCtrl, hal_->rdDpAux(kAuxCtrl) | kAuxCtrlEnable);
    }

    // Clear stale stream registers before programming mainlink, lane mapping & safe-to-exit level.
    hal_->wrDpLink(kLinkStateCtrl, 0u);
    hal_->wrDpLink(kLinkMisc, 0u);
    hal_->wrDpLink(kLinkMvid, 0u);
    hal_->wrDpLink(kLinkNvid, 0u);
    hal_->wrDpLink(kLinkTotalHorVer, 0u);
    hal_->wrDpLink(kLinkActiveHorVer, 0u);
    hal_->wrDpLink(kLinkValidBoundary, 0u);
    hal_->wrDpLink(kLinkTu, 0u);
    hal_->wrDpLink(kLinkValidBoundary2, 0u);

    hal_->wrDpLink(kLinkLaneMap, 0xe4u); // identity map: 0->0, 1->1, 2->2, 3->3
    uint32_t cfg = (2u << kCfgLsclkDivShift) | ((lanes - 1u) << kCfgLanesShift) |
                   kCfgProgressive | kCfgStaticDynCn | kCfgSyncAsync;
    if (caps_.enhancedFraming) cfg |= kCfgEnhancedFraming;
    if (caps_.edpAlternateScrambler) cfg |= kCfgAssr;
    hal_->wrDpLink(kLinkConfigCtrl, cfg);
    const uint32_t safeToExitLevel = (lanes == 4u) ? 5u : (lanes == 2u) ? 8u : 14u;
    const uint32_t curLevels = hal_->rdDpLink(kLinkLevels);
    hal_->wrDpLink(kLinkLevels, (curLevels & 0xfe0u) | safeToExitLevel);

    // Stock SM8850 msm_drm.ko dp_catalog_ctrl_config_ctrl -> dp_catalog_ctrl_mainlink_ctrl:
    // assert FB_BOUNDARY_SEL (BIT 25) before pulsing MAINLINK_RESET (BIT 1) and MAINLINK_ENABLE (BIT 0).
    uint32_t ml = (hal_->rdDpLink(kLinkMainlinkCtrl) & ~(kMainlinkReset | kMainlinkEnable | kMainlinkFlushSdePeriph)) |
                  kMainlinkFbBoundarySel;
    hal_->wrDpLink(kLinkMainlinkCtrl, ml);
    hal_->wrDpLink(kLinkMainlinkCtrl, ml | kMainlinkReset);
    hal_->wrDpLink(kLinkMainlinkCtrl, ml);
    hal_->wrDpLink(kLinkMainlinkCtrl, ml | kMainlinkEnable);

    trainedPhyRateKhz_ = rateKhz;
    trainedPhyLanes_ = lanes;
    linkPowered_ = true;
    if (!phyDumpCapturedThisPlug_) {
      capturePhyDump(rateKhz, lanes, false);
    }
    return true;
  }

  bool pollQmpMask(uint32_t offset, uint32_t mask)
  {
    for (unsigned i = 0; i < 20; ++i) {
      if (hal_->rdQmp(offset) & mask) return true;
      hal_->delayUs(500);
    }
    return false;
  }

  void setTrainingPattern(DpTrainingPattern pattern)
  {
    if (!readClockGates().canAccessDpLink()) return;
    uint32_t bit = 0;
    switch (pattern) {
      case DpTrainingPattern::Disabled: bit = 0; break;
      case DpTrainingPattern::Tps1: bit = kStateTps1; break;
      case DpTrainingPattern::Tps2: bit = kStateTps2; break;
      case DpTrainingPattern::Tps3: bit = kStateTps3; break;
      case DpTrainingPattern::Tps4: bit = kStateTps4; break;
    }
    hal_->wrDpLink(kLinkStateCtrl, bit);
    bool ready = (bit == 0u);
    if (bit) {
      const uint32_t readyBit = bit << kMainlinkReadyTrainShift;
      for (unsigned i = 0; i < 200; ++i) {
        if (hal_->rdDpLink(kLinkMainlinkReady) & readyBit) {
          ready = true;
          break;
        }
        hal_->delayUs(50);
      }
    }
    if (pattern == DpTrainingPattern::Tps1) {
      if (ready) trainDiag_.tps1Ready = true;
      if (!phyDumpCapturedThisPlug_) {
        capturePhyDump(trainedPhyRateKhz_, trainedPhyLanes_, ready);
        phyDumpCapturedThisPlug_ = true;
      }
    }
  }

  // Configure DISPCC PIXEL0 MND, DP mainlink MSA/TU, and launch TPG (Level 3) or DPU 13.0 INTF0 (Level 4).
  bool startVideoStream(DpLink link, const DpExternalTiming &mode)
  {
    const DpTiming timing = externalToTiming(mode);
    DpMsaTu msa{};
    if (!computeDpMsaTu(timing, link, msa)) { lastStreamStage_ = 1; return false; }

    const DpTuRegs tu = computeQualcommDpTu(timing, link);
    if (!tu.valid) { lastStreamStage_ = 1; return false; }

    const bool useTpg = tpg_ || (level_ == EngineLevel::LinkStream);
    // Kaanapali DP0 sets wide_bus_supported = true (2ppc) for all even-timed DPU modes (matches Linux patch 0051
    // and halves DISPCC DPTX0_PIXEL0 frequency, e.g. 320.77 MHz -> 160.385 MHz for 3440x1440@60).
    // DP P0 internal TPG runs at 1 pixel per clock.
    const bool evenHoriz =
        ((mode.horizontal.active | mode.horizontal.backPorch | mode.horizontal.frontPorch | mode.horizontal.syncWidth) &
         1u) == 0u;
    const bool wideBus = !useTpg && evenHoriz;

    const Pixel0Mnd mnd = computePixel0Mnd(link.rateKhz, timing.pixelKhz, wideBus);
    if (!mnd.valid) { lastStreamStage_ = 2; return false; }

    // Enable DISPCC DPTX0 PIXEL0 clock sourced from DP0_PHY_PLL_VCO_DIV_CLK (parent map 5: src 2).
    const bool useMnd = mnd.m < mnd.n;
    if (!configureDispRcg(kCcDpPixel0Rcg, kRcgSrcDp0VcoDiv, 0u, useMnd, mnd.regM, mnd.regN, mnd.regD)) {
      lastStreamStage_ = 3;
      return false;
    }
    if (!enableDispCbcr(kCcDpPixel0)) { lastStreamStage_ = 3; return false; }
    enabledPixel0Clk_ = true;

    if (!readClockGates().canAccessDpP0()) { lastStreamStage_ = 3; return false; }

    // Program DP Link stream configuration (8 bpc RGB, synchronous clock).
    uint32_t cfg = hal_->rdDpLink(kLinkConfigCtrl);
    cfg &= ~(0x3u << kCfgBpcShift);
    cfg |= (1u << kCfgBpcShift); // 8 bpc code = 1
    hal_->wrDpLink(kLinkConfigCtrl, cfg);

    const uint32_t misc = uint32_t(msa.misc0) | kMisc0SyncClk | (uint32_t(msa.misc1) << 8);
    hal_->wrDpLink(kLinkMisc, misc);

    // Program DP Link timing registers (msa.hStart = hSync + hBackPorch, msa.vStart = vSync + vBackPorch).
    hal_->wrDpLink(kLinkTotalHorVer, (uint32_t(msa.vTotal) << 16) | msa.hTotal);
    hal_->wrDpLink(kLinkStartHorVer, (uint32_t(msa.vStart) << 16) | msa.hStart);
    const uint32_t polWidth =
        (uint32_t(msa.vSyncWidth) << 16) | (msa.vSyncPositive ? 0u : (1u << 31)) |
        uint32_t(msa.hSyncWidth) | (msa.hSyncPositive ? 0u : (1u << 15));
    hal_->wrDpLink(kLinkHsyncVsyncWidthPol, polWidth);
    hal_->wrDpLink(kLinkActiveHorVer, (uint32_t(msa.vActive) << 16) | msa.hActive);

    uint32_t intfCfg = hal_->rdDpP0(kP0IntfConfig);
    if (wideBus) intfCfg |= kP0IntfWideBus;
    else intfCfg &= ~kP0IntfWideBus;
    hal_->wrDpP0(kP0IntfConfig, intfCfg);
    // Explicitly configure SST async FIFO (patch 0175), ensure DP P0 TPG/BIST bit 0 is off, and set
    // DP_P0 TIMING_ENGINE_EN BIT(8) (0x100) matching stock SM8850 msm_drm.ko dp_catalog_panel_config_ctrl.
    hal_->wrDpP0(kP0AsyncFifoConfig, 0u);
    if (!useTpg) {
      hal_->wrDpP0(kP0TpgMain, 0u);
      hal_->wrDpP0(kP0BistEnable, 0u);
      const uint32_t te = hal_->rdDpP0(kP0TimingEngineEn);
      hal_->wrDpP0(kP0TimingEngineEn, (te & ~1u) | kP0TimingEngineDpuEn);
    }

    hal_->wrDpLink(kLinkMvid, mnd.mvid);
    hal_->wrDpLink(kLinkNvid, mnd.nvid);
    hal_->wrDpP0(kP0DscDto, 0u);

    // Program exact Qualcomm Transfer Unit parameters (delay_start_link + boundary moderation).
    const uint32_t validBoundary = tu.regValidBoundary();
    const uint32_t dpTu = tu.regTu();
    const uint32_t validBoundary2 = tu.regValidBoundary2();
    hal_->wrDpLink(kLinkValidBoundary, validBoundary);
    hal_->wrDpLink(kLinkTu, dpTu);
    hal_->wrDpLink(kLinkValidBoundary2, validBoundary2);

    if (useTpg) {
      hal_->wrDpLink(kLinkStateCtrl, kStateSendVideo);
      programDpP0Tpg(mode);
      tpgActive_ = true;
      wideBusActive_ = false;
      lastStreamStage_ = 0;
      ++streamStartCount_;
      status_ = EngineStatus::StreamingTpg;
      captureActiveSnapshot(link, mode, dpTu, validBoundary, validBoundary2, true);
      return true;
    }

    // Enable DPU 13.0 INTF0 video timing engine FIRST, then assert DP SEND_VIDEO and poll READY_FOR_VIDEO.
    if (!enableDpu13Scanout(mode, wideBus)) {
      hal_->wrDpLink(kLinkStateCtrl, 0u);
      lastStreamStage_ = 4;
      return false;
    }

    hal_->wrDpLink(kLinkStateCtrl, kStateSendVideo);
    for (unsigned poll = 0; poll < 50; ++poll) {
      if (hal_->rdDpLink(kLinkMainlinkReady) & kMainlinkReadyForVideo) break;
      hal_->delayUs(1000);
    }

    wideBusActive_ = wideBus;
    lastStreamStage_ = 0;
    ++streamStartCount_;
    status_ = EngineStatus::StreamingDpu;
    captureActiveSnapshot(link, mode, dpTu, validBoundary, validBoundary2, false);
    return true;
  }

  // Stop only the active video stream (DPU/TPG + SEND_VIDEO + PIXEL0) while keeping the trained QMP PHY
  // and DP link clocks running so a live mode switch completes without link re-training.
  void stopStreamKeepLink()
  {
    disableDpu13Scanout();
    const ClockGates g = readClockGates();
    if (g.canAccessDpP0()) {
      hal_->wrDpP0(kP0TpgMain, 0u);
      hal_->wrDpP0(kP0BistEnable, 0u);
      // Clear only TPG/BIST bit 0; preserve BIT(8) (kP0TimingEngineDpuEn) matching stock msm_drm.ko.
      const uint32_t te = hal_->rdDpP0(kP0TimingEngineEn);
      hal_->wrDpP0(kP0TimingEngineEn, te & ~1u);
    }
    tpgActive_ = false;
    if (g.canAccessDpLink() && linkPowered_) {
      hal_->wrDpLink(kLinkStateCtrl, kStatePushIdle);
      for (unsigned i = 0; i < 100; ++i) {
        if (hal_->rdDpAhb(kAhbIntrStatus2) & kIntr2IdlePatternSent) break;
        hal_->delayUs(100);
      }
      hal_->wrDpLink(kLinkStateCtrl, 0u);
    }
    if (g.mdssGdscOn() && enabledPixel0Clk_) {
      phyDump_.pixel0RcgParkOk = parkDispRcgToTcxo(kCcDpPixel0Rcg);
      disableDispCbcr(kCcDpPixel0);
      enabledPixel0Clk_ = false;
    }
  }

  bool switchStreamMode(uint32_t modeIndex, const ScanoutConfig &nextScan)
  {
    if (!hal_ || !linkPowered_ || modeIndex >= modes_.count) return false;
    const ScanoutConfig prevScan = scanout_;
    const uint32_t prevIdx = activeModeIndex_;
    const DpExternalTiming prevMode = activeMode_;

    stopStreamKeepLink();
    scanout_ = nextScan;
    activeModeIndex_ = modeIndex;
    activeMode_ = modes_.modes[modeIndex];
    if (startVideoStream(activeLink_, activeMode_)) return true;

    // Best-effort rollback to previous mode on failure.
    scanout_ = prevScan;
    activeModeIndex_ = prevIdx;
    activeMode_ = prevMode;
    (void)startVideoStream(activeLink_, activeMode_);
    return false;
  }

  // Strictly read-only probe of apps-smmu@15000000 MDSS SID 0x800/0x802 context bank.
  DisplaySmmuSnapshot probeDisplaySmmu() const
  {
    DisplaySmmuSnapshot out{};
    if (!hal_ || !hal_->hasSmmu()) return out;
    const uint32_t idr0 = hal_->rdSmmu(kSmmuIdr0);
    const uint32_t idr1 = hal_->rdSmmu(kSmmuIdr1);
    uint32_t groups = idr0 & 0xffu;
    if (groups > 128u) groups = 128u;
    const uint32_t banks = idr1 & 0xffu;
    const uint32_t pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    if ((idr1 >> 31) || !groups || !banks || banks > 128u || pages > 128u ||
        uint64_t(pages + banks) * 4096ULL > kAppsSmmuBytes) {
      return out;
    }

    uint32_t matches = 0;
    for (uint32_t i = 0; i < groups; ++i) {
      const uint32_t smr = hal_->rdSmmu(kSmmuSmrBase + i * 4u);
      if (!(smr >> 31)) continue;
      if (((kDisplaySmmuSid ^ smr) & ~(smr >> 16) & 0x7fffu) != 0u) continue;
      ++matches;
      if (matches == 1u) {
        out.valid = true;
        out.smrIdx = i;
        out.smr = smr;
        out.s2cr = hal_->rdSmmu(kSmmuS2crBase + i * 4u);
      }
    }
    out.unique = (matches == 1u);
    if (!out.valid) return out;
    if (((out.s2cr >> 16) & 3u) != 0u) return out; // bypass/fault S2CR has no CB
    const uint32_t bank = out.s2cr & 0xffu;
    if (bank >= banks) return out;
    out.bank = bank;
    out.cbar = hal_->rdSmmu(kSmmuCbarBase + bank * 4u);
    out.cba2r = hal_->rdSmmu(kSmmuCba2rBase + bank * 4u);
    const uint32_t cbOff = (pages + bank) * 4096u;
    if (cbOff + 0x1000u > kAppsSmmuBytes) return out;
    out.cbOff = cbOff;
    out.sctlr = hal_->rdSmmu(cbOff + kSmmuCbSctlr);
    out.tcr = hal_->rdSmmu(cbOff + kSmmuCbTcr);
    const uint32_t ttLo = hal_->rdSmmu(cbOff + kSmmuCbTtbr0Lo);
    const uint32_t ttHi = hal_->rdSmmu(cbOff + kSmmuCbTtbr0Hi);
    out.ttbr0 = (uint64_t(ttHi & 0xffffu) << 32) | ttLo;
    out.fsr = hal_->rdSmmu(cbOff + kSmmuCbFsr);
    const uint32_t farLo = hal_->rdSmmu(cbOff + kSmmuCbFarLo);
    const uint32_t farHi = hal_->rdSmmu(cbOff + kSmmuCbFarHi);
    out.far = (uint64_t(farHi) << 32) | farLo;
    out.cbRead = true;
    return out;
  }

  // If ABL enabled Stage-1 translation on MDSS CB with a partial splash_region table (e.g. 32 MiB up to
  // 0xfe800000) and our external scanout inside [0xfc800000, 0xff300000) faults in FSR, atomically switch
  // that Stage-1-only bank to identity bypass (matching SM8550/SM8750/SM8845 ABLs) and unstall any pending DMA.
  // Performs ZERO SMMU writes if CB is already in bypass or has no splash_region fault.
  bool recoverSplashSmmuFaultIfNeeded(ActiveStreamSnapshot &snap)
  {
    if (!hal_ || !hal_->hasSmmu() || !dpuActive_) return false;
    if (scanout_.fbIova < kSplashRegionBase || scanout_.fbIova >= kSplashRegionEnd) return false;
    const DisplaySmmuSnapshot &sm = snap.smmu;
    if (!sm.valid || !sm.unique || !sm.cbRead) return false;
    if (((sm.s2cr >> 16) & 3u) != 0u || ((sm.cbar >> 16) & 3u) != 1u) return false;
    if ((sm.sctlr & kSmmuSctlrM) == 0u) return false;
    if ((sm.fsr & kSmmuFsrFaults) == 0u) return false;
    if (sm.far < kSplashRegionBase || sm.far >= kSplashRegionEnd) return false;

    const uint32_t cb = sm.cbOff;
    // Switch MDSS CB from partial Stage-1 identity map to Stage-1 bypass (clear M + CFCFG); NEVER touch SMR/S2CR/CB0.
    // Terminate any stalled transaction (RESUME=1) BEFORE W1C FSR, and write non-zero to TLBIALL/TLBSYNC (Gunyah trap).
    hal_->wrSmmu(cb + kSmmuCbSctlr, sm.sctlr & ~(kSmmuSctlrM | kSmmuSctlrCfcfg));
    if (sm.fsr & kSmmuFsrSs) hal_->wrSmmu(cb + kSmmuCbResume, 1u);
    hal_->wrSmmu(cb + kSmmuCbFsr, sm.fsr & kSmmuFsrFaults);
    hal_->wrSmmu(cb + kSmmuCbTlbiAll, 0xffffffffu);
    hal_->wrSmmu(cb + kSmmuCbTlbSync, 0xffffffffu);
    for (unsigned i = 0; i < 100; ++i) {
      if ((hal_->rdSmmu(cb + kSmmuCbTlbStatus) & 1u) == 0u) break;
      hal_->delayUs(5);
    }
    snap.smmuRecovered = true;
    return true;
  }

  void refreshActiveTelemetry(ActiveStreamSnapshot &snap)
  {
    const ClockGates g = readClockGates();
    if (g.mdssGdscOn()) {
      snap.pxl0Cfg = hal_->rdDispCc(kCcDpPixel0Rcg + kRcgCfg);
      snap.pxl0M = hal_->rdDispCc(kCcDpPixel0Rcg + kRcgM);
      snap.pxl0N = hal_->rdDispCc(kCcDpPixel0Rcg + kRcgN);
      snap.linkDiv = hal_->rdDispCc(kCcDpLinkDiv);
    }
    if (g.canAccessDpLink()) {
      snap.dpMainlinkCtrl = hal_->rdDpLink(kLinkMainlinkCtrl);
      snap.mainlinkReady = (hal_->rdDpLink(kLinkMainlinkReady) & kMainlinkReadyForVideo) != 0;
    }
    if (g.canAccessDpP0()) {
      snap.dpP0TimingEn = hal_->rdDpP0(kP0TimingEngineEn);
    }
    if (g.canAccessMdss()) {
      // Clear ONLY INTF0 underrun/vsync status bits (24/25) — NEVER touch built-in panel INTF1/INTF2 bits (26..29).
      hal_->wrMdss(kMdpTopIntrClear, kMdpTopIntrIntf0Underrun | kMdpTopIntrIntf0Vsync);
      const uint32_t fc1 = hal_->rdMdss(kIntf0 + kIntfFrameCount);
      hal_->delayUs(50000); // 50 ms live frame-rate & underrun verification (~3 frames @ 60 Hz)
      const uint32_t fc2 = hal_->rdMdss(kIntf0 + kIntfFrameCount);
      const uint32_t topIntr = hal_->rdMdss(kMdpTopIntrStatus);
      snap.dpPhySel = hal_->rdMdss(kMdpTopDpPhyIntfSel);
      snap.intf0Status = hal_->rdMdss(kIntf0 + kIntfStatus);
      snap.intf0FrameCount = fc2;
      snap.intf0FrameDelta = fc2 - fc1;
      snap.intf0LineCount = hal_->rdMdss(kIntf0 + kIntfLineCount);
      snap.intf0Cfg2 = hal_->rdMdss(kIntf0 + kIntfConfig2);
      snap.intf0AlignCtrl = hal_->rdMdss(kIntf0 + kIntfTimingAlignCtrl);
      snap.intf0Mux = hal_->rdMdss(kIntf0 + kIntfMux);
      const uint32_t hTotal = hal_->rdMdss(kIntf0 + kIntfHsyncCtl) >> 16;
      const uint32_t urRaw = hal_->rdMdss(kIntf0 + kIntfUnderrunLineCount);
      snap.intf0UrLine = hTotal ? (urRaw / hTotal) : urRaw;
      snap.intf0Underrun = (topIntr & kMdpTopIntrIntf0Underrun) != 0;
      snap.intf0Vsync = (topIntr & kMdpTopIntrIntf0Vsync) != 0;
      snap.pp2PpbFifo = hal_->rdMdss(kPp2 + kPpPpbFifoSize);
      snap.pp3PpbFifo = dualLmActive_ ? hal_->rdMdss(kPp3 + kPpPpbFifoSize) : 0u;
      snap.ctl1Flush = hal_->rdMdss(kCtl1 + kCtlFlush);
      snap.ctl1Master = hal_->rdMdss(kCtl1 + kCtlIntfMaster);
      snap.dma0CurAddr = hal_->rdMdss(kDma0Rec0 + kRecCurrentSrc0Addr);
      snap.dma1CurAddr = dualLmActive_ ? hal_->rdMdss(kDma1Rec0 + kRecCurrentSrc0Addr) : 0u;
      snap.vig0OpMode = hal_->rdMdss(kVig0Rec0 + kRecOpMode);
      snap.vbifRdLim0 = hal_->rdVbif(kVbifInRdLimConf0);
      snap.vbifRdLim1 = hal_->rdVbif(kVbifInRdLimConf0 + 4u);
      snap.vbifMem0 = hal_->rdVbif(kVbifOutAxiAmemtypeConf0);
      snap.vbifQosRp0 = hal_->rdVbif(kVbifQosRpRemapBase);
    }
    snap.smmu = probeDisplaySmmu();
  }

  void captureActiveSnapshot(DpLink link, const DpExternalTiming &mode,
                             uint32_t dpTu, uint32_t validBoundary, uint32_t validBoundary2, bool tpg)
  {
    ActiveStreamSnapshot snap{};
    snap.valid = true;
    snap.dualLm = dualLmActive_;
    snap.wideBus = wideBusActive_;
    snap.tpg = tpg;
    snap.linkRateKhz = link.rateKhz;
    snap.lanes = link.lanes;
    snap.modeW = mode.horizontal.active;
    snap.modeH = mode.vertical.active;
    snap.modePixelHz = mode.pixelHz;
    snap.fbIova = scanout_.fbIova;
    snap.fbW = scanout_.fbWidth;
    snap.fbH = scanout_.fbHeight;
    snap.fbStride = scanout_.fbStride;
    snap.tuReg = dpTu;
    snap.vbReg = validBoundary;
    snap.vb2Reg = validBoundary2;
    refreshActiveTelemetry(snap);
    if (recoverSplashSmmuFaultIfNeeded(snap)) {
      refreshActiveTelemetry(snap);
    }
    lastActive_ = snap;
  }

  void programDpP0Tpg(const DpExternalTiming &mode)
  {
    const uint32_t hTotal = mode.horizontal.total;
    const uint32_t vTotal = mode.vertical.total;
    const uint32_t hStart = mode.horizontal.syncWidth + mode.horizontal.backPorch;
    const uint32_t hEnd = hStart + mode.horizontal.active - 1u;
    const uint32_t vStart = (mode.vertical.syncWidth + mode.vertical.backPorch) * hTotal + hStart;
    const uint32_t vEnd = (vTotal - mode.vertical.frontPorch) * hTotal - mode.horizontal.frontPorch - 1u;

    hal_->wrDpP0(kP0HsyncCtl, (hTotal << 16) | mode.horizontal.syncWidth);
    hal_->wrDpP0(kP0VsyncPeriodF0, vTotal * hTotal);
    hal_->wrDpP0(kP0VsyncWidthF0, mode.vertical.syncWidth * hTotal);
    hal_->wrDpP0(kP0VsyncPeriodF1, 0u);
    hal_->wrDpP0(kP0VsyncWidthF1, 0u);
    hal_->wrDpP0(kP0DisplayHctl, (hEnd << 16) | hStart);
    hal_->wrDpP0(kP0ActiveHctl, 0u);
    hal_->wrDpP0(kP0DisplayVStartF0, vStart);
    hal_->wrDpP0(kP0DisplayVEndF0, vEnd);
    hal_->wrDpP0(kP0DisplayVStartF1, 0u);
    hal_->wrDpP0(kP0DisplayVEndF1, 0u);
    hal_->wrDpP0(kP0ActiveVStartF0, 0u);
    hal_->wrDpP0(kP0ActiveVEndF0, 0u);
    hal_->wrDpP0(kP0ActiveVStartF1, 0u);
    hal_->wrDpP0(kP0ActiveVEndF1, 0u);
    hal_->wrDpP0(kP0PolarityCtl, 0u);
    hal_->wrDpP0(kP0TpgMain, kP0TpgCheckerboard);
    hal_->wrDpP0(kP0TpgVideoConfig, kP0TpgVideoRgb8);
    hal_->wrDpP0(kP0BistEnable, 1u);
    const uint32_t te = hal_->rdDpP0(kP0TimingEngineEn);
    hal_->wrDpP0(kP0TimingEngineEn, te | kP0TimingEngineDpuEn | 1u);
  }

  // Configure VBIF RT OT read limit, non-coherent memtype, and RT QoS remap for one SSPP XIN.
  // Strictly RMWs ONLY the target XIN bitfields (DMA0=XIN 1, DMA1=XIN 5); never disturbs panel XIN 0/4.
  void programVbifXin(uint32_t xin)
  {
    if (!hal_ || xin >= 16u) return;
    // 1. VBIF_IN_RD_LIM_CONF0..3 (+0x0b0): 8-bit OT read limit = 0x28 (live-fdt.dtb).
    const uint32_t rdLimOff = kVbifInRdLimConf0 + (xin & ~3u);
    const uint32_t rdLimShift = (xin & 3u) * 8u;
    uint32_t v = hal_->rdVbif(rdLimOff);
    v = (v & ~(0xffu << rdLimShift)) | (kVbifDefaultOtRdLimit << rdLimShift);
    hal_->wrVbif(rdLimOff, v);

    // 2. VBIF_OUT_AXI_AMEMTYPE_CONF0/1 (+0x160/+0x164): 3-bit memtype = 3 (live-fdt.dtb).
    const uint32_t memOff = kVbifOutAxiAmemtypeConf0 + ((xin >= 8u) ? 4u : 0u);
    const uint32_t memShift = (xin & 7u) * 4u;
    v = hal_->rdVbif(memOff);
    v = (v & ~(0x7u << memShift)) | (kVbifMemtypeNc << memShift);
    hal_->wrVbif(memOff, v);

    // 3. VBIF_QOS_RP_REMAP (+0x550) & VBIF_QOS_LVL_REMAP (+0x590): 8 RT levels (live-fdt.dtb).
    static constexpr uint32_t kQosRtRemap[8] = {4u, 4u, 5u, 5u, 5u, 5u, 5u, 6u};
    const uint32_t xinWord = (xin >> 1) & 4u;
    const uint32_t qosShift = (xin & 7u) * 4u;
    for (uint32_t lvl = 0; lvl < 8u; ++lvl) {
      const uint32_t rpOff = kVbifQosRpRemapBase + xinWord + (lvl << 3);
      v = hal_->rdVbif(rpOff);
      v = (v & ~(0x7u << qosShift)) | (kQosRtRemap[lvl] << qosShift);
      hal_->wrVbif(rpOff, v);

      const uint32_t lvlOff = kVbifQosLvlRemapBase + xinWord + (lvl << 3);
      v = hal_->rdVbif(lvlOff);
      v = (v & ~(0x7u << qosShift)) | (kQosRtRemap[lvl] << qosShift);
      hal_->wrVbif(lvlOff, v);
    }
  }

  void programDmaRec0(uint32_t cmnBase, uint32_t recBase, uint32_t fmt, uint32_t unpack, uint32_t imgW, uint32_t imgH,
                      uint32_t srcW, uint32_t srcH, uint32_t srcX, uint32_t srcY,
                      uint32_t outX, uint32_t outY, uint32_t fbIova, uint32_t stride,
                      uint32_t dangerLut, uint32_t safeLut, uint32_t creq0, uint32_t creq1, uint32_t qosCtrl)
  {
    // Solo rect mode + mirror live VIG0 QoS LUTs (with Linux linear fallbacks) so DMA never starves.
    hal_->wrMdss(cmnBase + kSsppCmnMultiRecOpMode, 0u);
    hal_->wrMdss(cmnBase + kSsppCmnDangerLut, dangerLut ? dangerLut : kSsppDefaultDangerLut);
    hal_->wrMdss(cmnBase + kSsppCmnSafeLut, safeLut ? safeLut : kSsppDefaultSafeLut);
    hal_->wrMdss(cmnBase + kSsppCmnCreqLut0, creq0 ? creq0 : kSsppDefaultCreqLut0);
    hal_->wrMdss(cmnBase + kSsppCmnCreqLut1, creq1 ? creq1 : kSsppDefaultCreqLut1);
    hal_->wrMdss(cmnBase + kSsppCmnQosCtrl, qosCtrl ? qosCtrl : kSsppQosDangerSafeEn);

    hal_->wrMdss(recBase + kRecSrcFormat, fmt);
    hal_->wrMdss(recBase + kRecUnpackPattern, unpack);
    // Unscaled 1:1 linear DMA pipes MUST NOT assert MDSS_MDP_OP_PE_OVERRIDE (BIT 31) without full
    // SW_PIX_EXT_*_REQ_PIXELS programming; OP_MODE=0 lets DPU 13.0 fetch exact SRC_SIZE cleanly.
    hal_->wrMdss(recBase + kRecOpMode, 0u);
    hal_->wrMdss(recBase + kRecImgSize, (imgH << 16) | imgW);
    hal_->wrMdss(recBase + kRecSrcSize, (srcH << 16) | srcW);
    hal_->wrMdss(recBase + kRecSrcXy, (srcY << 16) | srcX);
    hal_->wrMdss(recBase + kRecOutSize, (srcH << 16) | srcW);
    hal_->wrMdss(recBase + kRecOutXy, (outY << 16) | outX);
    hal_->wrMdss(recBase + kRecSwPixExtLr, 0u);
    hal_->wrMdss(recBase + kRecSwPixExtTb, 0u);
    hal_->wrMdss(recBase + kRecSwPixExtLrOdx, 0u);
    hal_->wrMdss(recBase + kRecSwPixExtTbOdx, 0u);
    hal_->wrMdss(recBase + kRecSrc0Addr, fbIova);
    hal_->wrMdss(recBase + kRecYStride0, stride);
    hal_->wrMdss(recBase + kRecYStride1, 0u);
    hal_->wrMdss(recBase + kRecCdpCntl, kRecCdpPreload64Enable);
    hal_->wrMdss(recBase + kRecDecimation, 0u);
    hal_->wrMdss(recBase + kRecUbwcErrorStatus, 1u << 31);
  }

  void programLayerMixerV12(uint32_t lmBase, uint32_t lmW, uint32_t lmH, bool rightMixer, uint32_t stage0FgSrcSel)
  {
    hal_->wrMdss(lmBase + kLmOpMode, rightMixer ? kLmOpModeSplitRight : 0u);
    hal_->wrMdss(lmBase + kLmOutSize, (lmH << 16) | lmW);
    hal_->wrMdss(lmBase + kLmBgSrcSel, kLmSrcSelResetV12); // solid border background
    hal_->wrMdss(lmBase + kLmBorder0, 0u);
    hal_->wrMdss(lmBase + kLmBorder1, 0u);
    // Stage 0: opaque constant-alpha foreground (DPU >= v12 10-bit alpha: fg=0x3ff in [31:16], bg=0 in [15:0]).
    hal_->wrMdss(lmBase + kLmStage0 + kLmBlendOp, 0x00000100u); // FG_ALPHA_FG_CONST | BG_ALPHA_BG_CONST
    hal_->wrMdss(lmBase + kLmStage0 + kLmFgSrcSel, stage0FgSrcSel);
    hal_->wrMdss(lmBase + kLmStage0 + kLmConstAlpha, kLmConstAlphaOpaqueV12);
    // Clear unused stages 1..10 so no stale bootloader pipe stays staged on LM2/LM3.
    for (uint32_t s = 1; s < kLmMaxBlendStages; ++s) {
      hal_->wrMdss(lmBase + kLmStage0 + s * kLmStageStride + kLmFgSrcSel, kLmSrcSelResetV12);
    }
  }

  void programDpu13PipesAndMixers(uint32_t outW, uint32_t outH, bool dualLm,
                                  uint32_t &fetchPipeMask, uint32_t &layerMask, uint32_t &pipeAndLmFlush)
  {
    // Read-only probe of live built-in panel VIG0 (MDSS +0x2c000 / +0x2d000) to adopt exact DPU 13.0 pixel
    // format/unpack, QoS LUTs, and verified splash fallback address/stride.
    const uint32_t liveFmt = hal_->rdMdss(kVig0Rec0 + kRecSrcFormat);
    const uint32_t liveUnpack = hal_->rdMdss(kVig0Rec0 + kRecUnpackPattern);
    const uint32_t liveAddr = hal_->rdMdss(kVig0Rec0 + kRecSrc0Addr);
    const uint32_t liveStride = hal_->rdMdss(kVig0Rec0 + kRecYStride0) & 0xffffu;
    const uint32_t liveDangerLut = hal_->rdMdss(kVig0 + kSsppCmnDangerLut);
    const uint32_t liveSafeLut = hal_->rdMdss(kVig0 + kSsppCmnSafeLut);
    const uint32_t liveCreq0 = hal_->rdMdss(kVig0 + kSsppCmnCreqLut0);
    const uint32_t liveCreq1 = hal_->rdMdss(kVig0 + kSsppCmnCreqLut1);
    const uint32_t liveQosCtrl = hal_->rdMdss(kVig0 + kSsppCmnQosCtrl);

    const uint32_t fbW = scanout_.fbWidth ? scanout_.fbWidth : 1904u;
    const uint32_t fbH = scanout_.fbHeight ? scanout_.fbHeight : 3040u;
    const uint32_t srcW = fbW < outW ? fbW : outW;
    const uint32_t srcH = fbH < outH ? fbH : outH;
    const uint32_t outX = (outW - srcW) / 2u;
    const uint32_t outY = (outH - srcH) / 2u;
    const bool usingDefaultSplash = (scanout_.fbIova == uint32_t(kDefaultSplashFb));
    const uint32_t fbIova = (usingDefaultSplash && liveAddr) ? liveAddr : scanout_.fbIova;
    const uint32_t stride = (usingDefaultSplash && scanout_.fbStride == 7616u && liveStride >= srcW * 4u)
                                ? liveStride
                                : (scanout_.fbStride ? scanout_.fbStride : (fbW * 4u));

    constexpr uint32_t kDpuFmtXrgb8888 = 0x000237ffu;
    constexpr uint32_t kDpuUnpackBgra = 0x03020001u;
    const uint32_t fmt = liveFmt ? liveFmt : kDpuFmtXrgb8888;
    const uint32_t unpack = liveUnpack ? liveUnpack : kDpuUnpackBgra;

    fetchPipeMask = 0u;
    layerMask = 0u;
    pipeAndLmFlush = 0u;

    if (!dualLm) {
      programDmaRec0(kDma0, kDma0Rec0, fmt, unpack, fbW, fbH, srcW, srcH, 0u, 0u, outX, outY, fbIova, stride,
                     liveDangerLut, liveSafeLut, liveCreq0, liveCreq1, liveQosCtrl);
      // Stage 0: DMA0 (pipe_type=0 << 6 | rec=0 << 4 | id=0 = 0x00, second slot 0xc0 unused -> 0xc000).
      programLayerMixerV12(kLm2, outW, outH, false, 0x0000c000u);
      hal_->wrMdss(kMerge3d1 + kMerge3dMode, 0u);
      hal_->wrMdss(kMerge3d1 + kMerge3dMux, 0u);

      fetchPipeMask = 1u << 0; // DMA0
      layerMask = 1u << 2;     // LM2
      pipeAndLmFlush = (1u << 11) | (1u << 8); // DMA0 | LM2
    } else {
      const uint32_t halfW = outW >> 1;
      const uint32_t leftW = (outX < halfW) ? ((outX + srcW <= halfW) ? srcW : (halfW - outX)) : 0u;
      const uint32_t rightW = srcW - leftW;
      const uint32_t rightLocalX = (outX > halfW) ? (outX - halfW) : 0u;
      // On DPU 13.0 with LM3 LM_OP_MODE=BIT(31) (SPLIT_LEFT_RIGHT / source-split pair LM2+LM3), LM3
      // subtracts LM2.width (halfW) from staged pipe OUT_XY.x, so DMA1 takes combined CRTC X = halfW + rightLocalX.
      const uint32_t rightOutX = halfW + rightLocalX;

      if (leftW) {
        programDmaRec0(kDma0, kDma0Rec0, fmt, unpack, fbW, fbH, leftW, srcH, 0u, 0u, outX, outY, fbIova, stride,
                       liveDangerLut, liveSafeLut, liveCreq0, liveCreq1, liveQosCtrl);
        fetchPipeMask |= 1u << 0; // DMA0
        pipeAndLmFlush |= 1u << 11; // DMA0
      }
      if (rightW) {
        programDmaRec0(kDma1, kDma1Rec0, fmt, unpack, fbW, fbH, rightW, srcH, leftW, 0u, rightOutX, outY, fbIova,
                       stride, liveDangerLut, liveSafeLut, liveCreq0, liveCreq1, liveQosCtrl);
        fetchPipeMask |= 1u << 1; // DMA1
        pipeAndLmFlush |= 1u << 12; // DMA1
      }

      // LM2 (left half, DMA0 = 0x00) and LM3 (right half, SPLIT_LEFT_RIGHT bit 31, DMA1 = 0x01).
      programLayerMixerV12(kLm2, halfW, outH, false, leftW ? 0x0000c000u : kLmSrcSelResetV12);
      programLayerMixerV12(kLm3, halfW, outH, true, rightW ? 0x0000c001u : kLmSrcSelResetV12);

      // MERGE_3D_1 merges PINGPONG_2 (LM2) + PINGPONG_3 (LM3) in horizontal row-interleave mode -> INTF0.
      hal_->wrMdss(kMerge3d1 + kMerge3dMux, 0u);
      hal_->wrMdss(kMerge3d1 + kMerge3dMode, kMerge3dModeHRowInt);

      layerMask = (1u << 2) | (1u << 3);         // LM2 | LM3
      pipeAndLmFlush |= (1u << 8) | (1u << 9) | (1u << 23); // LM2 | LM3 | MERGE_3D
    }
  }

  // Flicker-free live scanout buffer update (e.g. switching from 0xfc800000 fallback to 0xfde20000
  // native external framebuffer) without stopping INTF0 or dropping the DP link.
  bool updateDpu13ScanoutLive()
  {
    if (!hal_ || !dpuActive_ || !activeMode_.horizontal.active || !activeMode_.vertical.active) return false;
    const ClockGates g = readClockGates();
    if (!g.canAccessMdss() || !g.mdssMdpOn()) return false;

    const uint32_t outW = activeMode_.horizontal.active;
    const uint32_t outH = activeMode_.vertical.active;
    uint32_t fetchPipeMask = 0u, layerMask = 0u, pipeAndLmFlush = 0u;
    programDpu13PipesAndMixers(outW, outH, dualLmActive_, fetchPipeMask, layerMask, pipeAndLmFlush);

    hal_->wrMdss(kCtl1 + kCtlFetchActive, fetchPipeMask);
    hal_->wrMdss(kCtl1 + kCtlPipeActive, fetchPipeMask);
    hal_->wrMdss(kCtl1 + kCtlLayerActive, layerMask);
    if (dualLmActive_) hal_->wrMdss(kCtl1 + kCtlMerge3dFlush, 1u << 1);
    hal_->wrMdss(kCtl1 + kCtlFlush, (1u << 17) | pipeAndLmFlush);

    lastActive_.fbIova = scanout_.fbIova;
    lastActive_.fbW = scanout_.fbWidth;
    lastActive_.fbH = scanout_.fbHeight;
    lastActive_.fbStride = scanout_.fbStride;
    refreshActiveTelemetry(lastActive_);
    if (recoverSplashSmmuFaultIfNeeded(lastActive_)) {
      refreshActiveTelemetry(lastActive_);
    }
    return true;
  }

  // Level 4: DPU 13.0 external DP SST scanout path via CTL1 -> INTF0.
  //   - Widths <= 2560: single-LM (DMA0 REC0 -> LM2 -> PINGPONG_2 -> INTF0).
  //   - Widths >  2560 (e.g. 3440x1440 ultrawide or 3840x2160 UHD): dual-LM split
  //     (DMA0/DMA1 REC0 -> LM2/LM3 -> MERGE_3D_1 -> INTF0), obeying DPU 13.0 max_mixer_width = 2560.
  // Strictly verifies built-in panel CTL0 does NOT claim INTF0, DMA0, or (if dual-LM) DMA1 before any write!
  bool enableDpu13Scanout(const DpExternalTiming &mode, bool wideBus)
  {
    const ClockGates g = readClockGates();
    if (!g.canAccessMdss() || !g.mdssMdpOn()) {
      status_ = EngineStatus::Unclocked;
      return false;
    }

    const uint32_t outW = mode.horizontal.active;
    const uint32_t outH = mode.vertical.active;
    const bool dualLm = (outW > kDpuMaxSingleLmWidth) && ((outW & 1u) == 0u);
    const uint32_t requiredDmaMask = dualLm ? ((1u << 0) | (1u << 1)) : (1u << 0);

    // Panel isolation invariant: CTL0 owns INTF1/INTF2 + VIG0/VIG1; refuse if CTL0 touches INTF0 or our DMA pipes.
    const uint32_t ctl0Intf = hal_->rdMdss(kCtl0 + kCtlIntfActive);
    const uint32_t ctl0Pipes = hal_->rdMdss(kCtl0 + kCtlPipeActive);
    if ((ctl0Intf & (1u << kIntfDp)) || (ctl0Pipes & requiredDmaMask)) {
      status_ = EngineStatus::DpuConflict;
      return false;
    }

    // 1. Preserve hardware reset MDP_DP_PHY_INTF_SEL if already configured (Linux dpu_kms only writes it on SC8180X);
    //    if zero, program INTF0 <-> DP_PHY_0 (0x41).
    if (hal_->rdMdss(kMdpTopDpPhyIntfSel) == 0u) {
      hal_->wrMdss(kMdpTopDpPhyIntfSel, kMdpDpPhyIntfSelDp0);
    }

    // 2. Program VBIF RT QoS/OT/memtype for DMA0 (XIN 1) and DMA1 (XIN 5) so 165 Hz built-in panel VIG0/VIG1
    //    (XIN 0/4) cannot starve external DP DMA fetches on DDR, and size PINGPONG_2/3 latency FIFOs (DPU 13.0).
    programVbifXin(kDma0XinId);
    if (dualLm) programVbifXin(kDma1XinId);

    const uint32_t numPp = dualLm ? 2u : 1u;
    const uint32_t ppbFifo = ((outW * kPpbBufMaxLines / numPp) / 4u) & 0xfffu;
    hal_->wrMdss(kPp2 + kPpPpbFifoSize, ppbFifo);
    if (dualLm) hal_->wrMdss(kPp3 + kPpPpbFifoSize, ppbFifo);

    // 3. Program DMA SSPP(s) and Layer Mixer(s) (LM2 alone or LM2 + LM3 + MERGE_3D_1).
    uint32_t fetchPipeMask = 0u, layerMask = 0u, pipeAndLmFlush = 0u;
    programDpu13PipesAndMixers(outW, outH, dualLm, fetchPipeMask, layerMask, pipeAndLmFlush);
    const uint32_t flushMask = (1u << 17) | (1u << 30) | (1u << 31) | pipeAndLmFlush; // CTL | PERIPH | INTF | pipes/LMs

    // 4. Program INTF0 (MDSS +0x18e000, DP video mode timing engine matching dpu_encoder_phys_vid + dpu_hw_intf).
    uint32_t intfW = outW;
    uint32_t hbp = mode.horizontal.backPorch;
    uint32_t hfp = mode.horizontal.frontPorch;
    uint32_t hsw = mode.horizontal.syncWidth;
    uint32_t vbp = mode.vertical.backPorch;
    uint32_t vfp = mode.vertical.frontPorch;
    const uint32_t vsw = mode.vertical.syncWidth;
    if (wideBus) {
      // dpu_encoder_phys_vid.c: DP widebus shifts porches to bottom-right and halves horizontal timing in 2ppc.
      hbp += hfp;
      hfp = 0u;
      vbp += vfp;
      vfp = 0u;
      intfW >>= 1;
      hbp >>= 1;
      hsw >>= 1;
    }
    const uint32_t hTotal = hsw + hbp + intfW + hfp;
    const uint32_t vTotal = vsw + vbp + outH + vfp;
    const uint32_t hStart = hsw + hbp;
    const uint32_t hEnd = hStart + intfW - 1u;
    const uint32_t vStart = (vsw + vbp) * hTotal + hStart;
    const uint32_t vEnd = (vTotal - vfp) * hTotal - hfp - 1u;
    const uint32_t hctl = (hEnd << 16) | hStart;
    const uint32_t pol = (mode.vertical.positiveSync ? 0u : 2u) | (mode.horizontal.positiveSync ? 0u : 1u);

    hal_->wrMdss(kIntf0 + kIntfTimingEn, 0u);
    // Preserve INTF_MUX bits [19:16] = 0xf (NONE) while binding primary [3:0] = 2 (PINGPONG_2),
    // matching stock sde_hw_intf_bind_pingpong_blk (0x000f0002; never zero [19:16] onto panel PP0!).
    const uint32_t curMux = hal_->rdMdss(kIntf0 + kIntfMux);
    hal_->wrMdss(kIntf0 + kIntfMux, (curMux & ~kIntfMuxMask) | kIntfMuxPp2);
    hal_->wrMdss(kIntf0 + kIntfHsyncCtl, (hTotal << 16) | hsw);
    hal_->wrMdss(kIntf0 + kIntfVsyncPeriodF0, vTotal * hTotal);
    hal_->wrMdss(kIntf0 + kIntfVsyncWidthF0, vsw * hTotal);
    hal_->wrMdss(kIntf0 + kIntfDispHctl, hctl);
    hal_->wrMdss(kIntf0 + kIntfDispDataHctl, hctl);
    // Match Linux dpu_hw_intf.c: with no border (active == display), leave ACTIVE_* = 0 and INTF_CONFIG = 0!
    // Setting INTF_CFG_ACTIVE_V_EN with widebus vfp=0 overflows ACTIVE_V_END_F0 past VSYNC_PERIOD_F0.
    hal_->wrMdss(kIntf0 + kIntfActHctl, 0u);
    hal_->wrMdss(kIntf0 + kIntfActDataHctl, 0u);
    hal_->wrMdss(kIntf0 + kIntfDispVStartF0, vStart);
    hal_->wrMdss(kIntf0 + kIntfDispVEndF0, vEnd);
    hal_->wrMdss(kIntf0 + kIntfActVStartF0, 0u);
    hal_->wrMdss(kIntf0 + kIntfActVEndF0, 0u);
    hal_->wrMdss(kIntf0 + kIntfBorderColor, 0u);
    hal_->wrMdss(kIntf0 + kIntfUnderflowColor, 0xff0000ffu);
    hal_->wrMdss(kIntf0 + kIntfHsyncSkew, 0u);
    hal_->wrMdss(kIntf0 + kIntfPolarityCtl, pol);
    hal_->wrMdss(kIntf0 + kIntfPanelFormat, 0x213fu); // RGB888 (bpc=3 for R/G/B, 0x21 << 8)
    hal_->wrMdss(kIntf0 + kIntfProgFetchStart, 0u);
    hal_->wrMdss(kIntf0 + kIntfConfig, 0u);
    // Match mainline tb323fu-linux dpu_hw_intf.c and live ABL i1_cfg2 (0x1111, BIT(28)=0): DATA_HCTL_EN | WIDEBUS.
    hal_->wrMdss(kIntf0 + kIntfConfig2, kIntfCfg2DataHctlEn | (wideBus ? kIntfCfg2WideBus : 0u));
    hal_->wrMdss(kIntf0 + kIntfCountEn, 0x3u);

    // 5. Commit CTL1 (MDSS +0x21000) video mode: flush BEFORE enabling INTF0 timing engine (dpu_encoder_phys_vid.c).
    hal_->wrMdss(kCtl1 + kCtlTop, 0xf0000000u);
    hal_->wrMdss(kCtl1 + kCtlWbActive, 0u);
    hal_->wrMdss(kCtl1 + kCtlDscActive, 0u);
    hal_->wrMdss(kCtl1 + kCtlIntfActive, 1u << kIntfDp);
    hal_->wrMdss(kCtl1 + kCtlCdmActive, 0u);
    hal_->wrMdss(kCtl1 + kCtlMerge3dActive, dualLm ? (1u << 1) : 0u);
    hal_->wrMdss(kCtl1 + kCtlIntfMaster, 1u << kIntfDp);
    hal_->wrMdss(kCtl1 + kCtlFetchActive, fetchPipeMask);
    hal_->wrMdss(kCtl1 + kCtlPipeActive, fetchPipeMask);
    hal_->wrMdss(kCtl1 + kCtlLayerActive, layerMask);
    if (dualLm) hal_->wrMdss(kCtl1 + kCtlMerge3dFlush, 1u << 1);
    hal_->wrMdss(kCtl1 + kCtlIntfFlush, 1u << kIntfDp);
    hal_->wrMdss(kCtl1 + kCtlPeriphFlush, 1u << kIntfDp);
    hal_->wrMdss(kCtl1 + kCtlFlush, flushMask);
    hal_->wrMdss(kIntf0 + kIntfTimingEn, 1u);
    hal_->wrMdss(kIntf0 + kIntfTimingAlignCtrl, kIntfTimingAlignVideo);

    dualLmActive_ = dualLm;
    dpuActive_ = true;
    return true;
  }

  void disableDpu13Scanout()
  {
    if (!dpuActive_ || !hal_) return;
    const ClockGates g = readClockGates();
    if (g.canAccessMdss()) {
      hal_->wrMdss(kIntf0 + kIntfTimingAlignCtrl, 0u);
      hal_->wrMdss(kIntf0 + kIntfTimingEn, 0u);
      hal_->wrMdss(kIntf0 + kIntfMux, kIntfMuxNone);
      hal_->wrMdss(kLm2 + kLmStage0 + kLmFgSrcSel, kLmSrcSelResetV12);
      if (dualLmActive_) {
        hal_->wrMdss(kLm3 + kLmStage0 + kLmFgSrcSel, kLmSrcSelResetV12);
        hal_->wrMdss(kMerge3d1 + kMerge3dMode, 0u);
        hal_->wrMdss(kMerge3d1 + kMerge3dMux, 0u);
      }
      hal_->wrMdss(kCtl1 + kCtlMerge3dActive, 0u);
      hal_->wrMdss(kCtl1 + kCtlIntfActive, 0u);
      hal_->wrMdss(kCtl1 + kCtlIntfMaster, 0u);
      hal_->wrMdss(kCtl1 + kCtlFetchActive, 0u);
      hal_->wrMdss(kCtl1 + kCtlPipeActive, 0u);
      hal_->wrMdss(kCtl1 + kCtlLayerActive, 0u);
      if (dualLmActive_) hal_->wrMdss(kCtl1 + kCtlMerge3dFlush, 1u << 1);
      hal_->wrMdss(kCtl1 + kCtlIntfFlush, 1u << kIntfDp);
      hal_->wrMdss(kCtl1 + kCtlPeriphFlush, 1u << kIntfDp);
      hal_->wrMdss(kCtl1 + kCtlFlush, (1u << 17) | (1u << 30) | (1u << 31) | (dualLmActive_ ? (1u << 23) : 0u));
    }
    dualLmActive_ = false;
    wideBusActive_ = false;
    dpuActive_ = false;
  }

  Hal *hal_ = nullptr;
  EngineLevel level_ = EngineLevel::Disabled;
  bool tpg_ = false;
  uint32_t maxWidth_ = 0;
  ScanoutConfig scanout_{};
  EngineStatus status_ = EngineStatus::Idle;
  SurveySnapshot survey_{};
  Fsa4480Snapshot fsa_{};
  PortState port_{};
  DpHotplug hotplug_{};
  DpReceiverCaps caps_{};
  EdidInfo edid_{};
  DpExternalModes modes_{};
  DpLink activeLink_{};
  DpExternalTiming activeMode_{};
  uint32_t activeModeIndex_ = 0;
  uint32_t generation_ = 0;
  uint32_t streamStartCount_ = 0;
  ActiveStreamSnapshot lastActive_{};
  TrainDiagSnapshot trainDiag_{};
  PhyDumpSnapshot phyDump_{};
  bool phyDumpCapturedThisPlug_ = false;
  uint8_t edidRaw_[kEdidMaxBlocks * kEdidBlockBytes] = {};
  uint32_t edidBytes_ = 0;
  uint32_t dpHwVersion_ = 0;
  uint32_t trainedPhyRateKhz_ = 0;
  unsigned trainedPhyLanes_ = 0;
  bool auxReady_ = false;
  bool qmpDpPowered_ = false;
  bool sinkD0Woken_ = false;
  bool inTrainRetry_ = false;
  bool linkPowered_ = false;
  bool fsaSwitchedToDp_ = false;
  bool enabledAuxClk_ = false;
  bool enabledLinkClks_ = false;
  bool enabledPixel0Clk_ = false;
  bool tpgActive_ = false;
  bool dpuActive_ = false;
  bool dualLmActive_ = false;
  bool wideBusActive_ = false;
  DpHotplugStatus lastHotplugStatus_ = DpHotplugStatus::Disconnected;
  EdidStatus lastEdidStatus_ = EdidStatus::Ok;
  uint8_t lastPhyStage_ = 0;
  uint8_t lastStreamStage_ = 0;
};

}  // namespace sm8750dp::baldur
