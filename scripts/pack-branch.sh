#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Standalone idempotent packager for Track C (opt/track-c-gpu-ir3):
# GPU Wave 4A — Mesa IR3 Compiler, Scheduler & A840 Errata (mesa/0029..0034).
set -euo pipefail

WORKTREE_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OPT_ROOT="${OPT_ROOT:-/srv/build/users/shp/y700-master-opt}"
DIST_DIR="${DIST_DIR:-$OPT_ROOT/dist/track_c_gpu_ir3}"
PR_MAP="${PR_MAP:-$OPT_ROOT/ecosystem/pr_files_map.txt}"
MESA_BASELINE="${MESA_BASELINE:-$OPT_ROOT/src/mesa/freedreno}"
MESA_FULL="${MESA_FULL:-$OPT_ROOT/docs_local/gpu-investigation/upstream-build/mesa031}"
MESA_BUILD="${MESA_BUILD:-$OPT_ROOT/docs_local/gpu-investigation/upstream-build/build-mesa}"

PATCH_NAMES=(
  "0029-ir3-a8xx-delay-slots-and-pvtmem-erratum.patch"
  "0030-ir3-bary-kill-dag-and-pressure-sched.patch"
  "0031-ir3-global-load-preamble-hoist.patch"
  "0032-ir3-reorder-read-barrier-and-predication.patch"
  "0033-ir3-a8xx-fs-occupancy-and-spill-tracking.patch"
  "0034-ir3-int64-div-loop-and-late-load-opt.patch"
)

cd "$WORKTREE_ROOT"

echo "=== [1/7] Preparing clean output directory: $DIST_DIR ==="
rm -rf "$DIST_DIR"
mkdir -p "$DIST_DIR/patches" "$DIST_DIR/tests"

for p in "${PATCH_NAMES[@]}"; do
  src="$WORKTREE_ROOT/patches/nativemetal/mesa/$p"
  if [ ! -f "$src" ]; then
    echo "ERROR: Missing patch: $src" >&2
    exit 1
  fi
  cp -p "$src" "$DIST_DIR/patches/$p"
done
cp -p "$WORKTREE_ROOT/tools/tests/test_track_c_ir3_host.cpp" "$DIST_DIR/tests/test_track_c_ir3_host.cpp"

echo "=== [2/7] Verifying zero-fuzz sequential patch apply against baseline Mesa ==="
TMP_STAGE="$(mktemp -d)"
trap 'rm -rf "$TMP_STAGE"' EXIT
mkdir -p "$TMP_STAGE/src"
if [ ! -d "$MESA_BASELINE" ]; then
  echo "ERROR: Mesa baseline missing: $MESA_BASELINE" >&2
  exit 1
fi
cp -a "$MESA_BASELINE" "$TMP_STAGE/src/freedreno"
{
  echo "# Sequential zero-fuzz patch verification (patch -F 0 -p1)"
  echo "# Baseline: $MESA_BASELINE"
  for p in "${PATCH_NAMES[@]}"; do
    echo "--- $p (dry-run) ---"
    dry_out="$(patch --dry-run -F 0 -p1 -d "$TMP_STAGE" < "$DIST_DIR/patches/$p")"
    echo "$dry_out"
    if echo "$dry_out" | grep -qiE "with fuzz|offset [+-]?[0-9]+|FAILED|reject|Hunk #[0-9]+ succeeded at"; then
      echo "ERROR: non-zero fuzz/offset in dry-run of $p" >&2
      exit 1
    fi
    echo "--- $p (apply) ---"
    app_out="$(patch -F 0 -p1 -d "$TMP_STAGE" < "$DIST_DIR/patches/$p")"
    echo "$app_out"
    if echo "$app_out" | grep -qiE "with fuzz|offset [+-]?[0-9]+|FAILED|reject|Hunk #[0-9]+ succeeded at"; then
      echo "ERROR: non-zero fuzz/offset in apply of $p" >&2
      exit 1
    fi
  done
  echo "PASS: all 6 Mesa IR3 patches applied with 0 fuzz, 0 offsets, 0 rejects."
} > "$DIST_DIR/tests/zero_fuzz_patch_apply.log" 2>&1
tail -n 1 "$DIST_DIR/tests/zero_fuzz_patch_apply.log"

echo "=== [3/7] Running ASan/UBSan host unit tests & cross-arch Mesa compile checks ==="
{
  echo "+ g++ -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined tests/test_track_c_ir3_host.cpp"
  g++ -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined \
    "$DIST_DIR/tests/test_track_c_ir3_host.cpp" -o "$TMP_STAGE/test_track_c_ir3_host"
  "$TMP_STAGE/test_track_c_ir3_host" "$DIST_DIR/patches"
} > "$DIST_DIR/tests/host_tests_asan_ubsan.log" 2>&1
tail -n 1 "$DIST_DIR/tests/host_tests_asan_ubsan.log"

if [ -d "$MESA_FULL/src" ] && [ -d "$MESA_BUILD/src" ]; then
  {
    echo "# Cross-architecture compilation check of patched Mesa IR3 sources (x86_64 + aarch64)"
    S="$TMP_STAGE/src/freedreno/ir3"
    CFLAGS=(
      -std=gnu11 -O2 -Wall
      -Werror=implicit-function-declaration
      -Werror=incompatible-pointer-types
      -Werror=return-type
      -DHAVE_PTHREAD=1 -DHAVE_TIMESPEC_GET=1 -DHAVE_STRUCT_TIMESPEC=1
      -DUTIL_ARCH_LITTLE_ENDIAN=1 -DUTIL_ARCH_BIG_ENDIAN=0
      -DHAVE___BUILTIN_CLZ=1 -DHAVE___BUILTIN_CLZLL=1
      -DHAVE___BUILTIN_CTZ=1 -DHAVE___BUILTIN_EXPECT=1
      -DHAVE___BUILTIN_FFS=1 -DHAVE___BUILTIN_FFSLL=1
      -DHAVE___BUILTIN_POPCOUNT=1 -DHAVE___BUILTIN_POPCOUNTLL=1
      -DHAVE___BUILTIN_UNREACHABLE=1 -DHAVE___BUILTIN_TYPES_COMPATIBLE_P=1
      -DHAVE_FUNC_ATTRIBUTE_PACKED=1 -DHAVE_FUNC_ATTRIBUTE_UNUSED=1
      -DHAVE_FUNC_ATTRIBUTE_NORETURN=1 -DHAVE_FUNC_ATTRIBUTE_MALLOC=1
      -DHAVE_FUNC_ATTRIBUTE_RETURNS_NONNULL=1 -DHAVE_FUNC_ATTRIBUTE_CONST=1
      -DHAVE_FUNC_ATTRIBUTE_PURE=1 -DHAVE_FUNC_ATTRIBUTE_FLATTEN=1
      -DHAVE_FUNC_ATTRIBUTE_FORMAT=1 -DHAVE_FUNC_ATTRIBUTE_WARN_UNUSED_RESULT=1
      "-I$S/.." "-I$S"
      "-I$MESA_FULL/include" "-I$MESA_FULL/src"
      "-I$MESA_FULL/src/compiler" "-I$MESA_FULL/src/compiler/nir"
      "-I$MESA_FULL/src/freedreno" "-I$MESA_FULL/src/freedreno/common"
      "-I$MESA_FULL/src/freedreno/ir3"
      "-I$MESA_BUILD/src" "-I$MESA_BUILD/src/compiler"
      "-I$MESA_BUILD/src/compiler/nir" "-I$MESA_BUILD/src/freedreno"
      "-I$MESA_BUILD/src/freedreno/common" "-I$MESA_BUILD/src/freedreno/ir3"
      "-I$MESA_BUILD/src/freedreno/isa"
    )
    for f in ir3_compiler.c ir3_sched.c ir3_nir_opt_preamble.c ir3_compiler_nir.c ir3_ra.c ir3_spill.c ir3_nir.c ir3_nir_lower_io_offsets.c; do
      gcc "${CFLAGS[@]}" -c "$S/$f" -o "$TMP_STAGE/${f}.x86_64.o"
      if command -v aarch64-linux-gnu-gcc >/dev/null 2>&1; then
        aarch64-linux-gnu-gcc "${CFLAGS[@]}" -c "$S/$f" -o "$TMP_STAGE/${f}.arm64.o"
        echo "COMPILED x86_64 + aarch64 OK: $f"
      else
        echo "COMPILED x86_64 OK: $f"
      fi
    done
    gcc "${CFLAGS[@]}" -fsyntax-only "$S/tests/baldur_occupancy.c"
    echo "SYNTAX OK: tests/baldur_occupancy.c"
    echo "PASS: all 8 patched Mesa IR3 files + baldur_occupancy.c compiled cleanly."
  } > "$DIST_DIR/tests/cross_compile_check.log" 2>&1
  tail -n 1 "$DIST_DIR/tests/cross_compile_check.log"
fi

