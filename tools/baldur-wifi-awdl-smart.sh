#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Smart AWDL monitor for Y700 5th Gen (TB-323FU / baldur) macOS.
# Upstream contribution: https://github.com/fxxx23333/y700-gen5-macos-bugfixes
set -euo pipefail

# ==============================================================================
# Y700 五代（TB323FU / baldur）macOS Wi-Fi 与 AirDrop 动态共存修复脚本（方案二）
#
# 致谢与思路来源（Original Design Credit）：
#   本脚本的调度思路参考自 juniorWee/y700-gen5-macos 项目的 Wi-Fi 驱动补丁：
#   - 仓库：https://github.com/juniorWee/y700-gen5-macos
#   - 核心补丁：src/UniXNU-baldur/package/BaldurWifi/core/0001-awdl-station-first.patch
#     （基于上游 UniXNU Ath12kWifi commit 40fce605bbf0 by rpone 改写）
#   - 相关文档：docs/baldur-wifi.md
#
# 原作者驱动补丁的核心思想：
#   1. en0 上网流量最高优先级（Station-First），后台发现帧/空闲扫描不得抢占 en0 空口；
#   2. 仅将「单播 IPv6 TCP 或非 mDNS(5353) 的 UDP 连接流量」视为真实 AirDrop 会话
#      （awdl_is_session_packet），排除组播/邻居发现/mDNS 噪声；
#   3. 检测到真实 AirDrop 传输连接时动态切回高响应调度（原驱动为 96 ms ROC 间隔），
#      最后一次连接收发后保持 6 秒（NW_AWDL_SESSION_HOLD_MS = 6000 ms），随后自动回退。
#
# 本脚本的适配说明：
#   MiaM1ku/Y700-5th-Gen-macOS 镜像内置的 Sm8750Wifi + Sm8750AirLink 驱动未向用户态
#   暴露毫秒级 ROC 信道间隔 sysctl，因此本脚本在不重编内核的前提下，将上述状态机思想
#   完整落地到 macOS 用户态 LaunchDaemon（en0 优先 + 有界发现窗口/退避冷却 + 真实
#   AirDrop 单播会话识别 + 传完 6 秒自动回退）。
# ==============================================================================

LABEL="local.baldur.wifi-awdl-smart"
CONFLICT_LABEL="local.baldur.wifi-fix"
CONFLICT_PLIST="/Library/LaunchDaemons/${CONFLICT_LABEL}.plist"
CONFLICT_SCRIPT="/usr/local/sbin/baldur-wifi-fix.sh"

DAEMON_SCRIPT="/usr/local/sbin/baldur-wifi-awdl-smart.sh"
PLIST_PATH="/Library/LaunchDaemons/${LABEL}.plist"
STATE_FILE="/var/run/baldur-wifi-awdl-smart.state"
LOG_FILE="/var/log/baldur-wifi-awdl-smart.log"
BOOST_FILE="/tmp/baldur_airdrop_boost"

require_root() {
  if [ "$(id -u)" -ne 0 ]; then
    echo "请使用 sudo 运行本脚本，例如：sudo $0 ${1:-install}" >&2
    exit 1
  fi
}

