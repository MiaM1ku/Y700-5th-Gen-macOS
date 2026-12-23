#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate verified SM8850 (TB-323FU / baldur) microphone & SoundWire constants.

Verified from boards/baldur/live-fdt.dtb and tb323fu-linux baldur-audio.dtsi:
  - WCD9395 on LPASS SoundWire TX (0x07630000, uid 3) & RX (0x06ad0000, uid 4)
  - Reset TLMM GPIO 161 (active-low, 16 mA, bias-disable; NOT GPIO 101!)
  - Supplies: B1B_E0 (0 mV preserve), L15B_E0 (1800 mV), L1G_E0 (1200 mV)
  - No SM8750 SPMI v7 observer reads (SM8850 uses SPMI v8)
  - TX SoundWire master port 3 (SWR_MIC4..7), lane 1, offset1/2 = 0, interval = 1
  - Analog mic paths: AMIC1 -> ADC1 -> MB1 -> DEC0 (SWR_MIC4),
                      AMIC4 -> ADC3 -> MB4 -> DEC1 (SWR_MIC6)
  - Micbias 1800 mV, ADC gain 15 (+22.5 dB), TX decimator gain 0 dB
  - TX macro decimator filter tuning block (0x800 + 0x80 * dec)
"""
from pathlib import Path
import sys

lines = [
    '// SPDX-License-Identifier: BSD-2-Clause-Patent',
    '#pragma once',
    'namespace baldur::micboard {',
    'constexpr unsigned tlmm = 0xf100000;',
    'constexpr unsigned channels = 2;',
    'constexpr unsigned tx_master = 0x7630000;',
    'constexpr unsigned rx_master = 0x6ad0000;',
    'constexpr unsigned tx_macro = 0x6ae0000;',
    'constexpr unsigned rx_macro = 0x6ac0000;',
    'constexpr unsigned va_macro = 0x7660000;',
    'constexpr unsigned lpi = 0x7760000;',
    'constexpr unsigned tx_clock_pin = 0;',
    'constexpr unsigned tx_data_pins[] = {1, 2, 14};',
    'constexpr unsigned rx_clock_pin = 3;',
    'constexpr unsigned rx_data_pins[] = {4, 5};',
    'constexpr unsigned reset_pin = 161;',
    'constexpr unsigned reset_drive_ma_code = 7; // 16 mA (baldur-audio.dtsi wcd_default)',
    'constexpr unsigned tx_uid = 3;',
    'constexpr unsigned rx_uid = 4;',
    'constexpr unsigned manufacturer = 0x217;',
    'constexpr unsigned part = 0x10e;',
    'constexpr unsigned tx_dout_ports = 0;',
    'constexpr unsigned tx_port_mapping[] = {3, 4, 3, 4};',
    'constexpr unsigned tx_sample_interval[] = {1, 1, 1, 1};',
    'constexpr unsigned tx_offset1[] = {0, 0, 0, 0};',
    'constexpr unsigned tx_offset2[] = {0, 0, 0, 0};',
    'constexpr unsigned tx_lane[] = {1, 2, 1, 2};',
    'constexpr unsigned micbias_mv = 1800;',
    'constexpr unsigned adc_gain = 15;',
    'constexpr unsigned decimator_gain_db = 0;',
    'constexpr bool spmi_observe_ldos = false;',
    'struct Path { unsigned amic, adc, bias, dec; };',
    'constexpr Path paths[] = {{1, 1, 1, 0}, {4, 3, 4, 1}};',
    'constexpr const char *const supply_names[] = {"B1B_E0", "L15B_E0", "L1G_E0"};',
    'constexpr unsigned supply_mv[] = {0, 1800, 1200};',
    'struct RegPair { unsigned offset, value; };',
    '// TX macro decimator filter tuning block (0x800 + 0x80 * dec), live-fdt & tb323fu patch 0035.',
    'constexpr RegPair dec_tuning[] = {',
    '    {0x00, 0x41}, {0x10, 0x4c}, {0x14, 0x1d}, {0x18, 0x7c}, {0x1c, 0x3c},',
    '    {0x20, 0x67}, {0x24, 0x16}, {0x28, 0x03}, {0x34, 0x59}, {0x38, 0x06},',
    '};',
    '}',
]
Path(sys.argv[2]).write_text('\n'.join(lines) + '\n')
