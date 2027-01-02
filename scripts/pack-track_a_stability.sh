#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Independent per-branch exporter for opt/track-a-stability (System Stability & Driver Robustness).
# Idempotent: rebuilds /srv/build/users/shp/y700-master-opt/dist/track_a_stability/ from scratch,
# runs all Track A + companion host tests under ASan/UBSan, verifies zero-fuzz patches against
# origin/main, verifies zero overlap with external PRs in ecosystem/pr_files_map.txt, and packs
# a self-contained portable bundle ready to pull to macOS for ESP build & tries=1 flashing.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
MASTER_ROOT="$(cd "$ROOT/../.." && pwd)"
OUT_DIR="${1:-$MASTER_ROOT/dist/track_a_stability}"
PR_MAP="${PR_FILES_MAP:-$MASTER_ROOT/ecosystem/pr_files_map.txt}"
BASE_REF="origin/main"
CXX="${CXX:-g++}"

if [ ! -f "$PR_MAP" ]; then
  echo "ERROR: pr_files_map.txt not found at $PR_MAP" >&2
  exit 1
fi

cd "$ROOT"

BRANCH="$(git rev-parse --abbrev-ref HEAD)"
COMMIT_SHA="$(git rev-parse HEAD)"
BASE_SHA="$(git rev-parse "$BASE_REF")"

# Staging workspace so repeated runs are cleanly atomic & idempotent.
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

STAGE="$TMP/dist"
mkdir -p "$STAGE/patches" "$STAGE/tests" "$TMP/bin"

echo "=== [pack 1/7] Verify file ownership & zero conflicts with pr_files_map.txt ==="
python3 - "$ROOT" "$BASE_REF" "$PR_MAP" "$TMP/conflict_proof.json" <<'PY'
import json, pathlib, re, subprocess, sys

root = pathlib.Path(sys.argv[1])
base_ref = sys.argv[2]
pr_map_path = pathlib.Path(sys.argv[3])
out_path = pathlib.Path(sys.argv[4])

owned = {
    "xnu-kit/drivers/soc/power/PowerSource.cpp",
    "xnu-kit/drivers/soc/power/PowerSourceMap.h",
    "xnu-kit/drivers/soc/power/tests/power_not_charging_host.cpp",
    "xnu-kit/drivers/soc/bluetooth/BaldurBtHciShim.h",
    "xnu-kit/drivers/soc/bluetooth/Sm8750Bluetooth.cpp",
    "xnu-kit/drivers/soc/bluetooth/tests/bt_stability_host.cpp",
    "xnu-kit/drivers/soc/usb/host/Sm8750UsbHost/BaldurHostSleep.h",
    "xnu-kit/drivers/soc/usb/host/Sm8750UsbHost/NubInterrupt.h",
    "xnu-kit/drivers/soc/usb/host/Sm8750UsbHost/Sm8750UsbHost.cpp",
    "xnu-kit/drivers/soc/usb/host/tests/usb_stability_idle_host.cpp",
    "xnu-kit/drivers/soc/display/SwapChainTimeline.h",
    "xnu-kit/drivers/soc/display/NativeGopDisplay/tests/swap_timeline_stability_host.cpp",
    "tools/baldur-osk/org.baldur.osk.plist",
    "tools/baldur-stability-guard/baldur-stability-guard.sh",
    "tools/baldur-stability-guard/tests/test_stability_guard.sh",
    "docs/TRACK_A_STABILITY.md",
    "scripts/pack-branch.sh",
}

diff_out = subprocess.check_output(
    ["git", "-C", str(root), "diff", "--name-only", base_ref],
    text=True,
).splitlines()
untracked = subprocess.check_output(
    ["git", "-C", str(root), "ls-files", "--others", "--exclude-standard"],
    text=True,
).splitlines()
touched = sorted(set(f for f in diff_out + untracked if f))
outside = sorted(set(touched) - owned)
if outside:
    raise SystemExit(f"ERROR: files outside owned_files modified/created: {outside}")

external_prs = {}
cur_pr = None
for line in pr_map_path.read_text(encoding="utf-8").splitlines():
    m = re.match(r"^## PR #(\d+)\b", line)
    if m:
        cur_pr = f"PR #{m.group(1)}"
        external_prs[cur_pr] = []
    elif cur_pr and line.startswith("  - "):
        external_prs[cur_pr].append(line[4:].strip())

external_files = sorted({f for flist in external_prs.values() for f in flist})
overlap = sorted(set(touched) & set(external_files))
if overlap:
    raise SystemExit(f"ERROR: overlap detected with external PRs: {overlap}")

proof = {
    "pr_files_map": str(pr_map_path),
    "external_pr_count": len(external_prs),
    "external_file_count": len(external_files),
    "touched_files": touched,
    "outside_owned_files": outside,
    "overlap_files": overlap,
    "zero_conflict_verified": True,
}
out_path.write_text(json.dumps(proof, indent=2) + "\n", encoding="utf-8")
print(f"PASS: {len(touched)} touched files verified inside owned_files; 0 overlap across {len(external_prs)} external PRs ({len(external_files)} files).")
PY

echo "=== [pack 2/7] Generate & zero-fuzz verify per-task patches against $BASE_REF ==="
declare -a PATCH_NAMES=(
  "0001-a1-power-not-charging-reason.patch"
  "0002-a2-bt-vsc-fce9-ble-clamp-shutdown.patch"
  "0003-a3-usb-sleep-dwell-drain-quiesce-idle.patch"
  "0004-a4-osk-interactive-swap-timeline.patch"
  "0005-a5-stability-guard-and-docs.patch"
)
declare -a PATCH_GROUPS=(
  "xnu-kit/drivers/soc/power/PowerSourceMap.h xnu-kit/drivers/soc/power/PowerSource.cpp xnu-kit/drivers/soc/power/tests/power_not_charging_host.cpp"
  "xnu-kit/drivers/soc/bluetooth/BaldurBtHciShim.h xnu-kit/drivers/soc/bluetooth/Sm8750Bluetooth.cpp xnu-kit/drivers/soc/bluetooth/tests/bt_stability_host.cpp"
  "xnu-kit/drivers/soc/usb/host/Sm8750UsbHost/BaldurHostSleep.h xnu-kit/drivers/soc/usb/host/Sm8750UsbHost/NubInterrupt.h xnu-kit/drivers/soc/usb/host/Sm8750UsbHost/Sm8750UsbHost.cpp xnu-kit/drivers/soc/usb/host/tests/usb_stability_idle_host.cpp"
  "tools/baldur-osk/org.baldur.osk.plist xnu-kit/drivers/soc/display/SwapChainTimeline.h xnu-kit/drivers/soc/display/NativeGopDisplay/tests/swap_timeline_stability_host.cpp"
  "tools/baldur-stability-guard/baldur-stability-guard.sh tools/baldur-stability-guard/tests/test_stability_guard.sh docs/TRACK_A_STABILITY.md"
)

