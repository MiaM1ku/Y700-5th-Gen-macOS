// SPDX-License-Identifier: GPL-2.0-only
// The amplifier's ready test, as sound/soc/codecs/aw88261.c checks SYSST before and after AMPPD is released
// (aw88261_dev_check_pll, aw88261_dev_check_sysst): the PLL locked and the clock stable. UVLS, BSTOCS, OCDS and
// OTHS report what the amplifier is already handling itself, and Linux does not count them.
#pragma once
#include "AwRegisters.h"

static inline bool aw88261_sysst_ready(unsigned value) {
    return (value & AW88261_BIT_PLL_CHECK) == AW88261_BIT_PLL_CHECK;
}

// AW88461 (PID 0x2308) SYSST check after AMPPD is released (aw_dev_sysst_check):
// BSTS (bit 9) | CLKS (bit 4) | PLLS (bit 0) when noise gate is enabled (NGCTRL3 bit 0 = 1),
// plus SWS (bit 8) when noise gate is disabled.
static inline bool aw2308_sysst_ready(unsigned value, bool noiseGateEnabled) {
    const unsigned check = noiseGateEnabled ? 0x0211u : 0x0311u;
    return ((value & 0x4b3fu) & check) == check;
}
