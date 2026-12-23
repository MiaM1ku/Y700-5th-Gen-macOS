#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build Lenovo Legion Y700 5th Gen (TB-323FU / baldur) pure-EDK2 SM8850 UEFI FD
# and repack into a locked-BL (efisp) compatible 96 MiB Android Boot v4 image.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WORKSPACE="$(cd "$ROOT/.." && pwd)"
RAM_GB="${BALDUR_RAM_GB:-16}"
POSITIONAL=()
while [[ $# -gt 0 ]]; do
  case "$1" in
    --ram-gb)
      RAM_GB="$2"
      shift 2
      ;;
    --ram-gb=*)
      RAM_GB="${1#*=}"
      shift
      ;;
    *)
      POSITIONAL+=("$1")
      shift
      ;;
  esac
done
if [[ "$RAM_GB" != "16" && "$RAM_GB" != "12" ]]; then
  echo "ERROR: unsupported --ram-gb '$RAM_GB' (expected 16 or 12)" >&2
  exit 1
fi
RAM_SUFFIX=""
if [[ "$RAM_GB" == "12" ]]; then
  RAM_SUFFIX="-12gb"
fi
WORK="${POSITIONAL[0]:-$ROOT/build/uefi}"
# Always prefer the target device's own live boot backup (boot_b.img) so AVB rollback index & vbmeta match!
if [[ -n "${POSITIONAL[1]:-}" ]]; then
  STOCK_BOOT="${POSITIONAL[1]}"
elif [[ -f "$WORKSPACE/boot_b.img" ]]; then
  STOCK_BOOT="$WORKSPACE/boot_b.img"
else
  STOCK_BOOT="$WORKSPACE/stock_rom/extracted/boot.img"
fi
IMAGE_TAG="baldur-uefi-build:ubuntu2404"
mkdir -p "$WORK"

echo "[1/4] Validating baldur board contract & UEFI memory map..."
python3 "$ROOT/tools/check-board-contract.py"

if [[ ! -d "$WORK/Mu-Silicium/.git" ]]; then
  echo "[2/4] Cloning Project-Silicium/Mu-Silicium (recursive, depth 1)..."
  git clone --recursive --depth 1 https://github.com/Project-Silicium/Mu-Silicium.git "$WORK/Mu-Silicium"
else
  echo "[2/4] Reusing existing Mu-Silicium checkout at $WORK/Mu-Silicium"
fi

PROXY_ENV=()
BUILD_PROXY_ARGS=()
if [[ -n "${http_proxy:-}" || -n "${https_proxy:-}" ]]; then
  PROXY_ENV=(--network host -e "http_proxy=${http_proxy:-}" -e "https_proxy=${https_proxy:-}")
  BUILD_PROXY_ARGS=(--network host --build-arg "http_proxy=${http_proxy:-}" --build-arg "https_proxy=${https_proxy:-}")
elif ss -tln 2>/dev/null | grep -q ':7890 '; then
  PROXY_ENV=(--network host -e "http_proxy=http://127.0.0.1:7890" -e "https_proxy=http://127.0.0.1:7890")
  BUILD_PROXY_ARGS=(--network host --build-arg "http_proxy=http://127.0.0.1:7890" --build-arg "https_proxy=http://127.0.0.1:7890")
fi

if ! docker image inspect "$IMAGE_TAG" >/dev/null 2>&1; then
  echo "[3/4] Building cached Docker toolchain image $IMAGE_TAG..."
  docker build "${BUILD_PROXY_ARGS[@]}" -t "$IMAGE_TAG" - <<'DOCKERFILE'
FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update -qq && apt-get install -y -qq \
    git build-essential uuid-dev nasm acpica-tools \
    python3 python3-venv python3-pip clang lld llvm \
    gcc-aarch64-linux-gnu libfuse3-dev && \
    rm -rf /var/lib/apt/lists/* && \
    git config --global --add safe.directory "*"
DOCKERFILE
else
  echo "[3/4] Reusing cached Docker toolchain image $IMAGE_TAG"
fi

echo "[4/4] Overlaying baldurPkg (RAM=${RAM_GB}GB), compiling DEBUG_CLANGPDB, and repacking v4 boot image..."
mkdir -p "$WORK/Mu-Silicium/Platforms/Lenovo" "$WORK/Mu-Silicium/Resources/DTBs"
rm -rf "$WORK/Mu-Silicium/Platforms/Lenovo/baldurPkg"
cp -r "$ROOT/firmware/baldur/Platforms/Lenovo/baldurPkg" "$WORK/Mu-Silicium/Platforms/Lenovo/baldurPkg"
cp "$ROOT/firmware/baldur/Resources/Configs/baldur.toml" "$WORK/Mu-Silicium/Resources/Configs/baldur.toml"
cp "$ROOT/firmware/baldur/Resources/DTBs/baldur.dtb" "$WORK/Mu-Silicium/Resources/DTBs/baldur.dtb"

docker run --rm \
  "${PROXY_ENV[@]}" \
  -e "BALDUR_RAM_GB=${RAM_GB}" \
  -e "RAM_SUFFIX=${RAM_SUFFIX}" \
  -v "$WORK:/work" \
  -w /work \
  "$IMAGE_TAG" \
  bash -c '
    set -euo pipefail
    D=/work/Mu-Silicium/Mu_Basecore/BaseTools/Bin/mu_nasm_extdep
    mkdir -p "$D/Linux-x86-64"
    echo "version: 20016.1.1" > "$D/extdep_state.yaml"
    ln -sf /usr/bin/nasm /usr/bin/ndisasm "$D/Linux-x86-64/" 2>/dev/null || true
    if [[ ! -d /work/venv ]]; then
      python3 -m venv /work/venv
      /work/venv/bin/pip install -q -r /work/Mu-Silicium/pip-requirements.txt
    fi
    source /work/venv/bin/activate
    cd /work/Mu-Silicium
    # Force MemoryMapLib + Sec rebuild when switching BALDUR_RAM_GB so stale objects are never reused.
    rm -rf Build/baldurPkg/DEBUG_CLANGPDB/AARCH64/baldurPkg/Library/MemoryMapLib \
           Build/baldurPkg/DEBUG_CLANGPDB/AARCH64/SiliciumPkg/Sec
    stuart_update -c Platforms/Lenovo/baldurPkg/DeviceBuild.py
    python3 build_uefi.py -d baldur -r DEBUG
    fd=Build/baldurPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd
    shim=Build/baldurPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd-bootshim
    test "$(stat -c %s "$fd")" -eq $((0x300000))
    cp "$fd" "/work/SILICIUM_UEFI${RAM_SUFFIX}.fd"
    cp "$shim" "/work/SILICIUM_UEFI${RAM_SUFFIX}.fd-bootshim"
    sha256sum "/work/SILICIUM_UEFI${RAM_SUFFIX}.fd" "/work/SILICIUM_UEFI${RAM_SUFFIX}.fd-bootshim"
  '

# Patch BootShim ARM64 Linux Image header (text_offset=0, image_size=0x310000, flags=0xa)
python3 - "$WORK/SILICIUM_UEFI${RAM_SUFFIX}.fd-bootshim" "$WORK/baldur-uefi-kernel${RAM_SUFFIX}.img" <<'PYEOF'
import struct, sys
from pathlib import Path
buf = bytearray(Path(sys.argv[1]).read_bytes())
struct.pack_into("<QQQ", buf, 8, 0x0, 0x310000, 0xa)
Path(sys.argv[2]).write_bytes(buf)
print(f"Patched ARM64 header -> {sys.argv[2]} ({len(buf)} B)")
PYEOF
sha256sum "$WORK/baldur-uefi-kernel${RAM_SUFFIX}.img"

if [[ -f "$STOCK_BOOT" && -f "$WORKSPACE/tb323fu-linux/tools/boot-repack-kernel.py" ]]; then
  python3 "$WORKSPACE/tb323fu-linux/tools/boot-repack-kernel.py" \
    "$STOCK_BOOT" \
    "$WORK/baldur-uefi-kernel${RAM_SUFFIX}.img" \
    "$WORK/boot-baldur-uefi-v4${RAM_SUFFIX}.img"
  sha256sum "$WORK/boot-baldur-uefi-v4${RAM_SUFFIX}.img"
  ls -lh "$WORK/boot-baldur-uefi-v4${RAM_SUFFIX}.img"
else
  echo "WARN: stock boot.img not found at $STOCK_BOOT; skipped v4 repack"
fi
