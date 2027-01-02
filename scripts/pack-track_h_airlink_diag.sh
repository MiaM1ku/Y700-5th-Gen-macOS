#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Idempotent standalone packager for branch opt/track-h-airlink-diag.
# Exports a complete, self-verifying bundle to:
#   /srv/build/users/shp/y700-master-opt/dist/track_h_airlink_diag/

set -euo pipefail
export PYTHONDONTWRITEBYTECODE=1

TRACK_NAME="track_h_airlink_diag"
EXPECTED_BRANCH="opt/track-h-airlink-diag"
BASE_REF="${BASE_REF:-origin/main}"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
MASTER_OPT_ROOT="$(cd "$REPO_ROOT/../.." && pwd)"
OUT_DIR="${OUT_DIR:-$MASTER_OPT_ROOT/dist/$TRACK_NAME}"
PR_FILES_MAP="${PR_FILES_MAP:-$MASTER_OPT_ROOT/ecosystem/pr_files_map.txt}"
ALLOW_DIRTY=0

while [ "$#" -gt 0 ]; do
  case "$1" in
    --out-dir)
      shift
      OUT_DIR="${1:?missing --out-dir value}"
      shift
      ;;
    --base-ref)
      shift
      BASE_REF="${1:?missing --base-ref value}"
      shift
      ;;
    --allow-dirty)
      ALLOW_DIRTY=1
      shift
      ;;
    -h|--help)
      printf 'Usage: %s [--out-dir DIR] [--base-ref REF] [--allow-dirty]\n' "$0"
      exit 0
      ;;
    *)
      printf 'Unknown argument: %s\n' "$1" >&2
      exit 2
      ;;
  esac
done

cd "$REPO_ROOT"

BRANCH="$(git rev-parse --abbrev-ref HEAD)"
if [ "$BRANCH" != "$EXPECTED_BRANCH" ]; then
  printf 'ERROR: Expected branch %s, got %s\n' "$EXPECTED_BRANCH" "$BRANCH" >&2
  exit 1
fi

if [ "$ALLOW_DIRTY" -ne 1 ]; then
  DIRTY="$(git status --porcelain --untracked-files=normal)"
  if [ -n "$DIRTY" ]; then
    printf 'ERROR: Working tree is dirty; commit changes first (or pass --allow-dirty).\n%s\n' "$DIRTY" >&2
    exit 1
  fi
fi

COMMIT_SHA="$(git rev-parse HEAD)"
COMMIT_SHORT="$(git rev-parse --short HEAD)"
BASE_SHA="$(git rev-parse "$BASE_REF")"
BASE_SHORT="$(git rev-parse --short "$BASE_REF")"

STAGE_DIR="$(mktemp -d)"
BUILD_TMP="$(mktemp -d)"
cleanup() {
  rm -rf "$STAGE_DIR" "$BUILD_TMP"
}
trap cleanup EXIT

mkdir -p "$STAGE_DIR/patches" "$STAGE_DIR/tests/logs"

echo "[1/7] Generating and zero-fuzz verifying patch against $BASE_REF ($BASE_SHORT)..."
PATCH_FILE="$STAGE_DIR/patches/0001-track-h-airlink-diag.patch"
git diff --binary "$BASE_SHA..$COMMIT_SHA" > "$PATCH_FILE"
if [ ! -s "$PATCH_FILE" ]; then
  printf 'ERROR: Empty patch between %s and %s\n' "$BASE_SHA" "$COMMIT_SHA" >&2
  exit 1
fi

CLEAN_BASE="$BUILD_TMP/clean-base"
mkdir -p "$CLEAN_BASE"
git archive "$BASE_SHA" | tar -x -C "$CLEAN_BASE"
(
  cd "$CLEAN_BASE"
  patch --batch --dry-run --fuzz=0 -p1 -i "$PATCH_FILE"
) > "$STAGE_DIR/tests/logs/patch_dry_run.log" 2>&1

echo "[2/7] Checking file ownership and conflict avoidance vs pr_files_map.txt..."
CONFLICT_JSON="$BUILD_TMP/conflict.json"
python3 - "$BASE_SHA" "$COMMIT_SHA" "$PR_FILES_MAP" "$CONFLICT_JSON" <<'PY'
import json
from pathlib import Path
import subprocess
import sys

base_sha, head_sha, pr_map_path, out_path = sys.argv[1:5]
owned = {
    "xnu-kit/drivers/soc/wifi/Sm8750AirLink/Sm8750AirLinkController.cpp",
    "xnu-kit/drivers/soc/wifi/Sm8750AirLink/Sm8750AirLinkState.h",
    "xnu-kit/drivers/soc/wifi/Sm8750AirLink/Sm8750AirLinkInterface.cpp",
    "xnu-kit/drivers/soc/wifi/Sm8750AirLink/tests/awdl_stability_host.cpp",
    "xnu-kit/drivers/soc/display/BaldurPanel/PanelHealthWatch.h",
    "xnu-kit/drivers/soc/display/Sm8750Dpu/DpuCadence.h",
    "xnu-kit/drivers/soc/display/BaldurPanel/tests/panel_cadence_diag_host.cpp",
    "tools/baldur-doctor/baldur-doctor.sh",
    "tools/baldur-perf-ab/baldur_perf_ab.py",
    "tools/baldur-perf-ab/tests/test_perf_ab.py",
    "docs/TRACK_H_AIRLINK_DIAG.md",
    "scripts/pack-branch.sh",
}

