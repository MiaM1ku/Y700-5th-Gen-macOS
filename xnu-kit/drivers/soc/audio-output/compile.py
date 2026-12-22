#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the native frontend after the board's audio transport."""
from pathlib import Path
import runpy
import tomllib

repo = Path('/project')
local = repo / 'drivers/soc/audio-output'
work = Path('/build/audio')
source = repo / 'drivers/soc/audio/Sm8750Audio'
stage = work / 'output-frontend'
stage.mkdir(exist_ok=True)
channels = tomllib.loads((repo/'boards/baldur/board.toml').read_text())['audio']['capture']['channels']
if channels != 2:
    raise SystemExit('The Baldur capture transport exposes interleaved stereo')
(stage/'BaldurAudioFrontend.h').write_text('// SPDX-License-Identifier: BSD-2-Clause-Patent\n'
    '#pragma once\nnamespace baldur_frontend { constexpr unsigned inputChannels = '
    + str(channels) + '; }\n')
drivers = runpy.run_path(str(repo / 'tools/build-support/drivers.py'))
drivers['compile_driver']('BaldurAudioOutput',
    [local / 'BaldurAudioOutput.cpp', source / 'Sm8750AudioDevice.cpp'],
    [stage, repo / 'drivers/soc/audio', source, drivers['INCLUDE']], descriptor=local / 'BaldurAudioOutput.json')
