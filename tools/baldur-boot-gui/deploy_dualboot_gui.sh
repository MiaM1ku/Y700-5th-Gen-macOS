#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Dual-Boot UEFI Graphical Picker (BaldurBootGui.efi v1.2) + KernelSU tries=1 Auto-Arm Installer.
# Upstream contribution: https://github.com/fxxx23333/y700-gen5-macos-bugfixes
set -euo pipefail

# Y700 Gen 5 (TB323FU) — Dual-Boot UEFI Graphical Picker + KernelSU Auto-Arm Installer
# Run from a PC/Mac while the tablet is booted in rooted Android (Slot A) via the long-edge USB-C port.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
EFI_LOCAL="$SCRIPT_DIR/BaldurBootGui.efi"
MOD_LOCAL="$SCRIPT_DIR/ksu_module/dualboot_bootmenu"
ACTION="${1:-install}"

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

install_gui() {
  [[ -f "$EFI_LOCAL" ]] || { echo "ERROR: Missing $EFI_LOCAL" >&2; exit 1; }
  [[ -f "$MOD_LOCAL/module.prop" && -f "$MOD_LOCAL/service.sh" ]] || { echo "ERROR: Missing KernelSU module files in $MOD_LOCAL" >&2; exit 1; }
  check_adb_root_slot_a

  local local_sha
  local_sha="$(shasum -a 256 "$EFI_LOCAL" | awk '{print $1}')"
  echo "[1/5] Local BaldurBootGui.efi SHA-256: $local_sha"

  echo "[2/5] Pushing BaldurBootGui.efi and KernelSU module files..."
  adb push "$EFI_LOCAL" /data/local/tmp/BaldurBootGui.efi >/dev/null
  adb push "$MOD_LOCAL/module.prop" /data/local/tmp/dualboot_module.prop >/dev/null
  adb push "$MOD_LOCAL/service.sh" /data/local/tmp/dualboot_service.sh >/dev/null

  echo "[3/5] Installing BaldurBootGui.efi to macos_esp and verifying SHA-256..."
  local remote_sha
  remote_sha="$(adb shell "su -c '
    set -e
    mkdir -p /mnt/macos_esp
    umount /mnt/macos_esp 2>/dev/null || true
    mount -t vfat /dev/block/by-name/macos_esp /mnt/macos_esp
    if [ ! -f /mnt/macos_esp/EFI/UniXNU/unixnu.toml.pre_gui.bak ]; then
      cp /mnt/macos_esp/EFI/UniXNU/unixnu.toml /mnt/macos_esp/EFI/UniXNU/unixnu.toml.pre_gui.bak
    fi
    cp /data/local/tmp/BaldurBootGui.efi /mnt/macos_esp/EFI/UniXNU/Drivers/BaldurBootGui.efi
    rm -f /data/local/tmp/BaldurBootGui.efi
    cp /mnt/macos_esp/EFI/UniXNU/unixnu.toml /data/local/tmp/unixnu_cur.toml
    chmod 644 /data/local/tmp/unixnu_cur.toml
    sha256sum /mnt/macos_esp/EFI/UniXNU/Drivers/BaldurBootGui.efi | awk \"{print \\\$1}\"
  '" | tr -d '\r\n')"

  if [[ "$remote_sha" != "$local_sha" ]]; then
    echo "ERROR: SHA-256 mismatch! local=$local_sha remote=$remote_sha" >&2
    exit 1
  fi
  echo "      Verified remote SHA-256: $remote_sha"

  echo "[4/5] Patching unixnu.toml (timeout = 0 + Drivers/BaldurBootGui.efi)..."
  local tmp_in tmp_out
  tmp_in="$(mktemp)"
  tmp_out="$(mktemp)"
  trap 'rm -f "$tmp_in" "$tmp_out"' EXIT
  adb pull /data/local/tmp/unixnu_cur.toml "$tmp_in" >/dev/null

  python3 - "$tmp_in" "$tmp_out" <<'PY'
import pathlib, re, sys

src = pathlib.Path(sys.argv[1]).read_text(encoding="utf-8")
txt = re.sub(r'(?m)^timeout\s*=\s*\d+\s*$', 'timeout = 0', src)

if 'Drivers/BaldurBootGui.efi' not in txt:
    anchor = '[[driver]]\npath = "Drivers/BaldurButtonsDxe.efi"\nconnect = true\n'
    insert = anchor + '[[driver]]\npath = "Drivers/BaldurBootGui.efi"\nconnect = false\n'
    if anchor in txt:
        txt = txt.replace(anchor, insert, 1)
    else:
        txt = txt.replace('[[entry]]', '[[driver]]\npath = "Drivers/BaldurBootGui.efi"\nconnect = false\n[[entry]]', 1)

pathlib.Path(sys.argv[2]).write_text(txt, encoding="utf-8")
PY

  adb push "$tmp_out" /data/local/tmp/unixnu_new.toml >/dev/null
  adb shell "su -c '
    set -e
    cp /data/local/tmp/unixnu_new.toml /mnt/macos_esp/EFI/UniXNU/unixnu.toml
    rm -f /data/local/tmp/unixnu_new.toml /data/local/tmp/unixnu_cur.toml
    sync
    umount /mnt/macos_esp
  '"

  echo "[5/5] Installing KernelSU module dualboot_bootmenu & arming Slot B (tries=1)..."
  adb shell "su -c '
    set -e
    mkdir -p /data/adb/modules/dualboot_bootmenu
    mv /data/local/tmp/dualboot_module.prop /data/adb/modules/dualboot_bootmenu/module.prop
    mv /data/local/tmp/dualboot_service.sh /data/adb/modules/dualboot_bootmenu/service.sh
    chmod 644 /data/adb/modules/dualboot_bootmenu/module.prop
    chmod 755 /data/adb/modules/dualboot_bootmenu/service.sh
    rm -f /data/adb/dualboot_bootmenu_disable

    if [ ! -x /data/adb/baldur-set-tries1 ]; then
      echo \"WARNING: /data/adb/baldur-set-tries1 not found; module installed but Slot B not armed.\"
      exit 0
    fi
    service call android.hardware.boot.IBootControl/default 9 i32 1
    blockdev --flushbufs /dev/block/sde
    DRY_OUT=\$(/data/adb/baldur-set-tries1 /dev/block/sde --dry 2>&1)
    echo \"\$DRY_OUT\"
    if ! echo \"\$DRY_OUT\" | grep -q \"DRY RUN OK\"; then
      echo \"ERROR: --dry gate failed; reverting active slot to Slot A!\"
      service call android.hardware.boot.IBootControl/default 9 i32 0
      exit 1
    fi
    /data/adb/baldur-set-tries1 /dev/block/sde
    echo \"ALL_DEPLOYED_AND_ARMED\"
  '"
}

