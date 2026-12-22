// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB-323FU ("baldur") panel reset is wired to PMH0110_F (SPMI SID 5) GPIO 10 (active low),
// NOT a TLMM GPIO. Touch controller reset is TLMM GPIO 66 (0x0f100000 + 66 * 0x1000).
#define BALDUR_PANEL_RESET_ON_PMIC_SPMI 1
#define BALDUR_PANEL_RESET_SPMI_SID     5u
#define BALDUR_PANEL_RESET_PMIC_GPIO    10u
#define BALDUR_TOUCH_RESET_GPIO_CFG     (0x0f100000UL + 66UL * 0x1000UL)
