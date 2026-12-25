#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build baldur-torch, baldur-camera and the camera extension into build/baldur-fw/camera/install, and trust them.

The binaries are cross-compiled in the kit's build container; build/baldur-fw/baldur.trustcache then gets their CDHashes, in
front of whatever it already trusts. tools/build-baldur-project.py puts the files into the Project volume.
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
FW = ROOT / "build/baldur-fw"
OUT = FW / "camera"
IMAGE = "gunyahvm-macos-kit-build:1a685a24600754c0"
BINARIES = (
    "usr/local/bin/baldur-torch",
    "usr/local/bin/baldur-camera",
    "usr/local/libexec/BaldurCameraExtension.systemextension/Contents/MacOS/BaldurCameraExtension",
)
SCRIPT = r"""
set -e
export ARCH=arm64 SDK=/sdk CC=clang LD=ld64.lld SIGNER=/signer/rcodesign
python3 /kit/userland/camera/build.py /out
python3 /kit/userland/camera-extension/build.py /out
$CC -target $ARCH-apple-macos14.0 -isysroot $SDK -std=c11 -D_DARWIN_C_SOURCE -O2 -Wall -Wextra -Werror \
  -c /kit/userland/torch/baldur-torch.c -o /out/baldur-torch.o
$LD -arch $ARCH -platform_version macos 14.0 26.1 -syslibroot $SDK -o /out/install/usr/local/bin/baldur-torch /out/baldur-torch.o \
  -framework CoreFoundation -framework IOKit -lSystem
$SIGNER sign --config-file /dev/null --binary-identifier org.baldur.baldur-torch /out/install/usr/local/bin/baldur-torch
"""


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--sdk", type=Path, default=ROOT / "build/xnu-sm8850/driver-inputs/MacOSX26.1.sdk")
    ap.add_argument("--signer", type=Path, default=ROOT / "build/xnu-sm8850/graphics-tools/rcodesign")
    args = ap.parse_args()
    trust = FW / "baldur.trustcache"
    for p in (args.sdk / "SDKSettings.json", args.signer, trust):
        if not p.is_file():
            raise SystemExit(f"Missing required input: {p}")
    shutil.rmtree(OUT, ignore_errors=True)
    OUT.mkdir(parents=True)
    subprocess.run(["docker", "run", "--rm", "--network", "none", "--user", f"{os.getuid()}:{os.getgid()}", "-e", "HOME=/tmp",
                    "-v", f"{ROOT / 'xnu-kit'}:/kit:ro", "-v", f"{args.sdk.resolve()}:/sdk:ro",
                    "-v", f"{args.signer.resolve().parent}:/signer:ro", "-v", f"{OUT}:/out",
                    IMAGE, "bash", "-c", SCRIPT], check=True)
    sys.path.insert(0, str(ROOT / "xnu-kit/tools/build-support"))
    import trustcache
    hashes = [trustcache.cdhash(OUT / "install" / name) for name in BINARIES]
    trust.write_bytes(trustcache.trust_bundle(hashes, trust.read_bytes(), namespace="org.baldur.trustcache"))
    print(f"{OUT / 'install'}: {len(hashes)} binaries trusted in {trust}")


if __name__ == "__main__":
    main()