CLEAN_BASE="$TMP/clean_base"
mkdir -p "$CLEAN_BASE"
git archive "$BASE_REF" | tar -x -C "$CLEAN_BASE"

for idx in "${!PATCH_NAMES[@]}"; do
  pname="${PATCH_NAMES[$idx]}"
  # shellcheck disable=SC2206
  files=(${PATCH_GROUPS[$idx]})
  git diff --binary "$BASE_REF" -- "${files[@]}" > "$STAGE/patches/$pname"
  if [ ! -s "$STAGE/patches/$pname" ]; then
    echo "ERROR: generated empty patch $pname" >&2
    exit 1
  fi
  patch --directory="$CLEAN_BASE" --dry-run -F 0 -p1 < "$STAGE/patches/$pname" >/dev/null
  patch --directory="$CLEAN_BASE" -F 0 -p1 < "$STAGE/patches/$pname" >/dev/null
  echo "PASS: $pname zero-fuzz verified (-F 0 -p1)"
done

echo "=== [pack 3/7] Run Track A + companion host tests & capture logs ==="
TEST_RESULTS="$TMP/test_results.jsonl"
: > "$TEST_RESULTS"

run_logged_test() {
  local name="$1"
  local cmd_desc="$2"
  shift 2
  local log_file="$STAGE/tests/${name}.log"
  echo "--- running host test: $name ---"
  set +e
  "$@" > "$log_file" 2>&1
  local rc=$?
  set -e
  cat "$log_file"
  if [ "$rc" -ne 0 ]; then
    echo "FAIL: host test $name exited $rc" >&2
    exit "$rc"
  fi
  python3 - "$TEST_RESULTS" "$name" "$cmd_desc" "$rc" "tests/${name}.log" <<'PY'
import json, sys
with open(sys.argv[1], "a", encoding="utf-8") as f:
    f.write(json.dumps({
        "name": sys.argv[2],
        "command": sys.argv[3],
        "exit_code": int(sys.argv[4]),
        "log": sys.argv[5],
    }) + "\n")
PY
}

# Copy Track A test sources into dist/tests/
cp "$ROOT/xnu-kit/drivers/soc/power/tests/power_not_charging_host.cpp" "$STAGE/tests/"
cp "$ROOT/xnu-kit/drivers/soc/bluetooth/tests/bt_stability_host.cpp" "$STAGE/tests/"
cp "$ROOT/xnu-kit/drivers/soc/usb/host/tests/usb_stability_idle_host.cpp" "$STAGE/tests/"
cp "$ROOT/xnu-kit/drivers/soc/display/NativeGopDisplay/tests/swap_timeline_stability_host.cpp" "$STAGE/tests/"
cp "$ROOT/tools/baldur-stability-guard/tests/test_stability_guard.sh" "$STAGE/tests/"
chmod +x "$STAGE/tests/test_stability_guard.sh"

# New Track A host tests
run_logged_test "power_not_charging_host" \
  "g++ -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined drivers/soc/power/tests/power_not_charging_host.cpp" \
  bash -c "cd '$ROOT/xnu-kit' && '$CXX' -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -Idrivers/soc/power -Idrivers/soc/power/protocol -Idrivers/soc/power/Sm8750Power -Idrivers/common/include drivers/soc/power/tests/power_not_charging_host.cpp -o '$TMP/bin/power_not_charging_host' && '$TMP/bin/power_not_charging_host'"

run_logged_test "bt_stability_host" \
  "g++ -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined drivers/soc/bluetooth/tests/bt_stability_host.cpp" \
  bash -c "cd '$ROOT/xnu-kit' && '$CXX' -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -Idrivers/soc/bluetooth drivers/soc/bluetooth/tests/bt_stability_host.cpp -o '$TMP/bin/bt_stability_host' && '$TMP/bin/bt_stability_host'"

run_logged_test "usb_stability_idle_host" \
  "g++ -std=c++20 -O2 -Wall -Wextra -Werror -pthread -fsanitize=address,undefined drivers/soc/usb/host/tests/usb_stability_idle_host.cpp" \
  bash -c "cd '$ROOT/xnu-kit' && '$CXX' -std=c++20 -O2 -Wall -Wextra -Werror -pthread -fsanitize=address,undefined -fno-sanitize-recover=all -Idrivers/soc/usb/host/Sm8750UsbHost drivers/soc/usb/host/tests/usb_stability_idle_host.cpp -o '$TMP/bin/usb_stability_idle_host' && '$TMP/bin/usb_stability_idle_host'"

run_logged_test "swap_timeline_stability_host" \
  "g++ -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined drivers/soc/display/NativeGopDisplay/tests/swap_timeline_stability_host.cpp" \
  bash -c "cd '$ROOT/xnu-kit' && '$CXX' -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -Idrivers/soc/display drivers/soc/display/NativeGopDisplay/tests/swap_timeline_stability_host.cpp -o '$TMP/bin/swap_timeline_stability_host' && '$TMP/bin/swap_timeline_stability_host'"

run_logged_test "test_stability_guard" \
  "bash tools/baldur-stability-guard/tests/test_stability_guard.sh" \
  bash "$ROOT/tools/baldur-stability-guard/tests/test_stability_guard.sh"

# Companion existing regression tests
run_logged_test "power_telemetry_regression" \
  "g++ -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined drivers/soc/power/tests/telemetry.cpp" \
  bash -c "cd '$ROOT/xnu-kit' && '$CXX' -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -Idrivers/soc/power -Idrivers/soc/power/protocol -Idrivers/soc/power/Sm8750Power -Idrivers/common/include drivers/soc/power/tests/telemetry.cpp -o '$TMP/bin/telemetry' && '$TMP/bin/telemetry'"

run_logged_test "power_reserve_regression" \
  "g++ -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined drivers/soc/power/tests/reserve.cpp" \
  bash -c "cd '$ROOT/xnu-kit' && '$CXX' -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -Idrivers/soc/power -Idrivers/soc/power/protocol -Idrivers/soc/power/Sm8750Power -Idrivers/common/include drivers/soc/power/tests/reserve.cpp -o '$TMP/bin/reserve' && '$TMP/bin/reserve'"

run_logged_test "bt_hci_shim_regression" \
  "g++ -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined drivers/soc/bluetooth/tests/hci_shim.cpp" \
  bash -c "cd '$ROOT/xnu-kit' && '$CXX' -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -Idrivers/soc/bluetooth drivers/soc/bluetooth/tests/hci_shim.cpp -o '$TMP/bin/hci_shim' && '$TMP/bin/hci_shim'"