cmd_install() {
  require_root install

  if [ -f "$CONFLICT_PLIST" ] || launchctl print "system/${CONFLICT_LABEL}" >/dev/null 2>&1; then
    echo "==> [0/4] 检测到方案一（${CONFLICT_LABEL}）正在安装/运行，先自动停用以避免冲突..."
    launchctl bootout "system/${CONFLICT_LABEL}" 2>/dev/null || true
    rm -f "$CONFLICT_PLIST" "$CONFLICT_SCRIPT"
  fi

  echo "==> [1/4] 写入动态共存守护脚本: $DAEMON_SCRIPT"
  mkdir -p /usr/local/sbin
  cat > "$DAEMON_SCRIPT" <<'EOS'
#!/bin/sh
# Dynamic Wi-Fi (en0-first) & AirDrop (awdl0) coexistence daemon for
# Lenovo Legion Y700 Gen 5 (TB323FU / baldur) running macOS 27.3.
#
# Design inspired by juniorWee/y700-gen5-macos:
#   src/UniXNU-baldur/package/BaldurWifi/core/0001-awdl-station-first.patch
#   (originally adapted from UniXNU Ath12kWifi 40fce605bbf0 by rpone)
#
# Userspace state machine:
#   - STA_PRIORITY     : Default state. Keep machdep.sm8750_wifi_ps=0 and awdl0 DOWN
#                        so en0 never gets starved by awdl0's 100% DutyCycle bug.
#   - AIRDROP_DISCOVERY: Bounded grace window when macOS sharingd/BLE or Share UI
#                        wakes awdl0 (suppressed during en0 bulk download or cooldown
#                        unless explicitly triggered).
#   - AIRDROP_SESSION  : Real AirDrop transfer detected (unicast IPv6 TCP or non-mDNS
#                        UDP on awdl0, or sustained awdl0 data flow). Keep awdl0 UP
#                        throughout transfer and automatically fall back 6 seconds
#                        after the last session activity (SESSION_HOLD_SEC=6).

STATE_FILE="/var/run/baldur-wifi-awdl-smart.state"
LOG_FILE="/var/log/baldur-wifi-awdl-smart.log"
BOOST_FILE="/tmp/baldur_airdrop_boost"
ALLOW_FILE="/tmp/allow_awdl"

# Tunables (seconds / bytes-per-sec / packets-per-sec)
POLL_IDLE_SEC=2
POLL_ACTIVE_SEC=1
SESSION_HOLD_SEC=6          # Mirrors NW_AWDL_SESSION_HOLD_MS = 6000 ms
DISCOVERY_IDLE_SEC=12       # Grace window for BLE/Finder AirDrop discovery when en0 is idle
DISCOVERY_ACTIVE_SEC=4      # Shorter window when en0 has light interactive traffic
EN0_ACTIVE_BPS=8192         # >= 8 KB/s  -> en0 interactive/active
EN0_BULK_BPS=262144         # >= 256 KB/s -> en0 sustained bulk download
EN0_BUSY_HOLD_SEC=8         # Prevents awdl0 starvation from falsely making en0 look idle
AWDL_SESSION_BPS=12288      # >= 12 KB/s on awdl0 -> active data transfer (filters mDNS noise)
AWDL_SESSION_PPS=16         # >= 16 data frames/s in Sm8750AirLinkDatapath (covers Skywalk flows)
COOLDOWN_BASE_SEC=15        # Initial backoff after a fruitless background awdl0 wakeup
COOLDOWN_MAX_SEC=60         # Cap backoff at 60 s so background Finder wakeups cannot loop-starve en0
MAX_LOG_LINES=200

sanitize_uint() {
  case "$1" in
    ''|*[!0-9]*) printf '0' ;;
    *) printf '%s' "$1" ;;
  esac
}

log_event() {
  ts="$(date '+%Y-%m-%d %H:%M:%S')"
  printf '%s %s\n' "$ts" "$1" >> "$LOG_FILE" 2>/dev/null || true
  if [ -f "$LOG_FILE" ]; then
    lines="$(wc -l < "$LOG_FILE" 2>/dev/null | tr -d ' ')"
    lines="$(sanitize_uint "$lines")"
    if [ "$lines" -gt "$MAX_LOG_LINES" ]; then
      tail -n 120 "$LOG_FILE" > "${LOG_FILE}.tmp" 2>/dev/null && mv -f "${LOG_FILE}.tmp" "$LOG_FILE" 2>/dev/null || true
    fi
  fi
}

# Read total bytes (Ibytes + Obytes) on <Link#...> row of `netstat -I <iface> -b -n`.
# Using NF-relative indexing handles macOS interfaces with or without a MAC Address column.
read_if_bytes() {
  val="$(netstat -I "$1" -b -n 2>/dev/null | awk '
    $3 ~ /^<Link#/ && NF >= 10 {
      ib = $(NF - 4)
      ob = $(NF - 1)
      if (ib ~ /^[0-9]+$/ && ob ~ /^[0-9]+$/) {
        print ib + ob
        exit
      }
    }
  ')"
  sanitize_uint "$val"
}

# Read Sm8750AirLinkDatapath txDataOk + rxDataOk packet counters from IORegistry
# (captures pure Skywalk IFCAP_CHANNEL_IO data frames even when no BSD socket is visible).
read_airlink_data_pkts() {
  val="$(ioreg -r -c Sm8750AirLinkInterface -d 1 2>/dev/null | awk '
    /Sm8750AirLinkDatapath/ {
      tx = 0; rx = 0
      if (match($0, /tx=[0-9]+/)) {
        s = substr($0, RSTART + 3, RLENGTH - 3)
        tx = s + 0
      }
      if (match($0, /rx=[0-9]+/)) {
        s = substr($0, RSTART + 3, RLENGTH - 3)
        rx = s + 0
      }
      print tx + rx
      exit
    }
  ')"
  sanitize_uint "$val"
}

