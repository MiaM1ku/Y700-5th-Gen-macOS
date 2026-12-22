#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build and sign the development-only Bluetooth CLI verification probe."""
import os
from pathlib import Path
import plistlib
import subprocess
import sys


def build(work):
    source = Path(__file__).resolve().parent
    obj = work / 'baldur-bt-probe.o'
    ent = work / 'baldur-bt-probe.entitlements.plist'
    target = work / 'install/usr/local/bin/baldur-bt-probe'
    target.parent.mkdir(parents=True, exist_ok=True)
    sdk, cc, ld, signer = (os.environ[k] for k in ('SDK', 'CC', 'LD', 'SIGNER'))
    ent.write_bytes(plistlib.dumps({
        'com.apple.private.security.no-container': True,
        'com.apple.private.tcc.allow': ['kTCCServiceBluetoothAlways'],
    }))
    subprocess.run([cc, '-target', 'arm64e-apple-macos14.0', '-isysroot', sdk,
                    '-Wall', '-Wextra', '-Werror', '-O2', '-fobjc-arc', '-fblocks',
                    '-c', source / 'baldur-bt-probe.m', '-o', obj], check=True)
    subprocess.run([ld, '-arch', 'arm64e', '-platform_version', 'macos', '14.0', '26.1',
                    '-syslibroot', sdk, '-o', target, obj,
                    '-framework', 'Foundation', '-framework', 'IOBluetooth',
                    '-framework', 'CoreBluetooth', '-framework', 'CoreAudio',
                    '-lobjc', '-lSystem'], check=True)
    subprocess.run([signer, 'sign', '--config-file', '/dev/null',
                    '--binary-identifier', 'org.baldur.bt-probe',
                    '--entitlements-xml-file', ent, target], check=True)
    target.chmod(0o755)


if __name__ == '__main__':
    build(Path(sys.argv[1]))