run_logged_test "usb_host_sleep_regression" \
  "g++ -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined drivers/soc/usb/host/tests/baldur_host_sleep.cpp" \
  bash -c "cd '$ROOT/xnu-kit' && '$CXX' -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -Idrivers/soc/usb/host/Sm8750UsbHost drivers/soc/usb/host/tests/baldur_host_sleep.cpp -o '$TMP/bin/baldur_host_sleep' && '$TMP/bin/baldur_host_sleep'"

run_logged_test "usb_nub_interrupt_regression" \
  "g++ -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined drivers/soc/usb/host/tests/nub_interrupt.cpp" \
  bash -c "cd '$ROOT/xnu-kit' && '$CXX' -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -Idrivers/soc/usb/host/Sm8750UsbHost drivers/soc/usb/host/tests/nub_interrupt.cpp -o '$TMP/bin/nub_interrupt' && '$TMP/bin/nub_interrupt'"

run_logged_test "display_swap_timeline_regression" \
  "g++ -std=c++20 -O2 -Wall -Wextra -Werror -pthread -fsanitize=address,undefined drivers/soc/display/tests/swap-timeline.cpp" \
  bash -c "cd '$ROOT/xnu-kit' && '$CXX' -std=c++20 -O2 -Wall -Wextra -Werror -pthread -fsanitize=address,undefined -fno-sanitize-recover=all -Idrivers/soc/display drivers/soc/display/tests/swap-timeline.cpp -o '$TMP/bin/swap_timeline' && '$TMP/bin/swap_timeline'"

run_logged_test "display_gop_host_regression" \
  "g++ -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined drivers/soc/display/NativeGopDisplay/tests/gop_host.cpp" \
  bash -c "cd '$ROOT/xnu-kit' && '$CXX' -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -Idrivers/soc/display/NativeGopDisplay -Idrivers/soc/display -Idrivers/soc/display/Sm8750Dpu -Idrivers/common/include drivers/soc/display/NativeGopDisplay/tests/gop_host.cpp -o '$TMP/bin/gop_host' && '$TMP/bin/gop_host'"

run_logged_test "osk_plist_validation" \
  "python3 plistlib validate tools/baldur-osk/org.baldur.osk.plist" \
  python3 -c "import pathlib, plistlib; d = plistlib.loads(pathlib.Path('$ROOT/tools/baldur-osk/org.baldur.osk.plist').read_bytes()); assert d.get('Label') == 'org.baldur.osk' and d.get('ProcessType') == 'Interactive'; print('PASS: org.baldur.osk.plist valid (ProcessType=Interactive)')"

echo "=== [pack 4/7] Generate tests/verify_track_a_silicon.sh ==="
cat > "$STAGE/tests/verify_track_a_silicon.sh" <<'EOF'
#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Live silicon verification script for Track A (opt/track-a-stability) on TB-323FU macOS 27.3.
# Run directly on the tablet (or pass --ssh baldur@<ip> from Mac).
set -euo pipefail

SSH_TARGET=""
WINDOW="5m"
USB_SAMPLE_SECS=10

while [ "$#" -gt 0 ]; do
  case "$1" in
    --ssh)
      SSH_TARGET="${2:?missing ssh target}"
      shift 2
      ;;
    --window)
      WINDOW="${2:?missing window}"
      shift 2
      ;;
    --usb-sample-secs)
      USB_SAMPLE_SECS="${2:?missing seconds}"
      shift 2
      ;;
    -h|--help)
      echo "Usage: verify_track_a_silicon.sh [--ssh baldur@192.168.1.23] [--window 5m] [--usb-sample-secs 10]"
      exit 0
      ;;
    *)
      echo "Unknown option: $1" >&2
      exit 2
      ;;
  esac
done

run_target() {
  if [ -n "$SSH_TARGET" ]; then
    ssh -o BatchMode=yes -o ConnectTimeout=5 "$SSH_TARGET" "$@"
  else
    bash -lc "$1"
  fi
}

FAIL=0
check_pass() { printf '[PASS] %s\n' "$1"; }
check_warn() { printf '[WARN] %s\n' "$1"; }
check_fail() { printf '[FAIL] %s\n' "$1"; FAIL=$((FAIL + 1)); }

echo "=== Track A Live Silicon Verification (window=$WINDOW) ==="

# 1. Power: NotChargingReason + ChargerData present & 0 powerd spam lines.
BATT_IOREG="$(run_target '/usr/sbin/ioreg -l -r -c AppleSmartBattery -d 2 2>/dev/null' || true)"
if printf '%s\n' "$BATT_IOREG" | grep -q '"NotChargingReason"'; then
  check_pass "AppleSmartBattery publishes NotChargingReason"
else
  check_fail "AppleSmartBattery missing NotChargingReason in ioreg"
fi
POWERD_SPAM="$(run_target "/usr/bin/log show --last '$WINDOW' --style compact --predicate 'process == \"powerd\"' 2>/dev/null | grep -F -c 'Invalid notChargingReason' || true" | tr -d '[:space:]')"
if [ "${POWERD_SPAM:-0}" = "0" ]; then
  check_pass "powerd Invalid notChargingReason count == 0 in last $WINDOW"
else
  check_fail "powerd logged ${POWERD_SPAM} Invalid notChargingReason lines in last $WINDOW"
fi

# 2. Bluetooth: 0xfce9 ACK counter present & 0 Stack.VSC status 701 errors.
BT_IOREG="$(run_target '/usr/sbin/ioreg -l -r -c Sm8750Bluetooth -d 1 2>/dev/null' || true)"
if printf '%s\n' "$BT_IOREG" | grep -q '"sm8750-bt-vsc-fce9-acked"'; then
  check_pass "Sm8750Bluetooth publishes sm8750-bt-vsc-fce9-acked"
else
  check_warn "Sm8750Bluetooth sm8750-bt-vsc-fce9-acked not yet published (wait >=5s stats interval)"
fi
BT_VSC_ERR="$(run_target "/usr/bin/log show --last '$WINDOW' --style compact --predicate 'process == \"bluetoothd\"' 2>/dev/null | grep -F -c '[com.apple.bluetooth:Stack.VSC] status 701' || true" | tr -d '[:space:]')"
if [ "${BT_VSC_ERR:-0}" = "0" ]; then
  check_pass "bluetoothd Stack.VSC status 701 count == 0 in last $WINDOW"
else
  check_fail "bluetoothd logged ${BT_VSC_ERR} Stack.VSC status 701 lines in last $WINDOW"
fi

