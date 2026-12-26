#!/usr/bin/env bash
set -euo pipefail

if [ "$(id -u)" -ne 0 ]; then
  echo "请使用 sudo 运行本脚本，例如：sudo $0" >&2
  exit 1
fi

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
FORCE_JXA=0
if [ "${1:-}" = "--force-jxa" ]; then
  FORCE_JXA=1
fi

CONSOLE_USER="${SUDO_USER:-$(stat -f '%Su' /dev/console)}"
if [ -z "$CONSOLE_USER" ] || [ "$CONSOLE_USER" = "root" ]; then
  echo "无法识别当前桌面登录用户，请在普通用户会话下通过 sudo 运行。" >&2
  exit 1
fi
CONSOLE_UID="$(id -u "$CONSOLE_USER")"
CONSOLE_HOME="$(dscl . -read "/Users/$CONSOLE_USER" NFSHomeDirectory | awk '{print $2}')"

echo "==> 目标用户: $CONSOLE_USER (uid=$CONSOLE_UID, home=$CONSOLE_HOME)"

echo "==> [1/5] 安装受限免密控制脚本与刷新率切换工具"
mkdir -p /usr/local/sbin /usr/local/bin /etc/sudoers.d
install -o root -g wheel -m 755 "$SCRIPT_DIR/baldur-status-ctl" /usr/local/sbin/baldur-status-ctl
install -o root -g wheel -m 755 "$SCRIPT_DIR/baldur-hz-click.sh" /usr/local/bin/baldur-hz-click.sh

if [ ! -x /usr/local/bin/baldur-set-hz ] || [ "$FORCE_JXA" = "1" ]; then
  install -o root -g wheel -m 755 "$SCRIPT_DIR/baldur-set-hz" /usr/local/bin/baldur-set-hz
  echo "    已安装免编译 JXA 版 /usr/local/bin/baldur-set-hz"
else
  echo "    检测到已存在 /usr/local/bin/baldur-set-hz，保留原版（如需替换为 JXA 版请加 --force-jxa）"
fi

echo "==> [2/5] 配置最小权限 sudoers.d 白名单 (/etc/sudoers.d/baldur-status)"
TMP_SUDOERS="$(mktemp /tmp/baldur-status-sudoers.XXXXXX)"
trap 'rm -f "$TMP_SUDOERS"' EXIT
cat > "$TMP_SUDOERS" <<EOF
# Allow ${CONSOLE_USER} passwordless execution of the restricted BaldurStatus control helper only
${CONSOLE_USER} ALL=(root) NOPASSWD: /usr/local/sbin/baldur-status-ctl
EOF
chmod 440 "$TMP_SUDOERS"
visudo -cf "$TMP_SUDOERS" >/dev/null
install -o root -g wheel -m 440 "$TMP_SUDOERS" /etc/sudoers.d/baldur-status

echo "==> [3/5] 部署 SwiftBar 插件 (${CONSOLE_HOME}/SwiftBarPlugins/baldur-status.5s.sh)"
PLUGIN_DIR="${CONSOLE_HOME}/SwiftBarPlugins"
mkdir -p "$PLUGIN_DIR"
install -o "$CONSOLE_USER" -g staff -m 755 "$SCRIPT_DIR/baldur-status.5s.sh" "$PLUGIN_DIR/baldur-status.5s.sh"
chown "$CONSOLE_USER:staff" "$PLUGIN_DIR"

echo "==> [4/5] 写入 SwiftBar 偏好设置与免弹窗开机自启 LaunchAgent"
sudo -u "$CONSOLE_USER" defaults write com.ameba.SwiftBar PluginDirectory -string "$PLUGIN_DIR"
sudo -u "$CONSOLE_USER" defaults write com.ameba.SwiftBar HideSwiftBarIcon -bool true
sudo -u "$CONSOLE_USER" defaults write com.ameba.SwiftBar MakePluginExecutable -bool true
sudo -u "$CONSOLE_USER" defaults write com.ameba.SwiftBar SUAutomaticallyUpdate -bool false

AGENT_DIR="${CONSOLE_HOME}/Library/LaunchAgents"
AGENT_PLIST="${AGENT_DIR}/local.baldur.swiftbar.plist"
mkdir -p "$AGENT_DIR"
cat > "$AGENT_PLIST" << 'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key>
  <string>local.baldur.swiftbar</string>
  <key>ProgramArguments</key>
  <array>
    <string>/usr/bin/open</string>
    <string>-a</string>
    <string>/Applications/SwiftBar.app</string>
  </array>
  <key>RunAtLoad</key>
  <true/>
</dict>
</plist>
PLIST
chown "$CONSOLE_USER:staff" "$AGENT_DIR" "$AGENT_PLIST"
chmod 644 "$AGENT_PLIST"

echo "==> [5/5] 重载并启动 SwiftBar"
rm -f /tmp/baldur_status_hz.cache /tmp/baldur_status_net.state
if [ -d /Applications/SwiftBar.app ]; then
  pkill -x SwiftBar 2>/dev/null || true
  sleep 1
  launchctl bootout "gui/${CONSOLE_UID}/local.baldur.swiftbar" 2>/dev/null || true
  launchctl bootstrap "gui/${CONSOLE_UID}" "$AGENT_PLIST" 2>/dev/null || true
  sudo -u "$CONSOLE_USER" open -a /Applications/SwiftBar.app
  echo "安装完成！请在顶部菜单栏右上角查看实时功耗与温度（⚡/🔌 xx.xW · xx°C · xx%）。"
else
  echo "脚本与配置已部署完成，但未检测到 /Applications/SwiftBar.app。"
  echo "请从 https://github.com/swiftbar/SwiftBar/releases 下载并拖入 /Applications 后打开即可生效。"
fi
