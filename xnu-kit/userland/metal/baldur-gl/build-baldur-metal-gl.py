#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile, link (via Apple ld-classic in Darling), and sign BaldurMetalGL.bundle (arm64e)."""
import argparse
import os
from pathlib import Path
import plistlib
import runpy
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
XNU_KIT = HERE.parents[2]
REPO_ROOT = XNU_KIT.parent
SUPPORT = XNU_KIT / "tools/build-support"
DEFAULT_BUILD = REPO_ROOT / "build/xnu-sm8850"
DEFAULT_OUT = REPO_ROOT / "build/baldur-fw/metal-addon/GPUBundles/BaldurMetalGL.bundle"
KIT_IMAGE = "gunyahvm-macos-kit-build:1a685a24600754c0"


def run(*args, **kwargs):
    subprocess.run([str(a) for a in args], check=True, **kwargs)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--xnu-build", type=Path, default=DEFAULT_BUILD)
    ap.add_argument("--out", type=Path, default=DEFAULT_OUT)
    args = ap.parse_args()

    xnu_build = args.xnu_build.resolve()
    out_bundle = args.out.resolve()
    sdk_rel = Path("driver-inputs/MacOSX26.1.sdk")
    if not (xnu_build / sdk_rel).is_dir():
        sys.exit(f"Missing MacOSX26.1.sdk under {xnu_build / sdk_rel}")
    if not (xnu_build / "graphics-tools/rcodesign").is_file():
        sys.exit(f"Missing rcodesign under {xnu_build / 'graphics-tools/rcodesign'}")

    work = xnu_build / "baldur-metal-gl"
    work.mkdir(parents=True, exist_ok=True)
    template = work / "template/BaldurMetalGL.bundle/Contents"
    (template / "MacOS").mkdir(parents=True, exist_ok=True)
    info = dict(
        CFBundleIdentifier="org.baldur.BaldurMetalGL",
        CFBundleExecutable="BaldurMetalGL",
        CFBundlePackageType="BNDL",
        CFBundleVersion="1",
        CFBundleShortVersionString="1",
        NSPrincipalClass="BaldurMetalGLDevice",
        CFBundleSupportedPlatforms=["MacOSX"],
        LSMinimumSystemVersion="14.0",
    )
    (template / "Info.plist").write_bytes(plistlib.dumps(info))

    darling = runpy.run_path(str(SUPPORT / "darling.py"))
    # darling.linker_tools checks cltools + appleclang image; pass noop stage_file since tools are already staged.
    def _already_staged(pin, inputs, dest):
        if not Path(dest).is_file():
            sys.exit(f"Missing staged tool: {dest}")

    with darling["linker"](xnu_build, REPO_ROOT.parent / "inputs", _already_staged) as link_service:
        compile_and_link = f"""
set -euo pipefail
SDK=/build/{sdk_rel}
/usr/lib/llvm-21/bin/clang++ \
  -target arm64e-apple-macos14.0 -isysroot "$SDK" \
  -fobjc-arc -O2 -std=c++17 -Wall -Wextra -Werror \
  -Wno-deprecated-declarations -Wno-unused-parameter \
  -c -x objective-c++ \
  -I /project/userland/metal/baldur-gl \
  /project/userland/metal/baldur-gl/BaldurMetalGL.mm \
  -o /build/baldur-metal-gl/BaldurMetalGL.o

/project/tools/build-support/darwin-ld \
  -arch arm64e -platform_version macos 14.0 26.1 \
  -syslibroot "$SDK" \
  -F /build/builder/overlay/metal/frameworks \
  -F "$SDK/System/Library/PrivateFrameworks" \
  -bundle -dead_strip -S \
  -o /build/baldur-metal-gl/BaldurMetalGL \
  /build/baldur-metal-gl/BaldurMetalGL.o \
  -framework Foundation -framework Metal -framework IOSurface \
  -framework IOKit -framework CoreFoundation -framework IOGPU \
  -lobjc -lc++ -lSystem

rm -rf /build/baldur-metal-gl/BaldurMetalGL.bundle
cp -R /build/baldur-metal-gl/template/BaldurMetalGL.bundle /build/baldur-metal-gl/BaldurMetalGL.bundle
cp /build/baldur-metal-gl/BaldurMetalGL /build/baldur-metal-gl/BaldurMetalGL.bundle/Contents/MacOS/BaldurMetalGL
chmod 0755 /build/baldur-metal-gl/BaldurMetalGL.bundle/Contents/MacOS/BaldurMetalGL
/build/graphics-tools/rcodesign sign /build/baldur-metal-gl/BaldurMetalGL.bundle
/usr/lib/llvm-21/bin/llvm-objdump --macho --private-header /build/baldur-metal-gl/BaldurMetalGL.bundle/Contents/MacOS/BaldurMetalGL | head -n 12
"""
        run(
            "docker", "run", "--rm", "--network", "none", "--platform", "linux/amd64",
            "--user", f"{os.getuid()}:{os.getgid()}",
            "-v", f"{xnu_build}:/build",
            "-v", f"{XNU_KIT}:/project:ro",
            "-v", f"{link_service}:/link-service",
            "-w", "/build/baldur-metal-gl",
            KIT_IMAGE, "bash", "-c", compile_and_link,
        )

    built = work / "BaldurMetalGL.bundle"
    if out_bundle.exists():
        shutil.rmtree(out_bundle)
    out_bundle.parent.mkdir(parents=True, exist_ok=True)
    shutil.copytree(built, out_bundle)
    bin_path = out_bundle / "Contents/MacOS/BaldurMetalGL"
    print(f"READY: {out_bundle} ({bin_path.stat().st_size} B)")


if __name__ == "__main__":
    main()
