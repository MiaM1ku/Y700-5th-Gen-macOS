#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Shared by deploy_dualboot_gui.sh and deploy_otg_fix.sh.

check_picker_args() {
  ACTION=${1:-install}
  REMEMBER=0
  if [[ $# -le 1 && ($ACTION == install || $ACTION == uninstall) ]]; then
    return
  fi
  if [[ $# == 2 && $ACTION == install && $2 == --remember ]]; then
    REMEMBER=1
    return
  fi
  echo "Usage: $0 {install [--remember]|uninstall}" >&2
  exit 1
}

check_adb_root_slot_a() {
  command -v adb >/dev/null 2>&1 || { echo "ERROR: adb not found in PATH." >&2; exit 1; }
  adb wait-for-device
  local slot
  slot="$(adb shell "getprop ro.boot.slot_suffix" | tr -d '\r\n')"
  if [[ "$slot" != "_a" ]]; then
    echo "ERROR: Expected Android Slot _a, got '$slot'. Aborting." >&2
    exit 1
  fi
  adb shell "su -c 'id'" | grep -q "uid=0" || { echo "ERROR: Root (su) access required." >&2; exit 1; }
}

# Each su process owns its own mount. Pass the script on stdin so only the
# Android shell expands variables and sets traps.
picker_esp() {
  adb shell -T "su -c 'sh -s -- $guard_hash $stage $mode $REMEMBER $*'" <<'ANDROID'
set -eu
guard_hash=$1
shift
stage=$1
mode=$2
remember=$3
action=$4

fail() { echo "ERROR: $*" >&2; exit 1; }
verify() {
  actual=$(sha256sum "$1")
  [ "${actual%% *}" = "$2" ] || fail "SHA-256 mismatch: $1"
}

if [ "$remember" = 1 ]; then
  case "$(getprop ro.product.device):$(getprop ro.product.model)" in
    TB323FU:*|TB-323FU:*|*:TB323FU|*:TB-323FU|*:"Lenovo TB323FU"|*:"Lenovo TB-323FU") ;;
    *) fail "Expected TB323FU for --remember" ;;
  esac
  nvmem=
  for dev in /sys/bus/nvmem/devices/*; do
    node=$dev/of_node
    if [ ! -e "$node" ]; then node=$dev/device/of_node; fi
    case "$(readlink -f "$node" 2>/dev/null)" in
      */pmic@0/*@7100|*/pmic@0,0/*@7100) ;;
      *) continue ;;
    esac
    [ -z "$nvmem" ] || fail "Ambiguous SDAM2 device"
    nvmem=$dev/nvmem
  done
  # Some Android kernels hide the nvmem node. The EFI always checks the
  # header, ownership, peripheral identity and current record before writing.
  record=
  if [ -r "$nvmem" ]; then
    record=$(dd if="$nvmem" bs=1 skip=184 count=2 2>/dev/null | od -An -tx1 | tr -d '[:space:]')
  fi
  case "$record" in
    0000|d42b|d52a|d629|d728) ;;
    "") echo "SDAM2 unavailable in Android. The picker will validate the cell at boot." >&2 ;;
    *) fail "Unknown SDAM2 preference record" ;;
  esac
fi

mnt=$(mktemp -d /mnt/baldur-picker.XXXXXXXX)
lock=/data/adb/baldur-arm-once.lock
module=/data/adb/modules/dualboot_bootmenu
disabled=/data/adb/dualboot_bootmenu_disable
log=/data/adb/dualboot_bootmenu.log
swapping=0
needs_rollback=0
locked=0
mounted=0
work=
changed=
cleanup() {
  rc=$?
  trap '' HUP INT TERM PIPE
  trap - EXIT
  # Attempt every independent recovery step. Never discard failed restores.
  set +e
  recovery_error=0
  if [ "$needs_rollback" = 1 ]; then
    rollback
    touch "$disabled" || recovery_error=1
  fi
  if [ "$swapping" = 1 ]; then
    if [ ! -d "$lock/new" ]; then mv "$module" "$lock/new" || recovery_error=1; fi
    if [ -d "$lock/old" ]; then
      [ ! -e "$module" ] && mv "$lock/old" "$module" || recovery_error=1
    fi
  fi
  if [ -n "$work" ]; then
    for file in $changed; do
      if [ -f "$work/$file.old" ]; then
        mv -f "$work/$file.old" "$mnt/EFI/UniXNU/$file" || recovery_error=1
      elif [ -f "$work/$file.absent" ]; then
        rm -f "$mnt/EFI/UniXNU/$file" || recovery_error=1
      fi
    done
    sync || recovery_error=1
    if [ "$recovery_error" = 0 ]; then rm -rf "$work" || recovery_error=1; fi
  fi
  cd /
  if [ "$mounted" = 1 ]; then umount "$mnt" || recovery_error=1; fi
  rmdir "$mnt" || recovery_error=1
  if [ "$locked" = 1 ]; then
    if [ "$recovery_error" = 0 ]; then
      rm -rf "$lock/new" "$lock/old" && rmdir "$lock" || recovery_error=1
    fi
    if [ "$recovery_error" = 1 ]; then
      echo "ERROR: Cleanup incomplete. Do not reboot. Inspect $lock and EFI/UniXNU/.baldur-update." >&2
      exit 1
    fi
  fi
  exit "$rc"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM PIPE
# Never mount a filesystem underneath a concurrent raw ESP update.
(umask 077; mkdir "$lock") || fail "Cannot acquire $lock. Check for an update in progress."
locked=1
access=rw
if [ "$action" = read ]; then
  access=ro
else
  # Verify the private copy before sourcing it or changing any installed file.
  mkdir "$lock/new"
  if [ "$mode" = gui ] && [ "$action" = install ]; then
    mkdir -p /data/adb/modules
    if [ -e "$module/disable" ] || [ -e "$module/remove" ]; then
      fail "Module disabled or pending removal. Resolve its state in KernelSU before installing."
    fi
    if [ -d "$module" ]; then cp -a "$module/." "$lock/new/"; fi
    rm -f "$lock/new/module.prop" "$lock/new/service.sh"
    cp "$stage/module.prop" "$stage/service.sh" "$lock/new/"
    verify "$lock/new/module.prop" "$8"
    verify "$lock/new/service.sh" "$9"
    chmod 644 "$lock/new/module.prop"
    chmod 755 "$lock/new/service.sh"
  fi
  rm -f "$lock/new/baldur-arm-once.sh"
  cp "$stage/baldur-arm-once.sh" "$lock/new/"
  verify "$lock/new/baldur-arm-once.sh" "$guard_hash"
  chmod 644 "$lock/new/baldur-arm-once.sh"
  load_slot_functions() {
    # shellcheck source=ksu_module/dualboot_bootmenu/baldur-arm-once.sh
    . "$lock/new/baldur-arm-once.sh"
  }
  load_slot_functions --slot-functions
  [ ! -e "$incomplete" ] || fail "Incomplete ESP update. Repeat the full update first."
  if [ "$mode" = gui ] && [ "$action" = install ]; then
    tool=/data/adb/baldur-set-tries1
    preflight || exit 1
  fi
  ensure_next_a || exit 1
fi
mount -t vfat -o "$access" /dev/block/by-name/macos_esp "$mnt"
mounted=1
cd "$mnt/EFI/UniXNU"
if [ "$action" = read ]; then
  cp unixnu.toml "$stage/original.toml"
  chmod 644 "$stage/original.toml"
  exit 0
fi

mkdir .baldur-update || fail "Picker update already in progress"
work=$mnt/EFI/UniXNU/.baldur-update
mkdir "$work/Drivers"
suffix=.pre_$mode.bak
marker=baldur_pref.cfg
printf '%s\n' TB323FU-SDAM2-v1 > "$stage/$marker"
files="Drivers/menu_assets.rgb Drivers/BaldurBootGui.efi"
if [ "$action" = install ]; then
  cmp -s unixnu.toml "$stage/original.toml" || fail "unixnu.toml changed during install"
  if [ "$remember" = 1 ] && [ -e "$marker" ]; then
    cmp -s "$marker" "$stage/$marker" || fail "Unknown $marker, kept original"
  fi

  # Commit the first-install backup last via the TOML file. Upgrades keep it.
  if [ ! -f "unixnu.toml$suffix" ]; then
    for file in $files "$marker" unixnu.toml; do
      if [ -f "$file" ]; then
        cp "$file" "$work/backup"
        cmp -s "$file" "$work/backup" || fail "Backup mismatch: $file"
        mv -f "$work/backup" "$file$suffix"
      fi
    done
  fi
  if [ "$remember" = 1 ]; then files="$files $marker"; fi
  files="$files unixnu.toml"
  for file in $files; do
    cp "$stage/${file##*/}" "$work/$file"
  done
  verify "$work/Drivers/BaldurBootGui.efi" "$5"
  verify "$work/Drivers/menu_assets.rgb" "$6"
  verify "$work/unixnu.toml" "$7"
  if [ "$remember" = 1 ]; then cmp -s "$stage/$marker" "$work/$marker"; fi
else
  [ -f "unixnu.toml$suffix" ] || fail "Missing original unixnu.toml$suffix"
  files="unixnu.toml $files"
  if cmp -s "$marker" "$stage/$marker"; then files="$files $marker"; fi
  for file in $files; do
    backup=$file$suffix
    if [ "$mode" = otg_gui ] && [ "$file" = Drivers/BaldurBootGui.efi ] && [ ! -f "$backup" ]; then
      backup=$file.bak
    fi
    if [ -f "$backup" ]; then
      cp "$backup" "$work/$file"
      cmp -s "$backup" "$work/$file" || fail "Restore mismatch: $file"
    fi
  done
fi

# Keep automatic arming disabled if a later step fails or is interrupted.
if [ "$mode" = gui ]; then touch "$disabled"; fi
sync
for file in $files; do
  # Record intent before moving the original. A failed move leaves it intact.
  changed="$file $changed"
  if [ -f "$file" ]; then
    mv "$file" "$work/$file.old"
  else
    touch "$work/$file.absent"
  fi
  if [ -f "$work/$file" ]; then mv "$work/$file" "$file"; fi
done
if [ "$mode" = gui ] && [ "$action" = install ]; then
  swapping=1
  if [ -d "$module" ]; then mv "$module" "$lock/old"; fi
  mv "$lock/new" "$module"
fi
sync
# The files and module now match. An arming failure keeps this pair disabled.
changed='' swapping=0
if [ "$mode" = gui ]; then
  rm -rf "$work"
  work=
  cd /
  umount "$mnt"
  mounted=0
  ensure_next_a || exit 1
  if [ "$action" = uninstall ]; then
    rm -rf "$module" "$log" "$disabled"
  else
    if ! arm_slot_b > "$log" 2>&1; then
      cat "$log" >&2
      fail "Menu arming failed. Automatic arming remains disabled."
    fi
    rm -f "$disabled"
    sync
    needs_rollback=0
    echo "ARMED_OK: Next reboot/power-on will launch BaldurBootGui.efi (Android / macOS)." >> "$log"
    cat "$log"
  fi
fi
ANDROID
}

deploy_picker() (
  local mode=$1 stage tmp guard_hash
  local module_dir="$SCRIPT_DIR/ksu_module/dualboot_bootmenu"
  local efi="$SCRIPT_DIR/BaldurBootGui.efi" assets="$SCRIPT_DIR/src/menu_assets.rgb" header="$SCRIPT_DIR/src/menu_assets.h"
  if [[ $ACTION == install ]]; then
    [[ -s $efi && -s $assets ]] || { echo "Missing EFI or RGB assets" >&2; exit 1; }
    local expected_size=24206562
    if [[ -r $header ]]; then
      expected_size=$(python3 - "$header" <<'PY'
import pathlib, re, sys
m = re.search(r"moving_tip\s*=\s*\{\s*(\d+)\s*,\s*\d+\s*,\s*\d+\s*,\s*(\d+)\s*,\s*(\d+)\s*\}",
              pathlib.Path(sys.argv[1]).read_text(encoding="ascii"))
if not m:
    raise SystemExit("Invalid menu_assets.h: moving_tip not found")
print(int(m.group(1)) + 3 * int(m.group(2)) * int(m.group(3)))
PY
      ) || exit 1
    fi
    [[ $(wc -c < "$assets") -eq $expected_size ]] || { echo "Invalid menu_assets.rgb size (expected $expected_size)" >&2; exit 1; }
  fi
  tmp=$(mktemp -d)
  trap 'rm -rf "$tmp"' EXIT
  stage=$(adb shell 'mktemp -d /data/local/tmp/baldur-picker.XXXXXXXX' | tr -d '\r\n')
  [[ $stage =~ ^/data/local/tmp/baldur-picker\.[a-zA-Z0-9]{8}$ ]] || exit 1
  trap 'rm -rf "$tmp"; adb shell "rm -rf $stage"' EXIT
  guard_hash=$(shasum -a 256 "$module_dir/baldur-arm-once.sh" | awk '{print $1}')
  adb push "$module_dir/baldur-arm-once.sh" "$stage/baldur-arm-once.sh" >/dev/null
  if [[ $ACTION == uninstall ]]; then
    picker_esp uninstall
    exit
  fi
  picker_esp read
  adb pull "$stage/original.toml" "$tmp/original.toml" >/dev/null
  python3 - "$tmp/original.toml" "$tmp/unixnu.toml" "$mode" <<'PY'
import pathlib, re, sys

src = pathlib.Path(sys.argv[1]).read_text(encoding="utf-8")
tables = re.split(r'(?m)(?=^[ \t]*\[)', src)
for i, table in enumerate(tables):
    if re.match(r'^[ \t]*\[boot\]', table):
        tables[i] = re.sub(r'(?m)^([ \t]*timeout[ \t]*=[ \t]*)\d+', r'\g<1>0', table, count=1)

# Only the two unmodified action entries from pack-baldur-esp.py duplicate
# the picker. Preserve custom entries, comments and following tables.
if sys.argv[3] == 'gui' and re.search(r'(?m)^id\s*=\s*"macos"\s*$', src):
    stock = {
        '[[entry]]\nid = "android"\ntitle = "Restart to Android"\ntype = "action"\naction = "reset"',
        '[[entry]]\nid = "shutdown"\ntitle = "Shutdown"\ntype = "action"\naction = "shutdown"',
    }
    tables = [table for table in tables if table.rstrip() not in stock]
txt = ''.join(tables)

if 'Drivers/BaldurBootGui.efi' not in txt:
    anchor = '[[driver]]\npath = "Drivers/BaldurButtonsDxe.efi"\nconnect = true\n'
    driver = '[[driver]]\npath = "Drivers/BaldurBootGui.efi"\nconnect = false\n'
    if anchor in txt:
        txt = txt.replace(anchor, anchor + driver, 1)
    elif '[[entry]]' in txt:
        txt = txt.replace('[[entry]]', driver + '[[entry]]', 1)
    else:
        sys.exit("Missing UniXNU boot entries")
pathlib.Path(sys.argv[2]).write_text(txt, encoding="utf-8")
PY

  local file hashes=() inputs=("$efi" "$assets" "$tmp/unixnu.toml")
  if [[ $mode == gui ]]; then inputs+=("$module_dir/module.prop" "$module_dir/service.sh"); fi
  for file in "${inputs[@]}"; do
    hashes+=("$(shasum -a 256 "$file" | awk '{print $1}')")
    adb push "$file" "$stage/${file##*/}" >/dev/null
  done
  picker_esp install "${hashes[@]}"
  echo "Verified BaldurBootGui.efi, menu_assets.rgb and unixnu.toml (SHA-256)."
)
