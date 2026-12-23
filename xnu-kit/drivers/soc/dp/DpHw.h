// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro, 751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb
// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8750 DisplayPort register model.
#pragma once
#include <stdint.h>

namespace sm8750dp {

// ---------------------------------------------------------------------------------------------------- the DP controller (DT)
// reg = ahb af54000 (0x104), aux af54200 (0xc0), link af55000 (0x770), p0 af56000 (0x9c), p1 af57000 (0x9c, MST: unused).
// interrupts-extended = MDSS hwirq 12; power-domains = MMCX; a child of the MDSS node (its runtime parent: the MDSS GDSC).
// clocks (DISPCC ids): core_iface 6 (MDSS AHB), core_aux 16 (DPTX0 AUX), ctrl_link 19 (DPTX0 LINK), ctrl_link_iface 22 (LINK_INTF),
// stream_pixel 23 (PIXEL0), stream_1_pixel 25 (PIXEL1). The register blocks' clock rule is msm's (dp_ctrl.c): the core clocks
// (core_iface + core_aux) before any ahb/aux access, the link clocks (ctrl_link + ctrl_link_iface) before the link block, the stream
// pixel clock before p0; msm_dp_snapshot reads none of them while DP is off "to avoid crash due to unclocked access" (dp_display.c).
constexpr uint64_t kDpAhb = 0x0af54000, kDpAux = 0x0af54200, kDpLink = 0x0af55000, kDpP0 = 0x0af56000, kDpP1 = 0x0af57000;
constexpr uint32_t kDpAhbBytes = 0x104, kDpAuxBytes = 0xc0, kDpLinkBytes = 0x770, kDpP0Bytes = 0x9c;
constexpr uint64_t kDpFirst = kDpAhb, kDpEnd = kDpP1 + 0x9c;   // the controller's whole window (host tests: never loaded unclocked)

// ahb (msm dp_reg.h): HW_VERSION is read once after a controller reset (msm_dp_ctrl_reset); MAJOR 31:28, MINOR 27:16, STEP 15:0
// (DP_HW_VERSION_1_2 = 0x10020000). SW_RESET bit 0; PHY_CTRL bit 0 PLL reset, bit 2 PHY reset; INTR_STATUS bit 0 HPD, bit 24 PLL
// unlocked; INTR_STATUS2 bit 0 ready for video. None of these is read-to-clear (msm acknowledges by writing the ack bits).
constexpr uint32_t kAhbHwVersion = 0x00, kAhbSwReset = 0x10, kAhbPhyCtrl = 0x14, kAhbClkCtrl = 0x18, kAhbClkActive = 0x1c,
                   kAhbIntrStatus = 0x20, kAhbIntrStatus2 = 0x24, kAhbIntrStatus3 = 0x28, kAhbIntrStatus4 = 0x2c, kAhbIntrMask4 = 0x30;
// aux (msm dp_reg.h, offsets from the aux block): HPD_CTRL bit 0 HPD enable; HPD_INT_STATUS 31:29 the HPD state (0 disconnected,
// 1 pending, 2 connected); HPD_INT_MASK; REFTIMER bit 16 enable; AUX_CTRL bit 0 enable; AUX_TRANS_CTRL; AUX_STATUS. AUX_DATA (0x34)
// is the transaction FIFO and HPD_INT_ACK (0x08) an acknowledge register: never read (a FIFO read has an effect).
constexpr uint32_t kAuxHpdCtrl = 0x00, kAuxHpdIntStatus = 0x04, kAuxHpdIntMask = 0x0c, kAuxHpdRefTimer = 0x18, kAuxHpdEventTime0 = 0x1c,
                   kAuxHpdEventTime1 = 0x20, kAuxCtrl = 0x30, kAuxTransCtrl = 0x38, kAuxTimeoutCount = 0x3c, kAuxLimits = 0x40,
                   kAuxStatus = 0x44;
constexpr uint32_t kAuxDataNeverRead = 0x34, kAuxHpdAckNeverRead = 0x08;
// link (msm dp_reg.h): MAINLINK_CTRL bit 0 enable, bit 1 reset; STATE_CTRL TPS1..4 bits 0..3, bit 7 SEND_VIDEO, bit 8 PUSH_IDLE;
// CONFIGURATION_CTRL lanes - 1 in 5:4, bpc code in 10:8; lane map 0x38 (2 bits a lane); MAINLINK_READY bit 0 ready for video.
constexpr uint32_t kLinkMainlinkCtrl = 0x00, kLinkStateCtrl = 0x04, kLinkConfigCtrl = 0x08, kLinkTotalHorVer = 0x1c,
                   kLinkActiveHorVer = 0x28, kLinkMisc = 0x2c, kLinkLaneMap = 0x38, kLinkMainlinkReady = 0x40, kLinkLevels = 0x44,
                   kLinkTu = 0x4c;
// p0 (msm dp_reg.h, MMSS_DP_*): TIMING_ENGINE_EN bit 0, INTF_CONFIG, HSYNC_CTL, VSYNC_PERIOD_F0, DISPLAY_HCTL, TPG_MAIN_CONTROL.
constexpr uint32_t kP0BistEnable = 0x00, kP0TimingEngineEn = 0x10, kP0IntfConfig = 0x14, kP0HsyncCtl = 0x18, kP0VsyncPeriodF0 = 0x1c,
                   kP0DisplayHctl = 0x4c, kP0TpgMain = 0x60;

// ---------------------------------------------------------------------------------------------------- DISPCC's DP clocks (cc)
// Branch CBCRs (bit 31 CLK_OFF, bit 0 enable): DPTX0 LINK 0x804c, USB_ROUTER_LINK_INTF 0x8050, LINK_INTF 0x8054, CRYPTO 0x8058,
// PIXEL0 0x805c, PIXEL1 0x8060, AUX 0x8064. RCGs (clk-rcg2.c: CMD +0 bit 31 ROOT_OFF, bit 1 ROOT_EN; CFG +4 source 10:8, mode 13:12,
// half-integer divider 4:0; M +8, N +0xc, D +0x10): AUX 0x8234 (TCXO), LINK 0x81e8 (parent: the QMP link clock), PIXEL0 0x8204 and
// PIXEL1 0x821c (MND, parent: the QMP vco_div clock); the link divider 0x8200 (LINK_INTF's source).
constexpr uint32_t kCcDpLink = 0x804c, kCcDpRouterLinkIntf = 0x8050, kCcDpLinkIntf = 0x8054, kCcDpCrypto = 0x8058,
                   kCcDpPixel0 = 0x805c, kCcDpPixel1 = 0x8060, kCcDpAux = 0x8064;
constexpr uint32_t kCcDpAuxRcg = 0x8234, kCcDpLinkRcg = 0x81e8, kCcDpPixel0Rcg = 0x8204, kCcDpPixel1Rcg = 0x821c, kCcDpLinkDiv = 0x8200;
constexpr uint32_t kRcgCmd = 0x0, kRcgCfg = 0x4, kRcgM = 0x8, kRcgN = 0xc, kRcgD = 0x10;
constexpr uint32_t kRcgRootOff = 1u << 31;

// ------------------------------------------------------------------------------------------ the QMP PHY's DP half (qmp, DT)
// phy@88e8000 (UsbHostHw.h kQmp), sm8750_usb3dpphy_cfg with qmp_combo_offsets_v8: DP serdes +0x3000, DP TX A +0x3400, TX B +0x3800,
// DP_PHY +0x3c00. DP_PHY (phy-qcom-qmp-dp-phy.h): REVISION_ID0..3 +0x00..+0x0c, CFG +0x10, CFG_1 +0x14, PD_CTL +0x18, MODE +0x1c,
// AUX_CFG0..9 +0x20..+0x44; the v6 words sm8750's layout names (qmp_v8_usb3phy_regs_layout: QSERDES_V6_DP_PHY_*): VCO_DIV +0x70,
// AUX_INTERRUPT_STATUS +0xe0, STATUS +0xe4. The DP serdes' status words (QSERDES_V8_COM_*): CMN_STATUS +0x2c8, C_READY_STATUS +0x2f0.
// Register access needs the PHY's power domain and its aux and com_aux clocks.
constexpr uint32_t kQmpDpSerdes = 0x3000, kQmpDpTxA = 0x3400, kQmpDpTxB = 0x3800, kQmpDpPhy = 0x3c00;
constexpr uint32_t kDpPhyRevision0 = 0x00, kDpPhyCfg = 0x10, kDpPhyCfg1 = 0x14, kDpPhyPdCtl = 0x18, kDpPhyMode = 0x1c,
                   kDpPhyAuxCfg0 = 0x20, kDpPhyVcoDiv = 0x70, kDpPhyAuxIntStatus = 0xe0, kDpPhyStatus = 0xe4;
constexpr unsigned kDpPhyAuxCfgCount = 10;
constexpr uint32_t kSerdesCmnStatus = 0x2c8, kSerdesCReadyStatus = 0x2f0;
// PD_CTL bits (phy-qcom-qmp-dp-phy.h; set = that part powered): PWRDN 0, PSR_PWRDN 1, AUX_PWRDN 2, LANE_0_1 3, LANE_2_3 4, PLL 5,
// DP_CLAMP_EN 6. msm writes PSR_PWRDN alone at power-off (0x02) and PWRDN|PSR|AUX|PLL|CLAMP after the AUX init.
constexpr uint32_t kPdPwrdn = 1u << 0, kPdPsr = 1u << 1, kPdAux = 1u << 2, kPdLane01 = 1u << 3, kPdLane23 = 1u << 4, kPdPll = 1u << 5,
                   kPdClamp = 1u << 6;
constexpr uint32_t kPdPoweredOff = kPdPsr;
// The bring-up polls (qmp_v456_configure_dp_phy): C_READY_STATUS bit 0, CMN_STATUS bit 0 then bit 1, DP_PHY STATUS bit 0 (and bit 1
// once the lanes are configured, qmp_v4_configure_dp_phy).
constexpr uint32_t kCReady = 1u << 0, kCmnFreqDone = 1u << 0, kCmnPllLocked = 1u << 1, kPhyTsyncDone = 1u << 0, kPhyReady = 1u << 1;
// DP_COM (UsbHostHw.h offsets): RESET_OVRD_CTRL bits (qmp): DP PHY reset 0, its mux 1, USB3 PHY reset 2, its mux 3.
constexpr uint32_t kOvrdDpReset = 1u << 0, kOvrdDpResetMux = 1u << 1, kOvrdUsbReset = 1u << 2, kOvrdUsbResetMux = 1u << 3;

// --------------------------------------------------------------------------- the DPU's DP interfaces (msm catalog, dpu_kms.c)
// INTF0 (+0x34000) is DP controller 0's stream interface, INTF3 (+0x37000) its MST pair; TOP0 interrupt bits 24/25 (INTF0 underrun /
// vsync), 30/31 (INTF3). PINGPONG blocks have no registers on DPU 12 (catalog len 0): not read. msm's own snapshot
// (dpu_kms_mdp_snapshot) reads every CTL, DSPP, INTF and LM with only the MDSS clocks on: the INTF0/INTF3 words are read under
// Sm8750Dpu's MDSS gate. TOP DP_PHY_INTF_SEL +0x460: which INTF feeds which DP PHY (dpu_hw_dp_phy_intf_sel).
constexpr unsigned kIntfDp = 0, kIntfDpMst = 3;

// ------------------------------------------------------------------------------------------ the port notification (glink)
// PMIC GLINK owner 0x800c, opcode word: bits 7:0 0x16 (USBC_NOTIFY_IND), bits 31:16 the SVID. struct usbc_notify: the 12-byte header,
// then port_idx @12, orientation @13 (0 normal, 1 reverse, else none), mux_ctrl @14 (0 no connection, 1 USB3 only, 2 DP 4 lanes, 3 USB3
// + DP, 4 tunnelling), res @15, vid @16 (le16), svid @18 (le16), the extended data @20 (DP: 5:0 pin assignment 0 HPD_OUT, 1 A .. 6 F,
// bit 6 HPD state, bit 7 IRQ_HPD; tunnelling: 2:0 USB speed, 5:3 cable type, 6 rounded, 7 power limited), reserved @28: 32 bytes,
// and Linux takes only exactly 32. Three ports (PMIC_GLINK_MAX_PORTS); the tablet's one connector is port 0. Linux's worker: orientation to the switch; SVID DP with mux "no connection" = the safe state (an HPD-low report),
// else the pin assignment (mode = pin - 1, at most F) to the mux and the HPD state to the DRM bridge; other SVIDs by mux: tunnelling
// TBT/USB4, USB3 only, none = safe; then the acknowledgement.
constexpr uint32_t kPanOwner = 0x800c, kPanNotify = 0x16, kNotifyBytes = 32, kPorts = 3;
constexpr uint16_t kSvidDp = 0xff01;
enum Mux : uint8_t { kMuxNone = 0, kMuxUsb3 = 1, kMuxDp4 = 2, kMuxUsb3Dp = 3, kMuxTunnel = 4 };

// Board DP endpoint permits RBR, HBR, HBR2 and HBR3 (sm8750-baldur.dts).
// 8b/10b: a lane carries rate x 8 / 10 of payload.
constexpr uint32_t kRateRbr = 1620, kRateHbr = 2700, kRateHbr2 = 5400, kRateMaxMbps = 8100;

// ------------------------------------------------------------------------------- SM8850 (kaanapali / baldur) hardware facts
// Verified against boards/baldur/live-fdt.dtb, tb323fu-linux DTS/patches, and Kaanapali clock/DPU/PHY catalogs.
namespace baldur {

// DP0 controller (live-fdt.dtb /soc/qcom,dp_display@9ad2000; MDSS hwirq 12, GIC SPI 83).
// CRITICAL: Never read or write ANY register in [kDpFirst, kDpEnd) unless MDSS GDSC + MDSS_AHB + the block's
// required DPTX0 clock (AUX for ahb/aux, LINK+LINK_INTF for link, PIXEL0 for p0) are confirmed active, or SM8850 TZ
// triggers a fatal system reset (900E dump mode).
constexpr uint64_t kDpAhb = 0x09ad2000ULL, kDpAux = 0x09ad2200ULL, kDpLink = 0x09ad3000ULL,
                   kDpP0 = 0x09ad4000ULL, kDpP1 = 0x09ad5000ULL, kDpHdcp = 0x09b41000ULL;
constexpr uint32_t kDpAhbBytes = 0x10c, kDpAuxBytes = 0xc8, kDpLinkBytes = 0xb78, kDpP0Bytes = 0xa0, kDpP1Bytes = 0xa0;
constexpr uint64_t kDpFirst = kDpAhb, kDpEnd = kDpP1 + kDpP1Bytes;
constexpr uint32_t kDpMaxPclkKhz = 675000, kDpPhyVersion = 0x800;
constexpr unsigned kDpMdssHwIrq = 12;

// Additional DP AHB / AUX / Link / P0 register offsets and bitfields (msm dp_reg.h spec).
constexpr uint32_t kAhbSwResetBit = 1u << 0;
constexpr uint32_t kAhbPhyResetPll = 1u << 0, kAhbPhyReset = 1u << 2;
constexpr uint32_t kIntrAuxXferDone = 1u << 3, kIntrWrongAddr = 1u << 6, kIntrTimeout = 1u << 9,
                   kIntrNackDefer = 1u << 12, kIntrWrongDataCnt = 1u << 15, kIntrI2cNack = 1u << 18,
                   kIntrI2cDefer = 1u << 21, kIntrPllUnlocked = 1u << 24, kIntrAuxError = 1u << 27;
constexpr uint32_t kIntrStatus1Events = kIntrAuxXferDone | kIntrWrongAddr | kIntrTimeout | kIntrNackDefer |
                                        kIntrWrongDataCnt | kIntrI2cNack | kIntrI2cDefer | kIntrAuxError;
constexpr uint32_t kIntrStatus1AckShift = 1, kIntrStatus1MaskShift = 2;
constexpr uint32_t kIntr2ReadyForVideo = 1u << 0, kIntr2IdlePatternSent = 1u << 3,
                   kIntr2FrameEnd = 1u << 6, kIntr2CrcUpdated = 1u << 9;

constexpr uint32_t kAuxCtrlEnable = 1u << 0, kAuxCtrlReset = 1u << 1;
constexpr uint32_t kAuxDataReg = 0x34;
constexpr uint32_t kAuxDataRead = 1u << 0, kAuxDataWrite = 0u, kAuxDataShift = 8, kAuxDataIndexShift = 16,
                   kAuxDataMask = 0x0000ff00u, kAuxDataIndexWrite = 1u << 31;
constexpr uint32_t kAuxTransI2c = 1u << 8, kAuxTransGo = 1u << 9, kAuxTransNoSendAddr = 1u << 10,
                   kAuxTransNoSendStop = 1u << 11;
constexpr uint32_t kAuxPhyIntClear = 0x4c, kAuxPhyIntStatus = 0xbc;

constexpr uint32_t kLinkMvid = 0x10, kLinkNvid = 0x18, kLinkStartHorVer = 0x20, kLinkHsyncVsyncWidthPol = 0x24,
                   kLinkValidBoundary = 0x30, kLinkValidBoundary2 = 0x34;
constexpr uint32_t kMainlinkEnable = 1u << 0, kMainlinkReset = 1u << 1, kMainlinkFlushSdePeriph = 3u << 23,
                   kMainlinkFbBoundarySel = 1u << 25;
constexpr uint32_t kStateTps1 = 1u << 0, kStateTps2 = 1u << 1, kStateTps3 = 1u << 2, kStateTps4 = 1u << 3,
                   kStateSendVideo = 1u << 7, kStatePushIdle = 1u << 8;
constexpr uint32_t kMainlinkReadyForVideo = 1u << 0, kMainlinkReadyTrainShift = 3;
constexpr uint32_t kCfgSyncAsync = 1u << 0, kCfgStaticDynCn = 1u << 1, kCfgProgressive = 1u << 2,
                   kCfgLanesShift = 4, kCfgEnhancedFraming = 1u << 6, kCfgBpcShift = 8, kCfgAssr = 1u << 10,
                   kCfgLsclkDivShift = 13;
constexpr uint32_t kMisc0SyncClk = 1u << 0, kMisc0BpcShift = 5;

constexpr uint32_t kP0VsyncPeriodF1 = 0x20, kP0VsyncWidthF0 = 0x24, kP0VsyncWidthF1 = 0x28,
                   kP0DisplayVStartF0 = 0x2c, kP0DisplayVStartF1 = 0x30, kP0DisplayVEndF0 = 0x34,
                   kP0DisplayVEndF1 = 0x38, kP0ActiveVStartF0 = 0x3c, kP0ActiveVStartF1 = 0x40,
                   kP0ActiveVEndF0 = 0x44, kP0ActiveVEndF1 = 0x48, kP0ActiveHctl = 0x50,
                   kP0PolarityCtl = 0x58, kP0TpgVideoConfig = 0x64, kP0DscDto = 0x7c,
                   kP0AsyncFifoConfig = 0x88;
constexpr uint32_t kP0IntfWideBus = 1u << 4, kP0TimingEngineDpuEn = 1u << 8,
                   kP0TpgCheckerboard = 0x100u,
                   kP0TpgVideoRgb8 = 0x05u; // BPP_8BIT (1) | RGB (4)

// DISPCC (live-fdt.dtb clock-controller@9ba2000, len 0x20000).
// All DPTX0 CBCRs are +0x10 and RCGs are +0x14 relative to SM8750.
constexpr uint64_t kDispCc = 0x09ba2000ULL;
constexpr uint32_t kDispCcBytes = 0x20000;
constexpr uint32_t kCcPll0Mode = 0x0000, kCcPll0Opmode = 0x0004, kCcPll0LVal = 0x0010,
                   kCcPll0AlphaVal = 0x0014, kCcPll0UserCtl = 0x0018;
constexpr uint32_t kCcMdssGdsc = 0x9000, kCcInt2Gdsc = 0xb000, kCcNonGdscAhb = 0xc004;
constexpr uint32_t kCcMdp = 0x8010, kCcMdpRcg = 0x8164, kCcAhbSwi = 0x80c0, kCcAhb = 0x80c4;
constexpr uint32_t kCcDpLink = 0x805c, kCcDpRouterLinkIntf = 0x8060, kCcDpLinkIntf = 0x8064,
                   kCcDpCrypto = 0x8068, kCcDpPixel0 = 0x806c, kCcDpPixel1 = 0x8070, kCcDpAux = 0x8074;
constexpr uint32_t kCcDpLinkRcg = 0x81fc, kCcDpLinkDiv = 0x8214, kCcDpPixel0Rcg = 0x8218,
                   kCcDpPixel1Rcg = 0x8230, kCcDpAuxRcg = 0x8248;
constexpr uint32_t kGdscPwrOn = 1u << 31, kCbcrClkEn = 1u << 0, kCbcrClkOff = 1u << 31;
constexpr uint32_t kRcgCmdUpdate = 1u << 0, kRcgCmdRootEn = 1u << 1;
constexpr uint32_t kRcgCfgSrcShift = 8, kRcgCfgModeDualEdge = 2u << 12;
// DISPCC RCG parent indices (dispcc-kaanapali):
//   AUX (map 0): 0 = BI_TCXO (19.2 MHz)
//   LINK (map 8): 0 = BI_TCXO, 1 = DP0_PHY_PLL_LINK_CLK
//   PIXEL0/1 (map 5): 0 = BI_TCXO, 1 = DP0_PHY_PLL_LINK_CLK, 2 = DP0_PHY_PLL_VCO_DIV_CLK
constexpr uint32_t kRcgSrcTcxo = 0, kRcgSrcDp0Link = 1, kRcgSrcDp0VcoDiv = 2;

// GCC & TCSR (live-fdt.dtb gcc@100000, tcsr@1fc0000).
// USB3 PHY CBCRs are +0x04 vs SM8750.
constexpr uint64_t kGcc = 0x00100000ULL, kTcsr = 0x01fc0000ULL;
constexpr uint32_t kGccBytes = 0x60000, kTcsrBytes = 0x20000;
constexpr uint32_t kGccDispAhb = 0x27004, kGccDispSfAxi = 0x27008, kGccDispHfAxi = 0x2701c;
constexpr uint32_t kGccUsb30Gdsc = 0x39004, kGccUsb3PhyGdsc = 0x50018;
constexpr uint32_t kGccUsb3PhyAux = 0x39068, kGccUsb3PhyComAux = 0x3906c,
                   kGccUsb3PhyPipe = 0x39070, kGccUsb3PhyAuxRcg = 0x39078;
constexpr uint32_t kGccUsb3PhyBcr = 0x50000, kGccUsb3PhyPhyBcr = 0x50004, kGccUsb3DpPhyBcr = 0x50008;
constexpr uint32_t kTcsrUsb3ClkrefEn = 0x1504c, kTcsrUsb2ClkrefEn = 0x1505c; // abs 0x01fd504c / 0x01fd505c

// QMP USB3/DP Combo PHY v8 (live-fdt.dtb phy@88e8000, len 0x4000; kaanapali_usb3dpphy_cfg).
constexpr uint64_t kQmp = 0x088e8000ULL;
constexpr uint32_t kQmpBytes = 0x4000;
constexpr uint32_t kDpComPhyMode = 0x00, kDpComSwReset = 0x04, kDpComPowerDown = 0x08,
                   kDpComSwi = 0x0c, kDpComTypec = 0x10, kDpComTypecPwrdn = 0x14, kDpComResetOvrd = 0x1c;
constexpr uint32_t kDpComSwPwrdn = 1u << 0, kDpComModeUsb3 = 1u << 0, kDpComModeDp = 1u << 1;
constexpr uint32_t kTypecPortSelectVal = 1u << 0, kTypecPortSelectMux = 1u << 1;
constexpr uint32_t kQmpPcs = 0x1e00, kQmpPcsStatus1 = 0x14;
constexpr uint32_t kSerdesBiasEnClkbuflrEn = 0x0dc, kSerdesResetSmCntrl = 0x118;
constexpr uint32_t kTxEmpPost1Lvl = 0x00c, kTxDrvLvl = 0x014, kTxTransceiverBiasEn = 0x054,
                   kTxHighzDrvrEn = 0x058, kTxPolInv = 0x05c;
constexpr uint32_t kDpPhyAuxIntMask = 0x54, kDpPhyTx0Tx1LaneCtl = 0x78, kDpPhyTx2Tx3LaneCtl = 0x9c,
                   kDpPhySpare0 = 0xc8;
constexpr uint32_t kDpPhyAuxIntErrMask = 0x1fu; // STOP | DEC | SYNC | ALIGN | REQ
constexpr uint32_t kDpPhyModeNormal = 0x5cu, kDpPhyModeReverse = 0x4cu;

// MDSS / DPU 13.0 (live-fdt.dtb display-subsystem@9800000, len 0x1c8800; verified in dpu_13_0_kaanapali.h & Opd2515DpuProbe).
// Panel owns CTL0, INTF1 (DSI0), INTF2 (DSI1), LM0/LM1, VIG0/VIG1 — DP MUST NEVER touch those blocks.
// External DP SST path uses CTL1, INTF0, LM2 (PINGPONG_2) + DMA0 REC0 for widths <= 2560, and dual-LM
// LM2 + LM3 + MERGE_3D_1 + DMA0/DMA1 REC0 for widths > 2560 (e.g. 3440x1440 ultrawide or 3840x2160 UHD).
constexpr uint64_t kMdss = 0x09800000ULL, kMdp = 0x09801000ULL;
constexpr uint32_t kMdssBytes = 0x1c9000;
constexpr uint32_t kMdpOff = 0x001000;
constexpr uint32_t kMdssHwRev = 0x000000, kMdssIntrStatus = 0x000010;
constexpr uint32_t kMdpTopIntrStatus = kMdpOff + 0x014, kMdpTopIntrClear = kMdpOff + 0x018;
constexpr uint32_t kMdpTopIntrIntf0Underrun = 1u << 24, kMdpTopIntrIntf0Vsync = 1u << 25;
constexpr uint32_t kMdpTopDpPhyIntfSel = kMdpOff + 0x460;
// MDP_DP_PHY_INTF_SEL: INTF0 = DPU_DP_PHY_0 (1 << 0) | PHY0 = INTF0 + 1 (1 << 6) (dpu_hw_top.c / dpu_hwio.h).
constexpr uint32_t kMdpDpPhyIntfSelDp0 = (1u << 0) | (1u << 6);
constexpr uint32_t kCtl0 = kMdpOff + 0x1f000, kCtl1 = kMdpOff + 0x20000, kCtlStride = 0x1000;
constexpr uint32_t kCtlTop = 0x014, kCtlFlush = 0x018, kCtlStart = 0x01c, kCtlMerge3dActive = 0x0e4,
                   kCtlWbActive = 0x0ec, kCtlDscActive = 0x0f0, kCtlIntfActive = 0x0f4, kCtlCdmActive = 0x0f8,
                   kCtlFetchActive = 0x0fc, kCtlMerge3dFlush = 0x100,
                   kCtlIntfFlush = 0x110, kCtlPeriphFlush = 0x128, kCtlPipeActive = 0x12c,
                   kCtlLayerActive = 0x130, kCtlIntfMaster = 0x134;
constexpr uint32_t kVig0 = kMdpOff + 0x2b000, kVig0Rec0 = kVig0 + 0x1000; // MDSS +0x2c000 / +0x2d000 (READ-ONLY!)
constexpr uint32_t kVig1 = kMdpOff + 0x34000, kVig1Rec0 = kVig1 + 0x1000; // MDSS +0x35000 / +0x36000 (READ-ONLY!)
constexpr uint32_t kDma0 = kMdpOff + 0x97000, kDma0Rec0 = kDma0 + 0x1000; // MDSS +0x98000 / +0x99000
constexpr uint32_t kDma1 = kMdpOff + 0xa0000, kDma1Rec0 = kDma1 + 0x1000; // MDSS +0xa1000 / +0xa2000
// DPU 13.0 SSPP CMN registers (relative to SSPP base, dpu_hw_sspp_v13.c & dpu_hw_util.c).
constexpr uint32_t kSsppCmnClkCtrl = 0x00, kSsppCmnMultiRecOpMode = 0x10, kSsppCmnQosCtrl = 0x28,
                   kSsppCmnDangerLut = 0x2c, kSsppCmnSafeLut = 0x30, kSsppCmnCreqLut0 = 0x34,
                   kSsppCmnCreqLut1 = 0x38;
// DPU 13.0 SSPP REC0 registers (relative to SSPP + 0x1000, dpu_hw_sspp_v13.c).
constexpr uint32_t kRecSrcFormat = 0x00, kRecUnpackPattern = 0x04, kRecOpMode = 0x08, kRecConstColor = 0x0c,
                   kRecImgSize = 0x10, kRecSrcSize = 0x14, kRecSrcXy = 0x18, kRecOutSize = 0x1c,
                   kRecOutXy = 0x20, kRecSwPixExtLr = 0x24, kRecSwPixExtTb = 0x28,
                   kRecSwPixExtLrOdx = 0x40, kRecSwPixExtTbOdx = 0x44, kRecSrc0Addr = 0x4c,
                   kRecYStride0 = 0x5c, kRecYStride1 = 0x60, kRecCurrentSrc0Addr = 0x64, kRecCdpCntl = 0x78,
                   kRecDecimation = 0x98, kRecFetchPipeActive = 0xc8, kRecUbwcErrorStatus = 0xd0;
constexpr uint32_t kRecOpModePeOverride = 1u << 31;
constexpr uint32_t kRecCdpPreload64Enable = (1u << 3) | (1u << 0);
constexpr uint32_t kSsppQosDangerSafeEn = 1u << 0;
// SM8850 linear QoS LUT defaults (live-fdt.dtb qcom,sde-{danger,safe,qos}-lut-linear).
constexpr uint32_t kSsppDefaultDangerLut = 0x0000ffffu, kSsppDefaultSafeLut = 0x0000ff00u,
                   kSsppDefaultCreqLut0 = 0x44556666u, kSsppDefaultCreqLut1 = 0x00112233u;
// DPU 13.0 PINGPONG blocks (live-fdt.dtb qcom,sde-pp-off, MDSS-relative, len 0x2c).
// PP0/PP1 belong to the built-in panel (READ-ONLY); PP2/PP3 carry external DP LM2/LM3.
constexpr uint32_t kPp0 = 0x109000, kPp1 = 0x111000, kPp2 = 0x119000, kPp3 = 0x121000;
constexpr uint32_t kPpPpbFifoSize = 0x1c;
constexpr uint32_t kPpbBufMaxLines = 4u;
constexpr uint32_t kLm0 = kMdpOff + 0x103000, kLm1 = kMdpOff + 0x10b000,
                   kLm2 = kMdpOff + 0x113000, kLm3 = kMdpOff + 0x11b000,
                   kLmStride = 0x8000;
constexpr uint32_t kLmOpMode = 0x00, kLmOutSize = 0x04, kLmBgSrcSel = 0x14, kLmBorder0 = 0x1c, kLmBorder1 = 0x20;
constexpr uint32_t kLmStage0 = 0x40, kLmStageStride = 0x30, kLmMaxBlendStages = 11;
constexpr uint32_t kLmBlendOp = 0x00, kLmFgSrcSel = 0x04, kLmConstAlpha = 0x08;
// DPU >= v12 LM_BLEND0_CONST_ALPHA_V12 packs 10-bit (bg_alpha << 0) | (fg_alpha << 16).
constexpr uint32_t kLmConstAlphaOpaqueV12 = 0x03ff0000u;
constexpr uint32_t kLmSrcSelResetV12 = 0x0000c0c0u;
constexpr uint32_t kLmOpModeSplitRight = 1u << 31;
constexpr uint32_t kMerge3d1 = kMdpOff + 0x164000; // MDSS +0x165000 (pairs PINGPONG_2 + PINGPONG_3)
constexpr uint32_t kMerge3dMux = 0x00, kMerge3dMode = 0x04, kMerge3dModeHRowInt = 0x03u;
constexpr uint32_t kDpuMaxSingleLmWidth = 2560u;
constexpr uint32_t kIntf0 = kMdpOff + 0x18d000, kIntf1 = kMdpOff + 0x18e000,
                   kIntf2 = kMdpOff + 0x18f000, kIntf3 = kMdpOff + 0x190000;
constexpr uint32_t kIntfTimingEn = 0x000, kIntfConfig = 0x004, kIntfHsyncCtl = 0x008, kIntfVsyncPeriodF0 = 0x00c,
                   kIntfVsyncWidthF0 = 0x014, kIntfDispVStartF0 = 0x01c, kIntfDispVEndF0 = 0x024,
                   kIntfActVStartF0 = 0x02c, kIntfActVEndF0 = 0x034, kIntfDispHctl = 0x03c, kIntfActHctl = 0x040,
                   kIntfBorderColor = 0x044, kIntfUnderflowColor = 0x048, kIntfHsyncSkew = 0x04c,
                   kIntfPolarityCtl = 0x050, kIntfConfig2 = 0x060, kIntfDispDataHctl = 0x064,
                   kIntfActDataHctl = 0x068, kIntfPanelFormat = 0x090, kIntfCountEn = 0x0a8,
                   kIntfFrameCount = 0x0ac, kIntfLineCount = 0x0b0, kIntfProgFetchStart = 0x170,
                   kIntfTimingAlignCtrl = 0x210, kIntfMux = 0x25c, kIntfUnderrunLineCount = 0x268,
                   kIntfStatus = 0x26c;
constexpr uint32_t kIntfCfgActiveHEn = 1u << 29, kIntfCfgActiveVEn = 1u << 30, kIntfCfgProgFetchEn = 1u << 31;
constexpr uint32_t kIntfCfg2WideBus = 1u << 0, kIntfCfg2DataHctlEn = 1u << 4, kIntfCfg2Dpu13 = 1u << 28;
constexpr uint32_t kIntfTimingAlignVideo = 0x11u;
// DPU 13.0 INTF_MUX (+0x25c): bits [3:0] = primary PP, bits [19:16] = secondary/DSC PP (0xf = NONE).
// Stock msm_drm.ko sde_hw_intf_bind_pingpong_blk preserves [19:16]=0xf on bind and writes 0x000f000f on unbind.
constexpr uint32_t kIntfMuxMask = 0x000f000fu, kIntfMuxNone = 0x000f000fu, kIntfMuxPp2 = 0x000f0002u;
constexpr uint64_t kDefaultSplashFb = 0xfc800000ULL;
constexpr uint32_t kSplashRegionBase = 0xfc800000u, kSplashRegionEnd = 0xff300000u;

// MDSS apps-smmu (live-fdt.dtb apps-smmu@15000000, MDSS unsec SID 0x800 mask 0x2 -> CB3).
constexpr uint64_t kAppsSmmu = 0x15000000ULL;
constexpr uint32_t kAppsSmmuBytes = 0x100000u;
constexpr uint32_t kDisplaySmmuSid = 0x800u;
constexpr uint32_t kSmmuIdr0 = 0x020, kSmmuIdr1 = 0x024, kSmmuSmrBase = 0x800, kSmmuS2crBase = 0xc00,
                   kSmmuCbarBase = 0x1000, kSmmuCba2rBase = 0x1800;
constexpr uint32_t kSmmuCbSctlr = 0x000, kSmmuCbResume = 0x008, kSmmuCbTtbr0Lo = 0x020, kSmmuCbTtbr0Hi = 0x024,
                   kSmmuCbTcr = 0x030, kSmmuCbFsr = 0x058, kSmmuCbFarLo = 0x060, kSmmuCbFarHi = 0x064,
                   kSmmuCbTlbiAll = 0x618, kSmmuCbTlbSync = 0x7f0, kSmmuCbTlbStatus = 0x7f4;
constexpr uint32_t kSmmuSctlrM = 1u << 0, kSmmuSctlrCfcfg = 1u << 7;
constexpr uint32_t kSmmuFsrFaults = 0xc00001feu, kSmmuFsrSs = 1u << 30;

// MDSS VBIF RT (live-fdt.dtb vbif_phys = 0x09b16000, len 0x2008; clocked under MDSS GDSC + MDSS_AHB).
// Built-in panel owns VIG0 (XIN 0) and VIG1 (XIN 4) — DP MUST ONLY RMW DMA0 (XIN 1) and DMA1 (XIN 5)!
constexpr uint64_t kVbif = 0x09b16000ULL;
constexpr uint32_t kVbifBytes = 0x2008;
constexpr uint32_t kVbifInRdLimConf0 = 0x0b0, kVbifOutAxiAmemtypeConf0 = 0x160,
                   kVbifQosRpRemapBase = 0x550, kVbifQosLvlRemapBase = 0x590;
constexpr uint32_t kVbifDefaultOtRdLimit = 0x28u, kVbifMemtypeNc = 3u;
constexpr uint32_t kDma0XinId = 1u, kDma1XinId = 5u;

// Type-C SBU switch on baldur (live-fdt.dtb i2c@a94000 / fsa4480_i2c@43, GPIO 52 SDA / 53 SCL).
constexpr uint64_t kTlmm = 0x0f100000ULL;
constexpr uint32_t kTlmmStride = 0x1000;
constexpr uint8_t kFsa4480Addr = 0x43, kFsa4480SubAddr = 0x42;
constexpr unsigned kFsa4480SdaGpio = 52, kFsa4480SclGpio = 53, kHsPortSelGpio = 30;

}  // namespace baldur

}  // namespace sm8750dp
