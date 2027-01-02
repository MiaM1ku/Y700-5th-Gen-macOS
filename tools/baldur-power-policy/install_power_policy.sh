#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# 3-mode system power/refresh-rate policy installer (with 3-tier AC thermal-adaptive turbo
# and native zero-fork LaunchDaemon/LaunchAgent).
# Upstream contribution: https://github.com/fxxx23333/y700-gen5-macos-bugfixes
set -euo pipefail

if [ "$(id -u)" -ne 0 ]; then
  echo "请使用 sudo 运行本脚本，例如：sudo $0" >&2
  exit 1
fi

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
CONSOLE_USER="${SUDO_USER:-$(stat -f '%Su' /dev/console)}"
if [ -z "$CONSOLE_USER" ] || [ "$CONSOLE_USER" = "root" ]; then
  echo "无法识别当前桌面登录用户，请在普通用户会话下通过 sudo 运行。" >&2
  exit 1
fi
CONSOLE_UID="$(id -u "$CONSOLE_USER")"
CONSOLE_HOME="$(dscl . -read "/Users/$CONSOLE_USER" NFSHomeDirectory | awk '{print $2}')"

echo "==> [1/5] 编译并安装原生零 fork 工具: baldur-set-hz & baldur-power-daemon"
mkdir -p /usr/local/bin /usr/local/sbin
clang -O2 -Wall -Wextra -fobjc-arc -framework CoreGraphics -framework CoreFoundation -framework Foundation -framework IOKit \
  "$SCRIPT_DIR/src/baldur_set_hz.m" -o /usr/local/bin/baldur-set-hz
chmod 755 /usr/local/bin/baldur-set-hz

clang -O2 -Wall -Wextra -fobjc-arc -framework CoreAudio -framework Foundation -framework IOKit \
  "$SCRIPT_DIR/src/baldur_power_daemon.m" -o /usr/local/sbin/baldur-power-daemon
chmod 755 /usr/local/sbin/baldur-power-daemon

echo "==> [2/5] 写入系统级配置文件: /etc/baldur_power_policy.conf"
cat > /etc/baldur_power_policy.conf << 'CEOF'
# Y700 Gen 5 macOS Dynamic Power & Refresh Rate Linkage Policy
# AC Thermal-Adaptive (EXT=Yes, LPM=0, 165 Hz, uncapped):
#   skin <  45 C (enter < 43 C) : AC_PERF  -> thermal_profile=1 (Performance: 95 C / 52 C)
#   skin 45..50 C               : AC_BAL   -> thermal_profile=0 (Balanced: 90 C / 48 C)
#   skin >= 50 C (exit  < 47 C) : AC_QUIET -> thermal_profile=2 (Quiet: 80 C / 43 C)
# Battery Quiet (EXT=No, LPM=0) : thermal_profile=2 (Quiet), 120 Hz, uncapped
# Manual Low Power Mode (LPM=1) : thermal_profile=2 (Quiet), 120 Hz (locked), Extreme cap (1.11 / 1.38 GHz)
AC_HZ=165
BAT_QUIET_HZ=120
LPM_HZ=120
LPM_CAP0_KHZ=1113600
LPM_CAP1_KHZ=1382400
AC_THERMAL_ADAPTIVE=1
AC_SKIN_PERF_EXIT_MC=45000
AC_SKIN_PERF_ENTER_MC=43000
AC_SKIN_QUIET_ENTER_MC=50000
AC_SKIN_QUIET_EXIT_MC=47000
POLL_INTERVAL=2
BAT_POLL_INTERVAL=5
WIFI_FIX_INTERVAL=15
ASLEEP_POLL_SEC=10
# Optional ProMotion-style HID-idle refresh-rate drop (0 = off by default; 1 = drop to IDLE_HZ after IDLE_HZ_TIMEOUT_SEC)
IDLE_HZ_ENABLE=0
IDLE_HZ=60
IDLE_HZ_TIMEOUT_SEC=5
IDLE_HZ_ON_AC=0
IDLE_WAKE_POLL_MS=250
# Optional BaldurPower battery protection (0 = off by default):
#   CHARGE_LIMIT_PCT=80              -> cap charging at 80% (valid 55..100, 0 = disabled)
#   AC_HOT_INPUT_SUSPEND_MC=48000    -> pause battery charging while AC skin >= 48 C, resume <= 44 C
CHARGE_LIMIT_PCT=0
AC_HOT_INPUT_SUSPEND_MC=0
AC_HOT_INPUT_RESUME_MC=44000
CEOF
chmod 644 /etc/baldur_power_policy.conf

