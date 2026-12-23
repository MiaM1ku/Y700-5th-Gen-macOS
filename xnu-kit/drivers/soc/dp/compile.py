#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the native service using the pinned build environment."""
from pathlib import Path
import runpy
import subprocess
import sys

here = Path(__file__).resolve().parent
drivers = runpy.run_path('/project/tools/build-support/drivers.py')
gen = drivers['OUTPUT'] / 'dp-gen'
gen.mkdir(parents=True, exist_ok=True)
subprocess.run(
    [sys.executable, str(here / 'dp-phy-tables.py'), 'header', str(here), str(gen / 'DpQmpTables.h')],
    check=True,
)
drivers['compile_driver']('Sm8750Dp', [here / 'Sm8750Dp.cpp'],
    [here, gen], descriptor=here / 'Sm8750Dp.json')