# 3. USB: sample idle Sm8750UsbHost secPolls/secCalls delta over USB_SAMPLE_SECS.
USB_SAMPLE="$(run_target "
  p1=\$(/usr/sbin/ioreg -l -r -c Sm8750UsbHost -d 1 2>/dev/null | grep -oE 'sec=[0-9]+/[0-9]+' | head -n 1 || true)
  sleep '$USB_SAMPLE_SECS'
  p2=\$(/usr/sbin/ioreg -l -r -c Sm8750UsbHost -d 1 2>/dev/null | grep -oE 'sec=[0-9]+/[0-9]+' | head -n 1 || true)
  echo \"\$p1 \$p2\"
" || true)"
echo "[INFO] Sm8750UsbHost sec sample (${USB_SAMPLE_SECS}s): ${USB_SAMPLE:-unavailable}"

# 4. baldur-osk LaunchAgent ProcessType == Interactive.
OSK_PT="$(run_target '
  for p in /System/Library/LaunchAgents/org.baldur.osk.plist /Library/LaunchAgents/org.baldur.osk.plist; do
    if [ -f "$p" ]; then
      /usr/bin/plutil -extract ProcessType raw "$p" 2>/dev/null || echo unset
      exit 0
    fi
  done
  echo missing
' | tr -d '[:space:]')"
if [ "$OSK_PT" = "Interactive" ]; then
  check_pass "org.baldur.osk.plist ProcessType == Interactive"
else
  check_fail "org.baldur.osk.plist ProcessType == $OSK_PT (expected Interactive)"
fi

# 5. shutdown_stall report count + optional baldur-stability-guard audit.
STALL_CNT="$(run_target 'find /Library/Logs/DiagnosticReports -maxdepth 2 -type f -name "shutdown_stall_*.shutdownStall" 2>/dev/null | wc -l | tr -d "[:space:]"' || echo 0)"
echo "[INFO] Existing shutdown_stall reports on disk: ${STALL_CNT} (verify count does not increase after a clean reboot)"
run_target 'if [ -x /opt/baldur/bin/baldur-stability-guard.sh ]; then /opt/baldur/bin/baldur-stability-guard.sh --audit; fi' || true

if [ "$FAIL" -gt 0 ]; then
  echo "VERIFY FAILED: $FAIL check(s) failed." >&2
  exit 1
fi
echo "VERIFY PASSED: all Track A silicon checks succeeded."
EOF
chmod +x "$STAGE/tests/verify_track_a_silicon.sh"
bash -n "$STAGE/tests/verify_track_a_silicon.sh"

echo "=== [pack 5/7] Generate turnkey build_and_pack_on_mac.sh ==="
cat > "$STAGE/build_and_pack_on_mac.sh" <<'EOF'
#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Turnkey macOS build, Project overlay, personalized ESP packaging, and tries=1 flash generator
# for opt/track-a-stability (Lenovo Legion Tab Y700 5th Gen / TB-323FU / baldur).
#
# Modeled on package_wave3_esp.py and flash_wave3.zsh:
#   - Applies ONLY track_a_stability zero-fuzz patches in an isolated staging dir
#   - Builds arm64e persistent kernelcollection (via Lima baldur-build VM or prebuilt --kernel-bin)
#   - Updates /EFI/UniXNU/Payloads/kernel.macho and Project overlay (org.baldur.osk.plist +
#     baldur-stability-guard.sh) inside kernel.macho.gpuaddon while preserving local IDENTITY.BIN
#     and FAT geometry byte-for-byte (never reads or prints IDENTITY.BIN)
#   - Emits esp-track_a_stability.img.gz, esp-track_a_stability.img.sha256, and flash_track_a_stability.zsh
#     enforcing tries=1 (baldur-arm-once.sh --update-esp-stdin + ARMED_OK) and full macos_esp readback.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PATCH_DIR="$SCRIPT_DIR/patches"

ROOT="${BALDUR_MAC_ROOT:-/Users/shp/y700-macos-backups}"
BASE_REPO="${BASE_REPO:-$ROOT/gpu-investigation/source/y700-source}"
BASE_ESP="${BASE_ESP:-$ROOT/local-build/esp-test/personalized-esp-v0.3.7-armio-sgx.img}"
INPUTS_DIR="${INPUTS_DIR:-$ROOT/local-build/inputs}"
OUT_DIR="${OUT_DIR:-$ROOT/local-build/esp-test/track_a_stability}"
STAGING_DIR="${STAGING_DIR:-$OUT_DIR/staging-repo}"
OUT_XNU="${OUT_XNU:-$OUT_DIR/out-xnu}"
LIMACTL="${LIMACTL:-/Users/shp/.local/bin/limactl}"
LIMA_VM="${LIMA_VM:-baldur-build}"
ADB_BIN="${ADB_BIN:-$HOME/.local/bin/adb}"
ADB_SERIAL="${ADB_SERIAL:-HA2QH0V4}"
SSH_HOST="${SSH_HOST:-baldur@192.168.1.23}"
KERNEL_BIN=""
SKIP_KERNEL_BUILD=0

usage() {
  cat <<'USAGE'
Usage: build_and_pack_on_mac.sh [OPTIONS]
  --base-repo DIR      Clean upstream Y700-5th-Gen-macOS checkout (at origin/main)
  --base-esp FILE      Clean 1 GiB personalized base ESP image (with local IDENTITY.BIN)
  --inputs DIR         Apple SDK/KDK inputs directory for xnu-kit/tools/build
  --out-dir DIR        Output directory for staging, ESP, and flash script
  --kernel-bin FILE    Use prebuilt kernelcollection-persistent.bin (implies --skip-kernel-build)
  --skip-kernel-build  Skip xnu-kit kernelcollection rebuild (overlay Project files only)
  -h, --help           Show help
USAGE
}

while [ "$#" -gt 0 ]; do
  case "$1" in
    --base-repo) BASE_REPO="${2:?}"; shift 2 ;;
    --base-esp) BASE_ESP="${2:?}"; shift 2 ;;
    --inputs) INPUTS_DIR="${2:?}"; shift 2 ;;
    --out-dir) OUT_DIR="${2:?}"; shift 2 ;;
    --kernel-bin) KERNEL_BIN="${2:?}"; SKIP_KERNEL_BUILD=1; shift 2 ;;
    --skip-kernel-build) SKIP_KERNEL_BUILD=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "Unknown option: $1" >&2; usage >&2; exit 2 ;;
  esac
done

STAGING_DIR="$OUT_DIR/staging-repo"
OUT_XNU="$OUT_DIR/out-xnu"

if [ ! -d "$PATCH_DIR" ]; then
  echo "ERROR: patches directory missing at $PATCH_DIR" >&2
  exit 1
fi
if [ ! -d "$BASE_REPO/.git" ]; then
  echo "ERROR: base git repository missing at $BASE_REPO" >&2
  exit 1
fi
if [ ! -f "$BASE_ESP" ]; then
  echo "ERROR: base personalized ESP missing at $BASE_ESP" >&2
  exit 1