uninstall_gui() {
  check_adb_root_slot_a
  echo "Uninstalling dualboot_bootmenu module, reverting to Slot A, and restoring unixnu.toml..."
  adb shell "su -c '
    set -e
    rm -rf /data/adb/modules/dualboot_bootmenu /data/adb/dualboot_bootmenu.log /data/adb/dualboot_bootmenu_disable
    service call android.hardware.boot.IBootControl/default 9 i32 0
    mkdir -p /mnt/macos_esp
    umount /mnt/macos_esp 2>/dev/null || true
    mount -t vfat /dev/block/by-name/macos_esp /mnt/macos_esp
    if [ -f /mnt/macos_esp/EFI/UniXNU/unixnu.toml.pre_gui.bak ]; then
      cp /mnt/macos_esp/EFI/UniXNU/unixnu.toml.pre_gui.bak /mnt/macos_esp/EFI/UniXNU/unixnu.toml
    fi
    rm -f /mnt/macos_esp/EFI/UniXNU/Drivers/BaldurBootGui.efi
    sync
    umount /mnt/macos_esp
  '"
  echo "Uninstalled cleanly. Next reboot goes directly into Android (Slot A)."
}

case "$ACTION" in
  install)   install_gui ;;
  uninstall) uninstall_gui ;;
  *)
    echo "Usage: $0 {install|uninstall}" >&2
    exit 1
    ;;
esac
