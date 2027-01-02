#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Baldur System Stability & Crash-Loop Guard Toolkit (Lenovo Legion Tab Y700 5th Gen / TB-323FU).
#
# Default mode is strictly READ-ONLY audit (zero mutations).
# Explicit opt-in --apply-mitigations and rollback --revert support safe, reversible fixes:
#   - Never modifies protected AVB / system partitions, never disables SIP, never adds baldur-reset-after.
#   - Instant opt-out via environment variable: BALDUR_STABILITY_GUARD_DISABLE=1
set -euo pipefail

if [ "${BALDUR_STABILITY_GUARD_DISABLE:-0}" = "1" ]; then
  echo "baldur-stability-guard: disabled by BALDUR_STABILITY_GUARD_DISABLE=1"
  exit 0
fi

MODE="audit"
OUTPUT_JSON=0
DRY_RUN=0
DIAG_DIR="/Library/Logs/DiagnosticReports"
VAR_LOG_DIR="/private/var/log"
UNIFIED_LOG=""
TCC_DB="/Library/Application Support/com.apple.TCC/TCC.db"
OSK_PLIST="/System/Library/LaunchAgents/org.baldur.osk.plist"
OSK_PLIST_EXPLICIT=0
PEN_BRIDGE_BIN="/opt/baldur/libexec/baldur-pen-bridge"
STATE_DIR="/private/var/db/baldur-stability-guard"
LAUNCHCTL_BIN="${BALDUR_LAUNCHCTL_BIN:-launchctl}"
SQLITE3_BIN="${BALDUR_SQLITE3_BIN:-sqlite3}"

usage() {
  cat <<'EOF'
Usage: baldur-stability-guard.sh [OPTIONS]

Modes (mutually exclusive; default: --audit):
  --audit                Read-only stability & crash-loop audit (default, zero mutations)
  --apply-mitigations    Apply safe, reversible mitigations (requires explicit opt-in)
  --revert               Revert mitigations previously applied by --apply-mitigations

Options:
  --diag-dir DIR         DiagnosticReports directory (default: /Library/Logs/DiagnosticReports)
  --var-log-dir DIR      System var log directory (default: /private/var/log)
  --unified-log FILE     Compact unified log file snapshot (optional)
  --tcc-db FILE          System TCC.db path (default: /Library/Application Support/com.apple.TCC/TCC.db)
  --osk-plist FILE       baldur-osk LaunchAgent plist path
  --pen-bridge-bin FILE  baldur-pen-bridge binary path (default: /opt/baldur/libexec/baldur-pen-bridge)
  --state-dir DIR        Reversible mitigation state directory
  --dry-run              Show planned changes without modifying state (--apply-mitigations/--revert)
  --json                 Emit machine-readable JSON report (in --audit mode)
  -h, --help             Show this help

Opt-out:
  BALDUR_STABILITY_GUARD_DISABLE=1   Disable guard execution immediately (exit 0)
EOF
}

while [ "$#" -gt 0 ]; do
  case "$1" in
    --audit)
      MODE="audit"
      shift
      ;;
    --apply-mitigations)
      MODE="apply"
      shift
      ;;
    --revert)
      MODE="revert"
      shift
      ;;
    --diag-dir)
      DIAG_DIR="${2:?missing argument for --diag-dir}"
      shift 2
      ;;
    --var-log-dir)
      VAR_LOG_DIR="${2:?missing argument for --var-log-dir}"
      shift 2
      ;;
    --unified-log)
      UNIFIED_LOG="${2:?missing argument for --unified-log}"
      shift 2
      ;;
    --tcc-db)
      TCC_DB="${2:?missing argument for --tcc-db}"
      shift 2
      ;;
    --osk-plist)
      OSK_PLIST="${2:?missing argument for --osk-plist}"
      OSK_PLIST_EXPLICIT=1
      shift 2
      ;;
    --pen-bridge-bin)
      PEN_BRIDGE_BIN="${2:?missing argument for --pen-bridge-bin}"
      shift 2
      ;;
    --state-dir)
      STATE_DIR="${2:?missing argument for --state-dir}"
      shift 2
      ;;
    --dry-run)
      DRY_RUN=1
      shift
      ;;
    --json)
      OUTPUT_JSON=1
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "baldur-stability-guard: unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

