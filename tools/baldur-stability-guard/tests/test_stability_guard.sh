#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host test suite for tools/baldur-stability-guard/baldur-stability-guard.sh.
# Tests read-only audit accuracy, benign vs real fsck classification, JSON output,
# reversible --apply-mitigations / --revert lifecycle, opt-out env var, and secret redaction.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
GUARD="$ROOT/tools/baldur-stability-guard/baldur-stability-guard.sh"

bash -n "$GUARD"

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

DIAG="$TMP/DiagnosticReports"
VARLOG="$TMP/var_log"
STATE="$TMP/state"
MOCKBIN="$TMP/bin"
mkdir -p "$DIAG/Retired" "$VARLOG" "$MOCKBIN"

# 1. Populate synthetic diagnostic reports & logs mirroring real tablet telemetry.
for i in 1 2 3 4 5; do
  printf '{"procName":"mobileactivationd"}\n' > "$DIAG/Retired/mobileactivationd-2027-01-02-000${i}.ips"
done
cat > "$DIAG/coresymbolicationd_2027-01-02.diag" <<'EOF'
Command:          coresymbolicationd
Event:            disk writes
Writes:           2159.31 MB of file backed memory dirtied over 41122 seconds
Total CPU Time:   7793.570s
EOF
for i in 1 2 3; do
  printf 'stub stall %s\n' "$i" > "$DIAG/shutdown_stall_2027-01-02-000${i}.shutdownStall"
done
printf 'stub spin\n' > "$DIAG/baldur-osk_2027-01-02-185216.spin"

cat > "$VARLOG/shutdown_monitor.log" <<'EOF'
GamePolicyAgent [714]: Unable to spawn ddt: 2 (No such file or directory)
GamePolicyAgent [1092]: Unable to spawn ddt: 2 (No such file or directory)
cdpd [507]: Unable to spawn ddt: 2 (No such file or directory)
Authorization: Bearer FAKE_SHOULD_NOT_APPEAR_TOKEN_12345
api_key=FAKE_SECRET_KEY_98765
EOF

cat > "$VARLOG/fsck_apfs_error.log" <<'EOF'
dev= uuid=1111 vers=3288 default_ans=n result=0 fp=0 fl=-1 repairs=0 time=0 iter=1
dev=/dev/rdisk4 uuid=0000 vers=3288 default_ans=n result=65 fp=2 fl=156 repairs=0 time=0 iter=1
dev=/dev/rdisk3 uuid=0000 vers=3288 default_ans=n result=65 fp=2 fl=156 repairs=0 time=0 iter=1
EOF

cat > "$VARLOG/baldur-pen-bridge.log" <<'EOF'
Missing kTCCServicePostEvent permission; refusing to seize stylus.
BALDUR_PEN_BRIDGE_READY spi=1 ble=0 krot=0
EOF

UNIFIED="$TMP/unified.log"
cat > "$UNIFIED" <<'EOF'
2027-01-02 14:38:13.163 E  powerd[116:1] [com.apple.powerd:batterychargingstate] Invalid notChargingReason, skip battery charging state update
2027-01-02 14:38:16.189 E  powerd[116:1] [com.apple.powerd:batterychargingstate] Invalid notChargingReason, skip battery charging state update
2027-01-02 14:38:12.410 E  bluetoothd[169:1] [com.apple.bluetooth:Stack.VSC] status 701, hlCb 0x010F2F24
2027-01-02 14:38:12.410 E  bluetoothd[169:2] [com.apple.bluetooth:Server.LE.Scan] clearDuplicateFilterCache failed with result 1
2027-01-02 14:38:21.098 E  bluetoothd[169:1] [com.apple.bluetooth:Stack.VSC] status 701, hlCb 0x010F318C
EOF

OSK_PLIST="$ROOT/tools/baldur-osk/org.baldur.osk.plist"
PEN_BIN="$TMP/baldur-pen-bridge"
printf '#!/bin/sh\nexit 0\n' > "$PEN_BIN"
chmod +x "$PEN_BIN"

# Create synthetic SQLite TCC.db if sqlite3 is available (fallback to Python sqlite3 module).
TCC_DB="$TMP/TCC.db"
python3 - "$TCC_DB" <<'PY'
import sqlite3, sys
conn = sqlite3.connect(sys.argv[1])
conn.execute("""
CREATE TABLE access (
  service TEXT NOT NULL,
  client TEXT NOT NULL,
  client_type INTEGER NOT NULL,
  auth_value INTEGER NOT NULL,
  auth_reason INTEGER NOT NULL,
  auth_version INTEGER NOT NULL,
  csreq BLOB,
  flags INTEGER,
  PRIMARY KEY (service, client, client_type)
)
""")
conn.commit()
conn.close()
PY

