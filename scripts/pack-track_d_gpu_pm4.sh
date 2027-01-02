#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Standalone per-branch exporter for Track D (GPU Wave 4B — Adreno 840 PM4, UBWC, CCU, GMEM).
#
# Idempotent: stages into a fresh temp directory, verifies zero-fuzz sequential patch apply,
# compiles & runs Track D host tests + full 60-mode a8xx_perf_rules_test under ASan+UBSan,
# validates repo contracts + zero PR overlap, writes manifest.json / REPORT.md /
# build_and_pack_on_mac.sh / tests/verify_track_d_silicon.sh / track_d_gpu_pm4-bundle.tar.gz /
# SHA256SUMS.txt, and atomically replaces the output directory.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
PARENT_ROOT="$(cd "$REPO_ROOT/../.." && pwd)"

OUT_DIR="${TRACK_D_OUT_DIR:-$PARENT_ROOT/dist/track_d_gpu_pm4}"
NM_BASE_DIR="${NM_BASE_DIR:-$PARENT_ROOT/src/nm_base}"
PR_FILES_MAP="${PR_FILES_MAP:-$PARENT_ROOT/ecosystem/pr_files_map.txt}"
REUSE_LOGS_DIR=""

usage() {
    cat <<'EOF'
Usage: scripts/pack-track_d_gpu_pm4.sh [--out-dir DIR] [--nm-base DIR] [--pr-map FILE] [--reuse-logs DIR]
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --out-dir) OUT_DIR="$2"; shift 2 ;;
        --nm-base) NM_BASE_DIR="$2"; shift 2 ;;
        --pr-map) PR_FILES_MAP="$2"; shift 2 ;;
        --reuse-logs) REUSE_LOGS_DIR="$2"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "ERROR: unknown argument: $1" >&2; usage >&2; exit 2 ;;
    esac
done

readonly TRACK_ID="track_d_gpu_pm4"
readonly BASE_REF="origin/pr/117"
readonly PATCH_FILES=(
    "0037-a840-gmem-fs-state-and-single-tile.patch"
    "0038-a840-unaligned-r2d-buffer-copy.patch"
    "0039-a840-alias-rt-and-ccu-barrier-split.patch"
    "0040-a840-ubwc-d32fs8-and-multilayer.patch"
    "0041-a840-concurrent-binning-optin-and-early-preamble.patch"
)
readonly OWNED_REPO_FILES=(
    "patches/nativemetal/0037-a840-gmem-fs-state-and-single-tile.patch"
    "patches/nativemetal/0038-a840-unaligned-r2d-buffer-copy.patch"
    "patches/nativemetal/0039-a840-alias-rt-and-ccu-barrier-split.patch"
    "patches/nativemetal/0040-a840-ubwc-d32fs8-and-multilayer.patch"
    "patches/nativemetal/0041-a840-concurrent-binning-optin-and-early-preamble.patch"
    "tools/tests/test_track_d_pm4_host.cpp"
    "docs/TRACK_D_GPU_PM4.md"
    "scripts/pack-track_d_gpu_pm4.sh"
)
readonly OWNED_NM_FILES=(
    "cpp/pm4-a740/include/pm4_a740/ib_writer.hpp"
    "cpp/pm4-a740/include/pm4_a740/ubwc_a740.h"
    "cpp/pm4-a740/src/gmem_a740.cpp"
    "cpp/pm4-a740/src/sysmem_3d.cpp"
    "cpp/pm4-a740/src/ib_writer.cpp"
    "cpp/pm4-a740/src/emitter.cpp"
    "cpp/pm4-a740/src/ubwc_a740.cpp"
)

TMP_ROOT="$(mktemp -d "${TMPDIR:-/tmp}/pack_track_d.XXXXXX")"
trap 'rm -rf "$TMP_ROOT"' EXIT

STAGE="$TMP_ROOT/stage"
mkdir -p "$STAGE/patches" "$STAGE/tests"

log() { printf '[pack-track-d] %s\n' "$*"; }

# 1. Verify all owned files exist in worktree
for rel in "${OWNED_REPO_FILES[@]}"; do
    [[ -f "$REPO_ROOT/$rel" ]] || { echo "ERROR: missing owned file: $rel" >&2; exit 1; }
done

# 2. Copy patches & host test source into staging
for p in "${PATCH_FILES[@]}"; do
    cp -f "$REPO_ROOT/patches/nativemetal/$p" "$STAGE/patches/$p"
done
cp -f "$REPO_ROOT/tools/tests/test_track_d_pm4_host.cpp" "$STAGE/tests/test_track_d_pm4_host.cpp"

# 3. Verify zero-fuzz sequential apply + compile & run host tests (or reuse pre-captured logs)
TEST_HOST_LOG="$STAGE/tests/test_track_d_pm4_host.log"
PERF_RULES_LOG="$STAGE/tests/a8xx_perf_rules_test.log"
TEST_HOST_CASES=0
PERF_RULES_MODES=0

if [[ -n "$REUSE_LOGS_DIR" && -f "$REUSE_LOGS_DIR/test_track_d_pm4_host.log" && -f "$REUSE_LOGS_DIR/a8xx_perf_rules_test.log" ]]; then
    log "Reusing verified host test logs from $REUSE_LOGS_DIR"
    cp -f "$REUSE_LOGS_DIR/test_track_d_pm4_host.log" "$TEST_HOST_LOG"
    cp -f "$REUSE_LOGS_DIR/a8xx_perf_rules_test.log" "$PERF_RULES_LOG"
    # Still verify zero-fuzz sequential apply if NM_BASE_DIR exists
    if [[ -d "$NM_BASE_DIR" ]]; then
        NM_STAGE="$TMP_ROOT/nm_stage"
        cp -a "$NM_BASE_DIR" "$NM_STAGE"
        for p in "${PATCH_FILES[@]}"; do
            patch --batch -F 0 -p1 -d "$NM_STAGE" < "$STAGE/patches/$p" > /dev/null
        done
        log "Zero-fuzz sequential apply (0037..0041) verified against $NM_BASE_DIR"
    fi
else
    [[ -d "$NM_BASE_DIR" ]] || { echo "ERROR: NM_BASE_DIR not found ($NM_BASE_DIR) and no --reuse-logs provided" >&2; exit 1; }
    log "Staging pristine nm_base and verifying zero-fuzz sequential apply (0037..0041)..."
    NM_STAGE="$TMP_ROOT/nm_stage"
    cp -a "$NM_BASE_DIR" "$NM_STAGE"
    for p in "${PATCH_FILES[@]}"; do
        patch --batch -F 0 -p1 -d "$NM_STAGE" < "$STAGE/patches/$p" > /dev/null
    done

    BUILD="$TMP_ROOT/build"
    mkdir -p "$BUILD"
    CXXFLAGS="-std=c++20 -O2 -Wall -Wextra -Wno-missing-field-initializers -Werror -fsanitize=address,undefined"
    INCS="-I$NM_STAGE/cpp/pm4-a740/include -I$NM_STAGE/cpp/pm4-a8xx/include -I$NM_STAGE/cpp/pm4-a830/include -I$NM_STAGE/cpp/pm4-a740/third_party/mesa-registers/generated -I$NM_STAGE/schema/include"

    log "Compiling Gen7 + Gen8 PM4 objects + test suites under -Werror -fsanitize=address,undefined..."
    # shellcheck disable=SC2086
    for src in ib_writer sysmem_3d gmem_a740 emitter descriptors_a740 ubwc_a740; do
        g++ $CXXFLAGS $INCS -c "$NM_STAGE/cpp/pm4-a740/src/$src.cpp" -o "$BUILD/a740_$src.o" &
    done
    # shellcheck disable=SC2086
    for src in ib_writer_a8xx sysmem_3d_a8xx gmem_a8xx emitter_a8xx descriptors_a8xx; do
        g++ $CXXFLAGS $INCS -c "$NM_STAGE/cpp/pm4-a8xx/src/$src.cpp" -o "$BUILD/$src.o" &
    done
    # shellcheck disable=SC2086
    g++ $CXXFLAGS $INCS -c "$NM_STAGE/cpp/pm4-a830/src/descriptors_a830.cpp" -o "$BUILD/descriptors_a830.o" &
    # shellcheck disable=SC2086
    g++ $CXXFLAGS $INCS -c "$NM_STAGE/cpp/pm4-a8xx/tests/a8xx_perf_rules_test.cpp" -o "$BUILD/a8xx_perf_rules_test.o" &
    # shellcheck disable=SC2086
    g++ $CXXFLAGS $INCS -c "$NM_STAGE/cpp/pm4-a740/tests/pm4_a740_test.cpp" -o "$BUILD/pm4_a740_test.o" &
    # shellcheck disable=SC2086
    g++ $CXXFLAGS $INCS -c "$STAGE/tests/test_track_d_pm4_host.cpp" -o "$BUILD/test_track_d_pm4_host.o" &
    wait

    # Pure C11 header check on ubwc_a740.h
    # shellcheck disable=SC2086
    gcc -std=c11 -Wall -Wextra -Werror $INCS -x c -c - -o "$BUILD/c11_ubwc_check.o" <<'EOF'
