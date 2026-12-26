#!/bin/sh
# User-space refresh rate click wrapper for BaldurStatus (SwiftBar).
if [ "${1:-}" = "auto" ]; then
  /usr/bin/sudo -n /usr/local/sbin/baldur-status-ctl hz auto
  /bin/launchctl kickstart -k "gui/$(id -u)/local.baldur.hz-auto" >/dev/null 2>&1 || true
  rm -f /tmp/baldur_status_hz.cache
else
  /usr/bin/sudo -n /usr/local/sbin/baldur-status-ctl hz "$1"
  /usr/local/bin/baldur-set-hz "$1" >/dev/null 2>&1 || true
  rm -f /tmp/baldur_status_hz.cache
fi