# Redact any credential-like tokens, keys, or identity strings before emitting text.
redact_stream() {
  sed -E \
    -e 's/([Aa]uthorization:[[:space:]]*[^[:space:]]+[[:space:]]+)[^[:space:]]+/\1[REDACTED]/g' \
    -e 's/((api[_-]?key|token|secret|password|passwd|auth[_-]?token|bearer|unique-chip-id|IDENTITY\.BIN)[[:space:]]*[:=][[:space:]]*)[^[:space:];,"'"'"']+/\1[REDACTED]/Ig' \
    -e 's/-----BEGIN [A-Z0-9 ]*PRIVATE KEY-----.*/[REDACTED PRIVATE KEY]/g'
}

count_glob_files() {
  local dir="$1"
  local pattern="$2"
  if [ ! -d "$dir" ]; then
    echo 0
    return
  fi
  find "$dir" -maxdepth 2 -type f -name "$pattern" 2>/dev/null | wc -l | tr -d '[:space:]'
}

count_grep_fixed() {
  local needle="$1"
  local file="$2"
  if [ -z "$file" ] || [ ! -f "$file" ]; then
    echo 0
    return
  fi
  local n
  n="$(grep -F -c -- "$needle" "$file" 2>/dev/null || true)"
  echo "${n:-0}"
}

MOBILEACT_CRASHES=0
CORESYM_DIAGS=0
CORESYM_MAX_CPU_S="0"
CORESYM_MAX_WRITES_MB="0"
SHUTDOWN_STALL_FILES=0
SHUTDOWN_CULPRITS="none"
FSCK_CLEAN_COUNT=0
FSCK_BENIGN_LIVE_COUNT=0
FSCK_REAL_ERROR_COUNT=0
POWERD_INVALID_NCR=0
BT_VSC_701_COUNT=0
BT_CLEAR_DUP_FAIL_COUNT=0
OSK_SPIN_COUNT=0
OSK_PROCESSTYPE="missing"
PEN_LOG_MISSING_TCC=0
PEN_TCC_POST_EVENT="unknown"
PEN_TCC_LISTEN_EVENT="unknown"
PEN_TCC_ACCESSIBILITY="unknown"