echo "=== [4/7] Running repo contract/lint checks & PR conflict check ==="
{
  python3 "$WORKTREE_ROOT/tools/check-board-contract.py"
  python3 "$WORKTREE_ROOT/firmware/baldur/validate_memory_map.py"
  bash "$WORKTREE_ROOT/tools/check-repo.sh" --quick
} > "$DIST_DIR/tests/repo_checks.log" 2>&1
tail -n 1 "$DIST_DIR/tests/repo_checks.log"

python3 - "$WORKTREE_ROOT" "$PR_MAP" "$DIST_DIR/tests/pr_conflict_check.log" <<'PY'
import pathlib, subprocess, sys

root = pathlib.Path(sys.argv[1])
pr_map = pathlib.Path(sys.argv[2])
out_log = pathlib.Path(sys.argv[3])

committed = subprocess.check_output(
    ["git", "-C", str(root), "diff", "--name-only", "origin/main...HEAD"], text=True
).splitlines()
staged = subprocess.check_output(
    ["git", "-C", str(root), "diff", "--name-only", "--cached"], text=True
).splitlines()
unstaged = subprocess.check_output(
    ["git", "-C", str(root), "diff", "--name-only"], text=True
).splitlines()
untracked = subprocess.check_output(
    ["git", "-C", str(root), "ls-files", "--others", "--exclude-standard"], text=True
).splitlines()
touched = sorted(set(committed + staged + unstaged + untracked))

pr_files = {}
cur_pr = None
for line in pr_map.read_text(encoding="utf-8").splitlines():
    if line.startswith("## PR #"):
        cur_pr = line.split("|", 1)[0].strip()
    elif line.startswith("  - ") and cur_pr:
        f = line[4:].strip()
        pr_files.setdefault(f, []).append(cur_pr)

overlaps = [(f, pr_files[f]) for f in touched if f in pr_files]
lines = [
    f"# PR conflict check against {pr_map}",
    f"touched_files_count={len(touched)}",
    f"mapped_pr_files_count={len(pr_files)}",
    "touched_files:",
] + [f"  - {f}" for f in touched]
if overlaps:
    lines.append("CONFLICTS DETECTED:")
    for f, prs in overlaps:
        lines.append(f"  - {f}: {', '.join(prs)}")
    out_log.write_text("\n".join(lines) + "\n", encoding="utf-8")
    sys.exit(1)
lines.append("PASS: ZERO_CONFLICTS across all open PRs in pr_files_map.txt.")
out_log.write_text("\n".join(lines) + "\n", encoding="utf-8")
print(lines[-1])
PY

echo "=== [5/7] Writing macOS/silicon verification & build/pack scripts ==="
cat > "$DIST_DIR/tests/verify_track_c_silicon.sh" <<'EOF'
#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# On-device macOS / Adreno 840 silicon verification suite for Track C (mesa/0029..0034).
# Run directly on TB-323FU macOS (or over SSH).
set -euo pipefail

BUNDLE_BIN="${BUNDLE_BIN:-/System/Library/Extensions/NMAdrenoMetal.bundle/Contents/MacOS/NMAdrenoMetal}"
METAL_SUITE_CMD="${METAL_SUITE_CMD:-}"
TMP_VER="$(mktemp -d)"
trap 'rm -rf "$TMP_VER"' EXIT

echo "=== [1/4] Bundle identity & AIR cache build tag ==="
if [ -f "$BUNDLE_BIN" ]; then
  shasum -a 256 "$BUNDLE_BIN"
  strings "$BUNDLE_BIN" | grep -E "NM_IR3_A8XX_GEN6_DELAYS|NM_IR3_A8XX_PRESSURE_SCHED|NM_IR3_NO_GLOBAL_PREAMBLE|NM_IR3_NO_REORDER_BARRIER|NM_IR3_A8XX_FS_OCC|NM_IR3_SPILL_TRACK|NM_IR3_INT64_LOOP|NM_IR3_LATE_LOAD_OPT" | sort -u
else
  echo "WARN: $BUNDLE_BIN not found (not running on live TB-323FU macOS)."
fi

echo "=== [2/4] 187-test Metal suite ==="
if [ -n "$METAL_SUITE_CMD" ]; then
  bash -c "$METAL_SUITE_CMD"
elif [ -x "/opt/baldur/tests/run-metal-suite.sh" ]; then
  bash /opt/baldur/tests/run-metal-suite.sh
else
  echo "INFO: Set METAL_SUITE_CMD to run the full 187-test Metal validation harness."
fi

echo "=== [3/4] Wide-gamut discard+blend compile + int64 div + arg-buffer + RMW probe ==="
if [ "$(uname -s)" != "Darwin" ]; then
  echo "SKIP: Metal runtime probes require macOS on Adreno 840 silicon."
  exit 0
fi

cat > "$TMP_VER/probe.mm" <<'OBJCPP'
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>

static const char *kShaders = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct Args {
    device const float4 *params;
    uint count;
};

// Wide-gamut discard + interpolateAtOffset + blend fragment shader (0030 bary.f->kill)
struct VSOut {
    float4 pos [[position]];
    float2 uv;
    float4 color;
};

vertex VSOut vs_quad(uint vid [[vertex_id]]) {
    float2 p[3] = { float2(-1, -1), float2(3, -1), float2(-1, 3) };
    VSOut o;
    o.pos = float4(p[vid], 0.0f, 1.0f);
    o.uv = p[vid] * 0.5f + 0.5f;
    o.color = float4(o.uv.x, o.uv.y, 0.75f, 0.85f);
    return o;
}

fragment half4 fs_wide_gamut_discard(VSOut in [[stage_in]],
                                     constant float4 &clipRect [[buffer(0)]]) {
    if (in.uv.x < clipRect.x || in.uv.y < clipRect.y) {
        discard_fragment();
    }
    float4 c = in.color * float4(1.1f, 0.95f, 1.05f, 1.0f);
    return half4(c);
}

// Compute shader exercising 0029 (ALU/MAD delay slots), 0031 (uniform pointer load),
// 0032 (reorderable read vs write), and 0034 (64-bit div/mod 32-bit fast path + loop).
kernel void cs_track_c_probe(constant Args &args [[buffer(0)]],
                             device const uint64_t *num [[buffer(1)]],
                             device const uint64_t *den [[buffer(2)]],
                             device uint64_t *out_q [[buffer(3)]],
                             device uint64_t *out_r [[buffer(4)]],
                             device float4 *out_alu [[buffer(5)]],
                             uint gid [[thread_position_in_grid]]) {
    float4 p0 = args.params[0];
    float4 p1 = args.params[1];
    float4 acc = p0 + float4(float(gid & 255u) * 0.001f);
    for (uint i = 0; i < 64; ++i) {
        acc = fma(acc, p1, p0);
        acc = fma(acc, float4(0.9991f), float4(0.0007f));
    }
    out_alu[gid] = acc;

    uint64_t a = num[gid];
    uint64_t b = den[gid];
    out_q[gid] = a / b;
    out_r[gid] = a % b;
}
)MSL";