is_awdl_up() {
  ifconfig awdl0 2>/dev/null | head -n 1 | grep -q "<UP,"
}

# Mirrors juniorWee's awdl_is_session_packet():
# Active unicast IPv6 TCP (excluding LISTEN / TIME_WAIT / CLOSED) or connected
# unicast IPv6 UDP (excluding multicast ff00::/8 and mDNS port 5353) on awdl0.
has_awdl_unicast_socket() {
  netstat -an -f inet6 2>/dev/null | awk '
    $1 ~ /^tcp/ && ($4 ~ /%awdl0\./ || $5 ~ /%awdl0\./) {
      if ($5 != "*.*" && $5 !~ /^ff/ &&
          $6 ~ /^(ESTABLISHED|SYN_SENT|SYN_RCVD|FIN_WAIT_1|FIN_WAIT_2|CLOSE_WAIT|CLOSING|LAST_ACK)$/) {
        found = 1
        exit 0
      }
    }
    $1 ~ /^udp/ && ($4 ~ /%awdl0\./ || $5 ~ /%awdl0\./) {
      if ($5 != "*.*" && $5 !~ /^ff/ && $4 !~ /\.5353$/ && $5 !~ /\.5353$/) {
        found = 1
        exit 0
      }
    }
    END { exit(found ? 0 : 1) }
  '
}

# Detect macOS Share -> AirDrop sender sheet XPC extension.
has_airdrop_share_ui() {
  pgrep -f 'com\.apple\.share\.AirDrop' >/dev/null 2>&1
}

read_boost_until() {
  if [ -f "$BOOST_FILE" ]; then
    raw="$(head -n 1 "$BOOST_FILE" 2>/dev/null | tr -d ' \t\r\n')"
    sanitize_uint "$raw"
  else
    printf '0'
  fi
}

write_state() {
  ts="$(date '+%Y-%m-%d %H:%M:%S')"
  printf 'state=%s awdl=%s wifi_ps=%s en0_bps=%s awdl_bps=%s awdl_pps=%s sess_sock=%s hold_rem=%s disc_rem=%s cooldown_rem=%s updated="%s"\n' \
    "$1" "$2" "$3" "$4" "$5" "$6" "$7" "$8" "$9" "${10}" "$ts" > "$STATE_FILE" 2>/dev/null || true
}

# Initial enforcement: disable WCN7860 power-save and start in STA_PRIORITY
if [ "$(sysctl -n machdep.sm8750_wifi_ps 2>/dev/null)" = "1" ]; then
  sysctl -w machdep.sm8750_wifi_ps=0 >/dev/null 2>&1 || true
fi
if [ ! -f "$ALLOW_FILE" ] && is_awdl_up; then
  ifconfig awdl0 down >/dev/null 2>&1 || true
fi

state="STA_PRIORITY"
prev_state=""
prev_ts="$(date +%s)"
prev_en0_bytes="$(read_if_bytes en0)"
prev_awdl_bytes="$(read_if_bytes awdl0)"
prev_airlink_pkts="$(read_airlink_data_pkts)"

en0_active_until=0
en0_bulk_until=0
session_hold_until=0
discovery_until=0
cooldown_until=0
fruitless_streak=0
last_state_write=0

log_event "daemon started (state=STA_PRIORITY, session_hold=${SESSION_HOLD_SEC}s)"