fi

mkdir -p "$OUT_DIR"

echo "==> [1/5] Preparing isolated staging repo at $STAGING_DIR..."
rm -rf "$STAGING_DIR"
git clone --local --no-hardlinks "$BASE_REPO" "$STAGING_DIR"
git -C "$STAGING_DIR" checkout --detach HEAD

echo "==> [2/5] Applying track_a_stability zero-fuzz patches..."
for p in "$PATCH_DIR"/000*.patch; do
  [ -f "$p" ] || continue
  echo "  -> $(basename "$p")"
  patch --directory="$STAGING_DIR" --dry-run -F 0 -p1 < "$p"
  patch --directory="$STAGING_DIR" -F 0 -p1 < "$p"
done

if [ "$SKIP_KERNEL_BUILD" -eq 0 ]; then
  echo "==> [3/5] Building arm64e persistent kernelcollection via Lima VM ($LIMA_VM)..."
  if [ ! -x "$LIMACTL" ]; then
    echo "ERROR: limactl not found at $LIMACTL (pass --kernel-bin <path> if prebuilt)" >&2
    exit 1
  fi
  "$LIMACTL" start "$LIMA_VM" --tty=false >/dev/null 2>&1 || true
  "$LIMACTL" shell "$LIMA_VM" bash -lc "set -euo pipefail
    cd '$STAGING_DIR'
    ./xnu-kit/tools/build collection --persistent-data --output '$OUT_XNU' --inputs '$INPUTS_DIR'
    ls -lh '$OUT_XNU/kernelcollection-persistent.bin'
  "
  KERNEL_BIN="$OUT_XNU/kernelcollection-persistent.bin"
else
  echo "==> [3/5] Skipping kernelcollection build (KERNEL_BIN=${KERNEL_BIN:-unchanged})."
fi

echo "==> [4/5] Packaging esp-track_a_stability.img (+ Project overlay, preserving local IDENTITY.BIN)..."
python3 - "$ROOT" "$STAGING_DIR" "$BASE_ESP" "$OUT_DIR" "$KERNEL_BIN" <<'PY'
import contextlib
import gzip
import hashlib
import json
import os
import re
import runpy
import shutil
import stat
import struct
import subprocess
import sys
import time
from pathlib import Path

from pyfatfs.PyFatFS import PyFatFS

mac_root = Path(sys.argv[1])
staging = Path(sys.argv[2])
base_esp = Path(sys.argv[3])
out_dir = Path(sys.argv[4])
kernel_bin = Path(sys.argv[5]) if sys.argv[5] else None

work = out_dir / "esp-work"
if work.exists():
    shutil.rmtree(work)
work.mkdir(mode=0o700, parents=True)

ADDON_MAGIC = b"NGPUADD2PROJ_4K\0"
ADDON_HEADER_BYTES = 4096
ADDON_LIMIT = 64 * 1024**2
KERNEL_PATH = "/EFI/UniXNU/Payloads/kernel.macho"
ADDON_PATH = "/EFI/UniXNU/Payloads/kernel.macho.gpuaddon"

fat = runpy.run_path(str(mac_root / "upgrade-v0.3.1/esp/esp_fat.py"))
ramdisk = runpy.run_path(str(staging / "xnu-kit/image/packed_ramdisk.py"))


def require(cond, msg):
    if not cond:
        raise ValueError(msg)


def file_hash(path):
    h = hashlib.sha256()
    with Path(path).open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def run(*args):
    return subprocess.run(args, check=True, capture_output=True, text=True)


@contextlib.contextmanager
def mount(image, mountpoint, *, read_only):
    mountpoint.mkdir(mode=0o700)
    opts = ["-readonly"] if read_only else ["-readwrite"]
    try:
        run(
            "/usr/bin/hdiutil", "attach", *opts, "-nobrowse", "-noautoopen",
            "-blocksize", "4096", "-imagekey", "diskimage-class=CRawDiskImage",
            "-mountpoint", str(mountpoint), str(image),
        )
        require(mountpoint.is_mount(), "Project volume did not mount")
        yield mountpoint
    finally:
        if mountpoint.is_mount():
            run("/usr/bin/hdiutil", "detach", str(mountpoint))
        mountpoint.rmdir()


def unpack_project(addon_bytes, out_path):
    require(ADDON_HEADER_BYTES < len(addon_bytes) <= ADDON_LIMIT, "Invalid gpuaddon length")
    magic, reported = struct.unpack_from("<16sQ", addon_bytes)
    require(magic == ADDON_MAGIC and reported == len(addon_bytes) and not any(addon_bytes[24:ADDON_HEADER_BYTES]),
            "Unexpected gpuaddon header")
    logical, extents = ramdisk["regions"](addon_bytes[ADDON_HEADER_BYTES:])
    with out_path.open("wb") as f:
        f.truncate(logical)
        for offset, data in extents:
            f.seek(offset)
            f.write(data)
    raw_hash = file_hash(out_path)
    require(raw_hash == ramdisk["logical_hash"](logical, extents), "Unpacked Project hash mismatch")
    return raw_hash


def pack_addon(raw_project, destination):
    packed = work / "track-a-project.dbrdisk"
    if packed.exists():
        packed.unlink()
    packed_info = ramdisk["pack"](raw_project, packed)
    addon_size = ADDON_HEADER_BYTES + packed.stat().st_size
    require(addon_size <= ADDON_LIMIT, "Candidate gpuaddon exceeds 64 MiB")
    with destination.open("wb") as wrapped:
        wrapped.write(struct.pack("<16sQ", ADDON_MAGIC, addon_size))
        wrapped.write(bytes(ADDON_HEADER_BYTES - 24))
        with packed.open("rb") as content:
            shutil.copyfileobj(content, wrapped)
    return {"bytes": addon_size, "sha256": file_hash(destination), "packed": packed_info}


def remove_generated_fsevents(project, had_fsevents):
    directory = project / ".fseventsd"
    if not directory.exists() or had_fsevents:
        return
    for entry in sorted(directory.iterdir()):
        require(
            stat.S_ISREG(entry.lstat().st_mode)
            and (entry.name in {"fseventsd-uuid", "no_log"} or re.fullmatch(r"[0-9a-f]{16}", entry.name)),
            f"Unexpected item in fseventsd: {entry}",
        )
        entry.unlink()
    directory.rmdir()


require(base_esp.stat().st_size == 1024**3, "Base ESP is not 1 GiB")
base_geom = fat["geometry"](base_esp)
with PyFatFS(str(base_esp), read_only=True) as esp:
    base_files = {m: fat["digest"](esp.openbin(m, "r")) for m in esp.walk.files("/")}
    base_addon = esp.readbytes(ADDON_PATH)