echo "==> [3/5] 写入系统电源设置 (pmset) 并关闭高耗电后台索引"
mdutil -a -i off >/dev/null 2>&1 || true
tmutil disable >/dev/null 2>&1 || true
# 连接电源：10 分钟无操作进入深睡，保留 Wi-Fi tcpkeepalive 确保推送正常
pmset -c lowpowermode 0 displaysleep 10 sleep 10 powernap 0 tcpkeepalive 1 proximitywake 0 ttyskeepawake 0
# 脱离电源：10 分钟无操作进入深睡，关闭 tcpkeepalive 并由驱动断开 Wi-Fi 供电轨
pmset -b lowpowermode 0 displaysleep 3 sleep 10 powernap 0 tcpkeepalive 0 proximitywake 0 ttyskeepawake 0 lessbright 1

echo "==> [4/5] 安装原生零 fork 系统电源与 Wi-Fi 守护进程: local.baldur.power-auto"
# 停用旧版 shell 轮询守护（已由 baldur-power-daemon 原生零 fork 接管 wifi_ps + awdl0 down）
launchctl bootout system/local.baldur.wifi-fix 2>/dev/null || true
rm -f /Library/LaunchDaemons/local.baldur.wifi-fix.plist \
      /usr/local/sbin/baldur-wifi-fix.sh \
      /usr/local/sbin/baldur-power-auto.sh

cat > /Library/LaunchDaemons/local.baldur.power-auto.plist << 'DPLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key>
  <string>local.baldur.power-auto</string>
  <key>ProgramArguments</key>
  <array>
    <string>/usr/local/sbin/baldur-power-daemon</string>
    <string>--daemon</string>
    <string>--config</string>
    <string>/etc/baldur_power_policy.conf</string>
  </array>
  <key>RunAtLoad</key>
  <true/>
  <key>KeepAlive</key>
  <true/>
  <key>StandardOutPath</key>
  <string>/tmp/baldur-power-auto.log</string>
  <key>StandardErrorPath</key>
  <string>/tmp/baldur-power-auto.log</string>
</dict>
</plist>
DPLIST
chown root:wheel /Library/LaunchDaemons/local.baldur.power-auto.plist
chmod 644 /Library/LaunchDaemons/local.baldur.power-auto.plist
launchctl bootout system/local.baldur.power-auto 2>/dev/null || true
launchctl bootstrap system /Library/LaunchDaemons/local.baldur.power-auto.plist
sysctl -w machdep.sm8750_wifi_ps=1 >/dev/null 2>&1 || true

echo "==> [5/5] 安装用户刷新率联动代理 (原生零 fork 守护): local.baldur.hz-auto (user=$CONSOLE_USER uid=$CONSOLE_UID)"
rm -f /usr/local/bin/baldur-hz-auto.sh

AGENT_DIR="$CONSOLE_HOME/Library/LaunchAgents"
AGENT_PLIST="$AGENT_DIR/local.baldur.hz-auto.plist"
mkdir -p "$AGENT_DIR"
cat > "$AGENT_PLIST" << 'APLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key>
  <string>local.baldur.hz-auto</string>
  <key>ProgramArguments</key>
  <array>
    <string>/usr/local/bin/baldur-set-hz</string>
    <string>--daemon</string>
    <string>--config</string>
    <string>/etc/baldur_power_policy.conf</string>
  </array>
  <key>RunAtLoad</key>
  <true/>
  <key>KeepAlive</key>
  <true/>
  <key>LimitLoadToSessionType</key>
  <string>Aqua</string>
  <key>StandardOutPath</key>
  <string>/tmp/baldur-hz-auto.log</string>
  <key>StandardErrorPath</key>
  <string>/tmp/baldur-hz-auto.log</string>
</dict>
</plist>
APLIST
chown "$CONSOLE_USER:staff" "$AGENT_PLIST"
chmod 644 "$AGENT_PLIST"
launchctl bootout "gui/${CONSOLE_UID}/local.baldur.hz-auto" 2>/dev/null || true
launchctl bootstrap "gui/${CONSOLE_UID}" "$AGENT_PLIST"

sleep 2
echo "=== 安装完成，当前配置状态 ==="
/usr/local/sbin/baldur-power-daemon --status || true
pmset -g custom
