#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# 3-mode dynamic power & refresh-rate linkage installer for Y700 5th Gen (TB-323FU / baldur) macOS.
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

echo "==> [1/6] 编译并安装 HiDPI 刷新率切换工具: /usr/local/bin/baldur-set-hz"
mkdir -p /usr/local/bin /usr/local/sbin
clang -O2 -fobjc-arc -framework CoreGraphics -framework CoreFoundation \
  "$SCRIPT_DIR/src/baldur_set_hz.m" -o /usr/local/bin/baldur-set-hz
chmod 755 /usr/local/bin/baldur-set-hz

echo "==> [2/6] 写入系统级配置文件: /etc/baldur_power_policy.conf"
cat > /etc/baldur_power_policy.conf << 'CEOF'
# Y700 Gen 5 macOS Power & Refresh Rate Linkage Policy
# AC Default: thermal_profile=0 (Balanced), 165 Hz, uncapped
# Battery Quiet: thermal_profile=2 (Quiet), 120 Hz, uncapped
# Manual Low Power Mode (lowpowermode=1): 120 Hz (locked), thermal_profile=2 (Quiet), Extreme CPU cap (1.11 / 1.38 GHz) + activity downgrade
AC_HZ=165
BAT_QUIET_HZ=120
LPM_HZ=120
LPM_CAP0_KHZ=1113600
LPM_CAP1_KHZ=1382400
POLL_INTERVAL=2
CEOF
chmod 644 /etc/baldur_power_policy.conf

echo "==> [3/6] 写入系统电源设置 (pmset) 并关闭高耗电后台索引"
mdutil -a -i off >/dev/null 2>&1 || true
tmutil disable >/dev/null 2>&1 || true
# 连接电源：默认档位（不开启低电量模式）
pmset -c lowpowermode 0 displaysleep 10 sleep 0 powernap 0 tcpkeepalive 0 proximitywake 0 ttyskeepawake 0
# 脱离电源：默认 Quiet（不强制开低电量模式，留给用户手动切换）
pmset -b lowpowermode 0 displaysleep 3 sleep 10 powernap 0 tcpkeepalive 0 proximitywake 0 ttyskeepawake 0 lessbright 1

echo "==> [4/6] 升级 Wi-Fi 省电满速守护脚本 (wifi_ps=1 + awdl0 down)"
cat > /usr/local/sbin/baldur-wifi-fix.sh << 'WEOF'
#!/bin/sh
# Y700 Gen 5 Wi-Fi speed + standby power optimization:
# 1. Enable Wi-Fi PS-poll power save (machdep.sm8750_wifi_ps=1, saves ~1.7W, 9+ MB/s verified with awdl0 down)
# 2. Keep awdl0 down unless /tmp/allow_awdl exists (prevents 100% DutyCycle AWDL from starving en0)
while true; do
  if [ "$(sysctl -n machdep.sm8750_wifi_ps 2>/dev/null)" != "1" ]; then
    sysctl -w machdep.sm8750_wifi_ps=1 >/dev/null 2>&1 || true
  fi
  if [ ! -f /tmp/allow_awdl ]; then
    if ifconfig awdl0 2>/dev/null | head -n 1 | grep -q "<UP,"; then
      ifconfig awdl0 down >/dev/null 2>&1 || true
    fi
  fi
  sleep 5
done
WEOF
chmod 755 /usr/local/sbin/baldur-wifi-fix.sh
cat > /Library/LaunchDaemons/local.baldur.wifi-fix.plist << 'WPLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key>
  <string>local.baldur.wifi-fix</string>
  <key>ProgramArguments</key>
  <array>
    <string>/usr/local/sbin/baldur-wifi-fix.sh</string>
  </array>
  <key>RunAtLoad</key>
  <true/>
  <key>KeepAlive</key>
  <true/>
</dict>
</plist>
WPLIST
chown root:wheel /Library/LaunchDaemons/local.baldur.wifi-fix.plist
chmod 644 /Library/LaunchDaemons/local.baldur.wifi-fix.plist
launchctl bootout system/local.baldur.wifi-fix 2>/dev/null || true
launchctl bootstrap system /Library/LaunchDaemons/local.baldur.wifi-fix.plist
sysctl -w machdep.sm8750_wifi_ps=1 >/dev/null 2>&1 || true

echo "==> [5/6] 安装三档电源联动守护进程: local.baldur.power-auto"
cat > /usr/local/sbin/baldur-power-auto.sh << 'PEOF'
#!/bin/sh
# Y700 Gen 5 macOS 3-Mode Dynamic Power Policy Daemon
# Modes:
#   AC_DEFAULT : ExternalConnected=Yes & lowpowermode=0 -> thermal_profile=0, uncapped
#   BAT_QUIET  : ExternalConnected=No  & lowpowermode=0 -> thermal_profile=2, uncapped
#   MANUAL_LPM : lowpowermode=1                         -> thermal_profile=2, CPU soft cap + activity downgrade
# Touch /tmp/baldur_power_manual to pause automatic switching.

