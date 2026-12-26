#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Cold-boot SM8850 USB30 OTG fix installer (BaldurBootGui.efi v1.2).
# Upstream contribution: https://github.com/fxxx23333/y700-gen5-macos-bugfixes
set -euo pipefail

# Y700 Gen 5 (TB323FU) macOS 27.3 — USB OTG Cold-Start Fix Installer (BaldurBootGui.efi v1.2)
# Run from a PC/Mac while the tablet is booted in rooted Android (Slot A) via the long-edge USB-C port.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
EFI_LOCAL="$SCRIPT_DIR/BaldurBootGui.efi"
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

install_fix() {
  [[ -f "$EFI_LOCAL" ]] || { echo "ERROR: Missing $EFI_LOCAL" >&2; exit 1; }
  check_adb_root_slot_a

  local local_sha
  local_sha="$(shasum -a 256 "$EFI_LOCAL" | awk '{print $1}')"
  echo "[1/4] Local BaldurBootGui.efi SHA-256: $local_sha"

  adb push "$EFI_LOCAL" /data/local/tmp/BaldurBootGui.efi >/dev/null

  echo "[2/4] Mounting macos_esp and installing BaldurBootGui.efi..."
  local remote_sha
  remote_sha="$(adb shell "su -c '
    set -e
    mkdir -p /mnt/macos_esp
    umount /mnt/macos_esp 2>/dev/null || true
    mount -t vfat /dev/block/by-name/macos_esp /mnt/macos_esp
    if [ ! -f /mnt/macos_esp/EFI/UniXNU/unixnu.toml.pre_otg_gui.bak ]; then
      cp /mnt/macos_esp/EFI/UniXNU/unixnu.toml /mnt/macos_esp/EFI/UniXNU/unixnu.toml.pre_otg_gui.bak
    fi
    if [ -f /mnt/macos_esp/EFI/UniXNU/Drivers/BaldurBootGui.efi ] && [ ! -f /mnt/macos_esp/EFI/UniXNU/Drivers/BaldurBootGui.efi.bak ]; then
      cp /mnt/macos_esp/EFI/UniXNU/Drivers/BaldurBootGui.efi /mnt/macos_esp/EFI/UniXNU/Drivers/BaldurBootGui.efi.bak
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
  echo "[2/4] Verified remote SHA-256: $remote_sha"

  echo "[3/4] Patching unixnu.toml (registering Drivers/BaldurBootGui.efi + timeout = 0)..."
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

  echo "[4/4] Done! BaldurBootGui.efi v1.2 (with SM8850 USB30 cold-start fix) is installed."
  echo "      Next time you boot into macOS, watch for 'Starting macOS 27.3 (USB30 ON)...' and wait ~15s after desktop."
}

uninstall_fix() {
  check_adb_root_slot_a
  echo "Restoring original unixnu.toml and removing BaldurBootGui.efi..."
  adb shell "su -c '
    set -e
    mkdir -p /mnt/macos_esp
    umount /mnt/macos_esp 2>/dev/null || true
    mount -t vfat /dev/block/by-name/macos_esp /mnt/macos_esp
    if [ -f /mnt/macos_esp/EFI/UniXNU/unixnu.toml.pre_otg_gui.bak ]; then
      cp /mnt/macos_esp/EFI/UniXNU/unixnu.toml.pre_otg_gui.bak /mnt/macos_esp/EFI/UniXNU/unixnu.toml
    fi
    rm -f /mnt/macos_esp/EFI/UniXNU/Drivers/BaldurBootGui.efi
    sync
    umount /mnt/macos_esp
  '"
  echo "Uninstalled cleanly."
}

case "$ACTION" in
  install)   install_fix ;;
  uninstall) uninstall_fix ;;
  *)
    echo "Usage: $0 {install|uninstall}" >&2
    exit 1
    ;;
esac
