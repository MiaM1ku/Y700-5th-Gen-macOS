// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro, 751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb
// SPDX-License-Identifier: BSD-2-Clause-Patent
// Data-only PHY selection. dp-phy-tables.py generates DpQmpTables.h.
#pragma once
#include "DpLinkTrain.h"
#include "DpQmpTables.h"

namespace sm8750dp {

static_assert(sm8750_dp_qmp_sm8750_max_mbps * 100u == kSm8750DpMaxRateKhz);

struct DpQmpPhySettings {
  const Sm8750DpQmpRate *rate = nullptr;
  uint8_t swing = 0, preemphasis = 0;
};

constexpr bool lookupDpQmpPhy(uint32_t rateKhz, DpDrive drive, DpQmpPhySettings &out)
{
  out = {};
  if (!validDpLink({rateKhz, 1}) || rateKhz > kSm8750DpMaxRateKhz ||
      drive.swing > 3 || drive.preemphasis > 3 - drive.swing)
    return false;

  const bool highRate = rateKhz >= kDpHbr2Khz;
  const auto &swingTable = highRate ? sm8750_dp_qmp_swing_hbr3_hbr2 : sm8750_dp_qmp_swing_hbr_rbr;
  const auto &preTable = highRate ? sm8750_dp_qmp_pre_emphasis_hbr3_hbr2 : sm8750_dp_qmp_pre_emphasis_hbr_rbr;
  const uint8_t swing = swingTable[drive.swing][drive.preemphasis];
  const uint8_t preemphasis = preTable[drive.swing][drive.preemphasis];
  if (swing > 0x3f || preemphasis > 0x3f) return false;

  for (const auto &rate : sm8750_dp_qmp_rates) {
    if (rate.link_clk_hz != rateKhz * 1000u) continue;
    out = {&rate, swing, preemphasis};
    return true;
  }
  return false;
}

// SM8850 (kaanapali / baldur) QMP Combo PHY v8 DP TX swing/pre-emphasis MUX enable bit (phy-qcom-qmp-dp-phy.h).
constexpr uint8_t kBaldurDpQmpTxDrvMuxEn = 0x20, kBaldurDpQmpTxEmpMuxEn = 0x20;

// SM8850 (kaanapali / baldur) uses the 4nm/3nm DP SerDes common sequence (qmp_v6_n4_dp_serdes_tbl):
// PLL_IVCO (0x00f4) is 0x07 instead of SM8750's 0x0f, plus DEC_START_MODE0 (0x0088 = 0x34) and
// DIV_FRAC_START2_MODE0 (0x0094 = 0xc0) initialized before the per-rate overlay.
// Per-rate overlays (rbr/hbr/hbr2/hbr3), dp_tx_tbl, aux_cfg0..9, VCO dividers, and swing/pre-emphasis matrices
// match sm8750_dp_qmp_* identically.
inline constexpr Sm8750DpQmpWrite kBaldurDpQmpSerdesCommon[] = {
    {0x017c, 0x15}, // SVS_MODE_CLK_SEL
    {0x0110, 0x3b}, // SYSCLK_EN_SEL
    {0x00e4, 0x02}, // SYS_CLK_CTRL
    {0x00e0, 0x0c}, // CLK_ENABLE1
    {0x00e8, 0x06}, // SYSCLK_BUF_ENABLE
    {0x0164, 0x30}, // CLK_SELECT
    {0x00f4, 0x07}, // PLL_IVCO (kaanapali: 0x07; SM8750 was 0x0f)
    {0x0078, 0x36}, // PLL_CCTRL_MODE0
    {0x0074, 0x16}, // PLL_RCTRL_MODE0
    {0x0070, 0x06}, // CP_CTRL_MODE0
    {0x0088, 0x34}, // DEC_START_MODE0
    {0x0090, 0x00}, // DIV_FRAC_START1_MODE0
    {0x0094, 0xc0}, // DIV_FRAC_START2_MODE0
    {0x0174, 0x12}, // CMN_CONFIG_1
    {0x00a0, 0x3f}, // INTEGLOOP_GAIN0_MODE0
    {0x00a4, 0x00}, // INTEGLOOP_GAIN1_MODE0
    {0x0140, 0x00}, // VCO_TUNE_MAP
    {0x00bc, 0x0a}, // BG_TIMER
    {0x007c, 0x14}, // PLL_CORE_CLK_DIV_MODE0
    {0x013c, 0x00}, // VCO_TUNE_CTRL
    {0x00dc, 0x17}, // PLL_BIAS_EN_CLK_BUFLR_EN
    {0x0170, 0x0f}, // CORE_CLK_EN
};
constexpr unsigned kBaldurDpQmpSerdesCommonCount = sizeof(kBaldurDpQmpSerdesCommon) / sizeof(kBaldurDpQmpSerdesCommon[0]);

} // namespace sm8750dp