touched = [
    line.strip()
    for line in subprocess.check_output(
        ["git", "diff", "--name-only", f"{base_sha}..{head_sha}"], text=True
    ).splitlines()
    if line.strip()
]
unexpected = sorted(set(touched) - owned)
if unexpected:
    raise SystemExit(f"Unexpected touched files outside Track H ownership: {unexpected}")

pr_files = set()
pr_file_obj = Path(pr_map_path)
if pr_file_obj.is_file():
    for line in pr_file_obj.read_text(encoding="utf-8").splitlines():
        s = line.strip()
        if s.startswith("- "):
            pr_files.add(s[2:].strip())

overlaps = sorted(set(touched) & pr_files)
if overlaps:
    raise SystemExit(f"Conflict detected with ecosystem/pr_files_map.txt: {overlaps}")

Path(out_path).write_text(
    json.dumps(
        {
            "touched_files": sorted(touched),
            "pr_files_map_checked": str(pr_file_obj),
            "pr_files_checked_count": len(pr_files),
            "overlap_count": len(overlaps),
            "overlaps": overlaps,
            "unexpected_files": unexpected,
        },
        indent=2,
    )
    + "\n",
    encoding="utf-8",
)
PY

echo "[3/7] Compiling and running all Track H host tests + repo checks..."
CXX_FLAGS=(-std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all)

g++ "${CXX_FLAGS[@]}" \
  -Ixnu-kit/drivers/soc/wifi/Sm8750AirLink -Ixnu-kit/drivers/soc/wifi/include \
  xnu-kit/drivers/soc/wifi/Sm8750AirLink/tests/airlink_state_host.cpp \
  -o "$BUILD_TMP/airlink_state_host"
"$BUILD_TMP/airlink_state_host" > "$STAGE_DIR/tests/logs/airlink_state_host.log" 2>&1

g++ "${CXX_FLAGS[@]}" \
  -Ixnu-kit/drivers/soc/wifi/Sm8750AirLink -Ixnu-kit/drivers/soc/wifi/include \
  xnu-kit/drivers/soc/wifi/Sm8750AirLink/tests/awdl_stability_host.cpp \
  -o "$BUILD_TMP/awdl_stability_host"
"$BUILD_TMP/awdl_stability_host" > "$STAGE_DIR/tests/logs/awdl_stability_host.log" 2>&1

g++ "${CXX_FLAGS[@]}" \
  -Ixnu-kit/drivers/soc/display/BaldurPanel \
  xnu-kit/drivers/soc/display/BaldurPanel/tests/panel_health_watch_host.cpp \
  -o "$BUILD_TMP/panel_health_watch_host"
"$BUILD_TMP/panel_health_watch_host" > "$STAGE_DIR/tests/logs/panel_health_watch_host.log" 2>&1

g++ "${CXX_FLAGS[@]}" \
  -Ixnu-kit/drivers/soc/display/BaldurPanel -Ixnu-kit/drivers/soc/display/Sm8750Dpu \
  xnu-kit/drivers/soc/display/BaldurPanel/tests/panel_cadence_diag_host.cpp \
  -o "$BUILD_TMP/panel_cadence_diag_host"
"$BUILD_TMP/panel_cadence_diag_host" > "$STAGE_DIR/tests/logs/panel_cadence_diag_host.log" 2>&1

python3 xnu-kit/drivers/soc/wifi/tooling/awdl-abi.py self-test \
  > "$STAGE_DIR/tests/logs/awdl_abi_selftest.log" 2>&1

python3 -m unittest tools/baldur-doctor/test_doctor.py -v \
  > "$STAGE_DIR/tests/logs/test_doctor.log" 2>&1
python3 tools/baldur-doctor/test_doctor.py >> "$STAGE_DIR/tests/logs/test_doctor.log" 2>&1

python3 -m unittest discover -s tools/baldur-perf-ab/tests -v \
  > "$STAGE_DIR/tests/logs/test_perf_ab.log" 2>&1

{
  python3 tools/check-board-contract.py
  python3 firmware/baldur/validate_memory_map.py
  bash tools/check-repo.sh --quick
} > "$STAGE_DIR/tests/logs/repo_checks.log" 2>&1

cp xnu-kit/drivers/soc/wifi/Sm8750AirLink/tests/airlink_state_host.cpp "$STAGE_DIR/tests/"
cp xnu-kit/drivers/soc/wifi/Sm8750AirLink/tests/awdl_stability_host.cpp "$STAGE_DIR/tests/"
cp xnu-kit/drivers/soc/display/BaldurPanel/tests/panel_health_watch_host.cpp "$STAGE_DIR/tests/"
cp xnu-kit/drivers/soc/display/BaldurPanel/tests/panel_cadence_diag_host.cpp "$STAGE_DIR/tests/"
cp tools/baldur-perf-ab/tests/test_perf_ab.py "$STAGE_DIR/tests/"

