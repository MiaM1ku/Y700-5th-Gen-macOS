#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Grant TCC Accessibility and LaunchDaemon privileges without triggering GUI admin-prompt hard reboot.
# Upstream contribution: https://github.com/fxxx23333/y700-gen5-macos-bugfixes
set -euo pipefail

TCC_DB="/Library/Application Support/com.apple.TCC/TCC.db"
HELPER_PLIST="/Library/LaunchDaemons/com.lingsmbp.StatusTrio.PowerHelper.plist"

require_root() {
  if [ "$(id -u)" -ne 0 ]; then
    echo "请使用 sudo 运行本脚本，例如：sudo $0 ${1:-fix-status-trio}" >&2
    exit 1
  fi
}

backup_tcc() {
  local bak="/tmp/TCC.db.bak.$(date +%Y%m%d_%H%M%S)"
  cp -p "$TCC_DB" "$bak"
  echo "==> 已备份 TCC 数据库至: $bak"
}

grant_accessibility() {
  local client="$1"
  if [[ "$client" == *$'\n'* || "$client" == *$'\r'* ]]; then
    echo "错误：client 参数不能包含换行符。" >&2
    exit 1
  fi
  local sql_client="${client//\'/\'\'}"
  local client_type="0"
  if [[ "$client" == /* ]]; then
    client_type="1"
  fi
  backup_tcc
  local exists
  exists=$(sqlite3 "$TCC_DB" "SELECT COUNT(*) FROM access WHERE service='kTCCServiceAccessibility' AND client='${sql_client}';")
  if [ "$exists" -gt 0 ]; then
    sqlite3 "$TCC_DB" "UPDATE access SET auth_value=2, auth_reason=4, csreq=NULL, last_modified=CAST(strftime('%s','now') AS INTEGER) WHERE service='kTCCServiceAccessibility' AND client='${sql_client}';"
  else
    sqlite3 "$TCC_DB" "INSERT INTO access(service,client,client_type,auth_value,auth_reason,auth_version,csreq,policy_id,indirect_object_identifier_type,indirect_object_identifier,indirect_object_code_identity,flags,last_modified) VALUES('kTCCServiceAccessibility','${sql_client}',${client_type},2,4,1,NULL,NULL,NULL,'UNUSED',NULL,0,CAST(strftime('%s','now') AS INTEGER));"
  fi
  echo "==> 已无弹窗授予辅助功能权限 (kTCCServiceAccessibility):"
  sqlite3 "$TCC_DB" "SELECT service,client,client_type,auth_value,auth_reason,datetime(last_modified,'unixepoch','localtime') FROM access WHERE service='kTCCServiceAccessibility' AND client='${sql_client}';"
}

register_status_trio_power_helper() {
  local helper_bin="/Applications/Status Trio.app/Contents/Helpers/StatusTrioPowerHelper"
  if [ ! -x "$helper_bin" ]; then
    echo "错误：未找到 $helper_bin，请先安装 Status Trio.app。" >&2
    exit 1
  fi
  cat > "$HELPER_PLIST" << 'PEOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key>
  <string>com.lingsmbp.StatusTrio.PowerHelper</string>
  <key>ProgramArguments</key>
  <array>
    <string>/Applications/Status Trio.app/Contents/Helpers/StatusTrioPowerHelper</string>
  </array>
  <key>MachServices</key>
  <dict>
    <key>com.lingsmbp.StatusTrio.PowerHelper</key>
    <true/>
  </dict>
  <key>ThrottleInterval</key>
  <integer>1</integer>
</dict>
</plist>
PEOF
  chown root:wheel "$HELPER_PLIST"
  chmod 644 "$HELPER_PLIST"
  launchctl bootout system/com.lingsmbp.StatusTrio.PowerHelper 2>/dev/null || true
  launchctl bootstrap system "$HELPER_PLIST"
  echo "==> 已注册按需唤醒守护进程: $HELPER_PLIST"
}

cmd_fix_status_trio() {
  require_root fix-status-trio
  grant_accessibility "com.lingsmbp.StatusTrio"
  register_status_trio_power_helper
  local console_user="${SUDO_USER:-$(stat -f '%Su' /dev/console)}"
  pkill -x StatusTrio 2>/dev/null || true
  sleep 1
  if [ -n "$console_user" ] && [ "$console_user" != "root" ]; then
    sudo -u "$console_user" open -a "/Applications/Status Trio.app"
  fi
  echo "完成！Status Trio 辅助功能与 PowerHelper 已生效，无需触发系统密码弹窗。"
}

case "${1:-fix-status-trio}" in
  grant-ax)
    require_root grant-ax
    if [ -z "${2:-}" ]; then
      echo "用法: sudo $0 grant-ax <BundleID或绝对路径>" >&2
      exit 1
    fi
    grant_accessibility "$2"
    ;;
  fix-status-trio)
    cmd_fix_status_trio
    ;;
  *)
    echo "用法:" >&2
    echo "  sudo $0 fix-status-trio" >&2
    echo "  sudo $0 grant-ax <BundleID或绝对路径>" >&2
    exit 1
    ;;
esac