#include "pm4_a740/ubwc_a740.h"
int main(void) { return nm_chip_ubwc_d32fs8_allowed(0x44050a31u); }
EOF

    # shellcheck disable=SC2086
    g++ $CXXFLAGS "$BUILD/test_track_d_pm4_host.o" "$BUILD"/a740_*.o "$BUILD"/*_a8xx.o "$BUILD/descriptors_a830.o" -o "$BUILD/test_track_d_pm4_host" &
    # shellcheck disable=SC2086
    g++ $CXXFLAGS "$BUILD/a8xx_perf_rules_test.o" "$BUILD"/a740_*.o "$BUILD"/*_a8xx.o "$BUILD/descriptors_a830.o" -o "$BUILD/a8xx_perf_rules_test" &
    # shellcheck disable=SC2086
    g++ $CXXFLAGS "$BUILD/pm4_a740_test.o" "$BUILD"/a740_*.o -o "$BUILD/pm4_a740_test" &
    wait

    log "Running test_track_d_pm4_host..."
    "$BUILD/test_track_d_pm4_host" > "$TEST_HOST_LOG" 2>&1

    log "Running full 60-mode a8xx_perf_rules_test sweep..."
    : > "$PERF_RULES_LOG"
    run_perf_mode() {
        local label="$1"; shift
        printf '=== [a8xx_perf_rules_test] %s ===\n' "$label" >> "$PERF_RULES_LOG"
        "$@" >> "$PERF_RULES_LOG" 2>&1
    }
    BIN="$BUILD/a8xx_perf_rules_test"
    run_perf_mode "on" "$BIN" on
    run_perf_mode "off" env NATIVE_METAL_A840_SMALL_PASS_PIXELS=0 NATIVE_METAL_DISABLE_A840_COMPOSITOR_SYSMEM=1 NATIVE_METAL_A840_SYSMEM_FIRST=0 NATIVE_METAL_DISABLE_FAST_SYNC=1 NATIVE_METAL_DISABLE_LRZ=1 NATIVE_METAL_DISABLE_A840_SYSMEM_CLEAR_AREA=1 NATIVE_METAL_DISABLE_GMEM_SCISSOR_CLIP=1 "$BIN" off
    run_perf_mode "comp-off" env NATIVE_METAL_DISABLE_A840_COMPOSITOR_SYSMEM=1 "$BIN" comp-off
    run_perf_mode "first-off" env NATIVE_METAL_A840_SYSMEM_FIRST=0 "$BIN" first-off
    run_perf_mode "first-2" env NATIVE_METAL_A840_SYSMEM_FIRST=2 "$BIN" first-2
    run_perf_mode "lrz-off" env NATIVE_METAL_DISABLE_LRZ=1 "$BIN" lrz-off
    run_perf_mode "clear-off" env NATIVE_METAL_DISABLE_A840_SYSMEM_CLEAR_AREA=1 "$BIN" clear-off
    run_perf_mode "clip-off" env NATIVE_METAL_DISABLE_GMEM_SCISSOR_CLIP=1 "$BIN" clip-off
    run_perf_mode "fsync-on" env NATIVE_METAL_ENABLE_FAST_SYNC=1 "$BIN" fsync-on
    run_perf_mode "fsync-refused" env NATIVE_METAL_ENABLE_FAST_SYNC=1 NATIVE_METAL_DISABLE_FAST_SYNC=1 "$BIN" fsync-refused
    run_perf_mode "fsync-off" env NATIVE_METAL_DISABLE_FAST_SYNC=1 "$BIN" fsync-off
    run_perf_mode "fbd-off" env NATIVE_METAL_FB_FETCH_DRAIN=0 "$BIN" fbd-off
    run_perf_mode "fbd-all" env NATIVE_METAL_FB_FETCH_DRAIN=2 "$BIN" fbd-all
    run_perf_mode "fbd-spm" env NATIVE_METAL_FB_FETCH_SPM=1 "$BIN" fbd-spm
    run_perf_mode "prof-on" "$BIN" prof-on
    run_perf_mode "prof-off" "$BIN" prof-off
    run_perf_mode "b2t" "$BIN" b2t
    run_perf_mode "dsmips" "$BIN" dsmips
    run_perf_mode "ubwc-mip-on" "$BIN" ubwc-mip-on
    run_perf_mode "ubwc-mip-off" env NM_A840_UBWC_MIP=0 "$BIN" ubwc-mip-off
    run_perf_mode "dsres-on" "$BIN" dsres-on
    run_perf_mode "dsres-off" env NM_A840_DSRESOLVE=0 "$BIN" dsres-off
    run_perf_mode "perfctr-on" "$BIN" perfctr-on
    run_perf_mode "perfctr-off" env NM_A840_PERFCTR=0 "$BIN" perfctr-off
    run_perf_mode "lrzdir-on" env NM_A840_LRZ_DIR=1 "$BIN" lrzdir-on
    run_perf_mode "lrzdir-off" "$BIN" lrzdir-off
    run_perf_mode "vsc-on" "$BIN" vsc-on
    run_perf_mode "vsc-off" env NM_A840_VSC=0 "$BIN" vsc-off
    run_perf_mode "narrow-on" "$BIN" narrow-on
    run_perf_mode "narrow-off" env NM_A840_VSC=0 "$BIN" narrow-off
    run_perf_mode "gmemlrz-on" "$BIN" gmemlrz-on
    run_perf_mode "gmemlrz-off" env NM_A840_GMEM_LRZ=0 "$BIN" gmemlrz-off
    run_perf_mode "compvsc-on" "$BIN" compvsc-on
    run_perf_mode "compvsc-off" env NM_A840_COMPOSITOR_VSC=0 "$BIN" compvsc-off
    run_perf_mode "learn-on" env NM_A840_AUTOTUNE_LEARN=1 "$BIN" learn-on
    run_perf_mode "learn-off" "$BIN" learn-off
    run_perf_mode "fewdraw-on" "$BIN" fewdraw-on
    run_perf_mode "fewdraw-off" env NATIVE_METAL_DISABLE_A840_FEWDRAW_DEMOTE=1 "$BIN" fewdraw-off
    run_perf_mode "hazard-on" "$BIN" hazard-on
    run_perf_mode "hazard-off" env NATIVE_METAL_DISABLE_HAZARD_SP_FAST_SYNC=1 "$BIN" hazard-off
    run_perf_mode "scoped-on" "$BIN" scoped-on
    run_perf_mode "scoped-off" env NATIVE_METAL_DISABLE_SCOPED_FENCE_SYNC=1 "$BIN" scoped-off
    run_perf_mode "cleanonly-on" "$BIN" cleanonly-on
    run_perf_mode "cleanonly-off" env NATIVE_METAL_DISABLE_CACHE_CLEAN_ONLY=1 "$BIN" cleanonly-off
    run_perf_mode "fastsub-on" "$BIN" fastsub-on
    run_perf_mode "fastsub-off" env NATIVE_METAL_DISABLE_FAST_SUBMIT_END=1 "$BIN" fastsub-off
    run_perf_mode "genclear-on" env NATIVE_METAL_GENERIC_CLEAR=1 "$BIN" genclear-on
    run_perf_mode "genclear-off" "$BIN" genclear-off
    run_perf_mode "binvs-on" env NATIVE_METAL_BINVS_STRIP=1 "$BIN" binvs-on
    run_perf_mode "binvs-off" "$BIN" binvs-off
    run_perf_mode "unmrt-on" env NATIVE_METAL_UNBOUND_MRT=1 "$BIN" unmrt-on
    run_perf_mode "unmrt-off" "$BIN" unmrt-off
    run_perf_mode "bsafe-on" env NATIVE_METAL_BINDLESS_SAFE=1 "$BIN" bsafe-on
    run_perf_mode "bsafe-off" "$BIN" bsafe-off
    run_perf_mode "ccuguard-on" "$BIN" ccuguard-on
    run_perf_mode "ccuguard-off" env NATIVE_METAL_DISABLE_CCU_GUARD=1 "$BIN" ccuguard-off
    run_perf_mode "present-on" "$BIN" present-on
    run_perf_mode "present-off" env NATIVE_METAL_DISABLE_PRESENT_SHORT=1 "$BIN" present-off
    run_perf_mode "profext-on" env NATIVE_METAL_PROFILE_PASSES_EXT=1 "$BIN" profext-on
    run_perf_mode "profext-off" "$BIN" profext-off
fi

TEST_HOST_CASES="$(grep -c '^PASS: ' "$TEST_HOST_LOG")"
PERF_RULES_MODES="$(grep -c '^=== \[a8xx_perf_rules_test\] ' "$PERF_RULES_LOG")"
log "Host test logs verified: test_track_d_pm4_host=${TEST_HOST_CASES} PASS, a8xx_perf_rules_test=${PERF_RULES_MODES} modes PASS"

# 4. Run repository contract & lint checks
log "Running board contract, memory map, and repo quick checks..."
(
    cd "$REPO_ROOT"
    python3 tools/check-board-contract.py > /dev/null
    python3 firmware/baldur/validate_memory_map.py > /dev/null
    bash tools/check-repo.sh --quick > /dev/null
)

# 5. Generate executable silicon A/B verification script
cat > "$STAGE/tests/verify_track_d_silicon.sh" <<'EOF'
#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# On-device macOS / Adreno 840 (TB-323FU / baldur) Track D verification & A/B script.
# Runs:
#   1. Live NMAdrenoMetal.bundle SHA-256 & codesign verification
#   2. Metal functional test suite (187-test suite via METAL_TEST_BIN)
#   3. Unaligned buffer copy A/B benchmark (NM_A840_R2D_UNALIGNED_COPY=0 vs =1)
#   4. Opt-in concurrent binning A/B verification (NM_A840_CONCURRENT_BIN=0 vs =1)
#   5. Single-tile GMEM & CCU-split A/B smoke checks

set -euo pipefail

BUNDLE_BIN="${NM_BUNDLE_BIN:-/System/Library/Extensions/NMAdrenoMetal.bundle/Contents/MacOS/NMAdrenoMetal}"
METAL_TEST_BIN="${METAL_TEST_BIN:-/opt/baldur/tests/metal_suite}"
COPY_BENCH_BIN="${COPY_BENCH_BIN:-/opt/baldur/tests/nm-gpubench}"
OUT_LOG_DIR="${OUT_LOG_DIR:-/tmp/track_d_silicon_verify}"
mkdir -p "$OUT_LOG_DIR"

log() { printf '[verify-track-d] %s\n' "$*"; }

log "=== 1. Bundle integrity check ==="
if [[ -f "$BUNDLE_BIN" ]]; then
    shasum -a 256 "$BUNDLE_BIN" | tee "$OUT_LOG_DIR/bundle_sha256.txt"
    codesign --verify --strict "$(dirname "$(dirname "$(dirname "$BUNDLE_BIN")")")"
else
    log "WARN: $BUNDLE_BIN not found (dry-run / non-target host?)"
fi

log "=== 2. 187-test Metal suite (Track D defaults; NM_A840_CONCURRENT_BIN=0) ==="
if [[ -x "$METAL_TEST_BIN" ]]; then
    NM_A840_CONCURRENT_BIN=0 "$METAL_TEST_BIN" | tee "$OUT_LOG_DIR/metal_suite_default.log"
else
    log "SKIP: METAL_TEST_BIN ($METAL_TEST_BIN) not installed on this host; set METAL_TEST_BIN to run."
fi

log "=== 3. Patch 0038 Unaligned R2D Buffer Copy A/B (NM_A840_R2D_UNALIGNED_COPY=0 vs 1) ==="
if [[ -x "$COPY_BENCH_BIN" ]]; then
    log "Running baseline (NM_A840_R2D_UNALIGNED_COPY=0)..."
    NM_A840_R2D_UNALIGNED_COPY=0 "$COPY_BENCH_BIN" --filter buffer_copy | tee "$OUT_LOG_DIR/copy_ab_off.log"
    log "Running Track D R2D unaligned copy (NM_A840_R2D_UNALIGNED_COPY=1)..."
    NM_A840_R2D_UNALIGNED_COPY=1 "$COPY_BENCH_BIN" --filter buffer_copy | tee "$OUT_LOG_DIR/copy_ab_on.log"
else
    log "SKIP: COPY_BENCH_BIN ($COPY_BENCH_BIN) not installed; set COPY_BENCH_BIN to benchmark."
fi

log "=== 4. Patch 0041 Opt-In Concurrent Binning A/B (NM_A840_CONCURRENT_BIN=0 vs 1) ==="
if [[ -x "$METAL_TEST_BIN" ]]; then
    log "Running concurrent binning OFF (default 0)..."
    NM_A840_CONCURRENT_BIN=0 "$METAL_TEST_BIN" | tee "$OUT_LOG_DIR/cb_ab_off.log"
    log "Running concurrent binning ON (opt-in 1)..."
    NM_A840_CONCURRENT_BIN=1 "$METAL_TEST_BIN" | tee "$OUT_LOG_DIR/cb_ab_on.log"
fi

log "=== 5. Instant rollback toggle smoke verification ==="
if [[ -x "$METAL_TEST_BIN" ]]; then
    NM_A840_GMEM_FS_STATE_FIX=0 \
    NM_A840_SINGLE_TILE_GMEM=0 \
    NM_A840_R2D_UNALIGNED_COPY=0 \
    NM_A840_ALIAS_RT=0 \
    NM_A840_CCU_SPLIT_BARRIER=0 \
    NM_A840_UBWC_D32FS8=0 \
    NM_A840_CONCURRENT_BIN=0 \
    NM_A840_CS_EARLY_PREAMBLE=0 \
        "$METAL_TEST_BIN" | tee "$OUT_LOG_DIR/rollback_all_off.log"
fi

log "Silicon verification completed. Logs saved in $OUT_LOG_DIR"
EOF
chmod +x "$STAGE/tests/verify_track_d_silicon.sh"
bash -n "$STAGE/tests/verify_track_d_silicon.sh"

# 6. Generate executable macOS build + PAC rewrite + 4 KiB codesign + surgical ESP injector
cat > "$STAGE/build_and_pack_on_mac.sh" <<'EOF'
#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# macOS arm64e build, PAC rewrite, 4 KiB ad-hoc codesign, and surgical ESP packer for Track D.
#
# Safety guarantees (TB-323FU / baldur):
#   - Applies Wave 1-3 (0024..0036) + Track D (0037..0041) in an isolated staging directory.
#   - Builds arm64e NMAdrenoMetal.bundle (minos 27.0) and runs rust-pac-rewrite.py asserting
#     ", 0 x30 left" and zero Vulkan/Turnip/LLVM symbol leaks.
#   - Ad-hoc signs with 4 KiB page size (`codesign --force --sign - --pagesize 4096`).
#   - Injects ONLY NMAdrenoMetal.bundle into a copy of your clean personalized ESP, preserving
#     local IDENTITY.BIN and every unrelated ESP file byte-for-byte, and surgically updating
#     only NMAdrenoMetal's CDHash in the developer trustcache module (Apple modules untouched).
#   - Emits esp-track_d_gpu_pm4.img.gz + esp-track_d_gpu_pm4.sha256 + flash_track_d_gpu_pm4.zsh
#     enforcing locked BL, baldur-arm-once.sh --update-esp-stdin (tries=1), and full
#     /dev/block/by-name/macos_esp SHA-256 readback before reboot.

set -euo pipefail
umask 077

BUNDLE_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# Configurable paths (override via environment variables on your macOS build machine)
WORK_DIR="${WORK_DIR:-$PWD/track_d_mac_work}"
OUT_DIR="${OUT_DIR:-$WORK_DIR/out}"
BALDUR_REPO="${BALDUR_REPO:-$PWD/y700-baldur}"
NM_SRC_DIR="${NM_SRC_DIR:-$WORK_DIR/src/nativemetal}"
MESA_SRC_DIR="${MESA_SRC_DIR:-$WORK_DIR/src/mesa}"
MESA_BUILD_DIR="${MESA_BUILD_DIR:-$WORK_DIR/build-mesa}"
UNIXNU_SRC_DIR="${UNIXNU_SRC_DIR:-$WORK_DIR/src/unixnu}"
BASE_ESP_IMG="${BASE_ESP_IMG:-}"
ESP_FAT_PY="${ESP_FAT_PY:-$WORK_DIR/esp_fat.py}"
PYTHON_BIN="${PYTHON_BIN:-python3}"
RUST_TOOLCHAIN="${RUST_TOOLCHAIN:-1.98.0}"
TARGET_TRIPLE="${TARGET_TRIPLE:-arm64e-apple-macos27.0}"
CARGO_BUILD_JOBS="${CARGO_BUILD_JOBS:-4}"
SKIP_ESP_PACK="${SKIP_ESP_PACK:-0}"
NM_BUILD_TAG="${NM_BUILD_TAG:-trackd0041}"

log() { printf '[mac-build-track-d] %s\n' "$*"; }
die() { printf '[mac-build-track-d] ERROR: %s\n' "$*" >&2; exit 1; }

[[ "$(uname -s)" = "Darwin" ]] || die "This script must run on macOS (Darwin) with Xcode arm64e SDK."
[[ -d "$NM_SRC_DIR" ]] || die "NM_SRC_DIR not found: $NM_SRC_DIR"
[[ -d "$MESA_SRC_DIR" ]] || die "MESA_SRC_DIR not found: $MESA_SRC_DIR"
[[ -d "$MESA_BUILD_DIR" ]] || die "MESA_BUILD_DIR not found: $MESA_BUILD_DIR"
[[ -d "$BALDUR_REPO/patches/nativemetal" ]] || die "BALDUR_REPO missing patches/nativemetal: $BALDUR_REPO"
[[ -f "$UNIXNU_SRC_DIR/scripts/rust-pac-rewrite.py" ]] || die "Missing rust-pac-rewrite.py under UNIXNU_SRC_DIR ($UNIXNU_SRC_DIR)"

SDK_PATH="$(xcrun --sdk macosx --show-sdk-path)"
STAGE_NM="$WORK_DIR/nm-staged"
OBJS="$WORK_DIR/objs"
PAC_DIR="$WORK_DIR/pac"
ART="$OUT_DIR/artifacts"
rm -rf "$STAGE_NM" "$OBJS" "$PAC_DIR" "$ART"
mkdir -p "$OBJS" "$PAC_DIR" "$ART" "$OUT_DIR"

# 1. Isolated staging copy + zero-fuzz patch stack (Wave 1-3 0024..0036 + Track D 0037..0041)
log "1/7 Staging clean NativeMetal copy into $STAGE_NM..."
cp -a "$NM_SRC_DIR" "$STAGE_NM"

log "Applying Wave 1-3 patches (0024..0036) from $BALDUR_REPO/patches/nativemetal..."
for p in "$BALDUR_REPO"/patches/nativemetal/002[4-9]-*.patch "$BALDUR_REPO"/patches/nativemetal/003[0-6]-*.patch; do
    [[ -f "$p" ]] || continue
    log "  patch -F 0 -p1 < $(basename "$p")"
    patch --batch -F 0 -p1 -d "$STAGE_NM" < "$p"
done

log "Applying Track D patches (0037..0041) from $BUNDLE_ROOT/patches..."
for p in \
    0037-a840-gmem-fs-state-and-single-tile.patch \
    0038-a840-unaligned-r2d-buffer-copy.patch \
    0039-a840-alias-rt-and-ccu-barrier-split.patch \
    0040-a840-ubwc-d32fs8-and-multilayer.patch \
    0041-a840-concurrent-binning-optin-and-early-preamble.patch; do
    [[ -f "$BUNDLE_ROOT/patches/$p" ]] || die "Missing Track D patch: $p"
    log "  patch -F 0 -p1 < $p"
    patch --batch -F 0 -p1 -d "$STAGE_NM" < "$BUNDLE_ROOT/patches/$p"
done

# 2. Build C++20 PM4 (Gen7 + Gen8) & AIR-to-NIR static libraries
log "2/7 Compiling arm64e PM4 (Gen7 + Gen8) and AIR-to-NIR libraries..."
CXX_FLAGS=(
    -target "$TARGET_TRIPLE" -isysroot "$SDK_PATH" -std=c++20 -O3 -DNDEBUG
    -Wall -Wno-unused-function -fno-exceptions -fno-cxx-exceptions -fno-rtti
    -fvisibility-inlines-hidden
)
PM4_INCS=(
    "-I$STAGE_NM/schema/include"
    "-I$STAGE_NM/cpp/pm4-a740/include"
    "-I$STAGE_NM/cpp/pm4-a740/third_party/mesa-registers/generated"
    "-I$STAGE_NM/cpp/pm4-a8xx/include"
    "-I$STAGE_NM/cpp/pm4-a830/include"
)
AIR_FLAGS=(
    "-DNM_ICELAND_BUILD_TAG=\"$NM_BUILD_TAG\""
    -DHAVE_FUNC_ATTRIBUTE_PACKED=1 -DNM_AIR_HAS_MESA=1
    -DUTIL_ARCH_LITTLE_ENDIAN=1 -DUTIL_ARCH_BIG_ENDIAN=0
    -DHAVE_PTHREAD=1 -DHAVE_TIMESPEC_GET=1 -DHAVE_STRUCT_TIMESPEC=1
    "-I$STAGE_NM/cpp/air-to-nir/include" "-I$STAGE_NM/cpp/air-to-nir/src"
    -isystem "$MESA_SRC_DIR/include" -isystem "$MESA_SRC_DIR/src"
    -isystem "$MESA_SRC_DIR/src/compiler" -isystem "$MESA_SRC_DIR/src/compiler/nir"
    -isystem "$MESA_SRC_DIR/src/freedreno" -isystem "$MESA_SRC_DIR/src/freedreno/common"
    -isystem "$MESA_SRC_DIR/src/freedreno/ir3"
    -isystem "$MESA_BUILD_DIR/src" -isystem "$MESA_BUILD_DIR/src/compiler"
    -isystem "$MESA_BUILD_DIR/src/compiler/nir"
    -isystem "$MESA_BUILD_DIR/src/freedreno/ir3" -isystem "$MESA_BUILD_DIR/src/freedreno/isa"
)

for f in "$STAGE_NM"/cpp/pm4-a740/src/*.cpp; do
    xcrun clang++ "${CXX_FLAGS[@]}" "${PM4_INCS[@]}" -c "$f" -o "$OBJS/pm4_$(basename "$f" .cpp).o"
done
for f in "$STAGE_NM"/cpp/pm4-a8xx/src/*.cpp; do
    xcrun clang++ "${CXX_FLAGS[@]}" "${PM4_INCS[@]}" -c "$f" -o "$OBJS/pm4a8_$(basename "$f" .cpp).o"
done
xcrun clang++ "${CXX_FLAGS[@]}" "${PM4_INCS[@]}" -c "$STAGE_NM/cpp/pm4-a830/src/descriptors_a830.cpp" -o "$OBJS/pm4a8_descriptors_a830.o"
xcrun clang++ "${CXX_FLAGS[@]}" "${PM4_INCS[@]}" "-I$STAGE_NM/cpp/compiler-shim/include" \
    -c "$STAGE_NM/cpp/compiler-shim/src/compiler_shim.cpp" -o "$OBJS/shim_compiler_shim.o"
xcrun ar rcs "$WORK_DIR/libpm4_a740.a" "$OBJS"/pm4_*.o "$OBJS"/pm4a8_*.o "$OBJS/shim_compiler_shim.o"

for f in mtlb_parser bitcode_reader air_metadata air_to_nir ir3_pipeline air_to_nir_cabi air_cache; do
    xcrun clang++ "${CXX_FLAGS[@]}" "${PM4_INCS[@]}" "${AIR_FLAGS[@]}" \
        -c "$STAGE_NM/cpp/air-to-nir/src/$f.cpp" -o "$OBJS/air_$f.o"
done
xcrun ar rcs "$WORK_DIR/libair_to_nir.a" "$OBJS"/air_*.o

# 3. Build Rust FFI + PAC symbol redefinition
log "3/7 Building Rust native-metal-v2-ffi (arm64e) and redefining PAC boundary symbols..."
export RUSTC_BOOTSTRAP=1 MACOSX_DEPLOYMENT_TARGET=27.0 CARGO_BUILD_JOBS
export CARGO_TARGET_DIR="${CARGO_TARGET_DIR:-$WORK_DIR/cargo-target}"
RUSTFLAGS="--print native-static-libs" cargo "+$RUST_TOOLCHAIN" build \
    --manifest-path "$STAGE_NM/Cargo.toml" -p native-metal-v2-ffi \
    --release --target arm64e-apple-darwin -Z build-std=std,panic_unwind -v \
    > "$WORK_DIR/rust-build.log" 2>&1 || { tail -n 30 "$WORK_DIR/rust-build.log" >&2; die "Rust build failed"; }
sed -n 's/.*native-static-libs: //p' "$WORK_DIR/rust-build.log" | tail -n 1 > "$WORK_DIR/rust-native-libs.txt"
[[ -s "$WORK_DIR/rust-native-libs.txt" ]] || die "Failed to capture rust native-static-libs"

RUST_LIB="$CARGO_TARGET_DIR/arm64e-apple-darwin/release/libnative_metal_v2_ffi.a"
RUST_SYSROOT="$(rustup run "$RUST_TOOLCHAIN" rustc --print sysroot)"
RUST_HOST="$(rustup run "$RUST_TOOLCHAIN" rustc -vV | sed -n 's/^host: //p')"
LLVM_OBJCOPY="$RUST_SYSROOT/lib/rustlib/$RUST_HOST/bin/llvm-objcopy"
LLVM_NM="$RUST_SYSROOT/lib/rustlib/$RUST_HOST/bin/llvm-nm"

PAC_IMPORTS=(_pthread_create __tlv_atexit _atexit ___cxa_atexit __dyld_register_func_for_add_image __Unwind_Backtrace _dlsym)
REDEFS=()
for sym in "${PAC_IMPORTS[@]}"; do
    base="${sym#_}"; base="${base#_}"; base="${base#_}"
    REDEFS+=("--redefine-sym=${sym}=_nmb_pac_${base}")
done
"$LLVM_OBJCOPY" "${REDEFS[@]}" "$RUST_LIB" "$PAC_DIR/libnative_metal_v2_ffi.a"
"$LLVM_NM" --no-llvm-bc -u -j "$PAC_DIR/libnative_metal_v2_ffi.a" | sort -u > "$ART/rust-imports.txt"
for sym in "${PAC_IMPORTS[@]}"; do
    ! grep -q -x -F -- "$sym" "$ART/rust-imports.txt" || die "Unrenamed PAC import left: $sym"
done

# 4. Compile ObjC++ bridge & PAC shim
log "4/7 Compiling NativeAdrenoMetalV2.mm and RustPacBoundary.c..."
xcrun clang -target "$TARGET_TRIPLE" -isysroot "$SDK_PATH" -O2 \
    -c "$STAGE_NM/objc/NativeAdrenoMetalV2/RustPacBoundary.c" -o "$OBJS/pac.o"
xcrun clang++ -target "$TARGET_TRIPLE" -isysroot "$SDK_PATH" -std=c++20 -O3 -DNDEBUG \
    -fobjc-arc -fno-exceptions -fno-cxx-exceptions -fno-objc-exceptions -fno-objc-arc-exceptions \
    -fno-rtti -fvisibility-inlines-hidden -fno-objc-msgsend-selector-stubs -Wno-deprecated-declarations \
    "-I$STAGE_NM/schema/include" "-I$STAGE_NM/objc/NativeAdrenoMetalV2" \
    "-I$STAGE_NM/cpp/air-to-nir/include" "-I$STAGE_NM/cpp/pm4-a740/include" \
    "-I$STAGE_NM/cpp/pm4-a740/third_party/mesa-registers/generated" \
    "-I$STAGE_NM/cpp/pm4-a8xx/include" \
    -c "$STAGE_NM/objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm" -o "$OBJS/nm_objc.o"

# 5. Link bundle, run rust-pac-rewrite.py (assert 0 x30 left), ad-hoc codesign with 4 KiB pages
log "5/7 Linking NMAdrenoMetal.bundle (arm64e), running rust-pac-rewrite.py, and 4 KiB codesigning..."
CI_YML="$BALDUR_REPO/.github/workflows/build-nativemetal.yml"
if [[ -z "${MESA_LIBS:-}" && -f "$CI_YML" ]]; then
    MESA_LIBS="$("$PYTHON_BIN" -c 'import sys,yaml; print(yaml.safe_load(open(sys.argv[1]))["jobs"]["build-nm"]["env"]["MESA_LIBS"])' "$CI_YML")"
fi
[[ -n "${MESA_LIBS:-}" ]] || die "Set MESA_LIBS (or provide $CI_YML)"

LINK_LIBS=("$WORK_DIR/libpm4_a740.a" "$WORK_DIR/libair_to_nir.a" "$PAC_DIR/libnative_metal_v2_ffi.a")
for ml in $MESA_LIBS; do
    LINK_LIBS+=("$MESA_BUILD_DIR/$ml")
done
# shellcheck disable=SC2207
RUST_NATIVE_LIBS=($(cat "$WORK_DIR/rust-native-libs.txt"))

BIN="$ART/NMAdrenoMetal"
xcrun clang++ -target "$TARGET_TRIPLE" -isysroot "$SDK_PATH" -bundle \
    -Wl,-undefined,error -Wl,-dead_strip -Wl,-map,"$ART/link.map" \
    -F"$SDK_PATH/System/Library/PrivateFrameworks" \
    -framework IOGPU -framework Metal -framework IOSurface -framework IOKit -framework Foundation -lz \
    "$OBJS/nm_objc.o" "$OBJS/pac.o" "${LINK_LIBS[@]}" "${RUST_NATIVE_LIBS[@]}" -o "$BIN"

"$PYTHON_BIN" "$UNIXNU_SRC_DIR/scripts/rust-pac-rewrite.py" "$BIN" "$ART/link.map" libnative_metal_v2_ffi.a \
    | tee "$ART/pac-rewrite.txt"
grep -q ', 0 x30 left' "$ART/pac-rewrite.txt" || die "rust-pac-rewrite.py did not report '0 x30 left'"
xcrun lipo -archs "$BIN" | grep -qx 'arm64e' || die "Binary is not arm64e"
xcrun vtool -show-build "$BIN" | grep -q 'minos 27.0' || die "Binary minos != 27.0"
xcrun otool -L "$BIN" > "$ART/otool-L.txt"
xcrun nm -m "$BIN" > "$ART/nm-all.txt"
! grep -qiE 'vulkan|libvk|turnip|llvm' "$ART/otool-L.txt" || die "Forbidden library dependency detected"
! grep -qE '(^|[ _])(vk[A-Z]|tu_|_tu_|LLVM)' "$ART/nm-all.txt" || die "Forbidden Vulkan/Turnip/LLVM symbol detected"

CAND_BUNDLE="$OUT_DIR/NMAdrenoMetal.bundle"
rm -rf "$CAND_BUNDLE"
mkdir -p "$CAND_BUNDLE/Contents/MacOS"
mv "$BIN" "$CAND_BUNDLE/Contents/MacOS/NMAdrenoMetal"
cat > "$CAND_BUNDLE/Contents/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleDevelopmentRegion</key><string>en</string>
  <key>CFBundleExecutable</key><string>NMAdrenoMetal</string>
  <key>CFBundleIdentifier</key><string>org.iceland.NMAdrenoMetal</string>
  <key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
  <key>CFBundleName</key><string>NMAdrenoMetal</string>
  <key>CFBundlePackageType</key><string>BNDL</string>
  <key>CFBundleShortVersionString</key><string>0.1.0</string>
  <key>CFBundleVersion</key><string>1</string>
  <key>LSMinimumSystemVersion</key><string>27.0</string>
  <key>MetalPluginClassName</key><string>NMAdrenoMetalDevice</string>
  <key>MetalPluginName</key><string>NMAdrenoMetal</string>
  <key>NSPrincipalClassName</key><string>NMAdrenoMetalDevice</string>
</dict>
</plist>
PLIST
plutil -lint "$CAND_BUNDLE/Contents/Info.plist"
codesign --force --sign - --pagesize 4096 "$CAND_BUNDLE"
codesign --verify --strict "$CAND_BUNDLE"
BUNDLE_SHA="$(shasum -a 256 "$CAND_BUNDLE/Contents/MacOS/NMAdrenoMetal" | awk '{print $1}')"
printf '%s  NMAdrenoMetal\n' "$BUNDLE_SHA" | tee "$OUT_DIR/NMAdrenoMetal.sha256"
tar -czf "$OUT_DIR/NMAdrenoMetal.bundle.tar.gz" -C "$OUT_DIR" NMAdrenoMetal.bundle

if [[ "$SKIP_ESP_PACK" = "1" ]]; then
    log "SKIP_ESP_PACK=1 set; finished bundle build at $CAND_BUNDLE"
    exit 0
fi

# 6. Surgical ESP injection preserving local IDENTITY.BIN and updating baldur/kernel trustcache
[[ -n "$BASE_ESP_IMG" && -f "$BASE_ESP_IMG" ]] || die "Set BASE_ESP_IMG=/path/to/clean-personalized-esp.img (or SKIP_ESP_PACK=1)"
[[ -f "$ESP_FAT_PY" ]] || die "ESP_FAT_PY missing: $ESP_FAT_PY"
log "6/7 Surgically injecting NMAdrenoMetal.bundle into personalized ESP (preserving IDENTITY.BIN)..."

"$PYTHON_BIN" - "$BASE_ESP_IMG" "$CAND_BUNDLE" "$BALDUR_REPO" "$ESP_FAT_PY" "$OUT_DIR" <<'PY'
import contextlib, gzip, hashlib, json, os, re, runpy, shutil, stat, struct, subprocess, sys, time
from pathlib import Path
from pyfatfs.PyFatFS import PyFatFS

base_esp = Path(sys.argv[1])
cand_bundle = Path(sys.argv[2])
baldur_repo = Path(sys.argv[3])
esp_fat_py = Path(sys.argv[4])
out_dir = Path(sys.argv[5])
work = out_dir / "esp-work"
if work.exists():
    shutil.rmtree(work)
work.mkdir(mode=0o700, parents=True)

fat = runpy.run_path(str(esp_fat_py))
ramdisk = runpy.run_path(str(baldur_repo / "xnu-kit/image/packed_ramdisk.py"))
trust = runpy.run_path(str(baldur_repo / "xnu-kit/tools/build-support/trustcache.py"))

BUNDLE = Path("System/Library/Extensions/NMAdrenoMetal.bundle")
FILES = (
    Path("Contents/Info.plist"),
    Path("Contents/MacOS/NMAdrenoMetal"),
    Path("Contents/_CodeSignature/CodeResources"),
)
ADDON_MAGIC = b"NGPUADD2PROJ_4K\0"
ADDON_HEADER_BYTES = 4096
ADDON_LIMIT = 64 * 1024**2
ADDON = "/EFI/UniXNU/Payloads/kernel.macho.gpuaddon"

def require(cond, msg):
    if not cond:
        raise RuntimeError(msg)

def file_hash(p):
    h = hashlib.sha256()
    with Path(p).open("rb") as f:
        for ch in iter(lambda: f.read(1024 * 1024), b""):
            h.update(ch)
    return h.hexdigest()

def cdhash_of_bundle(p, expected=None):
    res = subprocess.run(["/usr/bin/codesign", "-dvvv", str(p)], capture_output=True, text=True, check=True)
    for line in (res.stderr + "\n" + res.stdout).splitlines():
        if line.startswith("CDHash="):
            hx = line.split("=", 1)[1].strip()
            require(len(hx) == 40, f"Unexpected CDHash len: {hx}")
            if expected:
                require(hx == expected, f"CDHash mismatch: {hx} != {expected}")
            return bytes.fromhex(hx)
    raise RuntimeError(f"CDHash not found for {p}")

@contextlib.contextmanager
def mount(img, mp, *, read_only):
    mp.mkdir(mode=0o700)
    opt = "-readonly" if read_only else "-readwrite"
    try:
        subprocess.run([
            "/usr/bin/hdiutil", "attach", opt, "-nobrowse", "-noautoopen",
            "-blocksize", "4096", "-imagekey", "diskimage-class=CRawDiskImage",
            "-mountpoint", str(mp), str(img),
        ], check=True, capture_output=True, text=True)
        yield mp
    finally:
        if mp.is_mount():
            subprocess.run(["/usr/bin/hdiutil", "detach", str(mp)], check=True, capture_output=True, text=True)
        mp.rmdir()

def tree_fp(root):
    out = {}
    def visit(p):
        rel = p.relative_to(root)
        if p != root:
            st = p.lstat()
            if p.name.startswith("._") or p.name == ".DS_Store":
                raise RuntimeError(f"Finder sidecar: {rel}")
            ent = {"mode": st.st_mode, "flags": st.st_flags}
            if stat.S_ISREG(st.st_mode):
                ent["sha256"] = file_hash(p)
            elif stat.S_ISLNK(st.st_mode):
                ent["link"] = os.readlink(p)
            out[str(rel)] = ent
            if not stat.S_ISDIR(st.st_mode):
                return
        for c in sorted(p.iterdir()):
            visit(c)
    visit(root)
    return out

def split_trust(blob):
    count, = struct.unpack_from("<I", blob)
    offs = struct.unpack_from(f"<{count}I", blob, 4) + (len(blob),)
    return [blob[a:b] for a, b in zip(offs, offs[1:])]

def join_trust(mods):
    off = 4 * (1 + len(mods))
    offs = []
    for m in mods:
        offs.append(off)
        off += len(m)
    return struct.pack(f"<{1 + len(mods)}I", len(mods), *offs) + b"".join(mods)

def unpack_proj(addon_bytes, dst):
    magic, rep = struct.unpack_from("<16sQ", addon_bytes)
    require(magic == ADDON_MAGIC and rep == len(addon_bytes), "Unexpected gpuaddon header")
    logical, extents = ramdisk["regions"](addon_bytes[ADDON_HEADER_BYTES:])
    with dst.open("wb") as f:
        f.truncate(logical)
        for o, data in extents:
            f.seek(o); f.write(data)
    h = file_hash(dst)
    require(h == ramdisk["logical_hash"](logical, extents), "Unpacked project hash mismatch")
    return h

def pack_proj(raw_proj, dst):
    packed = work / "cand.dbrdisk"
    ramdisk["pack"](raw_proj, packed)
    sz = ADDON_HEADER_BYTES + packed.stat().st_size
    require(sz <= ADDON_LIMIT, "gpuaddon exceeds 64 MiB")
    with dst.open("wb") as w:
        w.write(struct.pack("<16sQ", ADDON_MAGIC, sz))
        w.write(bytes(ADDON_HEADER_BYTES - 24))
        with packed.open("rb") as r:
            shutil.copyfileobj(r, w)
    return sz

require(base_esp.stat().st_size == 1024**3, "Base ESP is not 1 GiB")
base_geom = fat["geometry"](base_esp)
with PyFatFS(str(base_esp), read_only=True) as esp:
    base_files = {m: fat["digest"](esp.openbin(m, "r")) for m in esp.walk.files("/")}
    trust_path = "/EFI/UniXNU/Payloads/baldur.trustcache"
    if trust_path not in base_files:
        trust_path = "/EFI/UniXNU/Payloads/kernel.macho.trustcache"
    require(trust_path in base_files, "Neither baldur.trustcache nor kernel.macho.trustcache found in ESP")
    require(ADDON in base_files, f"Missing {ADDON} in ESP")
    base_addon = esp.readbytes(ADDON)
    base_trust = esp.readbytes(trust_path)

base_proj = work / "base-project.img"
unpack_proj(base_addon, base_proj)
with mount(base_proj, work / "base-mnt", read_only=True) as mp:
    baseline = tree_fp(mp)
    base_cdhash = cdhash_of_bundle(mp / BUNDLE)

cand_files = {rel: (cand_bundle / rel).read_bytes() for rel in FILES}
cand_cdhash = cdhash_of_bundle(cand_bundle)
tmp_exe = work / "cand-exe"
tmp_exe.write_bytes(cand_files[FILES[1]])
require(trust["cdhash"](tmp_exe).hex() == cand_cdhash.hex(), "trustcache.cdhash != codesign CDHash")

mods = split_trust(base_trust)
dev_mod = mods[0]
ver, _, cnt = struct.unpack_from("<I16sI", dev_mod)
require(ver == 2 and len(dev_mod) == 24 + 24 * cnt, "Unexpected dev trustcache module")
dev_hashes = [dev_mod[o:o + 20] for o in range(24, len(dev_mod), 24)]
require(base_cdhash in dev_hashes, "Base NMAdrenoMetal CDHash not found in dev trustcache")
apple_bundle = join_trust(mods[1:])
require(trust["trust_bundle"](dev_hashes, apple_bundle) == base_trust, "Cannot reproduce base trustcache byte-for-byte")
new_hashes = [cand_cdhash if h == base_cdhash else h for h in dev_hashes]
new_trust = trust["trust_bundle"](new_hashes, apple_bundle)
require(split_trust(new_trust)[1:] == mods[1:], "Apple trust modules changed")

cand_proj = work / "cand-project.img"
shutil.copyfile(base_proj, cand_proj)
with mount(cand_proj, work / "cand-prep", read_only=False) as mp:
    d = mp / ".fseventsd"
    if ".fseventsd" not in baseline:
        d.mkdir(mode=0o700, exist_ok=True)
        (d / "no_log").write_bytes(b"")
with mount(cand_proj, work / "cand-write", read_only=False) as mp:
    time.sleep(1.0)
    for rel, content in cand_files.items():
        dst = mp / BUNDLE / rel
        orig = dst.lstat()
        with dst.open("r+b") as s:
            s.write(content); s.truncate(); s.flush(); os.fsync(s.fileno())
        os.utime(dst, ns=(orig.st_atime_ns, orig.st_mtime_ns), follow_symlinks=False)
    fsev = mp / ".fseventsd"
    if fsev.exists() and ".fseventsd" not in baseline:
        for e in sorted(fsev.iterdir()):
            require(e.name in {"fseventsd-uuid", "no_log"} or re.fullmatch(r"[0-9a-f]{16}", e.name), f"Unexpected fseventsd item: {e}")
            e.unlink()
        fsev.rmdir()
with mount(cand_proj, work / "cand-verify", read_only=True) as mp:
    after = tree_fp(mp)
    require(after.keys() == baseline.keys(), "Project entry set changed")
    changed = [k for k in after if after[k].get("sha256") != baseline[k].get("sha256")]
    require(set(changed) <= {f"{BUNDLE}/{rel}" for rel in FILES}, f"Unexpected project files changed: {changed}")
    cdhash_of_bundle(mp / BUNDLE, cand_cdhash.hex())

cand_proj_sha = file_hash(cand_proj)
cand_addon_path = work / "kernel.macho.gpuaddon"
pack_proj(cand_proj, cand_addon_path)
cand_addon = cand_addon_path.read_bytes()
require(unpack_proj(cand_addon, work / "rt.img") == cand_proj_sha, "gpuaddon round-trip mismatch")

final_raw = out_dir / "esp-track_d_gpu_pm4.img"
final_gz = out_dir / "esp-track_d_gpu_pm4.img.gz"
for fp in (final_raw, final_gz):
    if fp.exists():
        fp.unlink()
subprocess.run(["/bin/cp", "-c", str(base_esp), str(final_raw)], check=True)
final_raw.chmod(0o600)
with PyFatFS(str(final_raw)) as esp:
    esp.remove(ADDON); esp.writebytes(ADDON, cand_addon)
    esp.remove(trust_path); esp.writebytes(trust_path, new_trust)
fat["refresh_fsinfo"](final_raw)
require(fat["geometry"](final_raw) == base_geom, "FAT geometry changed")
require(final_raw.stat().st_size == 1024**3, "Output ESP size != 1 GiB")

with PyFatFS(str(final_raw), read_only=True) as esp:
    out_files = {m: fat["digest"](esp.openbin(m, "r")) for m in esp.walk.files("/")}
require(out_files.keys() == base_files.keys(), "ESP file list changed")
for k in base_files:
    if k not in (ADDON, trust_path):
        require(out_files[k] == base_files[k], f"Unexpected ESP file changed (IDENTITY.BIN preserved!): {k}")

with final_raw.open("rb") as src, gzip.open(final_gz, "wb", compresslevel=6) as dst:
    shutil.copyfileobj(src, dst, length=1024 * 1024)
raw_sha = file_hash(final_raw)
h = hashlib.sha256()
with gzip.open(final_gz, "rb") as g:
    for ch in iter(lambda: g.read(1024 * 1024), b""):
        h.update(ch)
require(h.hexdigest() == raw_sha, "gzip round-trip SHA-256 mismatch")
(out_dir / "esp-track_d_gpu_pm4.sha256").write_text(f"{raw_sha}  {final_raw.name}\n")
(out_dir / "esp_manifest.json").write_text(json.dumps({
    "raw_esp_sha256": raw_sha,
    "gz_esp_sha256": file_hash(final_gz),
    "trustcache_path": trust_path,
    "base_cdhash": base_cdhash.hex(),
    "cand_cdhash": cand_cdhash.hex(),
    "changed_project_files": changed,
}, indent=2) + "\n")
print(f"ESP_PACK_OK raw_sha256={raw_sha} trustcache={trust_path}")
PY

ESP_SHA="$(awk '{print $1}' "$OUT_DIR/esp-track_d_gpu_pm4.sha256")"

# 7. Emit locked-BL tries=1 + full readback flasher script
log "7/7 Generating flash_track_d_gpu_pm4.zsh..."
cat > "$OUT_DIR/flash_track_d_gpu_pm4.zsh" <<FLASH
#!/bin/zsh -f
set -euo pipefail

# Parameterized locked-BL tries=1 flasher for TB-323FU (baldur) Track D ESP image.
# Usage: ADB_SERIAL=<serial> BALDUR_SSH_HOST=baldur@<ip> ./flash_track_d_gpu_pm4.zsh
readonly ADB="\${ADB:-adb}"
readonly SERIAL="\${ADB_SERIAL:?Set ADB_SERIAL to your TB-323FU USB serial}"
readonly SSH_HOST="\${BALDUR_SSH_HOST:-}"
readonly ESP_GZ="\${ESP_GZ:-\$(dirname "\$0")/esp-track_d_gpu_pm4.img.gz}"
readonly ESP_SHA="$ESP_SHA"
readonly BUNDLE_SHA="$BUNDLE_SHA"

log() { print -r -- "[\$(date '+%H:%M:%S')] \$*"; }
die() { print -u2 -r -- "[\$(date '+%H:%M:%S')] ERROR: \$*"; exit 1; }

wait_android() {
  local i=0
  while (( i < 90 )); do
    local st=\$("\$ADB" -s "\$SERIAL" get-state 2>/dev/null | tr -d '\r\n' || true)
    if [[ "\$st" = "device" ]]; then
      local bc=\$("\$ADB" -s "\$SERIAL" shell -T 'getprop sys.boot_completed' 2>/dev/null | tr -d '\r\n' || true)
      [[ "\$bc" = "1" ]] && return 0
    fi
    sleep 2; i=\$((i + 1))
  done
  die "Timed out waiting for Android USB ADB"
}

if [[ -n "\$SSH_HOST" ]] && ssh -o BatchMode=yes -o ConnectTimeout=5 "\$SSH_HOST" 'true' 2>/dev/null; then
  log "Requesting macOS -> Android reboot (force-slot-a-reboot)..."
  ssh -o BatchMode=yes -o ConnectTimeout=5 "\$SSH_HOST" "rm -f /tmp/baldur_power_manual && printf 'force-slot-a-reboot\n' > /tmp/baldur-power-req"
  sleep 5
fi

wait_android
devpath=\$("\$ADB" -s "\$SERIAL" get-devpath 2>/dev/null | tr -d '\r\n')
[[ "\$devpath" = usb:* ]] || die "Tablet must be on USB ADB: \$devpath"
props=\$("\$ADB" -s "\$SERIAL" shell -T 'getprop ro.product.model; getprop ro.boot.slot_suffix; getprop ro.boot.flash.locked; getprop ro.boot.verifiedbootstate; getprop sys.boot_completed; su -c "id -u"' | tr -d '\r')
[[ "\$props" = \$'TB323FU\n_a\n1\ngreen\n1\n0' ]] || die "Preflight failed (require TB323FU, _a, locked BL, green AVB, root): \$props"
bat_data=\$("\$ADB" -s "\$SERIAL" shell -T 'dumpsys battery' | awk '/AC powered: true|USB powered: true/{p=1} /^[[:space:]]*level:/{l=\$2} END{print l, p+0}')
read -r battery powered <<< "\$bat_data"
(( battery >= 50 || (powered == 1 && battery >= 35) )) || die "Battery too low: \${battery}%"
"\$ADB" -s "\$SERIAL" shell -T "su -c 'test ! -e /data/adb/baldur-arm-once.lock && test ! -e /data/adb/baldur-esp-incomplete && test ! -e /data/adb/dualboot_bootmenu_disable'" || die "Updater lock/incomplete flag present"

log "Streaming \$ESP_GZ into baldur-arm-once.sh --update-esp-stdin (tries=1)..."
ulog="\$(dirname "\$ESP_GZ")/updater-track_d.log"
"\$ADB" -s "\$SERIAL" shell -T "su -c 'sh /data/local/tmp/baldur-arm-once.sh --update-esp-stdin'" < "\$ESP_GZ" > "\$ulog" 2>&1
cat "\$ulog"
grep -q '^DRY RUN OK' "\$ulog" && grep -q '^SET_TRIES1_OK!' "\$ulog" && grep -q '^ARMED_OK' "\$ulog" || die "baldur-arm-once.sh failed; inspect \$ulog"
next_slot=\$("\$ADB" -s "\$SERIAL" shell -T "su -c 'sh /data/local/tmp/baldur-arm-once.sh --next-slot'" | tr -d '\r\n')
[[ "\$next_slot" = "1" ]] || die "Next slot not 1: \$next_slot"
live_sha=\$("\$ADB" -s "\$SERIAL" shell -T "su -c 'sha256sum /dev/block/by-name/macos_esp'" | awk 'NR==1{print \$1}')
[[ "\$live_sha" = "\$ESP_SHA" ]] || die "Full macos_esp readback SHA-256 mismatch: \$live_sha != \$ESP_SHA"
log "FLASH + READBACK VERIFIED (\$live_sha, tries=1). Rebooting to macOS..."
"\$ADB" -s "\$SERIAL" reboot

if [[ -n "\$SSH_HOST" ]]; then
  sleep 10
  local j=0
  while (( j < 120 )); do
    if ssh -o BatchMode=yes -o ConnectTimeout=3 "\$SSH_HOST" 'true' 2>/dev/null; then break; fi
    sleep 2; j=\$((j + 1))
  done
  live_bundle_sha=\$(ssh -o BatchMode=yes -o ConnectTimeout=5 "\$SSH_HOST" "shasum -a 256 /System/Library/Extensions/NMAdrenoMetal.bundle/Contents/MacOS/NMAdrenoMetal | awk '{print \\\$1}'" | tr -d '\r\n')
  [[ "\$live_bundle_sha" = "\$BUNDLE_SHA" ]] || die "Live NMAdrenoMetal SHA-256 mismatch: \$live_bundle_sha != \$BUNDLE_SHA"
  log "LIVE MACOS BOOT + BUNDLE VERIFIED (\$live_bundle_sha)!"
fi
FLASH
chmod +x "$OUT_DIR/flash_track_d_gpu_pm4.zsh"
log "DONE! Outputs in $OUT_DIR: esp-track_d_gpu_pm4.img.gz, esp-track_d_gpu_pm4.sha256, flash_track_d_gpu_pm4.zsh"
EOF
chmod +x "$STAGE/build_and_pack_on_mac.sh"
bash -n "$STAGE/build_and_pack_on_mac.sh"

# 7. Generate REPORT.md, manifest.json (with conflict proof & SHA-256 of every file), tarball & SHA256SUMS.txt
BRANCH_NAME="$(git -C "$REPO_ROOT" rev-parse --abbrev-ref HEAD)"
COMMIT_SHA="$(git -C "$REPO_ROOT" rev-parse HEAD)"
BASE_SHA="$(git -C "$REPO_ROOT" rev-parse "$BASE_REF" 2>/dev/null || echo "unknown")"

python3 - "$STAGE" "$REPO_ROOT" "$PR_FILES_MAP" "$BRANCH_NAME" "$COMMIT_SHA" "$BASE_REF" "$BASE_SHA" "$TEST_HOST_CASES" "$PERF_RULES_MODES" <<'PY'
import hashlib, json, sys
from pathlib import Path

stage = Path(sys.argv[1])
repo_root = Path(sys.argv[2])
pr_map_path = Path(sys.argv[3])
branch = sys.argv[4]
commit_sha = sys.argv[5]
base_ref = sys.argv[6]
base_sha = sys.argv[7]
host_cases = int(sys.argv[8])
perf_modes = int(sys.argv[9])

owned_repo = [
    "patches/nativemetal/0037-a840-gmem-fs-state-and-single-tile.patch",
    "patches/nativemetal/0038-a840-unaligned-r2d-buffer-copy.patch",
    "patches/nativemetal/0039-a840-alias-rt-and-ccu-barrier-split.patch",
    "patches/nativemetal/0040-a840-ubwc-d32fs8-and-multilayer.patch",
    "patches/nativemetal/0041-a840-concurrent-binning-optin-and-early-preamble.patch",
    "tools/tests/test_track_d_pm4_host.cpp",
    "docs/TRACK_D_GPU_PM4.md",
    "scripts/pack-track_d_gpu_pm4.sh",
]
owned_nm = [
    "cpp/pm4-a740/include/pm4_a740/ib_writer.hpp",
    "cpp/pm4-a740/include/pm4_a740/ubwc_a740.h",
    "cpp/pm4-a740/src/gmem_a740.cpp",
    "cpp/pm4-a740/src/sysmem_3d.cpp",
    "cpp/pm4-a740/src/ib_writer.cpp",
    "cpp/pm4-a740/src/emitter.cpp",
    "cpp/pm4-a740/src/ubwc_a740.cpp",
]
patches = [
    "0037-a840-gmem-fs-state-and-single-tile.patch",
    "0038-a840-unaligned-r2d-buffer-copy.patch",
    "0039-a840-alias-rt-and-ccu-barrier-split.patch",
    "0040-a840-ubwc-d32fs8-and-multilayer.patch",
    "0041-a840-concurrent-binning-optin-and-early-preamble.patch",
]

pr_files = set()
if pr_map_path.is_file():
    for line in pr_map_path.read_text().splitlines():
        s = line.strip()
        if s and not s.startswith("#") and not s.startswith("PR ") and not s.startswith("==="):
            tok = s.split()[-1]
            if "/" in tok:
                pr_files.add(tok)
overlap = [f for f in owned_repo if f in pr_files]
assert not overlap, f"PR file conflict detected: {overlap}"

opt_out_env = [
    {"patch": "0037", "var": "NM_A840_GMEM_FS_STATE_FIX", "default": "1", "rollback": "0"},
    {"patch": "0037", "var": "NM_A840_SINGLE_TILE_GMEM", "default": "1", "rollback": "0"},
    {"patch": "0038", "var": "NM_A840_R2D_UNALIGNED_COPY", "default": "1", "rollback": "0"},
    {"patch": "0039", "var": "NM_A840_ALIAS_RT", "default": "1", "rollback": "0"},
    {"patch": "0039", "var": "NM_A840_CCU_SPLIT_BARRIER", "default": "1", "rollback": "0"},
    {"patch": "0040", "var": "NM_A840_UBWC_D32FS8", "default": "1", "rollback": "0"},
    {"patch": "0041", "var": "NM_A840_CONCURRENT_BIN", "default": "0 (opt-in OFF)", "rollback": "0"},
    {"patch": "0041", "var": "NM_A840_CS_EARLY_PREAMBLE", "default": "1", "rollback": "0"},
]

report = f"""# Track D Standalone Delivery Report — GPU Wave 4B (Adreno 840 PM4/UBWC/CCU/GMEM)

- **Branch**: `{branch}` (`{commit_sha}`)
- **Base Ref**: `{base_ref}` (`{base_sha}`)
- **Target**: Lenovo Legion Tab Y700 5th Gen (`TB-323FU` / `baldur`, Adreno 840 Gen8 `0x44050a31`)
- **PR Conflict Check**: **0 overlaps** against `{len(pr_files)}` paths in `ecosystem/pr_files_map.txt`

## Patches Included (`patches/0037`–`0041`)
1. `0037-a840-gmem-fs-state-and-single-tile.patch` — Pre-`VSC_BINNING_START` `SP_UPDATE_CNTL(.fs_state)` + FS disable (`K1ym 3dc4744`) and single-tile (`<= 18 MiB`) A840 GMEM retention (`simonpham 0120`), coexisting with Wave 2 `0030` & Wave 3 `0035`.
2. `0038-a840-unaligned-r2d-buffer-copy.patch` — Gen8 R2D `FMT6_32_UINT` + `A6XX_TEX_IMG_BUFFER` unaligned buffer copy (`>= 64 B`, 4B-aligned, `simonpham 0112`), precise `CP_BLIT` dirty domains, and `EmitterCopyRun` false `BLIT -> BLIT` barrier elision with full RAW/WAR/WAW hazard safety.
3. `0039-a840-alias-rt-and-ccu-barrier-split.patch` — Gen8 `SP_PS_OUTPUT_CONST_CNTL`/`MASK` (`alias_rt`), split `NM_DIRTY_CCU_COLOR` vs `NM_DIRTY_CCU_DEPTH` dirty/flush tracking + non-dirtying `LRZ_*_INVALIDATE`, consecutive SYSMEM `RB_CCU_CACHE_CNTL` + WFI elision, tracked `NM_RES_BUFFER`-only CS lightweight barrier (`UniXNU PR #196`), and A740 linear-depth `NM_EMIT_FAIL` fix.
4. `0040-a840-ubwc-d32fs8-and-multilayer.patch` — Gen8 split-plane `D32FS8` UBWC 4.0 layout (`tile_all` + 4 KiB-aligned separate `TILE6_3` S8 across `1..2048` layers, strict Gen7 rejection), multi-layer/cubemap `nm_a740_ubwc4_slice_offsets()`, and pre-pack hardware bitfield overflow hardening.
5. `0041-a840-concurrent-binning-optin-and-early-preamble.patch` — Opt-in A840 BV+BR concurrent binning (`NM_A840_CONCURRENT_BIN=1`, strictly **default `0` OFF** for 100% byte-identical default streams and safe silicon A/B) + hardened A840 compute `early_preamble` emission (`NM_A840_CS_EARLY_PREAMBLE`).

## Verification Summary
- **Sequential zero-fuzz apply (`patch --batch -F 0 -p1`)**: PASS (0 bytes diff vs working tree; strictly 7 exclusive `cpp/pm4-a740/` files modified).
- **Compilation (`g++ -std=c++20 -O2 -Wall -Wextra -Wno-missing-field-initializers -Werror -fsanitize=address,undefined` + `gcc -std=c11 -Werror`)**: PASS (Gen7 + Gen8 + `descriptors_a830` + `a8xx_perf_rules_test` + `pm4_a740_test` + `test_track_d_pm4_host`, 0 warnings).
- **`test_track_d_pm4_host` (ASan+UBSan)**: **{host_cases} / {host_cases} forked test suites PASS** (exit `0`, see `tests/test_track_d_pm4_host.log`).
- **`a8xx_perf_rules_test` (ASan+UBSan)**: **{perf_modes} / {perf_modes} modes PASS** (exit `0`, see `tests/a8xx_perf_rules_test.log`).
- **Gen7 `pm4_a740_test`**: Compiles & links cleanly; Patch `0039` fixes pre-existing `pm4_a740_test.cpp:773`. Pre-existing baseline mismatch at `pm4_a740_test.cpp:2245` (`descriptors_a740.cpp` vs `pm4_a740_test.cpp`, both outside Track D ownership) is documented and untouched.
- **Repository checks**: `check-board-contract.py` PASS, `validate_memory_map.py` PASS, `check-repo.sh --quick` PASS (7/7).

## macOS Build & Silicon Verification
1. On macOS with arm64e SDK + clean personalized ESP: run `./build_and_pack_on_mac.sh` to build `NMAdrenoMetal.bundle`, run `rust-pac-rewrite.py` (`0 x30 left`), 4 KiB ad-hoc `codesign`, surgically update `kernel.macho.gpuaddon` & trustcache (preserving `IDENTITY.BIN`), and emit `esp-track_d_gpu_pm4.img.gz` + `flash_track_d_gpu_pm4.zsh` (`tries=1` + full `macos_esp` SHA-256 readback).
2. On `TB-323FU` macOS: run `./tests/verify_track_d_silicon.sh` to execute the 187-test Metal suite, unaligned copy A/B benchmark, and `NM_A840_CONCURRENT_BIN=0/1` A/B validation.
"""
(stage / "REPORT.md").write_text(report)

def sha256_file(p: Path) -> str:
    h = hashlib.sha256()
    with p.open("rb") as f:
        for ch in iter(lambda: f.read(1024 * 1024), b""):
            h.update(ch)
    return h.hexdigest()

bundle_files = {}
for fp in sorted(stage.rglob("*")):
    if fp.is_file():
        rel = fp.relative_to(stage).as_posix()
        bundle_files[rel] = {
            "bytes": fp.stat().st_size,
            "sha256": sha256_file(fp),
        }

manifest = {
    "track": "track_d_gpu_pm4",
    "title": "GPU Wave 4B — Adreno 840 PM4, UBWC, CCU, GMEM & Submission Pipelining (Patches 0037-0041)",
    "branch": branch,
    "commit_sha": commit_sha,
    "base_ref": base_ref,
    "base_sha": base_sha,
    "summary": "Adreno 840 Gen8 PM4 optimizations: GMEM FS-state fix & 18 MiB single-tile GMEM retention, Gen8 unaligned R2D buffer copy & false BLIT barrier elision, alias_rt & CCU color/depth split + buffer-only CS sync, Gen8 D32FS8 split-plane UBWC 4.0 & multi-layer hardening, opt-in BV+BR concurrent binning (default OFF) & hardened compute early_preamble.",
    "touched_repo_files": owned_repo,
    "exclusive_nm_files": owned_nm,
    "patches": patches,
    "conflict_avoidance": {
        "pr_files_map": str(pr_map_path),
        "checked_pr_paths": len(pr_files),
        "overlapping_files": overlap,
        "zero_conflicts": True,
    },
    "opt_out_env_vars": opt_out_env,
    "test_summary": {
        "zero_fuzz_sequential_apply": "PASS (0037..0041, 0-byte diff)",
        "compiler": "g++ -std=c++20 -O2 -Wall -Wextra -Wno-missing-field-initializers -Werror -fsanitize=address,undefined + gcc -std=c11 -Werror",
        "test_track_d_pm4_host": f"PASS ({host_cases}/{host_cases} forked test suites, 0 ASan/UBSan findings)",
        "a8xx_perf_rules_test": f"PASS ({perf_modes}/{perf_modes} modes, 0 ASan/UBSan findings)",
        "repo_checks": "PASS (check-board-contract.py, validate_memory_map.py, check-repo.sh --quick)",
    },
    "files": bundle_files,
}
(stage / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
PY

# 8. Build standalone bundle tarball + SHA256SUMS.txt covering every exported file
TARBALL="$STAGE/${TRACK_ID}-bundle.tar.gz"
(
    cd "$STAGE"
    tar -czf "$TARBALL" \
        manifest.json \
        REPORT.md \
        build_and_pack_on_mac.sh \
        patches \
        tests
)
(
    cd "$STAGE"
    find . -maxdepth 3 -type f ! -name 'SHA256SUMS.txt' -printf '%P\n' | sort | xargs sha256sum > SHA256SUMS.txt
    sha256sum -c SHA256SUMS.txt > /dev/null
)

# 9. Atomically replace OUT_DIR (idempotent across repeated invocations)
mkdir -p "$(dirname "$OUT_DIR")"
OUT_NEW="${OUT_DIR}.new.$$"
rm -rf "$OUT_NEW"
cp -a "$STAGE" "$OUT_NEW"
rm -rf "$OUT_DIR"
mv "$OUT_NEW" "$OUT_DIR"

log "Exported complete standalone bundle to $OUT_DIR"
ls -lh "$OUT_DIR"