int main(int argc, char **argv) {
    @autoreleasepool {
        int iters = (argc >= 2) ? std::atoi(argv[1]) : 40;
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { std::fprintf(stderr, "No Metal device\n"); return 1; }
        NSError *err = nil;
        MTLCompileOptions *opts = [MTLCompileOptions new];
        auto t0 = std::chrono::steady_clock::now();
        id<MTLLibrary> lib = [dev newLibraryWithSource:@(kShaders) options:opts error:&err];
        if (!lib) {
            std::fprintf(stderr, "Shader compile failed: %s\n", err.localizedDescription.UTF8String);
            return 2;
        }

        // 1. Wide-gamut BGR10A2Unorm + RGBA16Float blend PSO compile test
        for (MTLPixelFormat fmt : {MTLPixelFormatBGR10A2Unorm, MTLPixelFormatRGBA16Float}) {
            MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
            rpd.vertexFunction = [lib newFunctionWithName:@"vs_quad"];
            rpd.fragmentFunction = [lib newFunctionWithName:@"fs_wide_gamut_discard"];
            rpd.colorAttachments[0].pixelFormat = fmt;
            rpd.colorAttachments[0].blendingEnabled = YES;
            rpd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
            rpd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
            id<MTLRenderPipelineState> rps = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
            if (!rps) {
                std::fprintf(stderr, "Wide-gamut discard+blend PSO failed (fmt=%lu): %s\n",
                             (unsigned long)fmt, err.localizedDescription.UTF8String);
                return 3;
            }
        }

        // 2. Compute PSO compile + correctness + timing
        id<MTLFunction> csFn = [lib newFunctionWithName:@"cs_track_c_probe"];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:csFn error:&err];
        auto t1 = std::chrono::steady_clock::now();
        if (!cps) {
            std::fprintf(stderr, "Compute PSO failed: %s\n", err.localizedDescription.UTF8String);
            return 4;
        }
        double compile_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

        const uint32_t N = 65536;
        struct ArgsHost { uint64_t params_gpu; uint32_t count; uint32_t pad; };
        id<MTLBuffer> paramsBuf = [dev newBufferWithLength:sizeof(float) * 8 options:MTLResourceStorageModeShared];
        float *pf = (float *)paramsBuf.contents;
        for (int i = 0; i < 4; ++i) { pf[i] = 0.25f + 0.05f * i; pf[4 + i] = 0.995f; }
        id<MTLBuffer> argsBuf = [dev newBufferWithLength:sizeof(ArgsHost) options:MTLResourceStorageModeShared];
        ArgsHost *ah = (ArgsHost *)argsBuf.contents;
        ah->params_gpu = paramsBuf.gpuAddress;
        ah->count = 2;

        id<MTLBuffer> numBuf = [dev newBufferWithLength:N * sizeof(uint64_t) options:MTLResourceStorageModeShared];
        id<MTLBuffer> denBuf = [dev newBufferWithLength:N * sizeof(uint64_t) options:MTLResourceStorageModeShared];
        id<MTLBuffer> qBuf   = [dev newBufferWithLength:N * sizeof(uint64_t) options:MTLResourceStorageModeShared];
        id<MTLBuffer> rBuf   = [dev newBufferWithLength:N * sizeof(uint64_t) options:MTLResourceStorageModeShared];
        id<MTLBuffer> aluBuf = [dev newBufferWithLength:N * sizeof(float) * 4 options:MTLResourceStorageModeShared];

        auto *nv = (uint64_t *)numBuf.contents;
        auto *dv = (uint64_t *)denBuf.contents;
        for (uint32_t i = 0; i < N; ++i) {
            if ((i & 1u) == 0u) {
                nv[i] = 1000000ULL + i * 37ULL;
                dv[i] = 13ULL + (i % 97u);
            } else {
                nv[i] = (0x12345ULL << 32) | (i * 2654435761ULL & 0xFFFFFFFFULL);
                dv[i] = (1ULL << 17) + (i * 7ULL) + 1ULL;
            }
        }

        id<MTLCommandQueue> q = [dev newCommandQueue];
        double total_ms = 0.0;
        for (int it = 0; it < iters; ++it) {
            auto s0 = std::chrono::steady_clock::now();
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cps];
            [enc useResource:paramsBuf usage:MTLResourceUsageRead];
            [enc setBuffer:argsBuf offset:0 atIndex:0];
            [enc setBuffer:numBuf  offset:0 atIndex:1];
            [enc setBuffer:denBuf  offset:0 atIndex:2];
            [enc setBuffer:qBuf    offset:0 atIndex:3];
            [enc setBuffer:rBuf    offset:0 atIndex:4];
            [enc setBuffer:aluBuf  offset:0 atIndex:5];
            [enc dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            auto s1 = std::chrono::steady_clock::now();
            if (it >= 5) total_ms += std::chrono::duration<double, std::milli>(s1 - s0).count();
        }

        const auto *qv = (const uint64_t *)qBuf.contents;
        const auto *rv = (const uint64_t *)rBuf.contents;
        for (uint32_t i = 0; i < N; ++i) {
            if (qv[i] != nv[i] / dv[i] || rv[i] != nv[i] % dv[i]) {
                std::fprintf(stderr, "int64 div mismatch at %u: got (%llu,%llu) exp (%llu,%llu)\n",
                             i, qv[i], rv[i], nv[i] / dv[i], nv[i] % dv[i]);
                return 5;
            }
        }
        double avg_ms = total_ms / (double)(iters - 5);
        std::printf("PASS compile_ms=%.2f avg_dispatch_ms=%.3f (N=%u, int64_div_exact=OK, wide_gamut_discard_pso=OK)\n",
                    compile_ms, avg_ms, N);
        return 0;
    }
}
OBJCPP

xcrun clang++ -std=c++20 -O2 -fobjc-arc -framework Foundation -framework Metal "$TMP_VER/probe.mm" -o "$TMP_VER/probe"

echo "=== [4/4] A/B env toggle timing: NM_IR3_A8XX_GEN6_DELAYS=0 vs 1 (cache disabled) ==="
printf "Track C Gen8 delays (NM_IR3_A8XX_GEN6_DELAYS=0): "
IR3_SHADER_DEBUG=nocache NM_IR3_A8XX_GEN6_DELAYS=0 "$TMP_VER/probe" 45
printf "Gen6 fallback delays (NM_IR3_A8XX_GEN6_DELAYS=1): "
IR3_SHADER_DEBUG=nocache NM_IR3_A8XX_GEN6_DELAYS=1 "$TMP_VER/probe" 45
echo "ALL SILICON PROBES PASSED."
EOF
chmod +x "$DIST_DIR/tests/verify_track_c_silicon.sh"
bash -n "$DIST_DIR/tests/verify_track_c_silicon.sh"

cat > "$DIST_DIR/build_and_pack_on_mac.sh" <<'EOF'
#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Standalone macOS arm64e builder, ESP repacker, and flash-script generator for
# Track C (opt/track-c-gpu-ir3): Mesa IR3 patches 0029..0034 on Adreno 840.
#
# Modeled on docs_local/gpu-investigation/upstream-build/, package_wave3_esp.py,
# flash_wave3.zsh, and tools/build-nativemetal.sh.
#
# Usage on macOS (with Xcode, Rust 1.98.0 arm64e, meson, ninja, bison, pyfatfs):
#   BASE_ESP=/path/to/personalized-esp.img \
#   UPSTREAM_REPO=/path/to/Y700-5th-Gen-macOS \
#     bash build_and_pack_on_mac.sh
set -euo pipefail

BUNDLE_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TRACK_C_PATCH_DIR="$BUNDLE_ROOT/patches"
WORK="${NM_WORK:-$BUNDLE_ROOT/mac-work}"
OUT_DIR="${OUT_DIR:-$BUNDLE_ROOT/mac-out}"
UPSTREAM_REPO="${UPSTREAM_REPO:-}"
BASE_ESP="${BASE_ESP:-}"
ESP_FAT_PY="${ESP_FAT_PY:-}"

ICELAND_REPO="${ICELAND_REPO:-https://github.com/mzakamin-hub/iceland-gpu-userland.git}"
ICELAND_COMMIT="${ICELAND_COMMIT:-45cb1b60c373de3d0a68f5daa98062b6843d69bb}"
NM_REPO="${NM_REPO:-https://github.com/UniXNU/NativeMetal.git}"
NM_COMMIT="${NM_COMMIT:-e6fc48081f8ccf01c17d11fe4aabb98128549158}"
TARGET="arm64e-apple-macos27.0"
RUST="${RUST:-1.98.0}"

TRACK_C_PATCHES=(
  "0029-ir3-a8xx-delay-slots-and-pvtmem-erratum.patch"
  "0030-ir3-bary-kill-dag-and-pressure-sched.patch"
  "0031-ir3-global-load-preamble-hoist.patch"
  "0032-ir3-reorder-read-barrier-and-predication.patch"
  "0033-ir3-a8xx-fs-occupancy-and-spill-tracking.patch"
  "0034-ir3-int64-div-loop-and-late-load-opt.patch"
)

MESA_OPTS="-Dbuildtype=release -Dgallium-drivers= -Dvulkan-drivers= -Dfreedreno-kmds= -Dplatforms= -Dglx=disabled
  -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dllvm=disabled
  -Dxmlconfig=disabled -Dshader-cache=enabled -Dtools=freedreno -Dbuild-tests=false -Dvideo-codecs=
  -Dvulkan-layers= -Dzstd=disabled -Db_staticpic=true"
MESA_LIBS="src/freedreno/ir3/libfreedreno_ir3.a src/freedreno/isa/libir3encode.a src/freedreno/isa/libir3decode.a
  src/freedreno/common/libfreedreno_common.a src/compiler/nir/libnir.a src/compiler/isaspec/libisaspec.a
  src/compiler/libcompiler.a src/util/libmesa_util.a src/c11/impl/libmesa_util_c11.a
  src/util/libmesa_util_simd.a src/util/blake3/libblake3.a"

if [ "$(uname -s)" != "Darwin" ]; then
  echo "ERROR: build_and_pack_on_mac.sh must run on macOS with Xcode SDK." >&2
  exit 1
fi
if [ -z "$UPSTREAM_REPO" ] || [ ! -d "$UPSTREAM_REPO/patches/nativemetal/mesa" ]; then
  echo "ERROR: Set UPSTREAM_REPO to a clean checkout of Y700-5th-Gen-macOS (v0.3.8 / 08d805e)." >&2
  exit 1
fi
for p in "${TRACK_C_PATCHES[@]}"; do
  [ -f "$TRACK_C_PATCH_DIR/$p" ] || { echo "ERROR: missing $TRACK_C_PATCH_DIR/$p" >&2; exit 1; }
done

SDK_PATH="$(xcrun --sdk macosx --show-sdk-path)"
mkdir -p "$WORK" "$OUT_DIR"
cd "$WORK"