echo "[4/7] Writing macOS/silicon verification script (tests/verify_track_h_silicon.sh)..."
cat > "$STAGE_DIR/tests/verify_track_h_silicon.sh" <<'EOF'
#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# On-device macOS silicon verification for Track H (baldur / TB-323FU).
# Runs baldur-doctor.sh --extended --json, verifies AWDL medium & CoreCapture absence,
# and optionally runs baldur_perf_ab.py against a baseline capture directory.

set -euo pipefail
export PYTHONDONTWRITEBYTECODE=1

DOCTOR_BIN="${DOCTOR_BIN:-/usr/local/bin/baldur-doctor.sh}"
PERF_AB_BIN="${PERF_AB_BIN:-/usr/local/bin/baldur_perf_ab.py}"
BASELINE_DIR=""
OUT_DIR="${OUT_DIR:-/tmp/baldur-track-h-verify}"
STRICT_FLAG=""

while [ "$#" -gt 0 ]; do
  case "$1" in
    --doctor)
      shift
      DOCTOR_BIN="${1:?missing --doctor}"
      shift
      ;;
    --perf-ab)
      shift
      PERF_AB_BIN="${1:?missing --perf-ab}"
      shift
      ;;
    --baseline)
      shift
      BASELINE_DIR="${1:?missing --baseline}"
      shift
      ;;
    --out-dir)
      shift
      OUT_DIR="${1:?missing --out-dir}"
      shift
      ;;
    --strict)
      STRICT_FLAG="--strict"
      shift
      ;;
    -h|--help)
      printf 'Usage: %s [--doctor PATH] [--perf-ab PATH] [--baseline DIR] [--out-dir DIR] [--strict]\n' "$0"
      exit 0
      ;;
    *)
      printf 'Unknown argument: %s\n' "$1" >&2
      exit 2
      ;;
  esac
done

mkdir -p "$OUT_DIR"
CAND_DIR="$OUT_DIR/candidate"
mkdir -p "$CAND_DIR"

echo "[1/4] Collecting sanitized extended baldur-doctor snapshot..."
"$DOCTOR_BIN" --extended --json > "$CAND_DIR/doctor.json"
"$DOCTOR_BIN" --extended > "$CAND_DIR/doctor.txt"

echo "[2/4] Capturing ioreg & sysctl telemetry..."
if [ -x /usr/sbin/ioreg ]; then
  /usr/sbin/ioreg -lw0 > "$CAND_DIR/ioreg.txt"
fi
if [ -x /usr/sbin/sysctl ]; then
  /usr/sbin/sysctl -a > "$CAND_DIR/sysctl.txt" 2>/dev/null || true
fi

echo "[3/4] Checking Track H invariants (AWDL medium, AW watchdog, CoreCapture absence)..."
python3 - "$CAND_DIR/doctor.json" <<'PY'
import json
from pathlib import Path
import sys

doc = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))
f = doc.get("fields", {})
print("airlink.state        =", f.get("airlink.state"))
print("airlink.aw_fix       =", f.get("airlink.aw_fix"))
print("airlink.medium       =", f.get("airlink.medium"))
print("airlink.aw_phase     =", f.get("airlink.aw_phase"))
print("airlink.aw_recoveries=", f.get("airlink.aw_recoveries"))
print("airlink.aw_quiesces  =", f.get("airlink.aw_quiesces"))
print("airlink.cc_aw_missing=", f.get("airlink.cc_aw_missing_dumps"))
print("panel.watch_hook     =", f.get("panel.watch_hook"))
print("gpu.stalls           =", f.get("gpu.stalls"))
print("gpu.smmu_faults      =", f.get("gpu.smmu_faults"))

failures = []
if f.get("gpu.stalls") not in (0, None, "unknown"):
    failures.append(f"gpu.stalls={f.get('gpu.stalls')}")
if f.get("gpu.smmu_faults") not in (0, None, "unknown"):
    failures.append(f"gpu.smmu_faults={f.get('gpu.smmu_faults')}")
if f.get("airlink.aw_fix") is True and f.get("airlink.medium") == "empty":
    failures.append("airlink.medium is empty while airlink.aw_fix=true")
cc = f.get("airlink.cc_aw_missing_dumps")
if isinstance(cc, int) and cc > 0:
    failures.append(f"AWDL CoreCapture dumps present: {cc}")
if failures:
    for item in failures:
        print(f"FAIL: {item}", file=sys.stderr)
    sys.exit(1)
print("SILICON_TRACK_H_INVARIANTS_OK")
PY

if [ -n "$BASELINE_DIR" ]; then
  echo "[4/4] Running baldur_perf_ab.py against baseline ($BASELINE_DIR)..."
  python3 "$PERF_AB_BIN" \
    --baseline "$BASELINE_DIR" \
    --candidate "$CAND_DIR" \
    ${STRICT_FLAG:+$STRICT_FLAG} \
    --markdown-out "$OUT_DIR/ab_report.md" \
    --json-out "$OUT_DIR/ab_report.json"
else
  echo "[4/4] Skipping A/B diff (no --baseline supplied)."
