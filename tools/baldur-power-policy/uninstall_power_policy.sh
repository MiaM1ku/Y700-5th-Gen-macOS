#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Uninstaller for baldur 3-mode power & refresh-rate linkage policy.
# Upstream contribution: https://github.com/fxxx23333/y700-gen5-macos-bugfixes
set -euo pipefail

if [ "$(id -u)" -ne 0 ]; then
  echo "请使用 sudo 运行本脚本，例如：sudo $0" >&2
  exit 1
fi

CONSOLE_USER="${SUDO_USER:-$(stat -f '%Su' /dev/console)}"
CONSOLE_UID="$(id -u "$CONSOLE_USER" 2>/dev/null || echo 501)"
CONSOLE_HOME="$(dscl . -read "/Users/$CONSOLE_USER" NFSHomeDirectory 2>/dev/null | awk '{print $2}')"

echo "==> 停止并移除电源与刷新率联动服务..."
launchctl bootout system/local.baldur.power-auto 2>/dev/null || true
launchctl bootout "gui/${CONSOLE_UID}/local.baldur.hz-auto" 2>/dev/null || true

rm -f /Library/LaunchDaemons/local.baldur.power-auto.plist \
      /usr/local/sbin/baldur-power-auto.sh \
      /usr/local/bin/baldur-hz-auto.sh \
      /etc/baldur_power_policy.conf \
      /tmp/baldur_power_manual

if [ -n "$CONSOLE_HOME" ]; then
  rm -f "$CONSOLE_HOME/Library/LaunchAgents/local.baldur.hz-auto.plist"
fi

echo "==> 恢复默认 CPU 温控、解除频点限制并切回 165 Hz..."
sysctl -w kern.baldur_cpu.thermal_profile=0 kern.baldur_cpu.cap0_khz=0 kern.baldur_cpu.cap1_khz=0 >/dev/null 2>&1 || true
if [ -x /usr/local/bin/baldur-set-hz ]; then
  sudo -u "$CONSOLE_USER" /usr/local/bin/baldur-set-hz 165 >/dev/null 2>&1 || true
fi

echo "==> 恢复系统默认 pmset 与 Spotlight 索引（可选）"
pmset -a lowpowermode 0 powernap 1 tcpkeepalive 1 ttyskeepawake 1
mdutil -a -i on >/dev/null 2>&1 || true

echo "已卸载电源联动策略并恢复默认设置（注：baldur-wifi-fix 仍保留，如需卸载请运行 Wi-Fi 目录下的卸载命令）。"
