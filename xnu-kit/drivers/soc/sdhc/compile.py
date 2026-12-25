#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate the slot's board header from board.toml and compile the native service."""
from pathlib import Path
import runpy
import sys
import tomllib


def header(board):
    lines = ['// SPDX-License-Identifier: BSD-2-Clause-Patent', '#pragma once']
    for key, value in tomllib.loads(Path(board).read_text())['microsd'].items():
        text = f'"{value}"' if isinstance(value, str) else f'{value:#x}'
        lines.append(f'#define BALDUR_SDHC_{key.upper()} {text}')
    return '\n'.join(lines) + '\n'


if __name__ == '__main__':
    here = Path(__file__).resolve().parent
    project = here.parents[2]
    drivers = runpy.run_path(str(project / 'tools/build-support/drivers.py'))
    out = drivers['OUTPUT'] / 'sdhc-gen'
    out.mkdir(parents=True, exist_ok=True)
    (out / 'BaldurSdhcBoard.h').write_text(header(project / 'boards/baldur/board.toml'))
    drivers['compile_driver']('Sm8750Sdhc', [here / 'Sm8750Sdhc.cpp'],
                              [here, out, project / 'drivers/common/block-io', project / 'drivers/common/tlmm', drivers['INCLUDE']],
                              ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'], descriptor=here / 'Sm8750Sdhc.json')