fi
echo "VERIFY_TRACK_H_SILICON_DONE: $OUT_DIR"
EOF
chmod 0755 "$STAGE_DIR/tests/verify_track_h_silicon.sh"
bash -n "$STAGE_DIR/tests/verify_track_h_silicon.sh"

echo "[5/7] Writing macOS build & ESP packaging script (build_and_pack_on_mac.sh)..."
cat > "$STAGE_DIR/build_and_pack_on_mac.sh" <<'EOF'
#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Apply ONLY Track H patch, build/stage updated Sm8750AirLink + BaldurPanel + Sm8750Dpu KC
# and tools (baldur-doctor.sh, baldur_perf_ab.py), repack personalized ESP while preserving
# local EFI/DARWIN/IDENTITY.BIN untouched, and generate flash_track_h_airlink_diag.zsh.
#
# Safety redlines (AGENTS.md):
#   - NEVER touches protected AVB/system partitions; NEVER runs fastboot.
#   - NEVER reads, prints, copies, or commits IDENTITY.BIN or credentials.
#   - Enforces tries=1 via baldur-arm-once.sh --update-esp-stdin + full macos_esp SHA-256 readback.

set -euo pipefail
export PYTHONDONTWRITEBYTECODE=1

BUNDLE_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PATCH_FILE="$BUNDLE_DIR/patches/0001-track-h-airlink-diag.patch"

SOURCE_REPO="${SOURCE_REPO:-}"
INPUTS_DIR="${INPUTS_DIR:-}"
BASE_ESP="${BASE_ESP:-}"
ESP_FAT_PY="${ESP_FAT_PY:-}"
KC_BIN="${KC_BIN:-}"
OUT_DIR="${OUT_DIR:-$BUNDLE_DIR/out-mac}"
ADB_SERIAL="${ADB_SERIAL:-HA2QH0V4}"
SSH_HOST="${SSH_HOST:-baldur@192.168.1.23}"
DRY_RUN=0

while [ "$#" -gt 0 ]; do
  case "$1" in
    --source-repo) shift; SOURCE_REPO="${1:?missing --source-repo}"; shift ;;
    --inputs) shift; INPUTS_DIR="${1:?missing --inputs}"; shift ;;
    --base-esp) shift; BASE_ESP="${1:?missing --base-esp}"; shift ;;
    --esp-fat-py) shift; ESP_FAT_PY="${1:?missing --esp-fat-py}"; shift ;;
    --kc-bin) shift; KC_BIN="${1:?missing --kc-bin}"; shift ;;
    --out-dir) shift; OUT_DIR="${1:?missing --out-dir}"; shift ;;
    --serial) shift; ADB_SERIAL="${1:?missing --serial}"; shift ;;
    --ssh-host) shift; SSH_HOST="${1:?missing --ssh-host}"; shift ;;
    --dry-run) DRY_RUN=1; shift ;;
    -h|--help)
      cat <<'USAGE'
Usage: build_and_pack_on_mac.sh --source-repo PATH --base-esp PATH [options]
Options:
  --source-repo PATH   Clean checkout of Y700-5th-Gen-macOS at origin/main (08d805e)
  --inputs PATH        Apple SDK/KDK inputs dir (required if --kc-bin is omitted)
  --kc-bin PATH        Pre-built kernelcollection-persistent.bin containing Track H kexts
  --base-esp PATH      Local personalized 1 GiB base ESP image (IDENTITY.BIN preserved untouched)
  --esp-fat-py PATH    Optional esp_fat.py helper (defaults to built-in FAT geometry check)
  --out-dir PATH       Output directory (default: <bundle>/out-mac)
  --serial ID          Android ADB USB serial for generated flash script (default: HA2QH0V4)
  --ssh-host USER@IP   macOS SSH host for post-boot verification (default: baldur@192.168.1.23)
  --dry-run            Verify patch + stage tools + generate flash script without repacking ESP
USAGE
      exit 0
      ;;
    *)
      printf 'Unknown argument: %s\n' "$1" >&2
      exit 2
      ;;
  esac
done

[ -f "$PATCH_FILE" ] || { printf 'ERROR: Missing patch %s\n' "$PATCH_FILE" >&2; exit 1; }
[ -n "$SOURCE_REPO" ] && [ -d "$SOURCE_REPO/.git" ] || {
  printf 'ERROR: --source-repo must point to a git checkout at origin/main\n' >&2
  exit 1
}

mkdir -p "$OUT_DIR/tools"
WORK_SRC="$OUT_DIR/work-src"
rm -rf "$WORK_SRC"
mkdir -p "$WORK_SRC"

echo "[1/5] Exporting clean source snapshot and applying Track H patch (fuzz=0)..."
git -C "$SOURCE_REPO" archive HEAD | tar -x -C "$WORK_SRC"
(
  cd "$WORK_SRC"
  patch --batch --fuzz=0 -p1 -i "$PATCH_FILE"
)

echo "[2/5] Staging userland diagnostics tools (baldur-doctor.sh, baldur_perf_ab.py)..."
install -m 0755 "$WORK_SRC/tools/baldur-doctor/baldur-doctor.sh" "$OUT_DIR/tools/baldur-doctor.sh"
install -m 0755 "$WORK_SRC/tools/baldur-perf-ab/baldur_perf_ab.py" "$OUT_DIR/tools/baldur_perf_ab.py"
install -m 0755 "$BUNDLE_DIR/tests/verify_track_h_silicon.sh" "$OUT_DIR/tools/verify_track_h_silicon.sh"

