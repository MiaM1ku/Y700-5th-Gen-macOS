#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Reject hardware write operations in the load-only survey interface."""
from pathlib import Path
import re
source=(Path(__file__).resolve().parents[1]/'CameraSurvey.h').read_text()
source=re.sub(r'/\*.*?\*/|//[^\n]*','',source,flags=re.S)
for pattern in (r'\b(?:wr|wrQuiet|store|write|write32|put|putQuiet|vrm)\s*\(',r'\b(?:asm|__asm__)\b',r'volatile\s+[^;]*\*'):
    if re.search(pattern,source): raise SystemExit('Survey contains a hardware-write capability: '+pattern)
print('CameraSurvey.h: no hardware-write operation or inline assembly; Loader exposes reads only')