while true; do
  now="$(date +%s)"
  dt=$((now - prev_ts))
  [ "$dt" -lt 1 ] && dt=1

  # 1. Keep WCN7860 Wi-Fi power-save disabled
  wifi_ps="$(sysctl -n machdep.sm8750_wifi_ps 2>/dev/null || printf 'na')"
  if [ "$wifi_ps" = "1" ]; then
    sysctl -w machdep.sm8750_wifi_ps=0 >/dev/null 2>&1 || true
    wifi_ps="0"
  fi

  # 2. Measure en0 throughput (Station-First load classification)
  cur_en0_bytes="$(read_if_bytes en0)"
  if [ "$cur_en0_bytes" -ge "$prev_en0_bytes" ]; then
    en0_bps=$(((cur_en0_bytes - prev_en0_bytes) / dt))
  else
    en0_bps=0
  fi
  prev_en0_bytes="$cur_en0_bytes"

  if [ "$en0_bps" -ge "$EN0_BULK_BPS" ]; then
    en0_bulk_until=$((now + EN0_BUSY_HOLD_SEC))
    en0_active_until=$((now + EN0_BUSY_HOLD_SEC))
  elif [ "$en0_bps" -ge "$EN0_ACTIVE_BPS" ]; then
    en0_active_until=$((now + EN0_BUSY_HOLD_SEC))
  fi

  en0_bulk=0
  en0_active=0
  [ "$now" -lt "$en0_bulk_until" ] && en0_bulk=1
  [ "$now" -lt "$en0_active_until" ] && en0_active=1

  # 3. Inspect manual override / user AirDrop triggers
  manual_allow=0
  [ -f "$ALLOW_FILE" ] && manual_allow=1

  boost_until="$(read_boost_until)"
  manual_boost=0
  if [ "$boost_until" -gt "$now" ]; then
    manual_boost=1
  elif [ -f "$BOOST_FILE" ]; then
    rm -f "$BOOST_FILE" 2>/dev/null || true
  fi

  share_ui=0
  if has_airdrop_share_ui; then
    share_ui=1
  fi

  # 4. Inspect awdl0 interface & real AirDrop session signals
  awdl_up=0
  if is_awdl_up; then
    awdl_up=1
  fi

  awdl_bps=0
  awdl_pps=0
  sess_sock=0
  sess_active=0

  if [ "$awdl_up" -eq 1 ]; then
    cur_awdl_bytes="$(read_if_bytes awdl0)"
    if [ "$cur_awdl_bytes" -ge "$prev_awdl_bytes" ]; then
      awdl_bps=$(((cur_awdl_bytes - prev_awdl_bytes) / dt))
    fi
    prev_awdl_bytes="$cur_awdl_bytes"

    cur_airlink_pkts="$(read_airlink_data_pkts)"
    if [ "$cur_airlink_pkts" -ge "$prev_airlink_pkts" ]; then
      awdl_pps=$(((cur_airlink_pkts - prev_airlink_pkts) / dt))
    fi
    prev_airlink_pkts="$cur_airlink_pkts"

    if has_awdl_unicast_socket; then
      sess_sock=1
      sess_active=1
    elif [ "$awdl_bps" -ge "$AWDL_SESSION_BPS" ] || [ "$awdl_pps" -ge "$AWDL_SESSION_PPS" ]; then
      sess_active=1
    fi
  else
    prev_awdl_bytes="$(read_if_bytes awdl0)"
    prev_airlink_pkts="$(read_airlink_data_pkts)"
  fi

  prev_ts="$now"

  # 5. State machine transitions (en0-first + AirDrop session hold 6s)
  if [ "$manual_allow" -eq 1 ]; then
    state="MANUAL_ALLOW"
    if [ "$awdl_up" -eq 0 ]; then
      ifconfig awdl0 up >/dev/null 2>&1 || true
      awdl_up=1
    fi
    fruitless_streak=0
    cooldown_until=0
  elif [ "$sess_active" -eq 1 ]; then
    # Real AirDrop transfer connection active: hold awdl0 UP & refresh 6s timer
    if [ "$state" != "AIRDROP_SESSION" ]; then
      log_event "enter AIRDROP_SESSION (sock=${sess_sock} awdl_bps=${awdl_bps} awdl_pps=${awdl_pps} en0_bps=${en0_bps})"
    fi
    state="AIRDROP_SESSION"
    session_hold_until=$((now + SESSION_HOLD_SEC))
    fruitless_streak=0
    cooldown_until=0
  elif [ "$state" = "AIRDROP_SESSION" ]; then
    # Waiting out the 6-second post-transfer hold window
    if [ "$now" -ge "$session_hold_until" ]; then
      log_event "AIRDROP_SESSION idle for ${SESSION_HOLD_SEC}s -> fallback to STA_PRIORITY (awdl0 down)"
      state="STA_PRIORITY"
      discovery_until=0
      if [ "$awdl_up" -eq 1 ]; then
        ifconfig awdl0 down >/dev/null 2>&1 || true
        awdl_up=0
      fi
    fi
  elif [ "$manual_boost" -eq 1 ] || [ "$share_ui" -eq 1 ]; then
    # Explicit user AirDrop intent: bypass bulk suppression & cooldown
    if [ "$awdl_up" -eq 0 ]; then
      ifconfig awdl0 up >/dev/null 2>&1 || true
      awdl_up=1
    fi
    fruitless_streak=0
    cooldown_until=0
    if [ "$manual_boost" -eq 1 ]; then
      discovery_until="$boost_until"
    else
      target_disc=$((now + DISCOVERY_IDLE_SEC))
      [ "$target_disc" -gt "$discovery_until" ] && discovery_until="$target_disc"
    fi
    if [ "$state" != "AIRDROP_DISCOVERY" ]; then
      log_event "enter AIRDROP_DISCOVERY (trigger: manual=${manual_boost} share_ui=${share_ui})"
    fi
    state="AIRDROP_DISCOVERY"
  elif [ "$state" = "AIRDROP_DISCOVERY" ]; then
    # Already inside a bounded discovery grace window
    if [ "$awdl_up" -eq 0 ]; then
      # macOS itself turned awdl0 back off cleanly
      state="STA_PRIORITY"
      discovery_until=0
    elif [ "$en0_bulk" -eq 1 ]; then
      # en0 started a heavy bulk download while no AirDrop transfer materialized
      log_event "en0 bulk traffic (${en0_bps} B/s) preempted idle discovery -> STA_PRIORITY"
      ifconfig awdl0 down >/dev/null 2>&1 || true
      awdl_up=0
      state="STA_PRIORITY"
      discovery_until=0
      cooldown_until=$((now + COOLDOWN_BASE_SEC))
    elif [ "$now" -ge "$discovery_until" ]; then
      # Discovery timed out with no AirDrop session -> backoff & return to STA_PRIORITY
      fruitless_streak=$((fruitless_streak + 1))
      cd_sec="$COOLDOWN_BASE_SEC"
      if [ "$fruitless_streak" -ge 3 ]; then
        cd_sec="$COOLDOWN_MAX_SEC"
      elif [ "$fruitless_streak" -eq 2 ]; then
        cd_sec=$((COOLDOWN_BASE_SEC * 2))
        [ "$cd_sec" -gt "$COOLDOWN_MAX_SEC" ] && cd_sec="$COOLDOWN_MAX_SEC"
      fi
      cooldown_until=$((now + cd_sec))
      log_event "AIRDROP_DISCOVERY expired without session -> STA_PRIORITY (cooldown=${cd_sec}s streak=${fruitless_streak})"
      ifconfig awdl0 down >/dev/null 2>&1 || true
      awdl_up=0
      state="STA_PRIORITY"
      discovery_until=0
    fi
  else
    # State is STA_PRIORITY
    state="STA_PRIORITY"
    if [ "$awdl_up" -eq 1 ]; then
      # macOS sharingd/BLE/Finder just woke awdl0 UP
      if [ "$en0_bulk" -eq 1 ] || [ "$now" -lt "$cooldown_until" ]; then
        # Protect en0 bulk downloads and prevent background Finder wake loops
        ifconfig awdl0 down >/dev/null 2>&1 || true
        awdl_up=0
      else
        if [ "$en0_active" -eq 1 ]; then
          win="$DISCOVERY_ACTIVE_SEC"
        else
          win="$DISCOVERY_IDLE_SEC"
        fi
        discovery_until=$((now + win))
        state="AIRDROP_DISCOVERY"
        log_event "macOS woke awdl0 -> AIRDROP_DISCOVERY (${win}s window, en0_bps=${en0_bps})"
      fi
    fi
  fi

  # 6. Publish lightweight state snapshot on transition or every 6 seconds
  hold_rem=0
  [ "$session_hold_until" -gt "$now" ] && hold_rem=$((session_hold_until - now))
  disc_rem=0
  [ "$discovery_until" -gt "$now" ] && disc_rem=$((discovery_until - now))
  cd_rem=0
  [ "$cooldown_until" -gt "$now" ] && cd_rem=$((cooldown_until - now))

  awdl_str="DOWN"
  [ "$awdl_up" -eq 1 ] && awdl_str="UP"

  if [ "$state" != "$prev_state" ] || [ $((now - last_state_write)) -ge 6 ]; then
    write_state "$state" "$awdl_str" "$wifi_ps" "$en0_bps" "$awdl_bps" "$awdl_pps" "$sess_sock" "$hold_rem" "$disc_rem" "$cd_rem"
    prev_state="$state"
    last_state_write="$now"
  fi

  if [ "$state" = "STA_PRIORITY" ]; then
    sleep "$POLL_IDLE_SEC"
  else
    sleep "$POLL_ACTIVE_SEC"
  fi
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

  echo "==> [3/4] 立即应用修复并启动动态共存守护服务"
  rm -f /tmp/allow_awdl "$BOOST_FILE"
  sysctl -w machdep.sm8750_wifi_ps=0 >/dev/null 2>&1 || true
  ifconfig awdl0 down >/dev/null 2>&1 || true

  launchctl bootout "system/${LABEL}" 2>/dev/null || true
  launchctl bootstrap system "$PLIST_PATH"
  sleep 1

  echo "==> [4/4] 校验运行状态"
  cmd_status
  echo "安装完成！动态共存守护已启动（默认 en0 最高优先级，AirDrop 传输时自动放行并在传完 6 秒后自动回退）。"
}