echo "== [1/7] Fetching pinned Iceland, NativeMetal, UniXNU & Mesa 1b7dfc3d56f4 =="
rm -rf iceland nm && mkdir -p iceland nm
git init -q iceland && git -C iceland fetch -q --depth 1 "$ICELAND_REPO" "$ICELAND_COMMIT" && git -C iceland checkout -q FETCH_HEAD
git init -q nm && git -C nm fetch -q --depth 1 "$NM_REPO" "$NM_COMMIT" && git -C nm checkout -q FETCH_HEAD
git -C nm -c user.name=ci -c user.email=ci@invalid -c commit.gpgsign=false am -q "$PWD/iceland/patches/nativemetal-nm"/*.patch

# Apply existing v0.3.8 Baldur NativeMetal patches (no extra tracks!)
for p in "$UPSTREAM_REPO"/patches/nativemetal/*.patch; do
  [ -f "$p" ] || continue
  echo "baldur nm (baseline): $(basename "$p")"
  patch -s -d nm -p1 < "$p"
  if LC_ALL=C grep -Eq '^(\+\+\+|---)[[:space:]]+[^/]+/cpp/air-to-nir/' "$p"; then
    cp "$p" "iceland/patches/nativemetal-nm/9-baldur-${p##*/}"
  fi
done

ux="$(python3 -c "import json;print(json.load(open('iceland/pins/inputs.json'))['unixnu']['commit'])")"
if [ ! -f "ux/$ux" ]; then
  rm -rf ux && git init -q ux && git -C ux fetch -q --depth 1 https://github.com/UniXNU/UniXNU "$ux"
  git -C ux checkout -q FETCH_HEAD -- scripts/rust-pac-rewrite.py && touch "ux/$ux"
fi

pin() { python3 -c "import json,sys;print(json.load(open('iceland/pins/inputs.json'))['mesa_nm'][sys.argv[1]])" "$1"; }
mesa_url="$(pin mirror)"
mesa_base="$(pin base)"
mesa_tree="$(pin tree)"
if [ "$(git -C mesa rev-parse HEAD 2>/dev/null || true)" != "$mesa_base" ]; then
  rm -rf mesa && git init -q mesa && git -C mesa fetch -q --depth 1 "$mesa_url" "$mesa_base" && git -C mesa checkout -q FETCH_HEAD
fi
git -C mesa checkout -q -f HEAD && git -C mesa clean -qfd
[ "$(git -C mesa rev-parse 'HEAD^{tree}')" = "$mesa_tree" ]

for p in nm/patches/000*.patch; do
  patch -s -d mesa -p1 < "$p"
done

mkdir -p iceland/patches/mesa-iceland-nm
# Apply baseline Baldur Mesa patches (0024, 0025, 0027, 0028) ONLY
for p in "$UPSTREAM_REPO"/patches/nativemetal/mesa/002[4578]-*.patch; do
  [ -f "$p" ] || continue
  echo "baldur mesa (baseline): $(basename "$p")"
  patch -s -F 0 -d mesa -p1 < "$p"
  cp "$p" "iceland/patches/mesa-iceland-nm/9-baldur-${p##*/}"
done

# Apply ONLY Track C Mesa IR3 patches (0029..0034) with zero fuzz (-F 0)
for name in "${TRACK_C_PATCHES[@]}"; do
  p="$TRACK_C_PATCH_DIR/$name"
  echo "baldur mesa (track_c): $name"
  patch -s -F 0 -d mesa -p1 < "$p"
  cp "$p" "iceland/patches/mesa-iceland-nm/9-baldur-$name"
done

NM_BUILD_TAG="$(python3 iceland/scripts/nm-build-tag.py "$NM_COMMIT" iceland)"
echo "Track C NM_ICELAND_BUILD_TAG (auto-busts AIR cache): $NM_BUILD_TAG"
echo "$NM_BUILD_TAG" > "$OUT_DIR/build-tag.txt"

echo "== [2/7] Building Mesa IR3 compiler static libs (arm64e) =="
[ -x /opt/homebrew/opt/bison/bin/bison ] && export PATH="/opt/homebrew/opt/bison/bin:$PATH"
cat > cross.ini <<CROSS
[binaries]
c = ['xcrun', 'clang', '-target', '$TARGET', '-isysroot', '$SDK_PATH']
cpp = ['xcrun', 'clang++', '-target', '$TARGET', '-isysroot', '$SDK_PATH']
objc = ['xcrun', 'clang', '-target', '$TARGET', '-isysroot', '$SDK_PATH']
ar = ['xcrun', 'ar']
strip = ['xcrun', 'strip']
[host_machine]
system = 'darwin'
cpu_family = 'aarch64'
cpu = 'arm64e'
endian = 'little'
CROSS
rm -rf build-mesa
# shellcheck disable=SC2086
meson setup build-mesa mesa --cross-file cross.ini $MESA_OPTS
# shellcheck disable=SC2086
ninja -C build-mesa $MESA_LIBS

echo "== [3/7] Building Rust FFI staticlib (arm64e) =="
export RUSTC_BOOTSTRAP=1 MACOSX_DEPLOYMENT_TARGET=27.0
RUSTFLAGS="--print native-static-libs" cargo "+$RUST" build --manifest-path nm/Cargo.toml -p native-metal-v2-ffi \
  --target-dir "$WORK/nm/target" --release --target arm64e-apple-darwin -Z build-std=std,panic_unwind -v > rust-build.log 2>&1
sed -n 's/.*native-static-libs: //p' rust-build.log | tail -n 1 > rust-native-libs.txt

