#!/system/bin/sh
while [ "$(getprop sys.boot_completed)" != "1" ]; do
  sleep 2
done
sleep 8

LOG=/data/adb/dualboot_bootmenu.log
{
  echo "=== $(date) dualboot_bootmenu service.sh ==="
  if [ -f /data/adb/dualboot_bootmenu_disable ]; then
    echo "Disabled by /data/adb/dualboot_bootmenu_disable; skipping."
    exit 0
  fi

  SLOT=$(getprop ro.boot.slot_suffix)
  if [ "$SLOT" != "_a" ]; then
    echo "Current slot is '$SLOT' (not '_a'); refusing to touch slots."
    exit 0
  fi

  if [ ! -x /data/adb/baldur-set-tries1 ]; then
    echo "ERROR: /data/adb/baldur-set-tries1 missing!"
    exit 1
  fi

  service call android.hardware.boot.IBootControl/default 9 i32 1
  blockdev --flushbufs /dev/block/sde

  DRY_OUT=$(/data/adb/baldur-set-tries1 /dev/block/sde --dry 2>&1)
  echo "$DRY_OUT"
  if ! echo "$DRY_OUT" | grep -q "DRY RUN OK"; then
    echo "ERROR: --dry gate failed; reverting active slot to 0!"
    service call android.hardware.boot.IBootControl/default 9 i32 0
    exit 1
  fi

  /data/adb/baldur-set-tries1 /dev/block/sde
  echo "ARMED_OK: Next reboot/power-on will launch BaldurBootGui.efi (Android / macOS)."
} >"$LOG" 2>&1