# Mock sqlite3 wrapper via python3 so tests run identically whether or not sqlite3 CLI is installed.
cat > "$MOCKBIN/mock-sqlite3" <<'PY'
#!/usr/bin/env python3
import sqlite3, sys
db, sql = sys.argv[1], sys.argv[2]
conn = sqlite3.connect(db)
cur = conn.execute(sql)
rows = cur.fetchall()
conn.commit()
conn.close()
for r in rows:
    print("|".join("" if v is None else str(v) for v in r))
PY
chmod +x "$MOCKBIN/mock-sqlite3"

# Mock launchctl recording calls.
LAUNCHCTL_LOG="$TMP/launchctl.log"
cat > "$MOCKBIN/mock-launchctl" <<EOF
#!/usr/bin/env bash
printf '%s\n' "\$*" >> "$LAUNCHCTL_LOG"
EOF
chmod +x "$MOCKBIN/mock-launchctl"

# 2. Test default read-only audit (text + JSON) & ensure zero mutations.
TEXT_OUT="$TMP/audit.txt"
JSON_OUT="$TMP/audit.json"
BALDUR_SQLITE3_BIN="$MOCKBIN/mock-sqlite3" \
  bash "$GUARD" --diag-dir "$DIAG" --var-log-dir "$VARLOG" --unified-log "$UNIFIED" \
    --tcc-db "$TCC_DB" --osk-plist "$OSK_PLIST" --state-dir "$STATE" > "$TEXT_OUT"

grep -q 'READ-ONLY' "$TEXT_OUT"
grep -q 'crashes=5' "$TEXT_OUT"
grep -q 'max_cpu_s=7793.570' "$TEXT_OUT"
grep -q 'stall_reports=3' "$TEXT_OUT"
grep -q 'clean(result=0)=1 benign_live_mount(result=65)=2 real_errors=0' "$TEXT_OUT"
grep -q 'occurrences=2' "$TEXT_OUT"
grep -q 'vsc_701=2 clearDuplicateFilterCache_fail=1' "$TEXT_OUT"
grep -q 'ProcessType=Interactive' "$TEXT_OUT"
grep -q 'log_missing_post_event=1 PostEvent=absent' "$TEXT_OUT"
test ! -e "$STATE"
test ! -e "$LAUNCHCTL_LOG"

BALDUR_SQLITE3_BIN="$MOCKBIN/mock-sqlite3" \
  bash "$GUARD" --json --diag-dir "$DIAG" --var-log-dir "$VARLOG" --unified-log "$UNIFIED" \
    --tcc-db "$TCC_DB" --osk-plist "$OSK_PLIST" --state-dir "$STATE" > "$JSON_OUT"

python3 - "$JSON_OUT" <<'PY'
import json, pathlib, sys
d = json.loads(pathlib.Path(sys.argv[1]).read_text())
assert d["read_only"] is True
assert d["mobileactivationd"]["crash_reports"] == 5
assert abs(d["mobileactivationd"]["coresymbolicationd_max_cpu_s"] - 7793.57) < 0.01
assert d["shutdown_stalls"]["stall_reports"] == 3
assert "GamePolicyAgent(2)" in d["shutdown_stalls"]["top_culprits"]
assert d["fsck_apfs"]["status"] == "INFO_BENIGN"
assert d["fsck_apfs"]["clean_result_0"] == 1
assert d["fsck_apfs"]["benign_live_mount_result_65"] == 2
assert d["fsck_apfs"]["real_errors"] == 0
assert d["powerd"]["invalid_not_charging_reason"] == 2
assert d["bluetoothd"]["vsc_status_701"] == 2
assert d["bluetoothd"]["clear_dup_filter_failed"] == 1
assert d["baldur_osk"]["process_type"] == "Interactive"
assert d["baldur_pen_bridge"]["tcc_post_event"] == "absent"
print("PASS: JSON audit report schema and counts verified")
PY

# 3. Verify real fsck error (result=8) escalates status to CRIT.
printf 'dev=/dev/rdisk4 uuid=9999 vers=3288 default_ans=n result=8 fp=0 fl=0 repairs=0 time=1 iter=1\n' >> "$VARLOG/fsck_apfs_error.log"
BALDUR_SQLITE3_BIN="$MOCKBIN/mock-sqlite3" \
  bash "$GUARD" --json --diag-dir "$DIAG" --var-log-dir "$VARLOG" --unified-log "$UNIFIED" \
    --tcc-db "$TCC_DB" --osk-plist "$OSK_PLIST" --state-dir "$STATE" > "$TMP/audit_crit.json"