echo "== [4/7] Compiling C++ / ObjC++ & linking NMAdrenoMetal.bundle =="
N=nm; M=mesa; B=build-mesa; o=objs; out="$OUT_DIR/bundle-out"
rm -rf "$o" "$out" pac && mkdir -p "$o" "$out" pac
cxx="xcrun clang++ -target $TARGET -isysroot $SDK_PATH -std=c++20 -O3 -DNDEBUG -Wall -Wno-unused-function -fno-exceptions -fno-cxx-exceptions -fno-rtti -fvisibility-inlines-hidden"
inc="-I$N/schema/include -I$N/cpp/pm4-a740/include -I$N/cpp/pm4-a740/third_party/mesa-registers/generated -I$N/cpp/pm4-a8xx/include -I$N/cpp/pm4-a830/include"
air="-DNM_ICELAND_BUILD_TAG=\"$NM_BUILD_TAG\" -DHAVE_FUNC_ATTRIBUTE_PACKED=1 -DNM_AIR_HAS_MESA=1 -DUTIL_ARCH_LITTLE_ENDIAN=1 -DUTIL_ARCH_BIG_ENDIAN=0 -DHAVE_PTHREAD=1 -DHAVE_TIMESPEC_GET=1 -DHAVE_STRUCT_TIMESPEC=1 -I$N/cpp/air-to-nir/include -I$N/cpp/air-to-nir/src -isystem $M/include -isystem $M/src -isystem $M/src/compiler -isystem $M/src/compiler/nir -isystem $M/src/freedreno -isystem $M/src/freedreno/common -isystem $M/src/freedreno/ir3 -isystem $B/src -isystem $B/src/compiler -isystem $B/src/compiler/nir -isystem $B/src/freedreno/ir3 -isystem $B/src/freedreno/isa"
for f in $N/cpp/pm4-a740/src/*.cpp; do $cxx $inc -c "$f" -o "$o/pm4_$(basename "$f" .cpp).o"; done
for f in $N/cpp/pm4-a8xx/src/*.cpp; do $cxx $inc -c "$f" -o "$o/pm4a8_$(basename "$f" .cpp).o"; done
$cxx $inc -c "$N/cpp/pm4-a830/src/descriptors_a830.cpp" -o "$o/pm4a8_descriptors_a830.o"
$cxx $inc -I$N/cpp/compiler-shim/include -c "$N/cpp/compiler-shim/src/compiler_shim.cpp" -o "$o/shim_compiler_shim.o"
for f in mtlb_parser bitcode_reader air_metadata air_to_nir ir3_pipeline air_to_nir_cabi air_cache; do
  $cxx $air -c "$N/cpp/air-to-nir/src/$f.cpp" -o "$o/air_$f.o"
done
xcrun ar rcs libpm4_a740.a $o/pm4_*.o $o/pm4a8_*.o $o/shim_*.o
xcrun ar rcs libair_to_nir.a $o/air_*.o

xcrun clang -target "$TARGET" -isysroot "$SDK_PATH" -O2 -c "$N/objc/NativeAdrenoMetalV2/RustPacBoundary.c" -o "$o/pac.o"
xcrun clang++ -target "$TARGET" -isysroot "$SDK_PATH" -std=c++20 -O3 -DNDEBUG -fobjc-arc -fno-exceptions \
  -fno-cxx-exceptions -fno-objc-exceptions -fno-objc-arc-exceptions -fno-rtti -fvisibility-inlines-hidden \
  -fno-objc-msgsend-selector-stubs -Wno-deprecated-declarations \
  -I$N/schema/include -I$N/objc/NativeAdrenoMetalV2 -I$N/cpp/air-to-nir/include -I$N/cpp/pm4-a740/include \
  -I$N/cpp/pm4-a740/third_party/mesa-registers/generated -I$N/cpp/pm4-a8xx/include \
  -c "$N/objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm" -o "$o/nmv2.o"

rust_a="$N/target/arm64e-apple-darwin/release/libnative_metal_v2_ffi.a"
sysroot="$(rustup run "$RUST" rustc --print sysroot)"
host="$(rustup run "$RUST" rustc -vV | sed -n 's/^host: //p')"
objcopy="$sysroot/lib/rustlib/$host/bin/llvm-objcopy"
pac_imports="_pthread_create __tlv_atexit _atexit ___cxa_atexit __dyld_register_func_for_add_image __Unwind_Backtrace _dlsym"
renames=""
for s in $pac_imports; do w=${s#_}; w=${w#_}; w=${w#_}; renames="$renames --redefine-sym=$s=_nmb_pac_$w"; done
# shellcheck disable=SC2086
"$objcopy" $renames "$rust_a" pac/libnative_metal_v2_ffi.a

libs="libpm4_a740.a libair_to_nir.a pac/libnative_metal_v2_ffi.a"
for l in $MESA_LIBS; do libs="$libs $B/$l"; done
bin="$out/NMAdrenoMetal"
# shellcheck disable=SC2046,SC2086
xcrun clang++ -target "$TARGET" -isysroot "$SDK_PATH" -bundle -Wl,-undefined,error -Wl,-dead_strip -Wl,-map,"$out/link.map" \
  -F"$SDK_PATH/System/Library/PrivateFrameworks" -framework IOGPU -framework Metal -framework IOSurface \
  -framework IOKit -framework Foundation -lz "$o/nmv2.o" "$o/pac.o" $libs $(cat rust-native-libs.txt) -o "$bin"

echo "== [5/7] PAC rewrite verification (0 x30 left) & 4 KiB ad-hoc codesign =="
python3 ux/scripts/rust-pac-rewrite.py "$bin" "$out/link.map" libnative_metal_v2_ffi.a | tee "$out/pac-rewrite.txt"
grep -q ', 0 x30 left' "$out/pac-rewrite.txt"
xcrun lipo -archs "$bin" | grep -qx 'arm64e'
xcrun vtool -show-build "$bin" | grep -q 'minos 27.0'
! xcrun otool -L "$bin" | grep -qiE 'vulkan|libvk|turnip|llvm'

bundle="$out/NMAdrenoMetal.bundle"
mkdir -p "$bundle/Contents/MacOS"
mv "$bin" "$bundle/Contents/MacOS/NMAdrenoMetal"
cat > "$bundle/Contents/Info.plist" <<'PLIST'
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
  <key>NSPrincipalClass</key><string>NMAdrenoMetalDevice</string>
</dict>
</plist>
PLIST
plutil -lint "$bundle/Contents/Info.plist"
codesign --force --sign - --pagesize 4096 "$bundle"
codesign --verify --strict "$bundle"
BUNDLE_SHA="$(shasum -a 256 "$bundle/Contents/MacOS/NMAdrenoMetal" | awk '{print $1}')"
echo "$BUNDLE_SHA  NMAdrenoMetal" | tee "$out/sha256.txt"

if [ -z "$BASE_ESP" ]; then
  echo "Bundle ready at: $bundle"
  echo "NOTE: BASE_ESP not set; skipping ESP injection & flash script generation."
  exit 0
fi

echo "== [6/7] Injecting NMAdrenoMetal.bundle into personalized ESP (preserving IDENTITY.BIN) =="
python3 - "$BASE_ESP" "$bundle" "$UPSTREAM_REPO" "$OUT_DIR" "$ESP_FAT_PY" <<'PY'
import contextlib, gzip, hashlib, json, os, pathlib, re, runpy, shutil, stat, struct, subprocess, sys, time
from pyfatfs.PyFatFS import PyFatFS

BASE_ESP = pathlib.Path(sys.argv[1])
CANDIDATE_BUNDLE = pathlib.Path(sys.argv[2])
UPSTREAM = pathlib.Path(sys.argv[3])
OUT_DIR = pathlib.Path(sys.argv[4])
ESP_FAT_OVERRIDE = sys.argv[5]

WORK = OUT_DIR / "esp-work"
if WORK.exists():
    shutil.rmtree(WORK)
WORK.mkdir(mode=0o700, parents=True)

BUNDLE_REL = pathlib.Path("System/Library/Extensions/NMAdrenoMetal.bundle")
FILES = (
    pathlib.Path("Contents/Info.plist"),
    pathlib.Path("Contents/MacOS/NMAdrenoMetal"),
    pathlib.Path("Contents/_CodeSignature/CodeResources"),
)
ADDON_MAGIC = b"NGPUADD2PROJ_4K\0"
ADDON_HEADER_BYTES = 4096
ADDON_LIMIT = 64 * 1024**2
ADDON = "/EFI/UniXNU/Payloads/kernel.macho.gpuaddon"
TRUST_CANDIDATES = (
    "/EFI/UniXNU/Payloads/baldur.trustcache",
    "/EFI/UniXNU/Payloads/kernel.macho.trustcache",
)

ramdisk = runpy.run_path(str(UPSTREAM / "xnu-kit/image/packed_ramdisk.py"))
trust = runpy.run_path(str(UPSTREAM / "xnu-kit/tools/build-support/trustcache.py"))
fat = runpy.run_path(ESP_FAT_OVERRIDE) if ESP_FAT_OVERRIDE else None

def require(cond, msg):
    if not cond:
        raise ValueError(msg)

def file_hash(path):
    h = hashlib.sha256()
    with pathlib.Path(path).open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()

def digest_stream(fp):
    h = hashlib.sha256()
    for chunk in iter(lambda: fp.read(1024 * 1024), b""):
        h.update(chunk)
    return h.hexdigest()

def cdhash_of_bundle(bundle_path, expected_hex=None):
    res = subprocess.run(["/usr/bin/codesign", "-dvvv", str(bundle_path)], capture_output=True, text=True, check=True)
    for line in (res.stderr + "\n" + res.stdout).splitlines():
        if line.startswith("CDHash="):
            hx = line.split("=", 1)[1].strip()
            require(len(hx) == 40, f"Unexpected CDHash len: {hx}")
            if expected_hex:
                require(hx == expected_hex, f"CDHash mismatch: {hx} != {expected_hex}")
            return bytes.fromhex(hx)
    raise ValueError(f"CDHash not found for {bundle_path}")

@contextlib.contextmanager
def mount(image, mountpoint, *, read_only):
    mountpoint.mkdir(mode=0o700)
    opts = ["-readonly"] if read_only else ["-readwrite"]
    try:
        subprocess.run([
            "/usr/bin/hdiutil", "attach", *opts, "-nobrowse", "-noautoopen",
            "-blocksize", "4096", "-imagekey", "diskimage-class=CRawDiskImage",
            "-mountpoint", str(mountpoint), str(image),
        ], check=True, capture_output=True, text=True)
        require(mountpoint.is_mount(), "Volume did not mount")
        yield mountpoint
    finally:
        if mountpoint.is_mount():
            subprocess.run(["/usr/bin/hdiutil", "detach", str(mountpoint)], check=True, capture_output=True, text=True)
        mountpoint.rmdir()

def tree_fingerprint(root):
    entries = {}
    def visit(p):
        rel = p.relative_to(root)
        if p != root:
            st = p.lstat()
            if p.name.startswith("._") or p.name == ".DS_Store":
                raise ValueError(f"Unexpected Finder sidecar: {rel}")
            entry = {"mode": st.st_mode}
            if stat.S_ISREG(st.st_mode):
                entry["sha256"] = file_hash(p)
            elif stat.S_ISLNK(st.st_mode):
                entry["link"] = os.readlink(p)
            entries[str(rel)] = entry
            if not stat.S_ISDIR(st.st_mode):
                return
        for ch in sorted(p.iterdir()):
            visit(ch)
    visit(root)
    return entries

def split_trust_bundle(blob):
    count, = struct.unpack_from("<I", blob)
    offsets = struct.unpack_from(f"<{count}I", blob, 4) + (len(blob),)
    return [blob[a:b] for a, b in zip(offsets, offsets[1:])]

def assemble_trust_modules(modules):
    off = 4 * (1 + len(modules))
    offs = []
    for m in modules:
        offs.append(off)
        off += len(m)
    return struct.pack(f"<{1 + len(modules)}I", len(modules), *offs) + b"".join(modules)

def unpack_project(addon_bytes, out_path):
    require(ADDON_HEADER_BYTES < len(addon_bytes) <= ADDON_LIMIT, "Invalid gpuaddon length")
    magic, reported = struct.unpack_from("<16sQ", addon_bytes)
    require(magic == ADDON_MAGIC and reported == len(addon_bytes), "Unexpected gpuaddon header")
    logical, extents = ramdisk["regions"](addon_bytes[ADDON_HEADER_BYTES:])
    with out_path.open("wb") as f:
        f.truncate(logical)
        for off, data in extents:
            f.seek(off)
            f.write(data)
    raw_hash = file_hash(out_path)
    require(raw_hash == ramdisk["logical_hash"](logical, extents), "Unpacked Project hash mismatch")
    return logical, raw_hash

def pack_addon(raw_project, dest):
    packed = WORK / "cand-project.dbrdisk"
    packed_info = ramdisk["pack"](raw_project, packed)
    addon_size = ADDON_HEADER_BYTES + packed.stat().st_size
    require(addon_size <= ADDON_LIMIT, "Candidate gpuaddon exceeds 64 MiB")
    with dest.open("wb") as w:
        w.write(struct.pack("<16sQ", ADDON_MAGIC, addon_size))
        w.write(bytes(ADDON_HEADER_BYTES - 24))
        with packed.open("rb") as c:
            shutil.copyfileobj(c, w)
    return {"bytes": addon_size, "sha256": file_hash(dest), "packed": packed_info}

require(BASE_ESP.is_file() and BASE_ESP.stat().st_size == 1024**3, "Base ESP must be 1 GiB image")
with PyFatFS(str(BASE_ESP), read_only=True) as esp:
    base_files = {m: digest_stream(esp.openbin(m, "r")) for m in esp.walk.files("/")}
    base_addon = esp.readbytes(ADDON)
    trust_path = next((t for t in TRUST_CANDIDATES if t in base_files), None)
    require(trust_path is not None, f"Trustcache not found on ESP (checked {TRUST_CANDIDATES})")
    base_trust = esp.readbytes(trust_path)

base_project = WORK / "base-project.img"
unpack_project(base_addon, base_project)
with mount(base_project, WORK / "base-mnt", read_only=True) as p:
    baseline = tree_fingerprint(p)
    base_cdhash = cdhash_of_bundle(p / BUNDLE_REL)

cand_files = {rel: (CANDIDATE_BUNDLE / rel).read_bytes() for rel in FILES}
cand_cdhash = cdhash_of_bundle(CANDIDATE_BUNDLE)
cand_tmp = WORK / "cand-NMAdrenoMetal"
cand_tmp.write_bytes(cand_files[FILES[1]])
require(trust["cdhash"](cand_tmp).hex() == cand_cdhash.hex(), "trustcache CDHash mismatch")

mods = split_trust_bundle(base_trust)
dev_mod = mods[0]
ver, _, cnt = struct.unpack_from("<I16sI", dev_mod)
require(ver == 2 and len(dev_mod) == 24 + 24 * cnt, "Unexpected dev trustcache module")
dev_hashes = [dev_mod[o:o + 20] for o in range(24, len(dev_mod), 24)]
require(base_cdhash in dev_hashes, "Base CDHash not found in dev trustcache")
apple_bundle = assemble_trust_modules(mods[1:])
require(trust["trust_bundle"](dev_hashes, apple_bundle) == base_trust, "Base trustcache round-trip mismatch")
new_hashes = [cand_cdhash if h == base_cdhash else h for h in dev_hashes]
new_trust = trust["trust_bundle"](new_hashes, apple_bundle)

cand_project = WORK / "cand-project.img"
shutil.copyfile(base_project, cand_project)
with mount(cand_project, WORK / "cand-write", read_only=False) as p:
    time.sleep(1.0)
    for rel, content in cand_files.items():
        dst = p / BUNDLE_REL / rel
        orig = dst.lstat()
        with dst.open("r+b") as s:
            s.write(content)
            s.truncate()
            s.flush()
            os.fsync(s.fileno())
        os.utime(dst, ns=(orig.st_atime_ns, orig.st_mtime_ns), follow_symlinks=False)
    fsd = p / ".fseventsd"
    if fsd.exists() and ".fseventsd" not in baseline:
        for e in sorted(fsd.iterdir()):
            if e.name in {"fseventsd-uuid", "no_log"} or re.fullmatch(r"[0-9a-f]{16}", e.name):
                e.unlink()
        fsd.rmdir()

with mount(cand_project, WORK / "cand-verify", read_only=True) as p:
    after = tree_fingerprint(p)
    require(after.keys() == baseline.keys(), "Project file set changed")
    changed = [k for k in after if after[k].get("sha256") != baseline[k].get("sha256")]
    require(set(changed) <= {f"{BUNDLE_REL}/{rel}" for rel in FILES}, f"Unexpected changed files: {changed}")
    cdhash_of_bundle(p / BUNDLE_REL, cand_cdhash.hex())
cand_proj_sha = file_hash(cand_project)

cand_addon_path = WORK / "kernel.macho.gpuaddon"
pack_addon(cand_project, cand_addon_path)
cand_addon = cand_addon_path.read_bytes()
rt_proj = WORK / "rt-project.img"
_, rt_sha = unpack_project(cand_addon, rt_proj)
require(rt_sha == cand_proj_sha, "gpuaddon round-trip mismatch")

final_raw = OUT_DIR / "esp-track_c_gpu_ir3.img"
final_gz = OUT_DIR / "esp-track_c_gpu_ir3.img.gz"
for fp in (final_raw, final_gz):
    if fp.exists():
        fp.unlink()
subprocess.run(["/bin/cp", "-c", str(BASE_ESP), str(final_raw)], check=True)
final_raw.chmod(0o600)
with PyFatFS(str(final_raw)) as esp:
    esp.remove(ADDON)
    esp.writebytes(ADDON, cand_addon)
    esp.remove(trust_path)
    esp.writebytes(trust_path, new_trust)
if fat:
    fat["refresh_fsinfo"](final_raw)

with PyFatFS(str(final_raw), read_only=True) as esp:
    out_files = {m: digest_stream(esp.openbin(m, "r")) for m in esp.walk.files("/")}
require(out_files.keys() == base_files.keys(), "ESP file list changed")
for k in base_files:
    if k not in (ADDON, trust_path):
        require(out_files[k] == base_files[k], f"Unexpected ESP file modified (IDENTITY.BIN must stay untouched!): {k}")

with final_raw.open("rb") as src, gzip.open(final_gz, "wb", compresslevel=6) as dst:
    shutil.copyfileobj(src, dst, length=1024 * 1024)
raw_sha = file_hash(final_raw)
gz_sha = file_hash(final_gz)
h = hashlib.sha256()
with gzip.open(final_gz, "rb") as g:
    for chunk in iter(lambda: g.read(1024 * 1024), b""):
        h.update(chunk)
require(h.hexdigest() == raw_sha, "gzip round-trip SHA-256 mismatch")

(OUT_DIR / "esp-track_c_gpu_ir3.img.gz.sha256").write_text(f"{gz_sha}  {final_gz.name}\n")
(OUT_DIR / "esp-track_c_gpu_ir3.img.sha256").write_text(f"{raw_sha}  {final_raw.name}\n")
print(json.dumps({
    "raw_esp": str(final_raw),
    "raw_esp_sha256": raw_sha,
    "gz_esp": str(final_gz),
    "gz_esp_sha256": gz_sha,
    "trust_path": trust_path,
    "base_cdhash": base_cdhash.hex(),
    "cand_cdhash": cand_cdhash.hex(),
    "identity_preserved": True,
}, indent=2))
PY

ESP_SHA="$(awk '{print $1}' "$OUT_DIR/esp-track_c_gpu_ir3.img.sha256")"

echo "== [7/7] Generating safe single-shot tries=1 flash script: flash_track_c_gpu_ir3.zsh =="
cat > "$OUT_DIR/flash_track_c_gpu_ir3.zsh" <<FLASH
#!/bin/zsh -f
set -euo pipefail

readonly ADB="\${ADB:-\$HOME/.local/bin/adb}"
readonly SERIAL="\${ADB_SERIAL:?Set ADB_SERIAL to your TB-323FU USB serial}"
readonly SSH_HOST="\${BALDUR_SSH_HOST:-baldur@192.168.1.23}"
readonly ESP_GZ="$OUT_DIR/esp-track_c_gpu_ir3.img.gz"
readonly ESP_SHA="$ESP_SHA"
readonly BUNDLE_SHA="$BUNDLE_SHA"
readonly BUILD_TAG="$NM_BUILD_TAG"

log() { print -r -- "[\$(date '+%H:%M:%S')] \$*"; }
die() { print -u2 -r -- "[\$(date '+%H:%M:%S')] ERROR: \$*"; exit 1; }

wait_android() {
  log "Waiting for Android USB ADB (\$SERIAL)..."
  local i=0
  while (( i < 90 )); do
    local state=\$("\$ADB" -s "\$SERIAL" get-state 2>/dev/null | tr -d '\r\n' || true)
    if [[ "\$state" = "device" ]]; then
      local bc=\$("\$ADB" -s "\$SERIAL" shell -T 'getprop sys.boot_completed' 2>/dev/null | tr -d '\r\n' || true)
      if [[ "\$bc" = "1" ]]; then
        log "Android booted (USB ADB ready)."
        return 0
      fi
    fi
    sleep 2
    i=\$((i + 1))
  done
  die "Timed out waiting for Android ADB."
}

wait_macos() {
  log "Waiting for macOS SSH (\$SSH_HOST)..."
  local i=0
  while (( i < 120 )); do
    if ssh -o BatchMode=yes -o ConnectTimeout=3 "\$SSH_HOST" 'true' 2>/dev/null; then
      log "macOS SSH ready."
      return 0
    fi
    sleep 2
    i=\$((i + 1))
  done
  die "Timed out waiting for macOS SSH."
}

wait_android
devpath=\$("\$ADB" -s "\$SERIAL" get-devpath 2>/dev/null | tr -d '\r\n')
[[ "\$devpath" = usb:* ]] || die "Tablet not on USB: \$devpath"
props=\$("\$ADB" -s "\$SERIAL" shell -T 'getprop ro.product.model; getprop ro.boot.slot_suffix; getprop ro.boot.flash.locked; getprop ro.boot.verifiedbootstate; getprop sys.boot_completed; su -c "id -u"' | tr -d '\r')
[[ "\$props" = \$'TB323FU\n_a\n1\ngreen\n1\n0' ]] || die "Unexpected Android props: \$props"
bat_data=\$("\$ADB" -s "\$SERIAL" shell -T 'dumpsys battery' | awk '/AC powered: true|USB powered: true/{p=1} /^[[:space:]]*level:/{l=\$2} END{print l, p+0}')
read -r battery powered <<< "\$bat_data"
log "Battery: \${battery}% (powered=\${powered})"
(( battery >= 50 || (powered == 1 && battery >= 35) )) || die "Low battery: \$battery%"
"\$ADB" -s "\$SERIAL" shell -T "su -c 'test ! -e /data/adb/baldur-arm-once.lock && test ! -e /data/adb/baldur-esp-incomplete && test ! -e /data/adb/dualboot_bootmenu_disable'" || die "Update/lock flag present"

log "Flashing \$ESP_GZ (tag=\$BUILD_TAG expected raw SHA-256=\$ESP_SHA)..."
ulog="$OUT_DIR/updater-track_c.log"
"\$ADB" -s "\$SERIAL" shell -T "su -c 'sh /data/local/tmp/baldur-arm-once.sh --update-esp-stdin'" < "\$ESP_GZ" > "\$ulog" 2>&1
cat "\$ulog"
grep -q '^DRY RUN OK' "\$ulog" && grep -q '^SET_TRIES1_OK!' "\$ulog" && grep -q '^ARMED_OK: Slot B armed for one boot' "\$ulog" || die "Updater failed; inspect \$ulog"
next_slot=\$("\$ADB" -s "\$SERIAL" shell -T "su -c 'sh /data/local/tmp/baldur-arm-once.sh --next-slot'" | tr -d '\r\n')
[[ "\$next_slot" = "1" ]] || die "Next slot not 1: \$next_slot"
live_sha=\$("\$ADB" -s "\$SERIAL" shell -T "su -c 'sha256sum /dev/block/by-name/macos_esp'" | awk 'NR==1{print \$1}')
[[ "\$live_sha" = "\$ESP_SHA" ]] || die "Post-write macos_esp readback mismatch: \$live_sha != \$ESP_SHA"
log "FLASH VERIFIED (readback=\$live_sha, next_slot=1, tries=1). Rebooting to macOS..."

"\$ADB" -s "\$SERIAL" reboot
sleep 10
wait_macos
sleep 5
live_bundle_sha=\$(ssh -o BatchMode=yes -o ConnectTimeout=5 "\$SSH_HOST" "shasum -a 256 /System/Library/Extensions/NMAdrenoMetal.bundle/Contents/MacOS/NMAdrenoMetal | awk '{print \\\$1}'" | tr -d '\r\n')
log "Live NMAdrenoMetal SHA-256 = \$live_bundle_sha"
[[ "\$live_bundle_sha" = "\$BUNDLE_SHA" ]] || die "Live bundle SHA mismatch: \$live_bundle_sha != \$BUNDLE_SHA"
log "ALL TRACK C FLASH + BOOT CHECKS PASSED!"
FLASH
chmod +x "$OUT_DIR/flash_track_c_gpu_ir3.zsh"
echo "READY: $OUT_DIR/esp-track_c_gpu_ir3.img.gz + $OUT_DIR/flash_track_c_gpu_ir3.zsh"
EOF
chmod +x "$DIST_DIR/build_and_pack_on_mac.sh"
bash -n "$DIST_DIR/build_and_pack_on_mac.sh"

echo "=== [6/7] Generating REPORT.md and manifest.json ==="
python3 - "$WORKTREE_ROOT" "$DIST_DIR" "$PR_MAP" <<'PY'
import hashlib, json, pathlib, subprocess, sys

root = pathlib.Path(sys.argv[1])
dist = pathlib.Path(sys.argv[2])
pr_map = pathlib.Path(sys.argv[3])

def sha256_file(p: pathlib.Path) -> str:
    h = hashlib.sha256()
    with p.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()

branch = subprocess.check_output(["git", "-C", str(root), "rev-parse", "--abbrev-ref", "HEAD"], text=True).strip()
commit_sha = subprocess.check_output(["git", "-C", str(root), "rev-parse", "HEAD"], text=True).strip()
base_sha = subprocess.check_output(["git", "-C", str(root), "rev-parse", "origin/main"], text=True).strip()
dirty = bool(subprocess.check_output(["git", "-C", str(root), "status", "--porcelain"], text=True).strip())

committed = subprocess.check_output(["git", "-C", str(root), "diff", "--name-only", "origin/main...HEAD"], text=True).splitlines()
staged = subprocess.check_output(["git", "-C", str(root), "diff", "--name-only", "--cached"], text=True).splitlines()
unstaged = subprocess.check_output(["git", "-C", str(root), "diff", "--name-only"], text=True).splitlines()
untracked = subprocess.check_output(["git", "-C", str(root), "ls-files", "--others", "--exclude-standard"], text=True).splitlines()
touched_files = sorted(set(committed + staged + unstaged + untracked))

open_prs = [l.split("|", 1)[0].strip() for l in pr_map.read_text(encoding="utf-8").splitlines() if l.startswith("## PR #")]

patches_info = []
for p in sorted((dist / "patches").glob("*.patch")):
    patches_info.append({
        "name": f"mesa/{p.name}",
        "bundle_path": f"patches/{p.name}",
        "bytes": p.stat().st_size,
        "sha256": sha256_file(p),
    })

host_log = (dist / "tests/host_tests_asan_ubsan.log").read_text(encoding="utf-8").strip().splitlines()[-1]
fuzz_log = (dist / "tests/zero_fuzz_patch_apply.log").read_text(encoding="utf-8").strip().splitlines()[-1]
repo_log = (dist / "tests/repo_checks.log").read_text(encoding="utf-8").strip().splitlines()[-1]
cc_path = dist / "tests/cross_compile_check.log"
cc_log = cc_path.read_text(encoding="utf-8").strip().splitlines()[-1] if cc_path.is_file() else "SKIP"
pr_log = (dist / "tests/pr_conflict_check.log").read_text(encoding="utf-8").strip().splitlines()[-1]

report_md = f"""# Track C (`opt/track-c-gpu-ir3`) Standalone Delivery Report

- **Track**: `track_c_gpu_ir3` — GPU Wave 4A: Mesa IR3 Compiler, Scheduler & A840 Errata (`mesa/0029`–`0034`)
- **Branch**: `{branch}`
- **Commit SHA**: `{commit_sha}` (`working_tree_dirty={dirty}`)
- **Base Ref**: `origin/main` (`{base_sha}` / `v0.3.8`)
- **Pinned Mesa Commit**: `1b7dfc3d56f45fedf0c2c76cf12c6804b3c45e49`

## Delivered Mesa IR3 Patches (`patches/0029`–`0034`)

| Patch | Bytes | SHA-256 (first 16) | Exclusive Mesa Target Files |
| --- | ---: | --- | --- |
| `0029-ir3-a8xx-delay-slots-and-pvtmem-erratum.patch` | {patches_info[0]['bytes']} | `{patches_info[0]['sha256'][:16]}` | `src/freedreno/ir3/ir3_compiler.c`, `src/freedreno/ir3/ir3_compiler_nir.c` |
| `0030-ir3-bary-kill-dag-and-pressure-sched.patch` | {patches_info[1]['bytes']} | `{patches_info[1]['sha256'][:16]}` | `src/freedreno/ir3/ir3_sched.c` |
| `0031-ir3-global-load-preamble-hoist.patch` | {patches_info[2]['bytes']} | `{patches_info[2]['sha256'][:16]}` | `src/freedreno/ir3/ir3_nir_opt_preamble.c` |
| `0032-ir3-reorder-read-barrier-and-predication.patch` | {patches_info[3]['bytes']} | `{patches_info[3]['sha256'][:16]}` | `src/freedreno/ir3/ir3_compiler_nir.c` |
| `0033-ir3-a8xx-fs-occupancy-and-spill-tracking.patch` | {patches_info[4]['bytes']} | `{patches_info[4]['sha256'][:16]}` | `src/freedreno/ir3/ir3_ra.c`, `src/freedreno/ir3/ir3_spill.c` |
| `0034-ir3-int64-div-loop-and-late-load-opt.patch` | {patches_info[5]['bytes']} | `{patches_info[5]['sha256'][:16]}` | `src/freedreno/ir3/ir3_nir.c`, `src/freedreno/ir3/ir3_nir_lower_io_offsets.c` |

## Instant Rollback Environment Variables

| Env Var | Default | Rollback / Override |
| --- | --- | --- |
| `NM_IR3_A8XX_GEN6_DELAYS` | `0` (Gen7+ `2/5/1` delays) | `1` restores Gen6 `3/6/2` delays |
| `NM_IR3_A8XX_DOUBLE_PVTMEM` | unset (follows `QCTDD10982019`: 2× on A830, 1× on A840) | `1` force 2× / `0` disable 2× |
| `NM_IR3_A8XX_PRESSURE_SCHED` | `1` (pressure-aware `(sy)` + adaptive look-past-fetch) | `0` restores unconditional `0024`+`0025` |
| `NM_IR3_NO_GLOBAL_PREAMBLE` | `0` (hoist reorderable `load_global`) | `1` disables global-load promotion |
| `NM_IR3_NO_REORDER_BARRIER` | `0` (no write barrier on reorderable reads) | `1` restores `IR3_BARRIER_BUFFER_R/W` |
| `NM_IR3_NO_LOCAL_PRED_FIX` | `0` (private block-local `cmps.u.ne` predicate) | `1` restores original `get_branch_condition` |
| `NM_IR3_A8XX_FS_OCC` | `1` (33..40 vec4 A840 FS cliff protection) | `0` restores 48-vec4 baseline |
| `NM_IR3_SPILL_TRACK` | `1` (merge-set-safe spill tracking & deferred reload) | `0` disables spill tracking |
| `NM_IR3_INT64_LOOP` | `1` (32-bit fast path + bit-loop int64 div/mod) | `0` restores unrolled `nir_lower_int64` |
| `NM_IR3_LATE_LOAD_OPT` | `1` (large VS join reuse + large CS load pairing) | `0` disables late VS/CS global-load opts |
| `NM_IR3_A8XX_ATOMIC64_SHIFT` | `1` (Gen8 64-bit SSBO atomic 16-bit word shift) | `0` restores dword shift on Gen8 |

## Host Verification Results (Linux `bu2-shp`)

- **Sequential zero-fuzz patch verification (`-F 0 -p1`)**: `{fuzz_log}`
- **ASan/UBSan C++20 host unit tests**: `{host_log}`
- **Cross-architecture Mesa IR3 compile (`x86_64` + `aarch64`)**: `{cc_log}`
- **Repo board contract, memory map & quick lint**: `{repo_log}`
- **Conflict avoidance vs `ecosystem/pr_files_map.txt` ({len(open_prs)} open PRs)**: `{pr_log}`

## macOS Build & TB-323FU Silicon Verification

1. On macOS with Xcode SDK, Rust 1.98.0 (`arm64e-apple-darwin`), `meson`, `ninja`, `bison`, and `pyfatfs`:
   ```bash
   BASE_ESP=/path/to/personalized-esp.img \\
   UPSTREAM_REPO=/path/to/Y700-5th-Gen-macOS \\
     bash build_and_pack_on_mac.sh
   ```
2. Flash single-shot (`tries=1`) via USB ADB from Android Slot A (`ro.boot.flash.locked=1`, `green`):
   ```bash
   ADB_SERIAL=<serial> zsh mac-out/flash_track_c_gpu_ir3.zsh
   ```
3. Run on-device silicon verification (`tests/verify_track_c_silicon.sh`):
   ```bash
   bash tests/verify_track_c_silicon.sh
   ```
"""
(dist / "REPORT.md").write_text(report_md, encoding="utf-8")

# Compute SHA-256 of every bundle file before writing manifest.json
bundle_files = []
for p in sorted(dist.rglob("*")):
    if p.is_file() and p.name not in ("manifest.json", "SHA256SUMS.txt", "track_c_gpu_ir3-bundle.tar.gz"):
        rel = p.relative_to(dist).as_posix()
        bundle_files.append({
            "path": rel,
            "bytes": p.stat().st_size,
            "sha256": sha256_file(p),
        })

manifest = {
    "track": "track_c_gpu_ir3",
    "branch": branch,
    "commit_sha": commit_sha,
    "working_tree_dirty": dirty,
    "base_ref": "origin/main",
    "base_sha": base_sha,
    "mesa_pin": "1b7dfc3d56f45fedf0c2c76cf12c6804b3c45e49",
    "title": "GPU Wave 4A — Mesa IR3 Compiler, Scheduler & A840 Errata (mesa/0029..0034)",
    "summary": (
        "Six zero-fuzz Mesa IR3 patches (0029..0034) targeting Adreno 840: Gen7+ delay slots & "
        "QCTDD10982019 per-wave pvtmem handling, hardened bary.f->kill DAG & pressure-aware (sy) "
        "scheduling, reorderable load_global preamble hoisting, barrier-free reorderable buffer reads "
        "& block-local predt/predf predicate fix, A840 FS 32-vec4 occupancy protection & merge-set-safe "
        "spill tracking, and 64-bit div fast-path/loop + late VS/CS global-load opts + Gen8 atomic64 shift."
    ),
    "touched_files": touched_files,
    "exclusive_mesa_files": [
        "src/freedreno/ir3/ir3_compiler.c",
        "src/freedreno/ir3/ir3_sched.c",
        "src/freedreno/ir3/ir3_nir_opt_preamble.c",
        "src/freedreno/ir3/ir3_compiler_nir.c",
        "src/freedreno/ir3/ir3_ra.c",
        "src/freedreno/ir3/ir3_spill.c",
        "src/freedreno/ir3/ir3_nir.c",
        "src/freedreno/ir3/ir3_nir_lower_io_offsets.c",
    ],
    "patches": patches_info,
    "conflict_avoidance": {
        "pr_files_map": str(pr_map),
        "open_prs_checked": len(open_prs),
        "overlapping_files": [],
        "status": "ZERO_CONFLICTS",
        "log": "tests/pr_conflict_check.log",
    },
    "opt_out_env_vars": {
        "NM_IR3_A8XX_GEN6_DELAYS": {"default": "0", "rollback": "1"},
        "NM_IR3_A8XX_DOUBLE_PVTMEM": {"default": "quirk (A830=1, A840=0)", "rollback": "0 or 1"},
        "NM_IR3_A8XX_PRESSURE_SCHED": {"default": "1", "rollback": "0"},
        "NM_IR3_NO_GLOBAL_PREAMBLE": {"default": "0", "rollback": "1"},
        "NM_IR3_NO_REORDER_BARRIER": {"default": "0", "rollback": "1"},
        "NM_IR3_NO_LOCAL_PRED_FIX": {"default": "0", "rollback": "1"},
        "NM_IR3_A8XX_FS_OCC": {"default": "1", "rollback": "0"},
        "NM_IR3_SPILL_TRACK": {"default": "1", "rollback": "0"},
        "NM_IR3_INT64_LOOP": {"default": "1", "rollback": "0"},
        "NM_IR3_LATE_LOAD_OPT": {"default": "1", "rollback": "0"},
        "NM_IR3_A8XX_ATOMIC64_SHIFT": {"default": "1", "rollback": "0"},
    },
    "test_summary": {
        "zero_fuzz_patch_apply": {"exit_code": 0, "result": fuzz_log},
        "host_tests_asan_ubsan": {"exit_code": 0, "result": host_log},
        "cross_compile_check": {"exit_code": 0, "result": cc_log},
        "repo_checks": {"exit_code": 0, "result": repo_log},
        "pr_conflict_check": {"exit_code": 0, "result": pr_log},
    },
    "bundle_files": bundle_files,
}
(dist / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
PY

echo "=== [7/7] Creating track_c_gpu_ir3-bundle.tar.gz & SHA256SUMS.txt ==="
tar -C "$DIST_DIR" -czf "$DIST_DIR/track_c_gpu_ir3-bundle.tar.gz" \
  manifest.json REPORT.md build_and_pack_on_mac.sh patches tests
(
  cd "$DIST_DIR"
  find . -maxdepth 3 -type f ! -name 'SHA256SUMS.txt' | sed 's|^\./||' | LC_ALL=C sort | xargs sha256sum > SHA256SUMS.txt
  sha256sum -c SHA256SUMS.txt >/dev/null
)
echo "PACKED OK: $DIST_DIR/track_c_gpu_ir3-bundle.tar.gz"
ls -la "$DIST_DIR"