collect_metrics() {
  # 1. mobileactivationd crash-loop & coresymbolicationd resource burn
  MOBILEACT_CRASHES="$(count_glob_files "$DIAG_DIR" 'mobileactivationd*')"
  CORESYM_DIAGS="$(count_glob_files "$DIAG_DIR" 'coresymbolicationd*.diag')"
  if [ -d "$DIAG_DIR" ] && [ "$CORESYM_DIAGS" -gt 0 ]; then
    local diag_file cpu_val wr_val
    while IFS= read -r diag_file; do
      [ -f "$diag_file" ] || continue
      cpu_val="$(awk '/^Total CPU Time:/{gsub(/s$/, "", $4); print $4; exit}' "$diag_file" 2>/dev/null || true)"
      wr_val="$(awk '/^Writes:/{print $2; exit}' "$diag_file" 2>/dev/null || true)"
      if [ -n "$cpu_val" ]; then
        CORESYM_MAX_CPU_S="$(awk -v a="$CORESYM_MAX_CPU_S" -v b="$cpu_val" 'BEGIN{print (b+0 > a+0) ? b : a}')"
      fi
      if [ -n "$wr_val" ]; then
        CORESYM_MAX_WRITES_MB="$(awk -v a="$CORESYM_MAX_WRITES_MB" -v b="$wr_val" 'BEGIN{print (b+0 > a+0) ? b : a}')"
      fi
    done < <(find "$DIAG_DIR" -maxdepth 2 -type f -name 'coresymbolicationd*.diag' 2>/dev/null)
  fi

  # 2. shutdown_stall files & shutdown_monitor.log culprits
  SHUTDOWN_STALL_FILES="$(count_glob_files "$DIAG_DIR" 'shutdown_stall_*.shutdownStall')"
  local sm_log="$VAR_LOG_DIR/shutdown_monitor.log"
  if [ -f "$sm_log" ]; then
    local top
    top="$(grep -oE '^[A-Za-z0-9._-]+ \[[0-9]+\]:' "$sm_log" 2>/dev/null \
      | sed 's/ \[.*//' \
      | sort | uniq -c | sort -rn | head -n 5 \
      | awk '{printf "%s%s(%s)", (NR>1?", ":""), $2, $1}' || true)"
    if [ -n "$top" ]; then
      SHUTDOWN_CULPRITS="$top"
    fi
  fi

  # 3. fsck_apfs_error.log classification (result=0 clean, result=65 benign live-mount -l, other=real error)
  local fsck_err="$VAR_LOG_DIR/fsck_apfs_error.log"
  if [ -f "$fsck_err" ]; then
    read -r FSCK_CLEAN_COUNT FSCK_BENIGN_LIVE_COUNT FSCK_REAL_ERROR_COUNT <<EOF
$(awk '
  /result=[0-9]+/ {
    for (i = 1; i <= NF; ++i) {
      if ($i ~ /^result=[0-9]+$/) {
        split($i, kv, "=");
        r = kv[2] + 0;
        if (r == 0) clean++;
        else if (r == 65) benign++;
        else realerr++;
      }
    }
  }
  END { printf "%d %d %d\n", clean+0, benign+0, realerr+0 }
' "$fsck_err" 2>/dev/null)
EOF
  fi

  # 4. powerd Invalid notChargingReason & bluetoothd 0xfce9 / Stack.VSC status 701
  POWERD_INVALID_NCR="$(count_grep_fixed 'Invalid notChargingReason' "$UNIFIED_LOG")"
  BT_VSC_701_COUNT="$(count_grep_fixed '[com.apple.bluetooth:Stack.VSC] status 701' "$UNIFIED_LOG")"
  BT_CLEAR_DUP_FAIL_COUNT="$(count_grep_fixed 'clearDuplicateFilterCache failed with result 1' "$UNIFIED_LOG")"

  # 5. baldur-osk spin reports & LaunchAgent ProcessType
  OSK_SPIN_COUNT="$(count_glob_files "$DIAG_DIR" 'baldur-osk_*.spin')"
  local osk_plist_path="$OSK_PLIST"
  if [ "$OSK_PLIST_EXPLICIT" -eq 0 ] && [ ! -f "$osk_plist_path" ] && [ -f "/Library/LaunchAgents/org.baldur.osk.plist" ]; then
    osk_plist_path="/Library/LaunchAgents/org.baldur.osk.plist"
  fi
  if [ -f "$osk_plist_path" ]; then
    if grep -q '<key>ProcessType</key>[[:space:]]*<string>Interactive</string>' "$osk_plist_path" 2>/dev/null; then
      OSK_PROCESSTYPE="Interactive"
    elif grep -q '<key>ProcessType</key>' "$osk_plist_path" 2>/dev/null; then
      OSK_PROCESSTYPE="other"
    else
      OSK_PROCESSTYPE="unset"
    fi
  else
    OSK_PROCESSTYPE="missing"
  fi

  # 6. baldur-pen-bridge TCC state
  local pen_log="$VAR_LOG_DIR/baldur-pen-bridge.log"
  PEN_LOG_MISSING_TCC="$(count_grep_fixed 'Missing kTCCServicePostEvent permission' "$pen_log")"
  if [ -f "$TCC_DB" ] && command -v "$SQLITE3_BIN" >/dev/null 2>&1; then
    local val
    val="$("$SQLITE3_BIN" "$TCC_DB" "SELECT auth_value FROM access WHERE service='kTCCServicePostEvent' AND client='/opt/baldur/libexec/baldur-pen-bridge' LIMIT 1;" 2>/dev/null || true)"
    PEN_TCC_POST_EVENT="${val:-absent}"
    val="$("$SQLITE3_BIN" "$TCC_DB" "SELECT auth_value FROM access WHERE service='kTCCServiceListenEvent' AND client='/opt/baldur/libexec/baldur-pen-bridge' LIMIT 1;" 2>/dev/null || true)"
    PEN_TCC_LISTEN_EVENT="${val:-absent}"
    val="$("$SQLITE3_BIN" "$TCC_DB" "SELECT auth_value FROM access WHERE service='kTCCServiceAccessibility' AND client='/opt/baldur/libexec/baldur-pen-bridge' LIMIT 1;" 2>/dev/null || true)"
    PEN_TCC_ACCESSIBILITY="${val:-absent}"
  fi
}

emit_audit_report() {
  local mobileact_status="OK"
  if [ "$MOBILEACT_CRASHES" -gt 0 ]; then
    mobileact_status="WARN"
  fi
  local shutdown_status="OK"
  if [ "$SHUTDOWN_STALL_FILES" -gt 0 ]; then
    shutdown_status="WARN"
  fi
  local fsck_status="OK"
  if [ "$FSCK_REAL_ERROR_COUNT" -gt 0 ]; then
    fsck_status="CRIT"
  elif [ "$FSCK_BENIGN_LIVE_COUNT" -gt 0 ]; then
    fsck_status="INFO_BENIGN"
  fi
  local powerd_status="OK"
  if [ "$POWERD_INVALID_NCR" -gt 0 ]; then
    powerd_status="WARN"
  fi
  local bt_status="OK"
  if [ "$BT_VSC_701_COUNT" -gt 0 ] || [ "$BT_CLEAR_DUP_FAIL_COUNT" -gt 0 ]; then
    bt_status="WARN"
  fi
  local osk_status="OK"
  if [ "$OSK_PROCESSTYPE" != "Interactive" ] && [ "$OSK_PROCESSTYPE" != "missing" ]; then
    osk_status="WARN"
  fi
  local pen_status="OK"
  if [ "$PEN_LOG_MISSING_TCC" -gt 0 ] || [ "$PEN_TCC_POST_EVENT" = "absent" ] || [ "$PEN_TCC_POST_EVENT" = "0" ]; then
    pen_status="WARN"
  fi

  if [ "$OUTPUT_JSON" -eq 1 ]; then
    local safe_culprits
    safe_culprits="$(printf '%s' "$SHUTDOWN_CULPRITS" | redact_stream | sed 's/\\/\\\\/g; s/"/\\"/g')"
    cat <<EOF | redact_stream
{
  "mode": "audit",
  "read_only": true,
  "mobileactivationd": {
    "status": "$mobileact_status",
    "crash_reports": $MOBILEACT_CRASHES,
    "coresymbolicationd_diags": $CORESYM_DIAGS,
    "coresymbolicationd_max_cpu_s": $CORESYM_MAX_CPU_S,
    "coresymbolicationd_max_writes_mb": $CORESYM_MAX_WRITES_MB
  },
  "shutdown_stalls": {
    "status": "$shutdown_status",
    "stall_reports": $SHUTDOWN_STALL_FILES,
    "top_culprits": "$safe_culprits"
  },
  "fsck_apfs": {
    "status": "$fsck_status",
    "clean_result_0": $FSCK_CLEAN_COUNT,
    "benign_live_mount_result_65": $FSCK_BENIGN_LIVE_COUNT,
    "real_errors": $FSCK_REAL_ERROR_COUNT
  },
  "powerd": {
    "status": "$powerd_status",
    "invalid_not_charging_reason": $POWERD_INVALID_NCR
  },
  "bluetoothd": {
    "status": "$bt_status",
    "vsc_status_701": $BT_VSC_701_COUNT,
    "clear_dup_filter_failed": $BT_CLEAR_DUP_FAIL_COUNT
  },
  "baldur_osk": {
    "status": "$osk_status",
    "process_type": "$OSK_PROCESSTYPE",
    "spin_reports": $OSK_SPIN_COUNT
  },
  "baldur_pen_bridge": {
    "status": "$pen_status",
    "log_missing_post_event": $PEN_LOG_MISSING_TCC,
    "tcc_post_event": "$PEN_TCC_POST_EVENT",
    "tcc_listen_event": "$PEN_TCC_LISTEN_EVENT",
    "tcc_accessibility": "$PEN_TCC_ACCESSIBILITY"
  }
}
EOF
    return 0
  fi

  {
    echo "=== Baldur Stability Guard Audit (READ-ONLY) ==="
    echo "[1/7] mobileactivationd / coresymbolicationd : $mobileact_status"
    echo "      crashes=$MOBILEACT_CRASHES coresym_diags=$CORESYM_DIAGS max_cpu_s=$CORESYM_MAX_CPU_S max_writes_mb=$CORESYM_MAX_WRITES_MB"
    if [ "$MOBILEACT_CRASHES" -gt 0 ]; then
      echo "      recommendation: launchctl disable system/com.apple.mobileactivationd (or --apply-mitigations)"
    fi
    echo "[2/7] shutdown_stall reports                 : $shutdown_status"
    echo "      stall_reports=$SHUTDOWN_STALL_FILES top_culprits=$SHUTDOWN_CULPRITS"
    echo "[3/7] fsck_apfs_error.log classification     : $fsck_status"
    echo "      clean(result=0)=$FSCK_CLEAN_COUNT benign_live_mount(result=65)=$FSCK_BENIGN_LIVE_COUNT real_errors=$FSCK_REAL_ERROR_COUNT"
    echo "[4/7] powerd Invalid notChargingReason       : $powerd_status"
    echo "      occurrences=$POWERD_INVALID_NCR (kernel opt-out: baldur-power-not-charging-reason=0)"
    echo "[5/7] bluetoothd VSC 0xfce9 / status 701     : $bt_status"
    echo "      vsc_701=$BT_VSC_701_COUNT clearDuplicateFilterCache_fail=$BT_CLEAR_DUP_FAIL_COUNT (opt-out: baldur-bt-vsc-fce9=0)"
    echo "[6/7] baldur-osk ProcessType & spins         : $osk_status"
    echo "      ProcessType=$OSK_PROCESSTYPE spin_reports=$OSK_SPIN_COUNT"
    echo "[7/7] baldur-pen-bridge TCC permissions      : $pen_status"
    echo "      log_missing_post_event=$PEN_LOG_MISSING_TCC PostEvent=$PEN_TCC_POST_EVENT ListenEvent=$PEN_TCC_LISTEN_EVENT Accessibility=$PEN_TCC_ACCESSIBILITY"
  } | redact_stream
}

apply_mitigations() {
  collect_metrics
  local state_file="$STATE_DIR/applied.state"
  local actions=0

  echo "=== Baldur Stability Guard: Apply Mitigations (dry_run=$DRY_RUN) ==="
  if [ "$DRY_RUN" -eq 0 ]; then
    mkdir -p "$STATE_DIR"
    : > "$state_file.tmp"
  fi

  # Mitigation 1: Persistently disable crash-looping com.apple.mobileactivationd (matches xnu-kit/image/disabled-jobs).
  if [ "$MOBILEACT_CRASHES" -gt 0 ] || [ "$CORESYM_DIAGS" -gt 0 ]; then
    actions=$((actions + 1))
    if [ "$DRY_RUN" -eq 1 ]; then
      echo "[dry-run] would run: $LAUNCHCTL_BIN disable system/com.apple.mobileactivationd"
    else
      if command -v "$LAUNCHCTL_BIN" >/dev/null 2>&1; then
        "$LAUNCHCTL_BIN" disable system/com.apple.mobileactivationd
        echo "disabled_launchd=system/com.apple.mobileactivationd" >> "$state_file.tmp"
        echo "[applied] disabled system/com.apple.mobileactivationd"
      else
        echo "[skip] launchctl unavailable ($LAUNCHCTL_BIN)"
      fi
    fi
  fi

  # Mitigation 2: Repair missing baldur-pen-bridge TCC entries using the full 8-column schema (csreq=NULL).
  if [ -x "$PEN_BRIDGE_BIN" ] && [ -f "$TCC_DB" ] && command -v "$SQLITE3_BIN" >/dev/null 2>&1; then
    local svc cur
    for svc in kTCCServicePostEvent kTCCServiceListenEvent kTCCServiceAccessibility; do
      cur="$("$SQLITE3_BIN" "$TCC_DB" "SELECT auth_value FROM access WHERE service='$svc' AND client='/opt/baldur/libexec/baldur-pen-bridge' AND client_type=1 LIMIT 1;" 2>/dev/null || true)"
      if [ "$cur" != "2" ]; then
        actions=$((actions + 1))
        if [ "$DRY_RUN" -eq 1 ]; then
          echo "[dry-run] would grant TCC $svc to /opt/baldur/libexec/baldur-pen-bridge in $TCC_DB"
        else
          "$SQLITE3_BIN" "$TCC_DB" \
            "INSERT OR REPLACE INTO access (service, client, client_type, auth_value, auth_reason, auth_version, csreq, flags) VALUES ('$svc', '/opt/baldur/libexec/baldur-pen-bridge', 1, 2, 4, 1, NULL, 0);"
          echo "tcc_added=$svc:${cur:-absent}" >> "$state_file.tmp"
          echo "[applied] granted TCC $svc to /opt/baldur/libexec/baldur-pen-bridge (prev=${cur:-absent})"
        fi
      fi
    done
  fi

  if [ "$DRY_RUN" -eq 0 ]; then
    if [ -s "$state_file.tmp" ]; then
      mv -f "$state_file.tmp" "$state_file"
      echo "State recorded for --revert at $state_file"
    else
      rm -f "$state_file.tmp"
      echo "No reversible mitigations were needed."
    fi
  elif [ "$actions" -eq 0 ]; then
    echo "[dry-run] no mitigations needed."
  fi
}

revert_mitigations() {
  local state_file="$STATE_DIR/applied.state"
  echo "=== Baldur Stability Guard: Revert Mitigations (dry_run=$DRY_RUN) ==="
  if [ ! -f "$state_file" ]; then
    echo "Nothing to revert (no state file at $state_file)."
    return 0
  fi

  local line key val svc prev
  while IFS= read -r line; do
    [ -n "$line" ] || continue
    key="${line%%=*}"
    val="${line#*=}"
    case "$key" in
      disabled_launchd)
        if [ "$DRY_RUN" -eq 1 ]; then
          echo "[dry-run] would run: $LAUNCHCTL_BIN enable $val"
        elif command -v "$LAUNCHCTL_BIN" >/dev/null 2>&1; then
          "$LAUNCHCTL_BIN" enable "$val"
          echo "[reverted] re-enabled $val"
        fi
        ;;
      tcc_added)
        svc="${val%%:*}"
        prev="${val#*:}"
        if [ "$DRY_RUN" -eq 1 ]; then
          echo "[dry-run] would restore TCC $svc (prev=$prev) in $TCC_DB"
        elif [ -f "$TCC_DB" ] && command -v "$SQLITE3_BIN" >/dev/null 2>&1; then
          if [ "$prev" = "absent" ]; then
            "$SQLITE3_BIN" "$TCC_DB" \
              "DELETE FROM access WHERE service='$svc' AND client='/opt/baldur/libexec/baldur-pen-bridge' AND client_type=1;"
          else
            "$SQLITE3_BIN" "$TCC_DB" \
              "UPDATE access SET auth_value=$prev WHERE service='$svc' AND client='/opt/baldur/libexec/baldur-pen-bridge' AND client_type=1;"
          fi
          echo "[reverted] restored TCC $svc to $prev"
        fi
        ;;
    esac
  done < "$state_file"

  if [ "$DRY_RUN" -eq 0 ]; then
    rm -f "$state_file"
    echo "Revert complete."
  fi
}

case "$MODE" in
  audit)
    collect_metrics
    emit_audit_report
    ;;
  apply)
    apply_mitigations
    ;;
  revert)
    revert_mitigations
    ;;
esac