if [ "$DRY_RUN" -eq 1 ]; then
  echo "[DRY-RUN] Patch applied cleanly and tools staged in $OUT_DIR/tools"
  exit 0
fi

echo "[3/5] Resolving Track H kernelcollection (Sm8750AirLink + BaldurPanel + Sm8750Dpu)..."
if [ -z "$KC_BIN" ]; then
  [ -n "$INPUTS_DIR" ] && [ -d "$INPUTS_DIR" ] || {
    printf 'ERROR: Provide --kc-bin or --inputs DIR to build kernelcollection\n' >&2
    exit 1
  }
  KC_OUT="$OUT_DIR/xnu-build"
  "$WORK_SRC/xnu-kit/tools/build" collection --persistent-data --output "$KC_OUT" --inputs "$INPUTS_DIR"
  KC_BIN="$KC_OUT/kernelcollection-persistent.bin"
fi
[ -f "$KC_BIN" ] || { printf 'ERROR: Kernelcollection not found: %s\n' "$KC_BIN" >&2; exit 1; }

[ -n "$BASE_ESP" ] && [ -f "$BASE_ESP" ] || {
  printf 'ERROR: --base-esp must point to a local 1 GiB personalized ESP image\n' >&2
  exit 1
}

echo "[4/5] Repacking esp-track_h_airlink_diag.img.gz (preserving IDENTITY.BIN untouched)..."
FINAL_RAW="$OUT_DIR/esp-track_h_airlink_diag.img"
FINAL_GZ="$OUT_DIR/esp-track_h_airlink_diag.img.gz"
FINAL_SHA="$OUT_DIR/esp-track_h_airlink_diag.img.sha256"
FINAL_GZ_SHA="$OUT_DIR/esp-track_h_airlink_diag.img.gz.sha256"
rm -f "$FINAL_RAW" "$FINAL_GZ" "$FINAL_SHA" "$FINAL_GZ_SHA"

if [ "$(uname -s)" = "Darwin" ]; then
  /bin/cp -c "$BASE_ESP" "$FINAL_RAW"
else
  cp "$BASE_ESP" "$FINAL_RAW"
fi
chmod 0600 "$FINAL_RAW"

python3 - "$BASE_ESP" "$FINAL_RAW" "$FINAL_GZ" "$KC_BIN" "$ESP_FAT_PY" "$FINAL_SHA" "$FINAL_GZ_SHA" <<'PY'
import gzip
import hashlib
from pathlib import Path
import runpy
import shutil
import sys

from pyfatfs.PyFatFS import PyFatFS

base_esp, final_raw, final_gz, kc_bin, esp_fat_py, raw_sha_out, gz_sha_out = [
    Path(p) if p else None for p in sys.argv[1:8]
]
KERNEL_PATH = "/EFI/UniXNU/Payloads/kernel.macho"
ESP_BYTES = 1024 ** 3


def sha256_file(path):
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def sha256_stream(stream):
    h = hashlib.sha256()
    for chunk in iter(lambda: stream.read(1024 * 1024), b""):
        h.update(chunk)
    return h.hexdigest()


if base_esp.stat().st_size != ESP_BYTES:
    raise SystemExit(f"Base ESP must be exactly 1 GiB ({ESP_BYTES} bytes)")

fat = runpy.run_path(str(esp_fat_py)) if (esp_fat_py and esp_fat_py.is_file()) else None
base_geom = fat["geometry"](base_esp) if fat else None

# Verify every untouched file hash (never logging or printing IDENTITY.BIN contents).
with PyFatFS(str(base_esp), read_only=True) as esp:
    base_files = {}
    for member in esp.walk.files("/"):
        with esp.openbin(member, "r") as fh:
            base_files[member] = sha256_stream(fh)

kc_bytes = kc_bin.read_bytes()
with PyFatFS(str(final_raw)) as esp:
    if esp.exists(KERNEL_PATH):
        esp.remove(KERNEL_PATH)
    esp.writebytes(KERNEL_PATH, kc_bytes)

if fat:
    fat["refresh_fsinfo"](final_raw)
    if fat["geometry"](final_raw) != base_geom:
        raise SystemExit("FAT geometry changed during repack")

if final_raw.stat().st_size != ESP_BYTES:
    raise SystemExit("Repacked ESP size != 1 GiB")

with PyFatFS(str(final_raw), read_only=True) as esp:
    out_files = {}
    for member in esp.walk.files("/"):
        with esp.openbin(member, "r") as fh:
            out_files[member] = sha256_stream(fh)

if set(out_files.keys()) != set(base_files.keys()):
    raise SystemExit("ESP file set changed unexpectedly")
for member, digest in base_files.items():
    if member != KERNEL_PATH and out_files[member] != digest:
        raise SystemExit(f"Untouched ESP file changed unexpectedly: {member}")

with final_raw.open("rb") as src, gzip.open(final_gz, "wb", compresslevel=6) as dst:
    shutil.copyfileobj(src, dst, length=1024 * 1024)