[ -f /etc/baldur_power_policy.conf ] && . /etc/baldur_power_policy.conf
: "${LPM_CAP0_KHZ:=1113600}"
: "${LPM_CAP1_KHZ:=1382400}"
: "${POLL_INTERVAL:=2}"

PREV_EXT=""
LAST_MODE=""

while true; do
  if [ ! -f /tmp/baldur_power_manual ]; then
    EXT=$(ioreg -rn AppleSmartBattery 2>/dev/null | awk -F' = ' '/"ExternalConnected"/{print $2; exit}')
    if [ "$PREV_EXT" = "No" ] && [ "$EXT" = "Yes" ]; then
      pmset -c lowpowermode 0 >/dev/null 2>&1 || true
    fi
    PREV_EXT="$EXT"

    LPM=$(pmset -g 2>/dev/null | awk '/lowpowermode/{print $2; exit}')
    [ -z "$LPM" ] && LPM=0

    if [ "$LPM" = "1" ]; then
      MODE="MANUAL_LPM"
    elif [ "$EXT" = "Yes" ]; then
      MODE="AC_DEFAULT"
    else
      MODE="BAT_QUIET"
    fi

    if [ "$MODE" != "$LAST_MODE" ]; then
      case "$MODE" in
        AC_DEFAULT)
          sysctl -w kern.baldur_cpu.thermal_profile=0 kern.baldur_cpu.cap0_khz=0 kern.baldur_cpu.cap1_khz=0 >/dev/null 2>&1 || true
          pmset -b displaysleep 3 >/dev/null 2>&1 || true
          ;;
        BAT_QUIET)
          sysctl -w kern.baldur_cpu.thermal_profile=2 kern.baldur_cpu.cap0_khz=0 kern.baldur_cpu.cap1_khz=0 >/dev/null 2>&1 || true
          pmset -b displaysleep 3 >/dev/null 2>&1 || true
          ;;
        MANUAL_LPM)
          sysctl -w kern.baldur_cpu.thermal_profile=2 "kern.baldur_cpu.cap0_khz=$LPM_CAP0_KHZ" "kern.baldur_cpu.cap1_khz=$LPM_CAP1_KHZ" >/dev/null 2>&1 || true
          pmset -b displaysleep 2 >/dev/null 2>&1 || true
          ;;
      esac
      echo "$(date '+%F %T') mode: ${LAST_MODE:-INIT} -> $MODE (EXT=$EXT LPM=$LPM)"
      LAST_MODE="$MODE"
    fi
  fi
  sleep "$POLL_INTERVAL"
done
PEOF
chmod 755 /usr/local/sbin/baldur-power-auto.sh

cat > /Library/LaunchDaemons/local.baldur.power-auto.plist << 'DPLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key>
  <string>local.baldur.power-auto</string>
  <key>ProgramArguments</key>
  <array>
    <string>/usr/local/sbin/baldur-power-auto.sh</string>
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

echo "==> [6/6] 安装用户刷新率联动代理: local.baldur.hz-auto (user=$CONSOLE_USER uid=$CONSOLE_UID)"
cat > /usr/local/bin/baldur-hz-auto.sh << 'HEOF'
#!/bin/sh
# Y700 Gen 5 macOS 3-Mode Dynamic Refresh Rate Agent
#   AC_DEFAULT : 165 Hz
#   BAT_QUIET  : 120 Hz
#   MANUAL_LPM : 120 Hz (locked unchanged while other activities downgrade)

[ -f /etc/baldur_power_policy.conf ] && . /etc/baldur_power_policy.conf
: "${AC_HZ:=165}"
: "${BAT_QUIET_HZ:=120}"
: "${LPM_HZ:=120}"
: "${POLL_INTERVAL:=2}"

LAST_TARGET=""

while true; do
  if [ ! -f /tmp/baldur_power_manual ]; then
    EXT=$(ioreg -rn AppleSmartBattery 2>/dev/null | awk -F' = ' '/"ExternalConnected"/{print $2; exit}')
    LPM=$(pmset -g 2>/dev/null | awk '/lowpowermode/{print $2; exit}')
    [ -z "$LPM" ] && LPM=0

    if [ "$LPM" = "1" ]; then
      TARGET="$LPM_HZ"
    elif [ "$EXT" = "Yes" ]; then
      TARGET="$AC_HZ"
    else
      TARGET="$BAT_QUIET_HZ"
    fi

    if [ "$TARGET" != "$LAST_TARGET" ]; then
      if /usr/local/bin/baldur-set-hz "$TARGET" >/dev/null 2>&1; then
        echo "$(date '+%F %T') hz: ${LAST_TARGET:-INIT} -> ${TARGET}Hz (EXT=$EXT LPM=$LPM)"
        LAST_TARGET="$TARGET"
      fi
    fi
  fi
  sleep "$POLL_INTERVAL"
done
HEOF
chmod 755 /usr/local/bin/baldur-hz-auto.sh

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
    <string>/usr/local/bin/baldur-hz-auto.sh</string>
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
sysctl machdep.sm8750_wifi_ps kern.baldur_cpu.thermal_profile kern.baldur_cpu.cap0_khz kern.baldur_cpu.cap1_khz
pmset -g custom