cmd_airdrop() {
  require_root airdrop
  local dur="${1:-30}"
  case "$dur" in
    ''|*[!0-9]*)
      echo "参数错误：秒数必须为正整数，例如：sudo $0 airdrop 30" >&2
      exit 1
      ;;
  esac
  if [ "$dur" -lt 5 ] || [ "$dur" -gt 600 ]; then
    echo "建议秒数范围在 5~600 之间（默认 30 秒，检测到传输后会自动续期直到传完 6 秒后回退）。" >&2
    exit 1
  fi
  local now
  now="$(date +%s)"
  echo $((now + dur)) > "$BOOST_FILE"
  ifconfig awdl0 up >/dev/null 2>&1 || true
  echo "已开启 AirDrop 发现窗口（${dur} 秒）。若检测到实际文件传输将自动保持畅通，传输结束 6 秒后自动切回 en0 优先模式。"
}

cmd_status() {
  echo "--- LaunchDaemon 状态 ---"
  if launchctl print "system/${LABEL}" 2>/dev/null | grep -E "state =|pid =" | head -n 4; then
    :
  else
    echo "服务 ${LABEL} 未运行"
  fi
  if launchctl print "system/${CONFLICT_LABEL}" >/dev/null 2>&1; then
    echo "警告：方案一（${CONFLICT_LABEL}）当前也在运行，两套方案请勿并行启用！"
  fi
  echo "--- 动态调度器当前快照 ---"
  if [ -f "$STATE_FILE" ]; then
    cat "$STATE_FILE"
  else
    echo "尚无状态快照（$STATE_FILE）"
  fi
  echo "--- Wi-Fi 省电开关 ---"
  sysctl machdep.sm8750_wifi_ps 2>/dev/null || echo "machdep.sm8750_wifi_ps 不可用"
  echo "--- awdl0 接口状态 ---"
  ifconfig awdl0 2>/dev/null | head -n 1 || echo "未找到 awdl0"
  if [ -f /tmp/allow_awdl ]; then
    echo "提示：检测到 /tmp/allow_awdl，当前处于手动常开隔空投送模式"
  fi
  if [ -f "$LOG_FILE" ]; then
    echo "--- 最近调度日志（最新 8 条）---"
    tail -n 8 "$LOG_FILE"
  fi
}

cmd_uninstall() {
  require_root uninstall
  echo "==> 停止并移除 ${LABEL}..."
  launchctl bootout "system/${LABEL}" 2>/dev/null || true
  rm -f "$PLIST_PATH" "$DAEMON_SCRIPT" "$STATE_FILE" "$LOG_FILE" "${LOG_FILE}.tmp" "$BOOST_FILE" /tmp/allow_awdl
  echo "==> 恢复默认 awdl0=up 与 machdep.sm8750_wifi_ps=1..."
  ifconfig awdl0 up >/dev/null 2>&1 || true
  sysctl -w machdep.sm8750_wifi_ps=1 >/dev/null 2>&1 || true
  cmd_status
  echo "已彻底卸载动态共存方案并恢复系统默认状态。"
}

ACTION="${1:-install}"
case "$ACTION" in
  install)   cmd_install ;;
  status)    cmd_status ;;
  airdrop)   cmd_airdrop "${2:-30}" ;;
  uninstall) cmd_uninstall ;;
  *)
    echo "用法: sudo $0 [install|status|airdrop [秒数]|uninstall]" >&2
    exit 1
    ;;
esac