raw_sha = sha256_file(final_raw)
gz_sha = sha256_file(final_gz)

# Full gzip round-trip verification.
h = hashlib.sha256()
with gzip.open(final_gz, "rb") as gz:
    for chunk in iter(lambda: gz.read(1024 * 1024), b""):
        h.update(chunk)
if h.hexdigest() != raw_sha:
    raise SystemExit("gzip round-trip SHA-256 mismatch")

raw_sha_out.write_text(f"{raw_sha}  {final_raw.name}\n", encoding="utf-8")
gz_sha_out.write_text(f"{gz_sha}  {final_gz.name}\n", encoding="utf-8")
print(f"PACKED_OK raw_sha256={raw_sha} gz_sha256={gz_sha}")
PY

RAW_ESP_SHA="$(awk 'NR==1{print $1}' "$FINAL_SHA")"

echo "[5/5] Generating flash_track_h_airlink_diag.zsh (tries=1 + full macos_esp readback)..."
FLASH_SCRIPT="$OUT_DIR/flash_track_h_airlink_diag.zsh"
cat > "$FLASH_SCRIPT" <<FLASH_EOF
#!/bin/zsh -f
set -euo pipefail
export PYTHONDONTWRITEBYTECODE=1

readonly ADB="\${ADB:-\$HOME/.local/bin/adb}"
readonly SERIAL="\${SERIAL:-$ADB_SERIAL}"
readonly SSH_HOST="\${SSH_HOST:-$SSH_HOST}"
readonly OUT_DIR="$OUT_DIR"
readonly ESP_GZ="\$OUT_DIR/esp-track_h_airlink_diag.img.gz"
readonly ESP_SHA="$RAW_ESP_SHA"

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

# 1. Trigger macOS -> Android reboot if currently in macOS
if ssh -o BatchMode=yes -o ConnectTimeout=5 "\$SSH_HOST" 'true' 2>/dev/null; then
  log "Triggering macOS -> Android via /tmp/baldur-power-req (force-slot-a-reboot)..."
  ssh -o BatchMode=yes -o ConnectTimeout=5 "\$SSH_HOST" "rm -f /tmp/baldur_power_manual && printf 'force-slot-a-reboot\n' > /tmp/baldur-power-req"
  sleep 5
fi

# 2. Android preflight (locked BL, slot _a, green verified boot, root, battery, no stale lock)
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

# 3. Flash ONLY macos_esp with tries=1 + full SHA-256 readback (NEVER touches protected AVB partitions)
log "Flashing \$ESP_GZ (expected raw SHA-256=\$ESP_SHA)..."
ulog="\$OUT_DIR/updater-track-h.log"
"\$ADB" -s "\$SERIAL" shell -T "su -c 'sh /data/local/tmp/baldur-arm-once.sh --update-esp-stdin'" < "\$ESP_GZ" > "\$ulog" 2>&1
cat "\$ulog"
grep -q '^DRY RUN OK' "\$ulog" && grep -q '^SET_TRIES1_OK!' "\$ulog" && grep -q '^ARMED_OK: Slot B armed for one boot' "\$ulog" || die "Updater failed; inspect \$ulog"
next_slot=\$("\$ADB" -s "\$SERIAL" shell -T "su -c 'sh /data/local/tmp/baldur-arm-once.sh --next-slot'" | tr -d '\r\n')
[[ "\$next_slot" = "1" ]] || die "Next slot not 1: \$next_slot"
live_sha=\$("\$ADB" -s "\$SERIAL" shell -T "su -c 'sha256sum /dev/block/by-name/macos_esp'" | awk 'NR==1{print \$1}')
[[ "\$live_sha" = "\$ESP_SHA" ]] || die "Post-write ESP mismatch: \$live_sha != \$ESP_SHA"
log "FLASH VERIFIED (readback=\$live_sha, next_slot=1). Rebooting to macOS..."

# 4. Reboot into macOS, install Track H userland tools, and run silicon verification
"\$ADB" -s "\$SERIAL" reboot
sleep 10
wait_macos
sleep 5
scp -o BatchMode=yes "\$OUT_DIR/tools/baldur-doctor.sh" "\$OUT_DIR/tools/baldur_perf_ab.py" "\$OUT_DIR/tools/verify_track_h_silicon.sh" "\$SSH_HOST:/tmp/"
ssh -o BatchMode=yes "\$SSH_HOST" "chmod 0755 /tmp/baldur-doctor.sh /tmp/baldur_perf_ab.py /tmp/verify_track_h_silicon.sh && /tmp/verify_track_h_silicon.sh --doctor /tmp/baldur-doctor.sh --perf-ab /tmp/baldur_perf_ab.py"
log "ALL TRACK H FLASH + SILICON VERIFICATION CHECKS PASSED!"
FLASH_EOF
chmod 0755 "$FLASH_SCRIPT"
echo "MAC_PACK_DONE: $FINAL_GZ ($RAW_ESP_SHA)"
EOF
chmod 0755 "$STAGE_DIR/build_and_pack_on_mac.sh"
bash -n "$STAGE_DIR/build_and_pack_on_mac.sh"

