#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate the audio drivers' shared board description.

Keeps BALDUR_ADSP_* from board.toml [adsp] (consumed by BaldurAdsp) and emits
the verified SM8850 (kaanapali / TB-323FU "baldur") audio topology from
boards/baldur/live-fdt.dtb:
  - 2x Awinic AW88461 (PID 0x2308) on QUP1 SE4 (TLMM GPIO 36 SDA / 37 SCL)
    at I2C 0x34 (Left, reset GPIO 114) and 0x37 (Right, reset GPIO 71),
    VDDIO L12B_E0 (1800 mV), runtime ACF /Library/Firmware/BaldurAudio/aw882xx_acf.bin.
  - Primary MI2S RX on SD1 (TLMM GPIO 122 SCK, 125 WS, 123 SD0, 124 SD1,
    func 1, 8 mA, bias-disable), 48 kHz 2ch 32-bit slots (3.072 MHz BCLK).
  - Apps SMMU (0x15000000, 1 MiB) audio SIDs 0x1001/0x1041/0x1061/0x1081,
    skipping SM8850 hypervisor-reserved CBs 0, 3, 7, 8 and >= 78.
"""
from pathlib import Path
import sys
import tomllib

board = tomllib.loads(Path(sys.argv[1]).read_text())
lines = ['// SPDX-License-Identifier: BSD-2-Clause-Patent', '#pragma once']
for key, value in board['adsp'].items():
    lines.append(f'#define BALDUR_ADSP_{key.upper()} {value:#x}ULL')

# Verified Lenovo Legion Tab Y700 5th Gen (TB-323FU / SM8850) audio hardware map.
lines.extend([
    '#define BALDUR_AUDIO_SM8850 1U',
    '#define BALDUR_AUDIO_TLMM 0xf100000U',
    '#define BALDUR_AUDIO_SMMU 0x15000000U',
    '#define BALDUR_AUDIO_SMMU_SIZE 0x100000U',
    '#define BALDUR_AUDIO_SMMU_MAX_CB 77U',
    '#define BALDUR_AUDIO_SAMPLE_RATE 48000U',
    '#define BALDUR_AUDIO_SLOT_WIDTH 32U',
    '#define BALDUR_AUDIO_I2S_CHANNELS 2U',
    '#define BALDUR_AUDIO_TDM_SLOTS 2U',
    '#define BALDUR_AUDIO_I2S_SD_LINE 2U',       # SD_LINE_IDX_I2S_SD1 (GPIO 124)
    '#define BALDUR_AUDIO_AMP_COUNT 2U',
    '#define BALDUR_AUDIO_AMP_PID 0x2308U',
    '#define BALDUR_AUDIO_AMP_SUPPLY "L12B_E0"',
    '#define BALDUR_AUDIO_AMP_SUPPLY_MV 1800U',
    '#define BALDUR_AUDIO_DEFAULT_ATTEN 159U',   # Safe unprotected speaker attenuation (~-15 dB)
    '#define BALDUR_AUDIO_MIN_ATTEN 21U',        # Hard hardware safety floor
    '#define BALDUR_AUDIO_ACF_PATH "/Library/Firmware/BaldurAudio/aw882xx_acf.bin"',
])

def array(key, values):
    lines.append(f'static const unsigned {key}[] = {{' + ', '.join(hex(v) for v in values) + '};')

# Primary MI2S (i2s0): SCK=122, WS=125, SD0=123, SD1=124 (live-fdt i2s0_*_active).
array('baldur_tdm_pins', [122, 125, 123, 124])
# QUP1 SE4 (i2c@a90000): SDA=36, SCL=37 (both unreserved in live-fdt).
array('baldur_i2c_pins', [36, 37])
# Amp 0 (Left, ch0) at 0x34 reset GPIO 114; Amp 1 (Right, ch1) at 0x37 reset GPIO 71.
array('baldur_amp_addrs', [0x34, 0x37])
array('baldur_amp_reset_pins', [114, 71])
array('baldur_amp_channels', [0, 1])
# qcom,msm-audio-ion iommus = <0x23 0x1001 0x80>, <0x23 0x1041 0x20>.
array('baldur_audio_sids', [0x1001, 0x1041, 0x1061, 0x1081])
# No 8-channel mix matrix on SM8850 stereo I2S; retained empty-safe sentinel if referenced.
array('baldur_speaker_mix', [0])

Path(sys.argv[2]).write_text('\n'.join(lines) + '\n')
