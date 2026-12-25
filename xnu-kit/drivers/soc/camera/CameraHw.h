// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8850 (kaanapali) camera registers; board values come from BaldurCameraBoard.h. Sources, by section:
//   CAMCC   Linux drivers/clk/qcom/camcc-kaanapali.c;  GCC  gcc-kaanapali.c
//   CAMSS   tb323fu-linux kernel/patches/0040: camss-csid-gen4.c, camss-vfe-gen4.c, camss.c (kaanapali), kaanapali.dtsi
//   CSIPHY  kernel/patches/0013 + 0040: phy-qcom-mipi-csi2-3ph-dphy.c (kaanapali: status words at +0x138)
//   CCI     drivers/i2c/busses/i2c-qcom-cci.c (v2);  TLMM  pinctrl-kaanapali.c;  PMIC GPIO  pinctrl-spmi-gpio.c
//   sensors kernel/patches/0045 with 0063 (rear colour order) and 0249 (rear gain limit)
#pragma once
#include <stdint.h>
#include "BaldurCameraBoard.h"
#include "SensorTables.h"
#include "Sm8750CameraABI.h"

namespace sm8750camera {

constexpr uint64_t kGcc = 0x00100000, kCamCc = 0x0956d000, kTlmm = 0x0f100000;
constexpr uint64_t cciBase(unsigned n) { return 0x0941b000ull + 0x1000ull * n; }
constexpr uint64_t csiphyBase(unsigned n) { return 0x09523000ull + 0x2000ull * n; }
constexpr uint64_t kSmmu = 0x15000000, kSmmuBytes = 0x200000;
constexpr uint16_t kCamStream = 0x1c00;                             // DT camss iommus = <&apps_smmu 0x1c00 0x0>
constexpr uint64_t kCmdDb = 0x81c60000, kCmdDbBytes = 0x20000;
constexpr uint64_t kXoHz = 19200000;

// ------------------------------------------------------------------------------------------------------------ clocks, power
// GCC: camera AHB and XO are "critical" in Linux (on from its probe); HF AXI carries the write masters (halt check skipped).
constexpr uint32_t kGccCameraAhb = 0x26004, kGccCameraXo = 0x2603c, kGccCameraHfAxi = 0x26014;
constexpr uint32_t kCbcrClkOff = 1u << 31, kCbcrEnable = 1u << 0, kCbcrHwCtl = 1u << 1;
constexpr unsigned kBranchPollUs = 500;
inline bool branchEnabled(uint32_t v) { return v & kCbcrEnable; }
inline bool branchRunning(uint32_t v) { return !(v & kCbcrClkOff); }

// GDSCR: 31 PWR_ON, 23:12 the waits, 11 RETAIN_FF, 2 SW_OVERRIDE, 1 HW_CONTROL, 0 SW_COLLAPSE; CFG at +4: 16 up, 15 down.
constexpr uint32_t kGdscTitanTop = 0x21334;
constexpr uint32_t kGdscPwrOn = 1u << 31, kGdscRetainFf = 1u << 11, kGdscSwOverride = 1u << 2, kGdscHwControl = 1u << 1,
                   kGdscCollapse = 1u << 0;
constexpr uint32_t kGdscWaitMask = 0xfffu << 12, kGdscWaitValues = 2u << 20 | 8u << 16 | 2u << 12;
constexpr uint32_t kGdscCfg = 4, kGdscCfgUpDone = 1u << 16, kGdscCfgDownDone = 1u << 15;
constexpr unsigned kGdscPollUs = 2000;

// CAMCC's own critical branches: DRV AHB, DRV XO, the GDSC clock, the sleep clock.
constexpr uint32_t kCcCritical[] = {0x21398, 0x21390, 0x21364, 0x21368};
constexpr unsigned kCcCriticalCount = sizeof kCcCritical / sizeof kCcCritical[0];
constexpr uint32_t kCcCamTopAhb = 0x2137c;
constexpr uint32_t cciRcg(unsigned n) { return 0x21250u + 0x1cu * n; }
constexpr uint32_t cciBranch(unsigned n) { return 0x21268u + 0x1cu * n; }
// CSIPHY 0's timer source is at 0x20000 with its branches at +0x18/+0x1c; 1..5 at 0x20024 + 0x20 (n - 1).
constexpr uint32_t csiTimerRcg(unsigned n) { return n ? 0x20024u + 0x20u * (n - 1) : 0x20000u; }
constexpr uint32_t csiTimerBranch(unsigned n) { return csiTimerRcg(n) + 0x18u; }
constexpr uint32_t csiphyBranch(unsigned n) { return csiTimerRcg(n) + 0x1cu; }

// RCGs: CMD (31 ROOT_OFF, 1 ROOT_EN, 0 UPDATE), CFG at +4 (4:0 2 x divider - 1, 10:8 source, 13:12 M/N mode).
// Sources: 0 XO, 1 PLL0 main, 2 PLL0 even, 3 PLL0 odd.
constexpr uint32_t kRcgRootOff = 1u << 31, kRcgRootEn = 1u << 1, kRcgUpdate = 1u << 0, kRcgCfg = 4;
constexpr uint32_t kRcgCfgMask = 0x1fu | 7u << 8 | 3u << 12, kRcgCfgXo = 0;
constexpr unsigned kRcgUpdatePolls = 500;

// PLL0 (Taycan EKO_T): 19.2 MHz x 62.5 = 1200 MHz, even 600, odd 400.
constexpr uint32_t kPllOpmode = 4, kPllL = 0x10, kPllAlpha = 0x14, kPllUserCtl = 0x18, kPllUserCtlU = 0x1c, kPllConfigCtl = 0x20,
                   kPllConfigCtlU = 0x24, kPllConfigCtlU1 = 0x28;
constexpr uint32_t kPllLockDet = 1u << 31, kPllResetN = 1u << 2, kPllOutctrl = 1u << 0, kPllOutputs = 7;
struct PllWord {
  uint32_t off, value;
};
constexpr PllWord kPll0Config[] = {
  {kPllL, 0x3eu | 0x48u << 16},   {kPllAlpha, 0x8000},           {kPllConfigCtl, 0x25c400e7}, {kPllConfigCtlU, 0x0a8062e0},
  {kPllConfigCtlU1, 0xf51dea20},  {kPllUserCtl, 0x00008408},     {kPllUserCtlU, 0x00000002},
};
constexpr unsigned kPllLockUs = 1500;

// The receive path's sources. The rates are camcc-kaanapali.c's table entries: the PHY driver asks for a
// quarter of the link rate, so 400 MHz covers both sensors, and the CAMNOC at 200 MHz x 32 bytes carries a rear stream 13 times.
constexpr uint32_t kRcgCfg400 = 5u | 1u << 8, kRcgCfgTimer400 = 1u | 3u << 8, kRcgCfg200 = 5u | 2u << 8;
constexpr uint32_t kTimerHz = 400000000;
struct Rcg {
  const char *name;
  uint32_t off, cfg;   // off 0: the sensor's CSIPHY timer
};
constexpr Rcg kRcgs[] = {
  {"cphy-rx", 0x21064, kRcgCfg400},  {"csi-timer", 0, kRcgCfgTimer400},  {"ife-lite", 0x21144, kRcgCfg400},
  {"ife-lite-csid", 0x21170, kRcgCfg400}, {"camnoc-rt-axi", 0x212cc, kRcgCfg200},
};
constexpr unsigned kRcgCount = sizeof kRcgs / sizeof kRcgs[0];
struct Branch {
  const char *name;
  uint32_t off;
  bool halt;           // CLK_OFF is waited on
};
constexpr unsigned kBranchPhy = 2, kBranchTimer = 3;   // chosen by the sensor's CSIPHY
constexpr Branch kBranches[] = {
  {"top-fast-ahb", 0x2136c, true},   {"core-ahb", 0x21348, false},       {"csiphy", 0, true},
  {"csi-timer", 0, true},            {"camnoc-rt-axi", 0x212e4, true},   {"camnoc-nrt-axi", 0x212f8, true},
  {"camnoc-rt-ife-lite", 0x2116c, true}, {"ife-lite-ahb", 0x2119c, true}, {"ife-lite", 0x2115c, true},
  {"ife-lite-csid", 0x21188, true},  {"ife-lite-cphy-rx", 0x21198, true}, {"qdss-debug-xo", 0x21330, true},
};
constexpr unsigned kBranchCount = sizeof kBranches / sizeof kBranches[0];

// The shared multimedia votes (Sm8750MmVotes.h): CAMCC's domains MXC and MMCX at low_svs, with the lit panel's MMCX floor.
constexpr uint32_t kCamMxcNeed = 0x40, kCamMmcxNeed = 0x40, kCamMmcxFloor = 0x140;

// ------------------------------------------------------------------------------------------------------------ pads, rails
// TLMM CFG: 1:0 pull (3 up), 5:2 function, 8:6 drive (v + 1) x 2 mA, 13 the strong I2C pull-up (Linux bias-pull-up = <2200>).
constexpr uint64_t tlmmCfg(unsigned gpio) { return kTlmm + uint64_t(gpio) * 0x1000; }
constexpr uint32_t kTlmmPadMask = 3u | 0xfu << 2 | 7u << 6 | 1u << 9 | 1u << 13, kTlmmCciPad = 3u | 1u << 2 | 1u << 13;
// PMIC GPIO (LV/MV): MODE +0x40 (1 = digital output), VIN +0x41, OUT_SOURCE +0x44 (3:0 function, 7 output level), EN +0x46.
constexpr uint8_t kPadType = 0x10, kPadMode = 0x40, kPadVin = 0x41, kPadSource = 0x44, kPadEnable = 0x46;
constexpr uint8_t kPadOutput = 1, kPadLevel = 0x80, kPadSourceMask = 0x8f, kPadFunc2 = 3, kPadOn = 0x80;
constexpr uint8_t kPadRegs[] = {kPadMode, kPadVin, kPadSource, kPadEnable};
constexpr unsigned kPadRegCount = sizeof kPadRegs;
// RPMh VRM resources: voltage +0 (mV), enable +4, mode +8 (7: an LDO's high-power mode).
constexpr uint32_t kVrmVoltage = 0, kVrmEnable = 4, kVrmMode = 8, kVrmModeHpm = 7;

// ------------------------------------------------------------------------------------------------------------------ CCI
constexpr uint32_t kCciHwVersion = 0x000, kCciResetCmd = 0x004, kCciQueueStart = 0x008, kCciHaltReq = 0x034;
constexpr uint32_t kCciResetAll = 0x0f73f3f7;
constexpr uint32_t cciResetMaster(unsigned m) { return m ? 0x0003f001u : 0x000003f1u; }
constexpr uint32_t cciSclCtl(unsigned m) { return 0x100u + 0x100u * m; }
constexpr uint32_t cciSdaCtl0(unsigned m) { return 0x104u + 0x100u * m; }
constexpr uint32_t cciSdaCtl1(unsigned m) { return 0x108u + 0x100u * m; }
constexpr uint32_t cciSdaCtl2(unsigned m) { return 0x10cu + 0x100u * m; }
constexpr uint32_t cciMiscCtl(unsigned m) { return 0x110u + 0x100u * m; }
constexpr uint32_t cciReadData(unsigned m) { return 0x118u + 0x100u * m; }
constexpr uint32_t cciReadLevel(unsigned m) { return 0x11cu + 0x100u * m; }
constexpr uint32_t cciExecCount(unsigned m, unsigned q) { return 0x300u + 0x200u * m + 0x100u * q; }
constexpr uint32_t cciCurCount(unsigned m, unsigned q) { return 0x304u + 0x200u * m + 0x100u * q; }
constexpr uint32_t cciLoad(unsigned m, unsigned q) { return 0x310u + 0x200u * m + 0x100u * q; }
constexpr uint32_t kCciIrqGlobalClear = 0xc00, kCciIrqMask = 0xc04, kCciIrqClear = 0xc08, kCciIrqStatus = 0xc0c;
constexpr uint32_t cciRdDone(unsigned m) { return 1u << (12 * m); }
constexpr uint32_t cciQReport(unsigned m, unsigned q) { return 1u << (12 * m + 4 + 4 * q); }
constexpr uint32_t cciHaltAck(unsigned m) { return 1u << (25 + m); }
constexpr uint32_t cciNack(unsigned m, unsigned q) { return 1u << (27 + 2 * m + q); }
constexpr uint32_t cciErrors(unsigned m) { return m ? 0x60ee6000u : 0x18000ee6u; }
constexpr uint32_t kCciRstDone = 1u << 24;
constexpr uint32_t kCciSetParam = 1, kCciReport = 8, kCciWrite = 9, kCciRead = 10, kCciReportIrq = 1u << 8;
constexpr unsigned kCciMaxWrite = 11, kCciMaxRead = 12, kCciTimeoutMs = 100;
struct CciTiming {
  uint16_t thigh, tlow, tsuSto, tsuSta, thdDat, thdSta, tbuf;
  uint8_t stretch;
  uint16_t trdhld, tsp;
};
constexpr CciTiming kCciXo400k = {20, 28, 21, 21, 13, 18, 32, 0, 6, 3};     // i2c-qcom-cci.c's 400 kHz set for a 19.2 MHz clock

// ------------------------------------------------------------------------------------------------------------------ sensors
enum class Sensor : uint8_t { rear, front };
struct SensorFacts {
  const char *name, *part;
  uint16_t idReg, id, idSwapped;     // the rear answers its ID byte-swapped before its initialisation
  uint8_t valueBytes;                // its tables' value width
  bool resetBeforeMclk;
  uint32_t settleUs[2];              // after the first and the second of reset release and MCLK
  uint32_t width, height, vts;
  uint32_t eMin, eMargin, eDefault;  // exposure in lines, register 0x0202
  uint32_t gMin, gMax, gUnit;        // analogue gain codes, register 0x0204; gUnit is 1x
  uint32_t bayer;
};
constexpr SensorFacts kSensors[2] = {
  {"rear", "S5KJNS", 0x0000, 0x38ee, 0xee38, 2, true, {8000, 10000}, 4080, 3072, 3184, 4, 12, 256, 32, 2048, 32, kSm8750CameraGRBG},
  {"front", "GC08A8", 0x03f0, 0x08a8, 0x08a8, 1, false, {2000, 2000}, 3264, 2448, 2548, 4, 16, 1000, 1024, 16384, 1024, kSm8750CameraRGGB},
};
constexpr uint16_t kRegStream = 0x0100, kRegExposure = 0x0202, kRegGain = 0x0204;
constexpr uint32_t kRawBlack = 64, kRawSaturated = 1000;   // both sensors clamp to 64 (libcamera tuning files' covered-lens reading)

// ------------------------------------------------------------------------------------------------------------------ CSIPHY
constexpr uint32_t kCsiphyBytes = 0x2000, kCsiphyCommon = 0x1000, kCsiphyStatus = 0x138;
constexpr uint32_t kCsiphyLanes = 0xd5;     // CTRL5: the clock lane and data lanes 0-3
constexpr uint32_t kCsiphyPwrdnB = 1u << 0, kCsiphyShowRevId = 1u << 1, kCsiphyCtrl7 = 2;
constexpr unsigned kCsiphyResetUs = 8000;
constexpr uint8_t csiphySettle(uint64_t linkHz, uint64_t timerHz)
{
  const uint32_t ui = uint32_t(1000000000000ull / linkHz) / 2, settle = 85000 + 6 * ui, period = uint32_t(1000000000000ull / timerHz);
  return uint8_t(settle / period - 6);
}

// ------------------------------------------------------------------------------------------------- CSID-lite 0 (generation 4)
constexpr uint64_t kCsidLite0 = 0x092d3000, kCsidLiteBytes = 0x3880;
constexpr uint32_t kCsidRstCfg = 0x108, kCsidRstCmd = 0x10c, kCsidIrqCmd = 0x110, kCsidRupCmd = 0x114, kCsidAupCmd = 0x118,
                   kCsidRupAupSet = 0x11c;
constexpr uint32_t kCsidTopStatus = 0x180, kCsidTopMask = 0x184, kCsidTopClear = 0x188;
constexpr uint32_t kCsidBufStatus = 0x1a0, kCsidBufMask = 0x1a4, kCsidBufClear = 0x1a8;
constexpr uint32_t kCsidRxStatus = 0x1b0, kCsidRxMask = 0x1b4, kCsidRxClear = 0x1b8;
constexpr uint32_t kCsidRdiStatus = 0x224, kCsidRdiMask = 0x228, kCsidRdiClear = 0x22c;
constexpr uint32_t kCsidRxCfg0 = 0x880, kCsidRxCfg1 = 0x884;
constexpr uint32_t kCsidRdiCfg0 = 0x3080, kCsidRdiCtrl = 0x3088, kCsidRdiCfg1 = 0x3094;
constexpr uint32_t kCsidRstDone = 1u << 0, kCsidTopBufDone = 1u << 3, kCsidBufRdi0 = 1u << 16, kCsidRdi0 = 1u << 8;
constexpr uint32_t kCsidRstValue = 1u << 4 | 1u << 0, kCsidRstCmdValue = 1u << 0 | 1u << 2;
// RUP_DONE is the driver's; INPUT_SOF is where CSID 680's word has it, which the frame count uses only once it has been seen.
constexpr uint32_t kRdiRupDone = 1u << 23, kRdiInputSof = 1u << 12;
constexpr unsigned kCsidResetMs = 500;
constexpr uint32_t kRdiCfg0 = 1u << 5 | 1u << 6 | 1u << 8 | 0xfu << 12 | 0x2bu << 16;   // payload only, RAW10, VC 0
constexpr uint32_t kRdiCfg0Enable = 1u << 31, kRdiCfg1Mipi = 1u << 15;
constexpr uint32_t csidRxCfg0(unsigned phy) { return 3u | 0x3210u << 4 | (phy + 1) << 20; }   // four lanes in order

// --------------------------------------------------------------------------------------------------- TFE-lite 0 (generation 4)
constexpr uint64_t kTfeLite0 = 0x092dc000;
constexpr uint32_t kTfeCgcOverride = 0x808, kTfeTestBus = 0x928, kWm0 = 0xd00;   // RDI0 is the lite TFE's write master 0
constexpr uint32_t kWmCfg = 0x0, kWmImageAddr = 0x4, kWmFrameIncr = 0x8, kWmImageCfg0 = 0xc, kWmImageCfg2 = 0x14, kWmPacker = 0x18,
                   kWmSubPeriod = 0x30, kWmSubPattern = 0x34, kWmPrefetch = 0x60, kWmPrefetchMax = 0x64;
constexpr uint32_t kWmEnable = 1u << 0, kWmFrameMode = 1u << 16, kWmCgcAll = 0x7ffffff;
constexpr uint64_t kWmAddressLimit = 1ull << 40;   // address >> 8 in 32 bits
constexpr uint32_t raw10Stride(uint32_t width) { return (width / 4 * 5 + 15) & ~15u; }

static_assert(csiTimerRcg(2) == 0x20044 && csiphyBranch(2) == 0x20060 && csiTimerRcg(3) == 0x20064 && csiTimerBranch(3) == 0x2007c);
static_assert(csiphyBranch(0) == 0x2001c && cciRcg(2) == 0x21288 && cciBranch(2) == 0x212a0);
static_assert(csiphySettle(672000000, kTimerHz) == 29 && csiphySettle(336000000, kTimerHz) == 31);
}  // namespace sm8750camera