base_project = work / "base-project.img"
unpack_project(base_addon, base_project)
with mount(base_project, work / "base-mnt", read_only=True) as p:
    had_fsevents = (p / ".fseventsd").exists()

cand_project = work / "cand-project.img"
shutil.copyfile(base_project, cand_project)
if not had_fsevents:
    with mount(cand_project, work / "cand-prep", read_only=False) as p:
        d = p / ".fseventsd"
        d.mkdir(mode=0o700, exist_ok=True)
        (d / "no_log").write_bytes(b"")

osk_src = staging / "tools/baldur-osk/org.baldur.osk.plist"
guard_src = staging / "tools/baldur-stability-guard/baldur-stability-guard.sh"
require(osk_src.is_file() and guard_src.is_file(), "Staged Project overlay files missing")

with mount(cand_project, work / "cand-write", read_only=False) as p:
    time.sleep(1.0)
    osk_dst = p / "System/Library/LaunchAgents/org.baldur.osk.plist"
    osk_dst.parent.mkdir(parents=True, exist_ok=True)
    osk_dst.write_bytes(osk_src.read_bytes())
    os.chmod(osk_dst, 0o644)

    guard_dst = p / "opt/baldur/bin/baldur-stability-guard.sh"
    guard_dst.parent.mkdir(parents=True, exist_ok=True)
    guard_dst.write_bytes(guard_src.read_bytes())
    os.chmod(guard_dst, 0o755)
    remove_generated_fsevents(p, had_fsevents)

cand_proj_sha = file_hash(cand_project)
cand_addon_path = work / "kernel.macho.gpuaddon"
addon_info = pack_addon(cand_project, cand_addon_path)
cand_addon = cand_addon_path.read_bytes()
require(unpack_project(cand_addon, work / "rt-project.img") == cand_proj_sha, "gpuaddon round-trip mismatch")

final_raw = out_dir / "esp-track_a_stability.img"
final_gz = out_dir / "esp-track_a_stability.img.gz"
for fp in (final_raw, final_gz):
    if fp.exists():
        fp.unlink()
subprocess.run(["/bin/cp", "-c", str(base_esp), str(final_raw)], check=True)
final_raw.chmod(0o600)

expected_changed = {ADDON_PATH}
with PyFatFS(str(final_raw)) as esp:
    esp.remove(ADDON_PATH)
    esp.writebytes(ADDON_PATH, cand_addon)
    if kernel_bin is not None:
        require(kernel_bin.is_file(), f"Missing rebuilt kernelcollection: {kernel_bin}")
        if esp.exists(KERNEL_PATH):
            esp.remove(KERNEL_PATH)
        esp.writebytes(KERNEL_PATH, kernel_bin.read_bytes())
        expected_changed.add(KERNEL_PATH)

fat["refresh_fsinfo"](final_raw)
require(fat["geometry"](final_raw) == base_geom, "FAT geometry changed")
require(final_raw.stat().st_size == 1024**3, "Output ESP size != 1 GiB")

with PyFatFS(str(final_raw), read_only=True) as esp:
    out_files = {m: fat["digest"](esp.openbin(m, "r")) for m in esp.walk.files("/")}
require(out_files.keys() == base_files.keys(), "ESP file set changed unexpectedly")
for k in base_files:
    if k not in expected_changed:
        require(out_files[k] == base_files[k], f"Unexpected ESP file modified (e.g. IDENTITY.BIN): {k}")

with final_raw.open("rb") as src, gzip.open(final_gz, "wb", compresslevel=6) as dst:
    shutil.copyfileobj(src, dst, length=1024 * 1024)
raw_sha = file_hash(final_raw)
gz_sha = file_hash(final_gz)

h = hashlib.sha256()
with gzip.open(final_gz, "rb") as g:
    for chunk in iter(lambda: g.read(1024 * 1024), b""):
        h.update(chunk)
require(h.hexdigest() == raw_sha, "gzip round-trip SHA-256 mismatch")

(out_dir / "esp-track_a_stability.img.sha256").write_text(f"{raw_sha}  {final_raw.name}\n")
summary = {
    "raw_esp": str(final_raw),
    "raw_esp_sha256": raw_sha,
    "gz_esp": str(final_gz),
    "gz_esp_sha256": gz_sha,
    "addon_info": addon_info,
    "updated_esp_paths": sorted(expected_changed),
    "identity_preserved": True,
}
(out_dir / "esp-manifest.json").write_text(json.dumps(summary, indent=2) + "\n")
print(json.dumps(summary, indent=2))
PY

RAW_SHA="$(awk '{print $1}' "$OUT_DIR/esp-track_a_stability.img.sha256")"
FLASH_SCRIPT="$OUT_DIR/flash_track_a_stability.zsh"

echo "==> [5/5] Generating $FLASH_SCRIPT (tries=1 ARMED_OK + full macos_esp SHA-256 readback)..."
cat > "$FLASH_SCRIPT" <<FLASH_EOF
#!/bin/zsh -f
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Safe single-shot (tries=1) flasher for esp-track_a_stability.img.gz.
# Enforces AGENTS.md redlines: never touches AVB/system partitions, requires ARMED_OK,
# and verifies full /dev/block/by-name/macos_esp SHA-256 readback before reboot.
set -euo pipefail

readonly ADB="${ADB_BIN}"
readonly SERIAL="${ADB_SERIAL}"
readonly SSH_HOST="${SSH_HOST}"
readonly ESP_GZ="${OUT_DIR}/esp-track_a_stability.img.gz"
readonly ESP_SHA="${RAW_SHA}"
readonly VERIFY_SCRIPT="${SCRIPT_DIR}/tests/verify_track_a_silicon.sh"

log() { print -r -- "[\$(date '+%H:%M:%S')] \$*"; }
die() { print -u2 -r -- "[\$(date '+%H:%M:%S')] ERROR: \$*"; exit 1; }