python3 - "$TMP/audit_crit.json" <<'PY'
import json, pathlib, sys
d = json.loads(pathlib.Path(sys.argv[1]).read_text())
assert d["fsck_apfs"]["status"] == "CRIT" and d["fsck_apfs"]["real_errors"] == 1
print("PASS: real fsck error escalates to CRIT")
PY

# 4. Verify secret redaction: injected fake secrets MUST NOT leak to output.
if grep -Eq 'FAKE_SHOULD_NOT_APPEAR_TOKEN_12345|FAKE_SECRET_KEY_98765' "$TEXT_OUT" "$JSON_OUT"; then
  echo "FAIL: unredacted secret leaked in output!" >&2
  exit 1
fi
# Also directly test redact behavior via synthetic culprit line.
cat > "$VARLOG/shutdown_monitor.log" <<'EOF'
api_key=LEAK_TEST_999 [123]: Unable to spawn ddt
EOF
REDACT_OUT="$(BALDUR_SQLITE3_BIN="$MOCKBIN/mock-sqlite3" bash "$GUARD" --diag-dir "$DIAG" --var-log-dir "$VARLOG" --tcc-db "$TCC_DB" --osk-plist "$OSK_PLIST")"
if printf '%s' "$REDACT_OUT" | grep -q 'LEAK_TEST_999'; then
  echo "FAIL: redaction filter failed on synthetic secret!" >&2
  exit 1
fi

# 5. Verify --apply-mitigations --dry-run makes zero mutations.
BALDUR_SQLITE3_BIN="$MOCKBIN/mock-sqlite3" BALDUR_LAUNCHCTL_BIN="$MOCKBIN/mock-launchctl" \
  bash "$GUARD" --apply-mitigations --dry-run --diag-dir "$DIAG" --var-log-dir "$VARLOG" \
    --tcc-db "$TCC_DB" --pen-bridge-bin "$PEN_BIN" --state-dir "$STATE" > "$TMP/dry.txt"
grep -q '\[dry-run\]' "$TMP/dry.txt"
test ! -e "$STATE/applied.state"
test ! -e "$LAUNCHCTL_LOG"

# 6. Verify --apply-mitigations + --revert full reversible round-trip.
BALDUR_SQLITE3_BIN="$MOCKBIN/mock-sqlite3" BALDUR_LAUNCHCTL_BIN="$MOCKBIN/mock-launchctl" \
  bash "$GUARD" --apply-mitigations --diag-dir "$DIAG" --var-log-dir "$VARLOG" \
    --tcc-db "$TCC_DB" --pen-bridge-bin "$PEN_BIN" --state-dir "$STATE" > "$TMP/apply.txt"
grep -q 'disable system/com.apple.mobileactivationd' "$LAUNCHCTL_LOG"
test -f "$STATE/applied.state"
POST_VAL="$("$MOCKBIN/mock-sqlite3" "$TCC_DB" "SELECT auth_value FROM access WHERE service='kTCCServicePostEvent' AND client='/opt/baldur/libexec/baldur-pen-bridge';")"
test "$POST_VAL" = "2"

BALDUR_SQLITE3_BIN="$MOCKBIN/mock-sqlite3" BALDUR_LAUNCHCTL_BIN="$MOCKBIN/mock-launchctl" \
  bash "$GUARD" --revert --tcc-db "$TCC_DB" --state-dir "$STATE" > "$TMP/revert.txt"
grep -q 'enable system/com.apple.mobileactivationd' "$LAUNCHCTL_LOG"
test ! -e "$STATE/applied.state"
REV_VAL="$("$MOCKBIN/mock-sqlite3" "$TCC_DB" "SELECT auth_value FROM access WHERE service='kTCCServicePostEvent' AND client='/opt/baldur/libexec/baldur-pen-bridge';")"
test -z "$REV_VAL"

# 7. Verify BALDUR_STABILITY_GUARD_DISABLE=1 opt-out exits 0 cleanly without doing work.
OPT_OUT="$(BALDUR_STABILITY_GUARD_DISABLE=1 bash "$GUARD" --apply-mitigations --state-dir "$STATE")"
printf '%s' "$OPT_OUT" | grep -q 'BALDUR_STABILITY_GUARD_DISABLE=1'
test ! -e "$STATE/applied.state"

echo "PASS: test_stability_guard.sh (audit, JSON, fsck CRIT, redaction, dry-run, apply/revert, opt-out)"