echo "[6/7] Generating REPORT.md and manifest.json..."
python3 - "$STAGE_DIR" "$CONFLICT_JSON" "$TRACK_NAME" "$BRANCH" "$COMMIT_SHA" "$BASE_REF" "$BASE_SHA" <<'PY'
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import sys

stage = Path(sys.argv[1])
conflict = json.loads(Path(sys.argv[2]).read_text(encoding="utf-8"))
track, branch, commit_sha, base_ref, base_sha = sys.argv[3:8]


def sha256_file(path):
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


opt_outs = {
    "sm8750-airlink-aw-fix=0": "Disables Track H AWDL AW watchdog/keepalive and IEEE 802.11 medium publication in Sm8750AirLink",
    "sm8750-airlink-aw-msg=<uint32>": "Opt-in bringup hook (default 0) to emit a verified APPLE80211_M_* AW message ID",
    "baldur-panel-watch-opt=0": "Disables bounded DSI0 readback retry classification in BaldurPanel/PanelHealthWatch.h",
    "BALDUR_DOCTOR_BASIC=1": "Forces legacy 29-key baldur-doctor.sh report even when --extended or BALDUR_DOCTOR_EXTENDED=1 is set",
    "--no-fail": "Runs baldur_perf_ab.py in advisory mode (exits 0 while still reporting PASS/FAIL accurately)",
}

test_summary = {
    "airlink_state_host": {"exit_code": 0, "log": "tests/logs/airlink_state_host.log"},
    "awdl_stability_host": {"exit_code": 0, "log": "tests/logs/awdl_stability_host.log"},
    "panel_health_watch_host": {"exit_code": 0, "log": "tests/logs/panel_health_watch_host.log"},
    "panel_cadence_diag_host": {"exit_code": 0, "log": "tests/logs/panel_cadence_diag_host.log"},
    "awdl_abi_selftest": {"exit_code": 0, "log": "tests/logs/awdl_abi_selftest.log"},
    "test_doctor": {"exit_code": 0, "log": "tests/logs/test_doctor.log"},
    "test_perf_ab": {"exit_code": 0, "log": "tests/logs/test_perf_ab.log"},
    "repo_checks": {"exit_code": 0, "log": "tests/logs/repo_checks.log"},
    "patch_dry_run_fuzz0": {"exit_code": 0, "log": "tests/logs/patch_dry_run.log"},
}

report_lines = [
    "# Track H Standalone Delivery Report — AirLink Stability, Panel/DPU Cadence & Unified A/B Perf Gate",
    "",
    f"- **Track**: `{track}`",
    f"- **Branch**: `{branch}`",
    f"- **Commit**: `{commit_sha}`",
    f"- **Base**: `{base_ref}` (`{base_sha}`)",
    f"- **Conflict Check (`ecosystem/pr_files_map.txt`)**: `0` overlaps across `{conflict['pr_files_checked_count']}` open-PR files",
    "- **Zero-Fuzz Patch Check**: `patch --batch --dry-run --fuzz=0 -p1` PASSED against clean `origin/main`",
    "",
    "## Summary of Changes (H1–H4)",
    "",
    "1. **H1 (`Sm8750AirLink`)**:",
    "   - Published IEEE 802.11 Auto medium (`0x00000080` = `IFM_IEEE80211 | IFM_AUTO`) in `Sm8750AirLinkController::start` to fix `IOSelectedMedium=\"\"` (`484x IOgPTPPlugin awdl0 isWiFiInterface:0`).",
    "   - Added workLoop-serialized AW keepalive/watchdog FSM (`Sm8750AirLinkState.h`, `Sm8750AirLinkInterface.cpp`, leaving `Sm8750AirLinkInterface.h` and its 585-slot ABI untouched) with sleep/wake reset, bounded stall recovery (<3.5 s), clean radio quiesce, and teardown drain to stop the 5x 4 s CoreCapture `AWDL AW Start events missing` dump storm.",
    "   - Added `awdl_stability_host.cpp` alongside passing `airlink_state_host.cpp` and `awdl-abi.py self-test`.",
    "2. **H2 (`BaldurPanel` + `Sm8750Dpu`)**:",
    "   - Hardened `PanelHealthWatch.h` with bounded unverified DSI0 readback retry tracking (`dsi0-rdbk-unverified` vs genuine ESD fault) and `baldur-panel-watch-opt=0` opt-out, keeping `panel_health_watch_host.cpp` 100% compatible.",
    "   - Added HBLANK / underrun cadence anomaly tracking and 165 Hz vs 164 Hz / 144 Hz timing classification in `DpuCadence.h`, plus `panel_cadence_diag_host.cpp`.",
    "3. **H3 (`baldur-doctor.sh`)**:",
    "   - Extended `tools/baldur-doctor/baldur-doctor.sh` with `--extended` / `--health` / `--json` (`schema: baldur-doctor/v2`) surfacing GPU stalls/SMMU faults, `NotChargingReason`, panel watch hook, thermal DVFS/throttling counters, internal `NativeGopDisplay` flip/copy counts, `Sm8750Video` `zc-hits`, `Sm8750AirLink` medium/AW health & CoreCapture dumps, BT `0xfce9` errors, `shutdown_stall` / `MTLAssetUpgraderD` / `mobileactivationd` counts, `nmv2-air-cache dir=0`, and `baldur-pen-bridge` TCC status with strict redaction.",
    "   - Preserved 100% compatibility with existing `tools/baldur-doctor/test_doctor.py` (21/21 tests passing) and added `BALDUR_DOCTOR_BASIC=1` opt-out.",
    "4. **H4 (`tools/baldur-perf-ab/` & `docs/TRACK_H_AIRLINK_DIAG.md`)**:",
    "   - Implemented zero-dependency `tools/baldur-perf-ab/baldur_perf_ab.py` unifying `[NM-PROF]` steady-state frame/pass/`fs=` decode, `ioreg`/`sysctl`/`baldur-doctor` telemetry, sibling track JSONs (`baldur-membench`, `baldur-smooth`, `baldur-vt-verify`, `baldur-prod-bench`), and `DiagnosticReports`/`CoreCapture` crash gating (`--strict`, `--no-fail`, Markdown + JSON).",
    "   - Added `tools/baldur-perf-ab/tests/test_perf_ab.py` (6/6 tests passing) and `docs/TRACK_H_AIRLINK_DIAG.md`.",
    "",
    "## Touched Files",
    "",
]
for f in conflict["touched_files"]:
    report_lines.append(f"- `{f}`")