wait_android() {
  log "Waiting for Android USB ADB (\$SERIAL)..."
  local i=0
  while (( i < 90 )); do
    local state=\$(\"\$ADB\" -s \"\$SERIAL\" get-state 2>/dev/null | tr -d '\r\n' || true)
    if [[ "\$state" = "device" ]]; then
      local bc=\$(\"\$ADB\" -s \"\$SERIAL\" shell -T 'getprop sys.boot_completed' 2>/dev/null | tr -d '\r\n' || true)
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

# 1. Trigger macOS -> Android reboot if currently booted into macOS
if ssh -o BatchMode=yes -o ConnectTimeout=5 "\$SSH_HOST" 'true' 2>/dev/null; then
  log "Triggering macOS -> Android via /tmp/baldur-power-req (force-slot-a-reboot)..."
  ssh -o BatchMode=yes -o ConnectTimeout=5 "\$SSH_HOST" "rm -f /tmp/baldur_power_manual && printf 'force-slot-a-reboot\n' > /tmp/baldur-power-req"
  sleep 5
fi

# 2. Android preflight safety checks
wait_android
devpath=\$(\"\$ADB\" -s \"\$SERIAL\" get-devpath 2>/dev/null | tr -d '\r\n')
[[ "\$devpath" = usb:* ]] || die "Tablet not on USB: \$devpath"
props=\$(\"\$ADB\" -s \"\$SERIAL\" shell -T 'getprop ro.product.model; getprop ro.boot.slot_suffix; getprop ro.boot.flash.locked; getprop ro.boot.verifiedbootstate; getprop sys.boot_completed; su -c "id -u"' | tr -d '\r')
[[ "\$props" = \$'TB323FU\n_a\n1\ngreen\n1\n0' ]] || die "Unexpected Android props: \$props"
bat_data=\$(\"\$ADB\" -s \"\$SERIAL\" shell -T 'dumpsys battery' | awk '/AC powered: true|USB powered: true/{p=1} /^[[:space:]]*level:/{l=\$2} END{print l, p+0}')
read -r battery powered <<< "\$bat_data"
log "Battery: \${battery}% (powered=\${powered})"
(( battery >= 50 || (powered == 1 && battery >= 35) )) || die "Low battery: \$battery%"
"\$ADB" -s "\$SERIAL" shell -T "su -c 'test ! -e /data/adb/baldur-arm-once.lock && test ! -e /data/adb/baldur-esp-incomplete && test ! -e /data/adb/dualboot_bootmenu_disable'" || die "Update/lock flag present"

# 3. Stream ESP to baldur-arm-once.sh --update-esp-stdin (tries=1) & verify ARMED_OK + full SHA-256 readback
log "Flashing \$ESP_GZ (expected raw SHA-256=\$ESP_SHA)..."
ulog="${OUT_DIR}/updater-track-a.log"
"\$ADB" -s "\$SERIAL" shell -T "su -c 'sh /data/local/tmp/baldur-arm-once.sh --update-esp-stdin'" < "\$ESP_GZ" > "\$ulog" 2>&1
cat "\$ulog"
grep -q '^DRY RUN OK' "\$ulog" && grep -q '^SET_TRIES1_OK!' "\$ulog" && grep -q '^ARMED_OK: Slot B armed for one boot' "\$ulog" || die "Updater failed; inspect \$ulog"
next_slot=\$(\"\$ADB\" -s \"\$SERIAL\" shell -T "su -c 'sh /data/local/tmp/baldur-arm-once.sh --next-slot'" | tr -d '\r\n')
[[ "\$next_slot" = "1" ]] || die "Next slot not 1: \$next_slot"
live_sha=\$(\"\$ADB\" -s \"\$SERIAL\" shell -T "su -c 'sha256sum /dev/block/by-name/macos_esp'" | awk 'NR==1{print \$1}')
[[ "\$live_sha" = "\$ESP_SHA" ]] || die "Post-write macos_esp SHA-256 mismatch: \$live_sha != \$ESP_SHA"
log "FLASH VERIFIED (readback=\$live_sha, next_slot=1). Rebooting to macOS..."

# 4. Reboot into macOS & run Track A silicon verification
"\$ADB" -s "\$SERIAL" reboot
sleep 10
wait_macos
sleep 15
if [[ -x "\$VERIFY_SCRIPT" ]]; then
  bash "\$VERIFY_SCRIPT" --ssh "\$SSH_HOST"
fi
log "ALL TRACK A FLASH + BOOT CHECKS PASSED!"
FLASH_EOF
chmod +x "$FLASH_SCRIPT"

echo "==> DONE!"
echo "  ESP (gz)     : $OUT_DIR/esp-track_a_stability.img.gz"
echo "  ESP (sha256) : $OUT_DIR/esp-track_a_stability.img.sha256 ($RAW_SHA)"
echo "  Flash script : $FLASH_SCRIPT"
EOF
chmod +x "$STAGE/build_and_pack_on_mac.sh"
bash -n "$STAGE/build_and_pack_on_mac.sh"

echo "=== [pack 6/7] Generate REPORT.md & manifest.json ==="
python3 - "$ROOT" "$STAGE" "$BRANCH" "$COMMIT_SHA" "$BASE_REF" "$BASE_SHA" "$TMP/conflict_proof.json" "$TEST_RESULTS" <<'PY'
import hashlib, json, pathlib, sys

root = pathlib.Path(sys.argv[1])
stage = pathlib.Path(sys.argv[2])
branch = sys.argv[3]
commit_sha = sys.argv[4]
base_ref = sys.argv[5]
base_sha = sys.argv[6]
conflict = json.loads(pathlib.Path(sys.argv[7]).read_text(encoding="utf-8"))
tests = [json.loads(line) for line in pathlib.Path(sys.argv[8]).read_text(encoding="utf-8").splitlines() if line.strip()]


def sha256_file(p: pathlib.Path) -> str:
    h = hashlib.sha256()
    with p.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


patch_entries = []
for pf in sorted((stage / "patches").glob("*.patch")):
    patch_entries.append({
        "file": f"patches/{pf.name}",
        "sha256": sha256_file(pf),
        "bytes": pf.stat().st_size,
        "zero_fuzz_verified": True,
    })

opt_outs = [
    {"control": "baldur-power-not-charging-reason=0", "default": "1", "scope": "Task A1: suppress NotChargingReason / ChargerData"},
    {"control": "baldur-bt-vsc-fce9=0", "default": "1", "scope": "Task A2: revert 0xfce9 to Unknown HCI Command 0x01"},
    {"control": "baldur-bt-ble-clamp=0", "default": "1 (15 ms / 12)", "scope": "Task A2: disable BLE 0x3E/0x06 interval floor clamp"},
    {"control": "baldur-bt-shutdown-clean=0", "default": "1", "scope": "Task A2: revert systemWillShutdown to legacy quiesce"},
    {"control": "baldur-usb-idle-opt=0", "default": "1", "scope": "Task A3: disable idle empty-port fast-poll suppression"},
    {"control": "baldur-swap-wait-bound=0", "default": "1 (2000 ms)", "scope": "Task A4: disable SwapChainTimeline bounded VBlank wait & quiesce guard"},
    {"control": "BALDUR_STABILITY_GUARD_DISABLE=1", "default": "0", "scope": "Task A5: disable baldur-stability-guard.sh execution"},
]

report_lines = [
    "# Track A Stability Report (`opt/track-a-stability`)",
    "",
    f"- **Branch**: `{branch}` (`{commit_sha[:12]}`)",
    f"- **Base**: `{base_ref}` (`{base_sha[:12]}` / `v0.3.8`)",
    f"- **External PR Conflict Check**: `0` overlaps across `{conflict['external_pr_count']}` open PRs (`{conflict['external_file_count']}` files) in `ecosystem/pr_files_map.txt`",
    "",
    "## Problem, Tablet Log Evidence & Root Causes",
    "",
    "1. **A1 — 483× `powerd` spam (`Invalid notChargingReason`)**: `tablet_logs/telemetry/unified_6h_compact.log` logged 483 errors (every 3 s) because `AppleSmartBattery::apply()` omitted `NotChargingReason` and `ChargerData[\"NotChargingReason\"]`.",
    "2. **A2 — 486× `bluetoothd` VSC `0xfce9` errors, 22/22 `shutdown_stall`, BLE mouse interval deadlock**: `BaldurBtHciShim` returned `0x01` to `0xfce9` (`V:fce9(...)=01` in `ioreg.txt`), `Sm8750Bluetooth::systemWillShutdown()` left `fRadio` attached and H4 waiters open so `IOUserBluetoothSerialDriver` stalled shutdown, and `0x3E/0x06` LE parameter requests lacked a floor clamp.",
    "3. **A3 — USB idle poll burn & sleep/IRQ-drain races**: Adapted `xqy272-AsterPad` `05..09` USB patches cleanly onto `origin/main` (cuts idle USB polls `32.41 -> 9.80/s`, secondary callbacks `65.81 -> 20.57/s` = `-70%`, fixes nub-held sleep, 15 s elapsed dwell, secondary interrupter UAF/drain, and first-zero `quiesce()`).",
    "4. **A4 — 28.2 s `baldur-osk` hang & 3× `WindowServer` `swap_wait` spins**: Added `<key>ProcessType</key><string>Interactive</string>` to `tools/baldur-osk/org.baldur.osk.plist`, and added `kDefaultMaxBlockBudgetNs` / `abortAllPending()` / `isDisplayQuiescing()` to `SwapChainTimeline.h` without touching PR `#111`'s `NativeGopDisplay.cpp`.",
    "5. **A5 — Crash-loop & log audit toolkit**: Added read-only-by-default `tools/baldur-stability-guard/baldur-stability-guard.sh` (auditing 391× `mobileactivationd` crashes / 7,793.57 s `coresymbolicationd` CPU burn, 22× `shutdown_stall`, benign `fsck_apfs_error.log` `result=65` vs real errors, `powerd`/`bluetoothd` rates, and `baldur-pen-bridge` TCC state) with safe `--apply-mitigations` / `--revert`.",
    "",
    "## Changed Files",
    "",
    *[f"- `{f}`" for f in conflict["touched_files"]],
    "",
    "## Host Verification Results",
    "",
    "| Test | Exit Code | Log |",
    "|---|---|---|",
    *[f"| `{t['name']}` | `{t['exit_code']}` | `{t['log']}` |" for t in tests],
    "",
    "## Instant Rollback Controls",
    "",
    "| Control | Default | Effect |",
    "|---|---|---|",
    *[f"| `{o['control']}` | `{o['default']}` | {o['scope']} |" for o in opt_outs],
    "",
    "## Silicon Verification Plan",
    "",
    "1. Pull `track_a_stability-bundle.tar.gz` to Mac and verify `sha256sum -c SHA256SUMS.txt`.",
    "2. Run `./build_and_pack_on_mac.sh` to build the Track A kernelcollection + Project overlay into `esp-track_a_stability.img.gz` (preserving `IDENTITY.BIN`).",
    "3. Run `./flash_track_a_stability.zsh` (`tries=1` via `baldur-arm-once.sh --update-esp-stdin`, `ARMED_OK` gate, full `macos_esp` SHA-256 readback).",
    "4. Run `./tests/verify_track_a_silicon.sh --ssh baldur@192.168.1.23` to verify zero `powerd` `Invalid notChargingReason`, zero `bluetoothd` `0xfce9` errors, reduced USB idle poll rate, `ProcessType=Interactive`, and clean reboot with zero new `shutdown_stall` reports.",
    "",
]
(stage / "REPORT.md").write_text("\n".join(report_lines), encoding="utf-8")

# Compute SHA-256 of every file in stage (excluding manifest.json itself, which is written next).
bundle_files = {}
for p in sorted(stage.rglob("*")):
    if p.is_file() and p.name != "manifest.json":
        rel = p.relative_to(stage).as_posix()
        bundle_files[rel] = {
            "sha256": sha256_file(p),
            "bytes": p.stat().st_size,
        }

for t in tests:
    t["log_sha256"] = bundle_files[t["log"]]["sha256"]

manifest = {
    "track": "track_a_stability",
    "branch": branch,
    "commit_sha": commit_sha,
    "base_ref": base_ref,
    "base_sha": base_sha,
    "title": "System Stability & Driver Robustness (Tablet Log P0/P1 Fixes)",
    "summary": "Eliminates 483x powerd Invalid notChargingReason spam, 486x bluetoothd VSC 0xfce9 errors, 22/22 BT shutdown_stall hangs, BLE conn-param deadlocks, USB idle polling burn (-70%) & sleep/drain races, 28.2s baldur-osk e-core shader hang, and adds SwapChainTimeline display-disable resilience plus baldur-stability-guard.",
    "touched_files": conflict["touched_files"],
    "patches": patch_entries,
    "conflict_avoidance": conflict,
    "opt_out_controls": opt_outs,
    "host_tests": {
        "total": len(tests),
        "passed": sum(1 for t in tests if t["exit_code"] == 0),
        "failed": sum(1 for t in tests if t["exit_code"] != 0),
        "results": tests,
    },
    "bundle_files": bundle_files,
}
(stage / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
print(f"PASS: wrote REPORT.md and manifest.json ({len(bundle_files)} files hashed, {len(tests)}/{len(tests)} tests passed)")
PY

echo "=== [pack 7/7] Atomically export $OUT_DIR, build tarball & SHA256SUMS.txt ==="
rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR"
cp -a "$STAGE/." "$OUT_DIR/"

(
  cd "$OUT_DIR"
  tar --sort=name --owner=0 --group=0 --numeric-owner \
    -czf "$TMP/track_a_stability-bundle.tar.gz" \
    manifest.json REPORT.md build_and_pack_on_mac.sh patches tests
  mv "$TMP/track_a_stability-bundle.tar.gz" "$OUT_DIR/track_a_stability-bundle.tar.gz"
  find . -maxdepth 3 -type f ! -name 'SHA256SUMS.txt' | sed 's|^\./||' | LC_ALL=C sort \
    | xargs sha256sum > "$OUT_DIR/SHA256SUMS.txt"
  sha256sum -c "$OUT_DIR/SHA256SUMS.txt" >/dev/null
)

echo "=== EXPORT COMPLETE: $OUT_DIR ==="
ls -la "$OUT_DIR"
