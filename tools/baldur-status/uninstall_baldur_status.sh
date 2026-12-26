#!/usr/bin/env bash
set -euo pipefail

if [ "$(id -u)" -ne 0 ]; then
  echo "请使用 sudo 运行本脚本，例如：sudo $0" >&2
  exit 1
fi

CONSOLE_USER="${SUDO_USER:-$(stat -f '%Su' /dev/console)}"
if [ -z "$CONSOLE_USER" ] || [ "$CONSOLE_USER" = "root" ]; then
  echo "无法识别当前桌面登录用户，请在普通用户会话下通过 sudo 运行。" >&2
  exit 1
fi
CONSOLE_UID="$(id -u "$CONSOLE_USER")"
CONSOLE_HOME="$(dscl . -read "/Users/$CONSOLE_USER" NFSHomeDirectory | awk '{print $2}')"

echo "==> 停止并卸载 BaldurStatus (SwiftBar 插件与免密控制组件)"
pkill -x SwiftBar 2>/dev/null || true
launchctl bootout "gui/${CONSOLE_UID}/local.baldur.swiftbar" 2>/dev/null || true

rm -f "${CONSOLE_HOME}/Library/LaunchAgents/local.baldur.swiftbar.plist"
rm -f "${CONSOLE_HOME}/SwiftBarPlugins/baldur-status.5s.sh"
rm -f /etc/sudoers.d/baldur-status
rm -f /usr/local/sbin/baldur-status-ctl
rm -f /usr/local/bin/baldur-hz-click.sh
rm -f /tmp/baldur_status_hz.cache /tmp/baldur_status_net.state

if [ ! -f /usr/local/sbin/baldur-power-auto.sh ] && head -n 1 /usr/local/bin/baldur-set-hz 2>/dev/null | grep -q "osascript"; then
  rm -f /usr/local/bin/baldur-set-hz
  echo "    已一并清理 JXA 版 /usr/local/bin/baldur-set-hz"
else
  echo "    检测到已安装电源策略或自定义 baldur-set-hz，已保留 /usr/local/bin/baldur-set-hz"
fi

echo "卸载完成（/Applications/SwiftBar.app 本体未删除，如不需要可手动移至废纸篓）。"