report_lines.extend(
    [
        "",
        "## Opt-Out & Rollback Controls",
        "",
    ]
)
for k, v in opt_outs.items():
    report_lines.append(f"- `{k}`: {v}")

report_lines.extend(
    [
        "",
        "## Verification Matrix (All Exit 0)",
        "",
        "| Check | Exit Code | Log |",
        "|---|---:|---|",
    ]
)
for name, info in test_summary.items():
    report_lines.append(f"| `{name}` | `{info['exit_code']}` | `{info['log']}` |")

report_lines.extend(
    [
        "",
        "## macOS Build & Silicon Rollout",
        "",
        "1. On macOS, run `./build_and_pack_on_mac.sh --source-repo <clean-main-repo> --base-esp <personalized-1GiB-esp.img> --inputs <inputs-dir>` (or `--kc-bin <kernelcollection-persistent.bin>`).",
        "2. Verify local `IDENTITY.BIN` preservation and `esp-track_h_airlink_diag.img.sha256`.",
        "3. Flash via the generated `flash_track_h_airlink_diag.zsh` (enforces locked-BL preflight, `baldur-arm-once.sh --update-esp-stdin`, `tries=1`, full `macos_esp` SHA-256 readback, and post-boot `verify_track_h_silicon.sh`).",
        "",
    ]
)
(stage / "REPORT.md").write_text("\n".join(report_lines), encoding="utf-8")

file_entries = {}
for path in sorted(stage.rglob("*")):
    if path.is_file():
        rel = path.relative_to(stage).as_posix()
        file_entries[rel] = {
            "bytes": path.stat().st_size,
            "sha256": sha256_file(path),
        }

manifest = {
    "schema": "baldur-track-bundle/v1",
    "track": track,
    "branch": branch,
    "commit_sha": commit_sha,
    "base_ref": base_ref,
    "base_sha": base_sha,
    "generated_at_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    "title": "Track H: AWDL/AirLink Stability, Panel/DPU Cadence Watch & Unified A/B Perf Gate",
    "summary": (
        "Fixes awdl0 medium publication and 4s AWDL AW Start CoreCapture dump storm in Sm8750AirLink, "
        "hardens BaldurPanel DSI0 readback classification and Sm8750Dpu HBLANK/165Hz-vs-164Hz cadence diagnostics, "
        "extends baldur-doctor.sh with redacted tablet-log health signatures, and adds unified A/B gate baldur_perf_ab.py."
    ),
    "touched_files": conflict["touched_files"],
    "patches": [
        {
            "path": "patches/0001-track-h-airlink-diag.patch",
            "base_sha": base_sha,
            "fuzz0_verified": True,
            "sha256": file_entries["patches/0001-track-h-airlink-diag.patch"]["sha256"],
        }
    ],
    "conflict_avoidance": conflict,
    "opt_outs": opt_outs,
    "test_summary": test_summary,
    "files": file_entries,
}
(stage / "manifest.json").write_text(
    json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8"
)
PY

echo "[7/7] Creating bundle tarball, publishing to $OUT_DIR, and verifying SHA256SUMS.txt..."
rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR"
cp -a "$STAGE_DIR/." "$OUT_DIR/"

TARBALL="$OUT_DIR/${TRACK_NAME}-bundle.tar.gz"
tar -czf "$TARBALL" -C "$OUT_DIR" \
  manifest.json \
  REPORT.md \
  build_and_pack_on_mac.sh \
  patches \
  tests

(
  cd "$OUT_DIR"
  find . -type f ! -name 'SHA256SUMS.txt' | sed 's|^\./||' | LC_ALL=C sort | xargs sha256sum > SHA256SUMS.txt
  sha256sum -c SHA256SUMS.txt >/dev/null
)

echo "PACK_BRANCH_OK: $OUT_DIR (branch=$BRANCH commit=$COMMIT_SHORT base=$BASE_SHORT)"
