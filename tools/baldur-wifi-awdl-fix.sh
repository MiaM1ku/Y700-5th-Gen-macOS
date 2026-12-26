#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Workaround for Y700 5th Gen (TB-323FU / baldur) macOS: prevents awdl0 100% duty-cycle starvation with wifi_ps=1 (or --ps0).
# Upstream contribution: https://github.com/fxxx23333/y700-gen5-macos-bugfixes
set -euo pipefail

LABEL="local.baldur.wifi-fix"
DAEMON_SCRIPT="/usr/local/sbin/baldur-wifi-fix.sh"
PLIST_PATH="/Library/LaunchDaemons/${LABEL}.plist"
# 默认启用 machdep.sm8750_wifi_ps=1（实测配合 awdl0 down 仍可达 9.00-9.38 MB/s 且待机省电约 1.71 W）
# 如需强制关闭 Wi-Fi 省电，可传参：sudo ./fix_wifi_awdl.sh install --ps0
WIFI_PS_TARGET="1"
if [ "${2:-}" = "--ps0" ]; then
  WIFI_PS_TARGET="0"
fi

require_root() {
  if [ "$(id -u)" -ne 0 ]; then
    echo "请使用 sudo 运行本脚本，例如：sudo $0 ${1:-install}" >&2
    exit 1
  fi
}

cmd_install() {
  require_root install
  echo "==> [1/4] 写入守护脚本: $DAEMON_SCRIPT (wifi_ps=${WIFI_PS_TARGET} + awdl0 down)"
  mkdir -p /usr/local/sbin
  cat > "$DAEMON_SCRIPT" <<EOS
#!/bin/sh
# Keep Wi-Fi fast & power-efficient on Lenovo Legion Y700 Gen 5 (TB323FU / baldur) macOS:
# 1. Keep machdep.sm8750_wifi_ps=${WIFI_PS_TARGET} (ps=1 saves ~1.7W idle while keeping 9+ MB/s with awdl0 down)
# 2. Keep awdl0 down unless /tmp/allow_awdl exists (prevents 100% DutyCycle AWDL from starving en0)
while true; do
  if [ "\$(sysctl -n machdep.sm8750_wifi_ps 2>/dev/null)" != "${WIFI_PS_TARGET}" ]; then
    sysctl -w machdep.sm8750_wifi_ps=${WIFI_PS_TARGET} >/dev/null 2>&1 || true
  fi
  if [ ! -f /tmp/allow_awdl ]; then
    if ifconfig awdl0 2>/dev/null | head -n 1 | grep -q "<UP,"; then
      ifconfig awdl0 down >/dev/null 2>&1 || true
    fi
  fi
  sleep 5
done
EOS
  chmod 755 "$DAEMON_SCRIPT"
  chown root:wheel "$DAEMON_SCRIPT"

  echo "==> [2/4] 写入 LaunchDaemon: $PLIST_PATH"
  cat > "$PLIST_PATH" <<EOP
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key>
  <string>${LABEL}</string>
  <key>ProgramArguments</key>
  <array>
    <string>${DAEMON_SCRIPT}</string>
  </array>
  <key>RunAtLoad</key>
  <true/>
  <key>KeepAlive</key>
  <true/>
</dict>
</plist>
EOP
  chmod 644 "$PLIST_PATH"
  chown root:wheel "$PLIST_PATH"

  echo "==> [3/4] 立即应用修复并启动守护服务"
  rm -f /tmp/allow_awdl
  sysctl -w "machdep.sm8750_wifi_ps=${WIFI_PS_TARGET}" >/dev/null 2>&1 || true
  ifconfig awdl0 down >/dev/null 2>&1 || true

  launchctl bootout "system/${LABEL}" 2>/dev/null || true
  launchctl bootstrap system "$PLIST_PATH"
  sleep 1

  echo "==> [4/4] 校验运行状态"
  cmd_status
  echo "安装完成！修复已立即生效，重启后也会自动保持。"
}

cmd_status() {
  echo "--- LaunchDaemon 状态 ---"
  if launchctl print "system/${LABEL}" 2>/dev/null | grep -E "state =|pid =" | head -n 4; then
    :
  else
    echo "服务 ${LABEL} 未运行"
  fi
  echo "--- Wi-Fi 省电开关 ---"
  sysctl machdep.sm8750_wifi_ps 2>/dev/null || echo "machdep.sm8750_wifi_ps 不可用"
  echo "--- awdl0 接口状态 ---"
  ifconfig awdl0 2>/dev/null | head -n 1 || echo "未找到 awdl0"
  if [ -f /tmp/allow_awdl ]; then
    echo "提示：检测到 /tmp/allow_awdl，当前处于临时放行隔空投送模式"
  fi
}

cmd_uninstall() {
  require_root uninstall
  echo "==> 停止并移除 ${LABEL}..."
  launchctl bootout "system/${LABEL}" 2>/dev/null || true
  rm -f "$PLIST_PATH" "$DAEMON_SCRIPT" /tmp/allow_awdl
  echo "==> 恢复默认 awdl0=up 与 machdep.sm8750_wifi_ps=1..."
  ifconfig awdl0 up >/dev/null 2>&1 || true
  sysctl -w machdep.sm8750_wifi_ps=1 >/dev/null 2>&1 || true
  cmd_status
  echo "已彻底卸载并恢复系统默认状态。"
}

ACTION="${1:-install}"
case "$ACTION" in
  install)   cmd_install ;;
  status)    cmd_status ;;
  uninstall) cmd_uninstall ;;
  *)
    echo "用法: sudo $0 [install [--ps0]|status|uninstall]" >&2
    exit 1
    ;;
esac
