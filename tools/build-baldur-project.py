#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate baldur first-boot desktop seed files + project.toml and build scratch-project.img."""
from __future__ import annotations

import argparse
import hashlib
import os
import plistlib
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
XNU_KIT = ROOT / "xnu-kit"
FW = ROOT / "build/baldur-fw"
SEED_DIR = FW / "firstboot-seed"
DEFAULT_GUEST_RELEASE = "6.14.0-29-generic"

USER = "baldur"
PASSWORD = b"baldur"
UID = 501
GID = 20
# Stable generated GUID so repeated project image rebuilds stay deterministic
USER_GUID = "B41D0001-7005-4850-A840-000000000501"

SKIP_PANES = (
    "Accessibility AdditionalPrivacySettings Appearance AppleID AppStore Biometric Diagnostics "
    "DisplayTone EnableLockdownMode FileVault iCloudDiagnostics iCloudStorage Intelligence Location "
    "OSShowcase Privacy Restore Safety ScreenTime Siri SoftwareUpdate TermsOfAddress TextSize TOS "
    "TouchIDPrompt UnlockWithWatch Wallpaper Welcome"
).split()


def write_bplist(path: Path, obj: object, mode: int = 0o644) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(plistlib.dumps(obj, fmt=plistlib.FMT_BINARY))
    os.chmod(path, mode)


def kcpassword_encode(pw: bytes) -> bytes:
    key = bytes.fromhex("7d895223d2bcddeaa3b91f")
    padded = pw + b"\0"
    padded += bytes(-len(padded) % 12)
    return bytes(b ^ key[i % len(key)] for i, b in enumerate(padded))


def build_seed_files(wifi_install: Path) -> list[tuple[Path, str, int]]:
    SEED_DIR.mkdir(parents=True, exist_ok=True)
    files: list[tuple[Path, str, int]] = []

    def add(src: Path, proj_path: str, mode: int) -> None:
        files.append((src, proj_path, mode))

    # 1. User record plist (SALTED-SHA512-PBKDF2; eligible for KeyStoreStandIn software SecureToken)
    salt = hashlib.sha256(b"baldur-y700-5th-salt-v1").digest()
    rounds = 100000
    verifier = hashlib.pbkdf2_hmac("sha512", PASSWORD, salt, rounds, 128)
    shadow = plistlib.dumps(
        {"SALTED-SHA512-PBKDF2": {"entropy": verifier, "iterations": rounds, "salt": salt}},
        fmt=plistlib.FMT_BINARY,
    )
    user_record = {
        "name": [USER],
        "realname": ["Lenovo Y700"],
        "uid": [str(UID)],
        "gid": [str(GID)],
        "home": [f"/Users/{USER}"],
        "shell": ["/bin/zsh"],
        "generateduid": [USER_GUID],
        "passwd": ["********"],
        "authentication_authority": [
            ";ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>",
        ],
        "ShadowHashData": [shadow],
        "_writers_passwd": [USER],
        "_writers_realname": [USER],
        "_writers_hint": [USER],
    }
    p_user = SEED_DIR / f"{USER}.plist"
    write_bplist(p_user, user_record, 0o600)
    add(p_user, f"opt/baldur/seed/{USER}.plist", 0o600)

    # 2. SetupAssistant managed skip plist
    p_setup = SEED_DIR / "com.apple.SetupAssistant.managed.plist"
    write_bplist(p_setup, {"SkipSetupItems": SKIP_PANES}, 0o644)
    add(p_setup, "opt/baldur/seed/com.apple.SetupAssistant.managed.plist", 0o644)

    # 3. GlobalPreferences (Simplified Chinese + en-CN fallback + touch tap menu fix)
    p_global = SEED_DIR / "GlobalPreferences.plist"
    write_bplist(
        p_global,
        {
            "AppleLanguages": ["zh-Hans-CN", "en-CN"],
            "AppleLocale": "zh_CN",
            "NSMouseEmulationPostsMouseMoved": False,
        },
        0o644,
    )
    add(p_global, "opt/baldur/seed/GlobalPreferences.plist", 0o644)

    # 4. HIToolbox (ABC + Pinyin Simplified)
    abc = {"InputSourceKind": "Keyboard Layout", "KeyboardLayout ID": 252, "KeyboardLayout Name": "ABC"}
    hitoolbox = {
        "AppleEnabledInputSources": [
            abc,
            {"Bundle ID": "com.apple.inputmethod.SCIM", "InputSourceKind": "Keyboard Input Method"},
            {"Bundle ID": "com.apple.inputmethod.SCIM", "Input Mode": "com.apple.inputmethod.SCIM.ITABC", "InputSourceKind": "Input Mode"},
        ],
        "AppleSelectedInputSources": [abc],
        "AppleCurrentKeyboardLayoutInputSourceID": "com.apple.keylayout.ABC",
    }
    p_hi = SEED_DIR / "com.apple.HIToolbox.plist"
    write_bplist(p_hi, hitoolbox, 0o644)
    add(p_hi, "opt/baldur/seed/com.apple.HIToolbox.plist", 0o644)

    # 5. SoftwareUpdate (disable macOS OTA auto-check)
    p_su = SEED_DIR / "com.apple.SoftwareUpdate.plist"
    write_bplist(
        p_su,
        {
            "AutomaticCheckEnabled": False,
            "AutomaticDownload": False,
            "AutomaticallyInstallMacOSUpdates": False,
            "ConfigDataInstall": True,
            "CriticalUpdateInstall": True,
        },
        0o644,
    )
    add(p_su, "opt/baldur/seed/com.apple.SoftwareUpdate.plist", 0o644)

    # 6. UniversalAccess (baldur-osk replaces Apple's bulky Accessibility Keyboard)
    kb_cfg = {"virtualKeyboardOnOff": False, "AssistiveControlType": 2}
    p_ua = SEED_DIR / "com.apple.universalaccess.plist"
    write_bplist(p_ua, {**kb_cfg, "virtualKeyboardEnabledByAccessibility": False}, 0o644)
    add(p_ua, "opt/baldur/seed/com.apple.universalaccess.plist", 0o644)

    # 7. loginwindow (autoLoginUser + virtual keyboard)
    p_lw = SEED_DIR / "com.apple.loginwindow.plist"
    write_bplist(
        p_lw,
        {
            "autoLoginUser": USER,
            "autoLoginUserScreenLocked": False,
            "accessibilitySettings": kb_cfg,
        },
        0o644,
    )
    add(p_lw, "opt/baldur/seed/com.apple.loginwindow.plist", 0o644)

    # 8. kcpassword
    p_kc = SEED_DIR / "kcpassword"
    p_kc.write_bytes(kcpassword_encode(PASSWORD))
    os.chmod(p_kc, 0o600)
    add(p_kc, "opt/baldur/seed/kcpassword", 0o600)

    # 9. disabled-jobs list from xnu-kit
    p_dis = SEED_DIR / "disabled-jobs"
    p_dis.write_bytes((XNU_KIT / "image/disabled-jobs").read_bytes())
    os.chmod(p_dis, 0o644)
    add(p_dis, "opt/baldur/seed/disabled-jobs", 0o644)

    # 10. firstboot.sh (idempotent root daemon run by launchd at boot)
    firstboot_sh = f"""#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -u
say() {{ printf 'baldur-firstboot: %s\\n' "$*"; }}
SEED=/opt/baldur/seed
[ -d "$SEED" ] || SEED=/System/Volumes/Data/opt/baldur/seed
say "start (seed=$SEED)"

# 1. Disable crash-looping / unsupported system daemons persistently
if [ -f "$SEED/disabled-jobs" ]; then
    disabled=$(/bin/launchctl print-disabled system 2>/dev/null || :)
    while read -r job; do
        [ -n "$job" ] || continue
        case $disabled in
            *"\\"$job\\" => disabled"*) ;;
            *) /bin/launchctl disable "system/$job" 2>/dev/null && say "disabled $job" ;;
        esac
    done < "$SEED/disabled-jobs"
fi

# 2. Seed SetupDone + local admin user '{USER}' + auto-login once on Data volume
NEED_LOGIN_RESTART=0
if [ ! -f /private/var/db/.AppleSetupDone ] || [ ! -f /private/var/db/dslocal/nodes/Default/users/{USER}.plist ]; then
    say "seeding .AppleSetupDone + user {USER} + autologin"
    /bin/mkdir -p "/Library/Managed Preferences" /Library/Preferences /private/var/db/dslocal/nodes/Default/users /Users/{USER}/Library/Preferences
    /usr/bin/touch /private/var/db/.AppleSetupDone
    /bin/chmod 644 /private/var/db/.AppleSetupDone

    /bin/cp "$SEED/com.apple.SetupAssistant.managed.plist" "/Library/Managed Preferences/com.apple.SetupAssistant.managed.plist"
    /bin/cp "$SEED/GlobalPreferences.plist" "/Library/Preferences/.GlobalPreferences.plist"
    /bin/cp "$SEED/com.apple.SoftwareUpdate.plist" "/Library/Preferences/com.apple.SoftwareUpdate.plist"
    /bin/cp "$SEED/com.apple.loginwindow.plist" "/Library/Preferences/com.apple.loginwindow.plist"
    /bin/cp "$SEED/kcpassword" /private/etc/kcpassword
    /bin/chmod 600 /private/etc/kcpassword
    /bin/ln -sfn /var/db/timezone/zoneinfo/Asia/Shanghai /private/etc/localtime

    /bin/cp "$SEED/{USER}.plist" "/private/var/db/dslocal/nodes/Default/users/{USER}.plist"
    /bin/chmod 600 "/private/var/db/dslocal/nodes/Default/users/{USER}.plist"

    # Populate home skeleton
    for d in Desktop Documents Downloads Library Movies Music Pictures Public; do
        /bin/mkdir -p "/Users/{USER}/$d"
    done
    /usr/bin/touch "/Users/{USER}/.skipbuddy"
    /bin/cp "$SEED/GlobalPreferences.plist" "/Users/{USER}/Library/Preferences/.GlobalPreferences.plist"
    /bin/cp "$SEED/com.apple.HIToolbox.plist" "/Users/{USER}/Library/Preferences/com.apple.HIToolbox.plist"
    /bin/cp "$SEED/com.apple.universalaccess.plist" "/Users/{USER}/Library/Preferences/com.apple.universalaccess.plist"
    /usr/sbin/chown -R {UID}:{GID} "/Users/{USER}"
    /bin/chmod 600 "/Users/{USER}/.skipbuddy"

    # Wait briefly for opendirectoryd and add {USER} to admin & staff groups
    i=0
    while [ "$i" -lt 20 ]; do
        if /usr/bin/dscl . -read /Groups/admin >/dev/null 2>&1; then
            break
        fi
        /bin/sleep 1
        i=$((i + 1))
    done
    /usr/bin/dscl . -append /Groups/admin GroupMembership {USER} 2>/dev/null || :
    /usr/bin/dscl . -append /Groups/admin GroupMembers {USER_GUID} 2>/dev/null || :
    /usr/bin/dscl . -append /Groups/staff GroupMembership {USER} 2>/dev/null || :
    /usr/bin/dscl . -append /Groups/staff GroupMembers {USER_GUID} 2>/dev/null || :
    /bin/sync
    NEED_LOGIN_RESTART=1
    say "seeded user {USER} (id=$(/usr/bin/id {USER} 2>&1 || echo pending))"
fi

# 2b. Ensure '{USER}' is eligible for KeyStoreStandIn software SecureToken (no legacy DisabledTags;SecureToken)
#     and auto-provision the first software SecureToken + SRP-RFC5054 shadow hash on unencrypted Data volumes that
#     have zero APFS cryptographic users (fixes Privacy & Security "Open Anyway" ODErrorCredentialsMethodNotSupported).
#     Never modifies a customized password (guarded by dscl -authonly).
ensure_baldur_secure_token() {{
    _i=0
    while [ "$_i" -lt 15 ]; do
        if /usr/bin/dscl . -read /Users/{USER} GeneratedUID >/dev/null 2>&1; then
            break
        fi
        /bin/sleep 1
        _i=$((_i + 1))
    done
    _aa=$(/usr/bin/dscl . -read /Users/{USER} AuthenticationAuthority 2>/dev/null || :)
    case "$_aa" in
        *";DisabledTags;SecureToken"*)
            /usr/bin/dscl . -delete /Users/{USER} AuthenticationAuthority ";DisabledTags;SecureToken" 2>/dev/null || :
            say "removed legacy DisabledTags;SecureToken from {USER}"
            ;;
    esac
    for _wk in _writers_passwd _writers_realname _writers_hint; do
        if ! /usr/bin/dscl . -read /Users/{USER} "$_wk" >/dev/null 2>&1; then
            /usr/bin/dscl . -create /Users/{USER} "$_wk" {USER} 2>/dev/null || :
        fi
    done
    _st=$(/usr/sbin/sysadminctl -secureTokenStatus {USER} 2>&1 || :)
    case "$_st" in
        *"DISABLED"*)
            _cu=$(/usr/sbin/diskutil apfs listUsers /System/Volumes/Data 2>&1 || :)
            case "$_cu" in
                *"No cryptographic users"*)
                    if /usr/bin/dscl . -authonly {USER} {PASSWORD.decode()} >/dev/null 2>&1; then
                        if /usr/bin/dscl . -passwd /Users/{USER} {PASSWORD.decode()} {PASSWORD.decode()} >/dev/null 2>&1 || \
                           /usr/bin/dscl . -passwd /Users/{USER} {PASSWORD.decode()} >/dev/null 2>&1; then
                            say "provisioned software SecureToken for {USER} ($(/usr/sbin/sysadminctl -secureTokenStatus {USER} 2>&1 | /usr/bin/tr '\\n' ' '))"
                        else
                            say "warn: dscl -passwd SecureToken provisioning failed for {USER}"
                        fi
                    else
                        say "skipping auto SecureToken provisioning: {USER} password is customized"
                    fi
                    ;;
            esac
            ;;
    esac
}}
ensure_baldur_secure_token

# Pre-seed ANSI keyboard types (40) so Keyboard Setup Assistant does not pop up for virtual/USB keyboards
/usr/bin/defaults write /Library/Preferences/com.apple.keyboardtype keyboardtype -dict-add "1-1575-0" -int 40 "4106-14391-0" -int 40 "64009-13652-0" -int 40 2>/dev/null || :

# Grant TCC permissions to baldur-osk (TouchKeys) and baldur-pen-bridge (stylus pressure/tilt/BLE buttons)
# so virtual keyboard, offline voice dictation, and active stylus work immediately without TCC deadlocks.
grant_baldur_user_mic_tcc() {{
    [ -x /usr/bin/sqlite3 ] || return 0
    _u_changed=0
    for _udb in \
        "/private/var/containers/Data/ProtectedSystem"/*/Data/Library/Application\ Support/com.apple.TCC/TCC.db \
        "/Users/{USER}/Library/Application Support/com.apple.TCC/TCC.db"; do
        [ -f "$_udb" ] && [ ! -L "$_udb" ] || continue
        _u_owner=$(/usr/bin/stat -f '%u:%g' "$_udb" 2>/dev/null || echo "")
        _db_mod=0
        _has_p=$(/usr/bin/sqlite3 "$_udb" "SELECT auth_value FROM access WHERE service='kTCCServiceMicrophone' AND client='/opt/baldur/libexec/baldur-osk' AND client_type=1;" 2>/dev/null || echo "")
        if [ "$_has_p" != "2" ]; then
            /usr/bin/sqlite3 "$_udb" "INSERT OR REPLACE INTO access (service, client, client_type, auth_value, auth_reason, auth_version, csreq, flags) VALUES ('kTCCServiceMicrophone', '/opt/baldur/libexec/baldur-osk', 1, 2, 4, 1, NULL, 0);" 2>/dev/null && _db_mod=1
        fi
        _has_b=$(/usr/bin/sqlite3 "$_udb" "SELECT auth_value FROM access WHERE service='kTCCServiceMicrophone' AND client='org.baldur.osk' AND client_type=0;" 2>/dev/null || echo "")
        if [ "$_has_b" != "2" ]; then
            /usr/bin/sqlite3 "$_udb" "INSERT OR REPLACE INTO access (service, client, client_type, auth_value, auth_reason, auth_version, csreq, flags) VALUES ('kTCCServiceMicrophone', 'org.baldur.osk', 0, 2, 4, 1, NULL, 0);" 2>/dev/null && _db_mod=1
        fi
        if [ "$_db_mod" -eq 1 ]; then
            if [ -n "$_u_owner" ]; then
                /usr/sbin/chown "$_u_owner" "$_udb" "${{_udb}}-wal" "${{_udb}}-shm" "${{_udb}}-journal" 2>/dev/null || :
            fi
            _u_changed=1
            say "granted kTCCServiceMicrophone to baldur-osk in $_udb"
        fi
    done
    if [ "$_u_changed" -eq 1 ]; then
        /usr/bin/killall tccd 2>/dev/null || :
    fi
}}

TCC_DB="/Library/Application Support/com.apple.TCC/TCC.db"
if [ -f "$TCC_DB" ] && [ -x /usr/bin/sqlite3 ]; then
    TCC_CHANGED=0
    PEN_TCC_CHANGED=0
    for _svc in kTCCServiceAccessibility kTCCServicePostEvent; do
        HAS_PERM=$(/usr/bin/sqlite3 "$TCC_DB" "SELECT auth_value FROM access WHERE service='$_svc' AND client='/opt/baldur/libexec/baldur-osk' AND client_type=1;" 2>/dev/null || echo "")
        if [ "$HAS_PERM" != "2" ]; then
            /usr/bin/sqlite3 "$TCC_DB" "INSERT OR REPLACE INTO access (service, client, client_type, auth_value, auth_reason, auth_version, csreq, flags) VALUES ('$_svc', '/opt/baldur/libexec/baldur-osk', 1, 2, 4, 1, NULL, 0);" 2>/dev/null || :
            TCC_CHANGED=1
            say "granted $_svc (path) to baldur-osk"
        fi
        HAS_BID=$(/usr/bin/sqlite3 "$TCC_DB" "SELECT auth_value FROM access WHERE service='$_svc' AND client='org.baldur.osk' AND client_type=0;" 2>/dev/null || echo "")
        if [ "$HAS_BID" != "2" ]; then
            /usr/bin/sqlite3 "$TCC_DB" "INSERT OR REPLACE INTO access (service, client, client_type, auth_value, auth_reason, auth_version, csreq, flags) VALUES ('$_svc', 'org.baldur.osk', 0, 2, 4, 1, NULL, 0);" 2>/dev/null || :
            TCC_CHANGED=1
            say "granted $_svc (bundle) to org.baldur.osk"
        fi
    done
    if [ -x /opt/baldur/libexec/baldur-pen-bridge ]; then
        for _svc in kTCCServicePostEvent kTCCServiceListenEvent kTCCServiceAccessibility; do
            HAS_PERM=$(/usr/bin/sqlite3 "$TCC_DB" "SELECT auth_value FROM access WHERE service='$_svc' AND client='/opt/baldur/libexec/baldur-pen-bridge';" 2>/dev/null || echo "")
            if [ "$HAS_PERM" != "2" ]; then
                /usr/bin/sqlite3 "$TCC_DB" "INSERT OR REPLACE INTO access (service, client, client_type, auth_value, auth_reason, auth_version, flags) VALUES ('$_svc', '/opt/baldur/libexec/baldur-pen-bridge', 1, 2, 4, 1, 0);" 2>/dev/null || :
                TCC_CHANGED=1
                PEN_TCC_CHANGED=1
                say "granted $_svc to baldur-pen-bridge"
            fi
        done
    fi
    if [ "$TCC_CHANGED" -eq 1 ]; then
        /usr/bin/killall tccd 2>/dev/null || :
        [ "$PEN_TCC_CHANGED" -eq 1 ] && /bin/launchctl kickstart -k system/org.baldur.pen-bridge 2>/dev/null || :
    fi
fi
grant_baldur_user_mic_tcc

# Seed /etc/baldur-pen.conf (never overwrite user customization) and expose baldur-pen CLI
if [ -f /opt/baldur/etc/baldur-pen.conf ] && [ ! -f /etc/baldur-pen.conf ]; then
    /bin/cp -f /opt/baldur/etc/baldur-pen.conf /etc/baldur-pen.conf 2>/dev/null || :
    /bin/chmod 0644 /etc/baldur-pen.conf 2>/dev/null || :
    say "seeded /etc/baldur-pen.conf"
fi
if [ -x /opt/baldur/bin/baldur-pen ]; then
    /bin/mkdir -p /usr/local/bin 2>/dev/null || :
    /bin/ln -sf /opt/baldur/bin/baldur-pen /usr/local/bin/baldur-pen 2>/dev/null || :
fi

# AirDrop & Bluetooth settings (mirrors onepluspad-2pro-macos):
# - Disable PINPairingAirDrop unless the user explicitly configured it: with PIN pairing enabled,
#   macOS 27 lists same-Apple-Account devices only via SEP device registration and drops certificate matching.
# - Skip BlueTool's UART serial-flash firmware update probe (the kernel driver loads WCN7860 BT firmware).
# - Remove legacy ScanEnhancements.DisableScanEnhancements if present (BaldurBtHciShim translates 0xfdd0/0xfe29).
_airdrop_pref=/Library/Preferences/com.apple.Sharing
/usr/bin/defaults read "$_airdrop_pref" PINPairingAirDrop >/dev/null 2>&1 || \
    {{ /usr/bin/defaults write "$_airdrop_pref" PINPairingAirDrop -bool false 2>/dev/null && say "set PINPairingAirDrop=false"; }}
# Disable Apple Music HLS streaming unless explicitly configured: Music.app's default HLS path
# asks mobileactivationd for SEP SDCRT attestation via lskdd and fails with -42765 on non-SEP
# tablets. noHLS=true falls back to progressive 256 kbps AAC (.m4p) via FigCPEFP/fairplayd.
_music_pref=/Library/Preferences/com.apple.Music
/usr/bin/defaults read "$_music_pref" noHLS >/dev/null 2>&1 || \
    {{ /usr/bin/defaults write "$_music_pref" noHLS -bool true 2>/dev/null && say "set Music noHLS=true"; }}
# AirPlay receiver: advertise 4:2:0 only (Iris VPU rejects HEVC 4:4:4 with -12910).
# Do NOT set AVConfBasedMirroringReceiverAllowAllDevices=false here: macOS 27 senders
# hide receivers whose /info lacks hasUDPMirroringSupport.
_airplay_pref=/Library/Preferences/com.apple.airplay
/usr/bin/defaults read "$_airplay_pref" receiverSupports444 >/dev/null 2>&1 || \
    {{ /usr/bin/defaults write "$_airplay_pref" receiverSupports444 -bool false 2>/dev/null && say "set AirPlay receiverSupports444=false"; }}
# Pre-create NMAdrenoMetal AIR shader cache with sticky world-writable perms so both _windowserver
# (UID 88) and console user apps (UID 501) can populate air-v3 subdirectories without EACCES.
/bin/mkdir -p /private/var/tmp/NMAdrenoMetal.cache/air-v3 2>/dev/null || :
/bin/chmod 1777 /private/var/tmp/NMAdrenoMetal.cache /private/var/tmp/NMAdrenoMetal.cache/air-v3 2>/dev/null || :
/usr/bin/find /private/var/tmp/NMAdrenoMetal.cache/air-v3 -maxdepth 1 -type d -exec /bin/chmod 1777 {{}} + 2>/dev/null || :
# Apply idempotent Preview CoreImage shim, touch tap menu defaults, and QQ compat launcher
if [ -x /opt/baldur/bin/baldur-compat-fix ]; then
    /opt/baldur/bin/baldur-compat-fix --boot --user {USER} --home "/Users/{USER}" 2>/dev/null || :
fi
_bt_skip=/private/etc/bluetool/SkipBluetoothAutomaticFirmwareUpdate
[ -e "$_bt_skip" ] || {{ /bin/mkdir -p /private/etc/bluetool && : > "$_bt_skip" && say "created $_bt_skip"; }}
_bt_dbg=/Library/Preferences/com.apple.MobileBluetooth.debug
if /usr/bin/defaults read "$_bt_dbg" ScanEnhancements 2>/dev/null | /usr/bin/grep -q DisableScanEnhancements; then
    /usr/bin/defaults delete "$_bt_dbg" ScanEnhancements 2>/dev/null && say "removed legacy BT ScanEnhancements override"
fi

# Preserve auto-login credentials on boot, and restore native macOS Lock Screen on display sleep
# (baldur-osk renders the virtual keyboard above the native lock screen since v0.2.6).
if [ ! -f /private/etc/kcpassword ] && [ -f "$SEED/kcpassword" ]; then
    /bin/cp "$SEED/kcpassword" /private/etc/kcpassword
    /bin/chmod 600 /private/etc/kcpassword
fi
LOCKED_BEFORE=$(/usr/bin/defaults read /Library/Preferences/com.apple.loginwindow autoLoginUserScreenLocked 2>/dev/null || echo 0)
/usr/bin/defaults write /Library/Preferences/com.apple.loginwindow autoLoginUserScreenLocked -bool false 2>/dev/null || :
/usr/bin/defaults write /Library/Preferences/com.apple.loginwindow LoginwindowLaunchesRelaunchApps -bool false 2>/dev/null || :
if [ ! -f /private/var/db/.baldur_screenlock_restored_v1 ]; then
    _had_dis=$(/usr/bin/defaults read /Library/Preferences/com.apple.loginwindow DisableScreenLock 2>/dev/null || echo "")
    /usr/bin/defaults delete /Library/Preferences/com.apple.loginwindow DisableScreenLock 2>/dev/null || :
    /usr/bin/defaults delete /Library/Preferences/com.apple.loginwindow DisableScreenLockImmediate 2>/dev/null || :
    _touch_unlock_on=0
    _unlock_json="/Users/{USER}/Library/Application Support/org.baldur.osk/unlock.json"
    if [ -f "$_unlock_json" ] && /usr/bin/grep -q '"enabled"[[:space:]]*:[[:space:]]*true' "$_unlock_json" 2>/dev/null && \
       ! /usr/bin/grep -q '"lockOnWake"[[:space:]]*:[[:space:]]*false' "$_unlock_json" 2>/dev/null; then
        _touch_unlock_on=1
    fi
    if [ "$_touch_unlock_on" = 0 ]; then
        /usr/bin/defaults write /Users/{USER}/Library/Preferences/com.apple.screensaver askForPassword -int 1 2>/dev/null || :
        /usr/bin/defaults write /Users/{USER}/Library/Preferences/com.apple.screensaver askForPasswordDelay -int 0 2>/dev/null || :
        /usr/sbin/chown {UID}:{GID} /Users/{USER}/Library/Preferences/com.apple.screensaver.plist 2>/dev/null || :
        /bin/launchctl asuser {UID} /usr/bin/defaults -currentHost write com.apple.screensaver askForPassword -int 1 2>/dev/null || :
        /bin/launchctl asuser {UID} /usr/bin/defaults -currentHost write com.apple.screensaver askForPasswordDelay -int 0 2>/dev/null || :
        if /usr/bin/dscl . -authonly {USER} {PASSWORD.decode()} >/dev/null 2>&1; then
            /bin/launchctl asuser {UID} /usr/sbin/sysadminctl -screenLock immediate -password {PASSWORD.decode()} >/dev/null 2>&1 || :
        fi
    fi
    /usr/bin/touch /private/var/db/.baldur_screenlock_restored_v1 2>/dev/null || :
    say "restored native screen lock on display sleep (prev DisableScreenLock=$_had_dis)"
    if [ "$_had_dis" = "1" ] || [ "$_had_dis" = "true" ]; then
        NEED_LOGIN_RESTART=1
    fi
fi
if [ "$LOCKED_BEFORE" = "1" ] || [ "$LOCKED_BEFORE" = "true" ]; then
    say "clearing stale autoLoginUserScreenLocked -> restarting loginwindow"
    NEED_LOGIN_RESTART=1
fi

# Prevent DiskArbitration/Finder from auto-mounting MACOS_ESP to Desktop on boot (baldur-update mounts nobrowse on demand)
if ! /usr/bin/grep -q "LABEL=MACOS_ESP" /etc/fstab 2>/dev/null; then
    echo "LABEL=MACOS_ESP none msdos rw,noauto" >> /etc/fstab 2>/dev/null || :
fi

# One-time migration: turn off Apple's giant Accessibility Keyboard now that baldur-osk is active
if [ -x /opt/baldur/libexec/baldur-osk ] && [ ! -f /Users/{USER}/Library/Preferences/.baldur_osk_migrated ]; then
    /usr/bin/defaults write /Users/{USER}/Library/Preferences/com.apple.universalaccess virtualKeyboardOnOff -bool false 2>/dev/null || :
    /usr/bin/defaults write /Users/{USER}/Library/Preferences/com.apple.universalaccess virtualKeyboardEnabledByAccessibility -bool false 2>/dev/null || :
    /usr/bin/defaults write /Library/Preferences/com.apple.loginwindow accessibilitySettings -dict virtualKeyboardOnOff -bool false AssistiveControlType -int 2 2>/dev/null || :
    /usr/bin/touch /Users/{USER}/Library/Preferences/.baldur_osk_migrated 2>/dev/null || :
    /usr/sbin/chown {UID}:{GID} /Users/{USER}/Library/Preferences/com.apple.universalaccess.plist /Users/{USER}/Library/Preferences/.baldur_osk_migrated 2>/dev/null || :
    /usr/bin/killall AssistiveControl 2>/dev/null || :
    say "migrated from Apple Accessibility Keyboard to baldur-osk"
fi

# If Language Chooser or loginwindow already started before .AppleSetupDone landed, restart loginwindow
if [ "$NEED_LOGIN_RESTART" = 1 ]; then
    /usr/bin/killall -9 "Language Chooser" 2>/dev/null || :
    /usr/bin/killall -TERM loginwindow 2>/dev/null || :
    /bin/sleep 5
    if /usr/bin/pgrep -x "Language Chooser" >/dev/null 2>&1; then
        say "Language Chooser still alive after first kick, kicking again"
        /usr/bin/killall -9 "Language Chooser" 2>/dev/null || :
        /usr/bin/killall -TERM loginwindow 2>/dev/null || :
    fi
fi
say "done (setupDone=$(/bin/ls -l /private/var/db/.AppleSetupDone 2>&1 | /usr/bin/tr '\\n' ' '))"

# Background root diagnostics snapshot to Desktop (35s + 75s) for Wi-Fi / Sensors / RAM debugging
(
    dump_diag() {{
        OUT="/Users/{USER}/Desktop/baldur-diag.txt"
        /bin/mkdir -p "/Users/{USER}/Desktop" 2>/dev/null || :
        {{
            echo "=== BALDUR DIAG ($1) ==="
            /bin/date
            /usr/sbin/sysctl hw.memsize hw.memsize_usable kern.baldur_bootargs 2>&1
            echo "--- Firmware & libexec ---"
            /bin/ls -la /Library/Firmware/WCN7860 /Library/Firmware/Sm8750Video /Library/Firmware/BaldurAudio /System/Library/Extensions/NMAdrenoMetal.bundle/Contents/MacOS /opt/baldur/libexec 2>&1
            echo "--- Launchd jobs ---"
            /bin/launchctl list 2>&1 | /usr/bin/grep -E "baldur|baldur" || true
            echo "--- LoginWindow & ScreenLock ---"
            /usr/bin/defaults read /Library/Preferences/com.apple.loginwindow 2>&1 || true
            /bin/launchctl asuser {UID} /usr/sbin/sysadminctl -screenLock status 2>&1 || true
            /usr/sbin/sysadminctl -secureTokenStatus {USER} 2>&1 || true
            /usr/bin/dscl . -read /Users/{USER} AuthenticationAuthority 2>&1 || true
            /usr/sbin/diskutil apfs listUsers /System/Volumes/Data 2>&1 || true
            /bin/ps aux 2>&1 | /usr/bin/grep -iE "loginwindow|LockScreen|ScreenLock|SecurityAgent|WindowServer|CoreAuthUI|baldur-osk|sm8750-rotated|sm8750-wifi" | /usr/bin/grep -v grep || true
            echo "--- IOReg BaldurVkbd ---"
            /usr/sbin/ioreg -r -c BaldurVirtualKbdHID -d 3 2>&1 | /usr/bin/head -n 40
            /usr/sbin/ioreg -l -r -c BaldurVkbdCtrlHID -d 2 2>&1 | /usr/bin/grep -v '"Elements" =' | /usr/bin/head -n 35
            echo "--- baldur-osk logs & TCC ---"
            /usr/bin/sqlite3 "/Library/Application Support/com.apple.TCC/TCC.db" "SELECT service,client,client_type,auth_value FROM access WHERE auth_value=2 OR client LIKE '%baldur%';" 2>&1 || true
            for _udb in \
                "/private/var/containers/Data/ProtectedSystem"/*/Data/Library/Application\ Support/com.apple.TCC/TCC.db \
                "/Users/{USER}/Library/Application Support/com.apple.TCC/TCC.db"; do
                if [ -f "$_udb" ]; then
                    echo ">>> user TCC: $_udb"
                    /usr/bin/sqlite3 "$_udb" "SELECT service,client,client_type,auth_value FROM access WHERE client LIKE '%baldur%';" 2>&1 || true
                fi
            done
            for lf in /tmp/baldur-osk*.log; do
                if [ -f "$lf" ]; then
                    echo ">>> $lf"
                    /usr/bin/tail -n 60 "$lf" 2>&1
                fi
            done
            echo "--- ifconfig en0 & awdl0 ---"
            /sbin/ifconfig en0 2>&1 || true
            /sbin/ifconfig awdl0 2>&1 || true
            /usr/bin/defaults read /Library/Preferences/com.apple.Sharing PINPairingAirDrop 2>&1 || true
            echo "--- IOReg Sm8750Wifi ---"
            /usr/sbin/ioreg -l -r -c Sm8750Wifi -d 1 2>&1 | /usr/bin/grep -v '"sm8750-wifi-scan" =' | /usr/bin/head -n 60
            echo "--- IOReg Sm8750AirLinkController ---"
            /usr/sbin/ioreg -l -r -c Sm8750AirLinkController -d 1 2>&1 | /usr/bin/grep -v '"IOReportLegend" =' | /usr/bin/head -n 50
            echo "--- CPU Topology, Freq Scaling, Thermal & RTC/LPM ---"
            /usr/sbin/sysctl hw.ncpu hw.activecpu hw.nperflevels hw.perflevel0.physicalcpu hw.perflevel1.physicalcpu kern.baldur_cpu machdep.baldur_rtc machdep.sm8750_cpuidle machdep.sm8750_sleep machdep.baldur_cpuidle_wfi_holds machdep.sm8750_wifi_ps machdep.native_gop_display_beam 2>&1 || true
            /usr/sbin/ioreg -l -r -c Sm8750Thermal -d 1 2>&1 | /usr/bin/grep -E "baldur-|scmi-|cpu[01]-(name|level-count|boot-mhz|current-mhz|opp-index|min-mhz-seen|max-mhz-seen|ceiling-mhz|fc-set|fc-get|level-changes|max-khz)|tsens-|hottest-|quiet-mC|quiet-max-mC|skin-limited-ms|junction-limited-ms|residency-ms|skin-gear|thermal-throttle-state|adc-" | /usr/bin/head -n 80
            echo "--- GPU (AGXAccelerator) & Display Refresh ---"
            /usr/sbin/ioreg -l -r -c AGXAccelerator -d 1 2>&1 | /usr/bin/grep -E "model|MetalPlugin|IOGLBundleName|IOGLESBundleName|BaldurGpu" | /usr/bin/head -n 55
            /usr/sbin/ioreg -l -r -c NativeGopDisplay -d 1 2>&1 | /usr/bin/grep -E "NativeGopRefreshHz|NativeGopSupportedHz|NativeGopExtConnected|NativeGopExtMode|NativeGopBeam|IOMFBUUID|DisplayPortCount|frames-(selected|shown|copied|flipped|unfinished)" | /usr/bin/head -n 45
            echo "--- IOReg Sm8750Dpu ---"
            /usr/sbin/ioreg -rn Sm8750Dpu -l 2>&1 | /usr/bin/head -n 40
            echo "--- DisplayPort (Sm8750Dp) & Video (Sm8750Video / VideoToolbox) ---"
            /usr/sbin/ioreg -l -r -c Sm8750Dp -d 1 2>&1 | /usr/bin/grep -E "BaldurDp|HPD|AltMode|LaneCount|Orientation|PinAssignment|PortEvents|SBUPlanValid" | /usr/bin/head -n 80
            /usr/sbin/sysctl kern.sm8750_video_vt 2>&1 || true
            /bin/ls -la /System/Library/Video/Plug-Ins/BaldurVideoService.bundle 2>&1 || true
            /usr/sbin/ioreg -l -r -c Sm8750Video -d 1 2>&1 | /usr/bin/head -n 60
            /usr/sbin/ioreg -l -r -c AppleVideoToolboxParavirtualizationDriver -d 1 2>&1 | /usr/bin/head -n 45
            echo "--- IOReg NativeUfs, NativeRamBlock & Disk Auto-Expand ---"
            /usr/sbin/ioreg -rn NativeUfs -l 2>&1 | /usr/bin/head -n 60
            /usr/sbin/ioreg -rn NativeRamBlock -l 2>&1 | /usr/bin/grep -E "StoreVersion|StoreBasePages|StoreTotalPages|DataStoreUnavailable|Size|Preferred Block Size" | /usr/bin/head -n 25
            /usr/sbin/diskutil list 2>&1 | /usr/bin/head -n 45
            if [ -f /private/var/log/baldur-auto-expand.log ]; then
                echo ">>> /private/var/log/baldur-auto-expand.log"
                /usr/bin/tail -n 60 /private/var/log/baldur-auto-expand.log 2>&1
            fi
            /opt/baldur/libexec/baldur-osk --probe-slot-a 2>&1 || true
            echo "--- BaldurAudio / CoreAudio ---"
            /usr/sbin/ioreg -l -r -c BaldurAudio -d 1 2>&1 | /usr/bin/head -n 55
            /usr/sbin/ioreg -l -r -c BaldurAudioOutput -d 1 2>&1 | /usr/bin/head -n 45
            /usr/sbin/ioreg -l -r -c Sm8750AudioDevice -d 1 2>&1 | /usr/bin/head -n 45
            /usr/sbin/system_profiler SPAudioDataType 2>&1 | /usr/bin/head -n 45 || true
            echo "--- IOReg Sm8750Sensors ---"
            /usr/sbin/ioreg -l -r -c Sm8750Sensors -d 1 2>&1 | /usr/bin/head -n 80
            echo "--- Battery & Power (pmset / BaldurPower / AppleSmartBattery) ---"
            /usr/bin/pmset -g batt 2>&1 || true
            /usr/sbin/ioreg -l -r -c BaldurPower -d 2 2>&1 | /usr/bin/head -n 80
            /usr/sbin/ioreg -l -r -c AppleSmartBattery -d 2 2>&1 | /usr/bin/head -n 80
            echo "--- IOReg BaldurButtons & BaldurBacklight ---"
            /usr/sbin/ioreg -l -r -c BaldurButtons -d 2 2>&1 | /usr/bin/grep -v '"Elements" =' | /usr/bin/head -n 45
            /usr/sbin/ioreg -l -r -c BaldurBacklight -d 1 2>&1 | /usr/bin/head -n 45
            echo "--- IOReg Sm8750UsbHost & USB Devices ---"
            /usr/sbin/ioreg -l -r -c Sm8750UsbHost -d 1 2>&1 | /usr/bin/head -n 45
            /usr/sbin/ioreg -r -c Sm8750UsbHostNub -d 4 2>&1 | /usr/bin/head -n 55
            /usr/sbin/ioreg -r -c IOUSBHostDevice -d 5 2>&1 | /usr/bin/grep -v '"Elements" =' | /usr/bin/head -n 140
            /usr/sbin/ioreg -r -c IOUSBHostHIDDevice -d 3 2>&1 | /usr/bin/grep -v '"Elements" =' | /usr/bin/head -n 80
            echo "--- IOReg Sm8750Bluetooth ---"
            /usr/sbin/ioreg -l -r -c Sm8750Bluetooth -d 2 2>&1 | /usr/bin/head -n 90
            /bin/ps aux 2>&1 | /usr/bin/grep -iE "bluetoothd|BlueTool" | /usr/bin/grep -v grep || true
            /bin/ls -lt /Library/Logs/DiagnosticReports/*bluetooth* 2>&1 | /usr/bin/head -n 6 || true
            /usr/bin/log show --last 2m --style compact --predicate 'process == "bluetoothd" OR process == "BlueTool"' 2>&1 | /usr/bin/tail -n 60 || true
            echo "--- Wi-Fi saved-join & daemon logs ---"
            /bin/ls -la /private/var/db/sm8750-wifi 2>&1 || true
            for lf in /private/var/log/wcn7860-firmware.log /private/var/log/sm8750-wifi-controls.log /private/var/log/sm8750-wifi-supplicant.log /private/var/log/sm8750-wifi-join.log /private/var/log/sm8750-airportd-kick.log; do
                if [ -f "$lf" ]; then
                    echo ">>> $lf"
                    /usr/bin/tail -n 40 "$lf" 2>&1
                fi
            done
            echo "--- dmesg (Sm8750Video, Sm8750Dp & BaldurAudio dedicated trace) ---"
            /sbin/dmesg 2>&1 | /usr/bin/grep -E "Sm8750Video|Sm8750VideoVT|Sm8750Dp|BaldurAudio|Sm8750Audio" | /usr/bin/tail -n 140
            echo "--- dmesg (Sm8750UsbHost early init & SMMU) ---"
            /sbin/dmesg 2>&1 | /usr/bin/grep -E "Sm8750UsbHost: (baldur|host switch|nub:|smmu:|Apple xHCI)" | /usr/bin/head -n 45
            echo "--- dmesg (USBHost / Battery / Buttons / Touch / Vkbd / Sensors / ADSP / GPU / Thermal / RTC / LPM / DP / Video / RAM; Wi-Fi scan spam omitted) ---"
            /sbin/dmesg 2>&1 | /usr/bin/grep -E "NativeRamBlock|Sm8750Wifi|Sm8750AirLink|Sm8750Bluetooth|Sm8750Sensors|Sm8750Rotate|Sm8750Adsp|BaldurAdsp|BaldurPower|soccp-glink|AppleSmartBattery|Sm8750UsbHost|Sm8750XhciHost|AppleUSBXHCI|IOUSBHost|BaldurTouch|BaldurButtons|BaldurVkbd|BaldurGpu|OPD2515-GPU|agx:|Sm8750Thermal|Sm8750Dp|Sm8750Video|sm8750-rtc|sm8750-pm|sm8750-cpuidle|sm8750-sleep|baldur-cpuidle|wcn7860|project image|memory outside|per-tablet address|beam|baldur" | /usr/bin/grep -vE "Sm8750Wifi80211:|Sm8750Wifi: level 7:" | /usr/bin/tail -n 320
        }} > "$OUT.tmp" 2>&1
        /bin/mv -f "$OUT.tmp" "$OUT" 2>/dev/null || :
        /bin/cp -f "$OUT" /private/var/log/baldur-diag.txt 2>/dev/null || :
        /usr/sbin/chown {UID}:{GID} "$OUT" 2>/dev/null || :
        /bin/chmod 644 "$OUT" /private/var/log/baldur-diag.txt 2>/dev/null || :
        # Flush directly to unused macos_nvram (sda16) so Android shell can always read it even after cold reboot
        if /usr/sbin/sysctl -w machdep.baldur_diag=RESET >/dev/null 2>&1; then
            /usr/bin/base64 -b 512 -i "$OUT" 2>/dev/null | while read -r chunk; do
                [ -n "$chunk" ] && /usr/sbin/sysctl -w "machdep.baldur_diag=$chunk" >/dev/null 2>&1 || break
            done
            /usr/sbin/sysctl -w machdep.baldur_diag=FLUSH >/dev/null 2>&1 || :
        fi
    }}
    /bin/rm -f /tmp/baldur-power-req /tmp/baldur-reboot-now
    /bin/sleep 20
    grant_baldur_user_mic_tcc
    dump_diag "t+20s"
    /bin/sleep 25
    dump_diag "t+45s"
    /bin/sleep 45
    dump_diag "t+90s"
    # Post-boot DP hotplug diag watcher (bounded to 10 min post-boot and paused during dark screen
    # so we do not spawn 4 forks every 5 s indefinitely when no external DP monitor is attached).
    _dp_prev=$(/usr/sbin/ioreg -l -r -c Sm8750Dp -d 1 2>/dev/null | /usr/bin/grep -E '"BaldurDpState"|"BaldurDpLastActive"|"BaldurDpMode"' | /usr/bin/tr '\n' ';')
    _dp_flushes=0
    _dp_ticks=0
    while [ "$_dp_flushes" -lt 6 ] && [ "$_dp_ticks" -lt 120 ]; do
        /bin/sleep 5
        _dp_ticks=$((_dp_ticks + 1))
        if /usr/sbin/ioreg -l -r -c NativeGopDisplay -d 1 2>/dev/null | /usr/bin/grep -Eq '"sm8750-display-power" = (No|0)'; then
            /bin/sleep 10
            continue
        fi
        _dp_cur=$(/usr/sbin/ioreg -l -r -c Sm8750Dp -d 1 2>/dev/null | /usr/bin/grep -E '"BaldurDpState"|"BaldurDpLastActive"|"BaldurDpMode"' | /usr/bin/tr '\n' ';')
        if [ -n "$_dp_cur" ] && [ "$_dp_cur" != "$_dp_prev" ]; then
            case "$_dp_cur" in
                *'"BaldurDpState" = "idle"'*)
                    case "$_dp_cur" in
                        *'"BaldurDpLastActive"'*)
                            _dp_prev="$_dp_cur"
                            _dp_flushes=$((_dp_flushes + 1))
                            /bin/sleep 2
                            dump_diag "dp-hotplug-$_dp_flushes"
                            /bin/sleep 15
                            ;;
                        *)
                            _dp_prev="$_dp_cur"
                            ;;
                    esac
                    ;;
                *)
                    _dp_prev="$_dp_cur"
                    _dp_flushes=$((_dp_flushes + 1))
                    /bin/sleep 2
                    dump_diag "dp-hotplug-$_dp_flushes"
                    /bin/sleep 15
                    ;;
            esac
        fi
    done
) </dev/null >/dev/null 2>&1 &
"""
    p_sh = SEED_DIR / "firstboot.sh"
    p_sh.write_text(firstboot_sh, encoding="utf-8")
    os.chmod(p_sh, 0o755)
    add(p_sh, "opt/baldur/firstboot.sh", 0o755)

    # 10b. Event-driven root power-action helper triggered by launchd WatchPaths (0 Hz idle wakeups,
    # replacing the former 0.5 s /tmp polling loop in firstboot.sh) with symlink safety checks.
    power_helper_sh = """#!/bin/sh
if [ -f /tmp/baldur-reboot-now ] && [ ! -L /tmp/baldur-reboot-now ]; then
    /bin/rm -f /tmp/baldur-reboot-now /tmp/baldur-power-req
    /bin/sync
    /sbin/reboot
    exit 0
fi
if [ -f /tmp/baldur-power-req ] && [ ! -L /tmp/baldur-power-req ]; then
    act=$(/bin/cat /tmp/baldur-power-req 2>/dev/null | /usr/bin/tr -d ' \r\n')
    /bin/rm -f /tmp/baldur-power-req
    case "$act" in
        reboot-android|reboot|reboot-now)
            /bin/sync
            /sbin/reboot
            ;;
        force-slot-a-reboot)
            if [ ! -L /tmp/baldur-osk-0.log ]; then
                /opt/baldur/libexec/baldur-osk --reboot-android >>/tmp/baldur-osk-0.log 2>&1 || :
            else
                /opt/baldur/libexec/baldur-osk --reboot-android >/dev/null 2>&1 || :
            fi
            ;;
        shutdown)
            /bin/sync
            /sbin/shutdown -h now
            ;;
        screenlock-off)
            if [ ! -L /tmp/baldur-osk-0.log ]; then
                /opt/baldur/libexec/baldur-osk --root-screenlock off >>/tmp/baldur-osk-0.log 2>&1 || :
            else
                /opt/baldur/libexec/baldur-osk --root-screenlock off >/dev/null 2>&1 || :
            fi
            ;;
        screenlock-restore:*)
            _sl_mode="${act#screenlock-restore:}"
            case "$_sl_mode" in
                immediate|[0-9]|[0-9][0-9]|[0-9][0-9][0-9]|[0-9][0-9][0-9][0-9]|[0-9][0-9][0-9][0-9][0-9])
                    if [ ! -L /tmp/baldur-osk-0.log ]; then
                        /opt/baldur/libexec/baldur-osk --root-screenlock "$_sl_mode" >>/tmp/baldur-osk-0.log 2>&1 || :
                    else
                        /opt/baldur/libexec/baldur-osk --root-screenlock "$_sl_mode" >/dev/null 2>&1 || :
                    fi
                    ;;
            esac
            ;;
        grant-mic-tcc)
            if [ -x /opt/baldur/bin/baldur-voice-model ]; then
                if [ ! -L /tmp/baldur-osk-0.log ]; then
                    /opt/baldur/bin/baldur-voice-model grant-mic >>/tmp/baldur-osk-0.log 2>&1 || :
                else
                    /opt/baldur/bin/baldur-voice-model grant-mic >/dev/null 2>&1 || :
                fi
            fi
            ;;
    esac
fi
"""
    p_ph = SEED_DIR / "power-helper.sh"
    p_ph.write_text(power_helper_sh, encoding="utf-8")
    os.chmod(p_ph, 0o755)
    add(p_ph, "opt/baldur/power-helper.sh", 0o755)

    power_helper_plist = """<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key><string>com.baldur.power-helper</string>
    <key>ProgramArguments</key>
    <array>
        <string>/bin/sh</string>
        <string>/opt/baldur/power-helper.sh</string>
    </array>
    <key>WatchPaths</key>
    <array>
        <string>/private/tmp/baldur-reboot-now</string>
        <string>/private/tmp/baldur-power-req</string>
    </array>
    <key>ThrottleInterval</key><integer>1</integer>
    <key>StandardOutPath</key><string>/dev/null</string>
    <key>StandardErrorPath</key><string>/dev/null</string>
</dict>
</plist>
"""
    p_ph_ld = SEED_DIR / "com.baldur.power-helper.plist"
    p_ph_ld.write_text(power_helper_plist, encoding="utf-8")
    os.chmod(p_ph_ld, 0o644)
    add(p_ph_ld, "System/Library/LaunchDaemons/com.baldur.power-helper.plist", 0o644)

    # 10c. One-shot APFS container auto-expander: when NativeRamBlock auto-grew the underlying
    # SHNGDATA system disk (v1 -> v2) to fill a larger UFS `macos` partition (e.g. 200G/512G/700G),
    # detect trailing free GPT space (>= 512 MiB) after the root APFS physical store and grow the
    # container online with `diskutil apfs resizeContainer <diskXsY> 0`.
    auto_expand_sh = """#!/bin/sh
LOG="/private/var/log/baldur-auto-expand.log"
say() {
    printf '[%s] %s\\n' "$(/bin/date '+%Y-%m-%d %H:%M:%S')" "$*" >> "$LOG" 2>&1 || :
}

BOOTARGS="$(/usr/sbin/sysctl -n kern.bootargs 2>/dev/null) $(/usr/sbin/sysctl -n kern.baldur_bootargs 2>/dev/null)"
case " $BOOTARGS " in
    *" baldur-auto-grow=0 "*)
        say "disabled by baldur-auto-grow=0"
        exit 0
        ;;
esac

# Wait for diskmanagementd / diskutil to become responsive after boot.
DATA_CONT=""
PHYS_STORE=""
_try=0
while [ "$_try" -lt 20 ]; do
    _try=$((_try + 1))
    DATA_CONT=$(/usr/sbin/diskutil info -plist /System/Volumes/Data 2>/dev/null | /usr/bin/plutil -extract ParentWholeDisk raw - 2>/dev/null || true)
    if [ -n "$DATA_CONT" ]; then
        PHYS_STORE=$(/usr/sbin/diskutil info -plist "$DATA_CONT" 2>/dev/null | /usr/bin/plutil -extract APFSPhysicalStores.0.APFSPhysicalStore raw - 2>/dev/null || true)
        if [ -z "$PHYS_STORE" ]; then
            PHYS_STORE=$(/usr/sbin/diskutil info -plist "$DATA_CONT" 2>/dev/null | /usr/bin/plutil -extract APFSPhysicalStores.0.DeviceIdentifier raw - 2>/dev/null || true)
        fi
        if [ -z "$PHYS_STORE" ]; then
            PHYS_STORE=$(/usr/sbin/diskutil apfs list "$DATA_CONT" 2>/dev/null | /usr/bin/awk '/APFS Physical Store/{print $NF; exit}')
        fi
        [ -n "$PHYS_STORE" ] && break
    fi
    /bin/sleep 2
done

if [ -z "$PHYS_STORE" ]; then
    say "could not resolve root APFS physical store (DATA_CONT=$DATA_CONT); skipping"
    exit 0
fi

WHOLE_DISK=$(/usr/sbin/diskutil info -plist "$PHYS_STORE" 2>/dev/null | /usr/bin/plutil -extract ParentWholeDisk raw - 2>/dev/null || true)
PART_SIZE=$(/usr/sbin/diskutil info -plist "$PHYS_STORE" 2>/dev/null | /usr/bin/plutil -extract TotalSize raw - 2>/dev/null || true)
PART_OFF=$(/usr/sbin/diskutil info -plist "$PHYS_STORE" 2>/dev/null | /usr/bin/plutil -extract PartitionMapPartitionOffset raw - 2>/dev/null || true)
WHOLE_SIZE=$(/usr/sbin/diskutil info -plist "$WHOLE_DISK" 2>/dev/null | /usr/bin/plutil -extract TotalSize raw - 2>/dev/null || true)

case "$WHOLE_SIZE:$PART_SIZE:$PART_OFF" in
    ''|*[^0-9:]*)
        say "non-numeric geometry for $PHYS_STORE on $WHOLE_DISK (whole=$WHOLE_SIZE part=$PART_SIZE off=$PART_OFF); skipping"
        exit 0
        ;;
esac

if [ -z "$WHOLE_DISK" ] || [ "$WHOLE_SIZE" -le 0 ] || [ "$PART_SIZE" -le 0 ] || [ "$PART_OFF" -le 0 ]; then
    say "invalid geometry for $PHYS_STORE on $WHOLE_DISK (whole=$WHOLE_SIZE part=$PART_SIZE off=$PART_OFF); skipping"
    exit 0
fi

PART_END=$((PART_OFF + PART_SIZE))
if [ "$PART_END" -ge "$WHOLE_SIZE" ]; then
    say "already full: $PHYS_STORE on $WHOLE_DISK (whole=$((WHOLE_SIZE / 1048576)) MiB, part=$((PART_SIZE / 1048576)) MiB)"
    exit 0
fi

TRAILING=$((WHOLE_SIZE - PART_END))
# Require >= 512 MiB of trailing free space (GPT tail + alignment headroom is ~1 MiB).
if [ "$TRAILING" -lt 536870912 ]; then
    say "already expanded: $PHYS_STORE on $WHOLE_DISK (whole=$((WHOLE_SIZE / 1048576)) MiB, part=$((PART_SIZE / 1048576)) MiB, trailing=$((TRAILING / 1048576)) MiB)"
    exit 0
fi

say "detected $((TRAILING / 1048576)) MiB trailing free space after $PHYS_STORE on $WHOLE_DISK (whole=$((WHOLE_SIZE / 1048576)) MiB, part=$((PART_SIZE / 1048576)) MiB); resizing APFS container..."
if /usr/sbin/diskutil apfs resizeContainer "$PHYS_STORE" 0 >> "$LOG" 2>&1; then
    say "resizeContainer $PHYS_STORE succeeded"
    /usr/sbin/diskutil list "$WHOLE_DISK" >> "$LOG" 2>&1 || :
    /bin/df -h /System/Volumes/Data >> "$LOG" 2>&1 || :
else
    RC=$?
    say "resizeContainer $PHYS_STORE failed (rc=$RC); leaving existing container untouched"
fi
exit 0
"""
    p_ae = SEED_DIR / "auto-expand.sh"
    p_ae.write_text(auto_expand_sh, encoding="utf-8")
    os.chmod(p_ae, 0o755)
    add(p_ae, "opt/baldur/auto-expand.sh", 0o755)

    auto_expand_plist = """<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key><string>com.baldur.auto-expand</string>
    <key>ProgramArguments</key>
    <array>
        <string>/bin/sh</string>
        <string>/opt/baldur/auto-expand.sh</string>
    </array>
    <key>RunAtLoad</key><true/>
    <key>StandardOutPath</key><string>/private/var/log/baldur-auto-expand.log</string>
    <key>StandardErrorPath</key><string>/private/var/log/baldur-auto-expand.log</string>
</dict>
</plist>
"""
    p_ae_ld = SEED_DIR / "com.baldur.auto-expand.plist"
    p_ae_ld.write_text(auto_expand_plist, encoding="utf-8")
    os.chmod(p_ae_ld, 0o644)
    add(p_ae_ld, "System/Library/LaunchDaemons/com.baldur.auto-expand.plist", 0o644)

    # 11. LaunchDaemon plist (union-mounted into /System/Library/LaunchDaemons/)
    plist_xml = """<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key><string>com.baldur.firstboot</string>
    <key>ProgramArguments</key>
    <array>
        <string>/bin/sh</string>
        <string>/opt/baldur/firstboot.sh</string>
    </array>
    <key>RunAtLoad</key><true/>
    <key>AbandonProcessGroup</key><true/>
    <key>StandardOutPath</key><string>/dev/console</string>
    <key>StandardErrorPath</key><string>/dev/console</string>
</dict>
</plist>
"""
    p_ld = SEED_DIR / "com.baldur.firstboot.plist"
    p_ld.write_text(plist_xml, encoding="utf-8")
    os.chmod(p_ld, 0o644)
    add(p_ld, "System/Library/LaunchDaemons/com.baldur.firstboot.plist", 0o644)

    # 12. Built-in Retina HiDPI display override (Vendor 0x610, Product 0x8750 -> 1904x3040 8.8" 406 PPI).
    # 100% = native 1904x3040 (built-in), plus HiDPI 125%..250% (200% = 952x1520 pt recommended).
    # Mounted before launchd so WindowServer reads it on boot.
    panel_w, panel_h = 1904, 3040
    hidpi_modes = [
        struct.pack(">II", 2 * ((panel_w * 100 + pct // 2) // pct), 2 * ((panel_h * 100 + pct // 2) // pct))
        for pct in (125, 150, 175, 200, 225, 250)
    ]
    p_disp = SEED_DIR / "DisplayProductID-8750"
    p_disp.write_bytes(
        plistlib.dumps(
            {
                "DisplayVendorID": 0x610,
                "DisplayProductID": 0x8750,
                "DisplayProductName": "Lenovo Legion Y700",
                "IOGFlags": 4,
                "scale-resolutions": hidpi_modes,
            }
        )
    )
    os.chmod(p_disp, 0o644)
    add(p_disp, "Library/Displays/Contents/Resources/Overrides/DisplayVendorID-610/DisplayProductID-8750", 0o644)

    # 13. sm8750-rotated LaunchAgent (4-way IMU auto-rotation) + baldur-osk LaunchAgent (floating dark mini keyboard)
    rot_plist = SEED_DIR / "org.baldur.sm8750-rotated.plist"
    rot_xml = (XNU_KIT / "drivers/soc/sensors/Sm8750Rotate/daemon/org.baldur.sm8750-rotated.plist").read_text(encoding="utf-8")
    rot_xml = rot_xml.replace("/usr/local/libexec/sm8750-rotated", "/opt/baldur/libexec/sm8750-rotated")
    rot_plist.write_text(rot_xml, encoding="utf-8")
    os.chmod(rot_plist, 0o644)
    add(rot_plist, "System/Library/LaunchAgents/org.baldur.sm8750-rotated.plist", 0o644)
    add(ROOT / "tools/baldur-osk/org.baldur.osk.plist", "System/Library/LaunchAgents/org.baldur.osk.plist", 0o644)
    add(ROOT / "tools/baldur-pen/org.baldur.pen-bridge.plist", "System/Library/LaunchDaemons/org.baldur.pen-bridge.plist", 0o644)
    add(ROOT / "tools/baldur-pen/baldur-pen.conf", "opt/baldur/etc/baldur-pen.conf", 0o644)

    # 13b. NativeMetal GUI session environment (match Apple Silicon: disable incomplete D24S8 so
    # Chromium/Electron/Skia apps such as QQ & Douyin use Depth32Float_Stencil8 instead of D24S8).
    nm_env_plist = SEED_DIR / "org.baldur.nativemetal-env.plist"
    nm_env_plist.write_bytes(
        plistlib.dumps(
            {
                "Label": "org.baldur.nativemetal-env",
                "ProgramArguments": ["/bin/launchctl", "setenv", "NM_A840_D24S8", "0"],
                "LimitLoadToSessionType": "Aqua",
                "RunAtLoad": True,
            }
        )
    )
    os.chmod(nm_env_plist, 0o644)
    add(nm_env_plist, "System/Library/LaunchAgents/org.baldur.nativemetal-env.plist", 0o644)

    # 14. WCN7860 Wi-Fi LaunchDaemons + airportd kick script (paths rewritten to /opt/baldur/libexec/)
    wifi_plists = [
        "org.baldur.wcn7860-firmware.plist",
        "org.baldur.sm8750-wifi-controls.plist",
        "org.baldur.sm8750-wifi-supplicant.plist",
        "org.baldur.sm8750-wifi-join.plist",
        "org.baldur.sm8750-airportd-kick.plist",
    ]
    for pname in wifi_plists:
        src_p = wifi_install / "Library/LaunchDaemons" / pname
        dst_p = SEED_DIR / pname
        txt = src_p.read_text(encoding="utf-8").replace("/usr/local/libexec/", "/opt/baldur/libexec/")
        if "StandardOutPath" not in txt:
            log_base = pname.removeprefix("org.baldur.").removesuffix(".plist")
            log_path = f"/private/var/log/{log_base}.log"
            head, sep, tail = txt.rpartition("</dict>")
            if sep:
                txt = (
                    head
                    + f"\t<key>StandardOutPath</key><string>{log_path}</string>\n"
                    + f"\t<key>StandardErrorPath</key><string>{log_path}</string>\n"
                    + sep
                    + tail
                )
        dst_p.write_text(txt, encoding="utf-8")
        os.chmod(dst_p, 0o644)
        add(dst_p, f"System/Library/LaunchDaemons/{pname}", 0o644)
    kick_src = wifi_install / "usr/local/libexec/sm8750-airportd-kick"
    kick_dst = SEED_DIR / "sm8750-airportd-kick"
    kick_txt = kick_src.read_text(encoding="utf-8").replace(
        'case " $(/usr/sbin/sysctl -n kern.bootargs) " in\n  *" sm8750-wifi-native-boot=1 "*) ;;',
        'case " $(/usr/sbin/sysctl -n kern.bootargs) machdep=$(/usr/sbin/sysctl -n machdep.sm8750_wifi_native_boot 2>/dev/null) " in\n  *" sm8750-wifi-native-boot=1 "*|*" machdep=1 "*) ;;',
    )
    kick_dst.write_text(kick_txt, encoding="utf-8")
    os.chmod(kick_dst, 0o755)
    add(kick_dst, "opt/baldur/libexec/sm8750-airportd-kick", 0o755)

    add(ROOT / "tools/baldur-qq-compat.sh", "opt/baldur/bin/baldur-qq", 0o755)
    add(ROOT / "tools/baldur-compat-fix.sh", "opt/baldur/bin/baldur-compat-fix", 0o755)
    add(ROOT / "tools/baldur-osk/baldur-voice-model.sh", "opt/baldur/bin/baldur-voice-model", 0o755)

    # 15. In-macOS OTA updater CLI (baldur-update); LaunchDaemon plist is added in main() only when baldur-updated binary is present
    upd_script = ROOT / "tools/baldur-update/baldur_update.py"
    if upd_script.is_file():
        add(upd_script, "opt/baldur/libexec/baldur-update", 0o755)

    return files


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument(
        "--xnu-output", type=Path,
        help="Use Wi-Fi and the required signed video service from this xnu-kit build output",
    )
    ap.add_argument(
        "--guest-release",
        default=os.environ.get("BALDUR_GUEST_RELEASE", DEFAULT_GUEST_RELEASE),
        help=(
            "Guest Linux kernel release passed to build_volumes.py "
            f"(env: BALDUR_GUEST_RELEASE, default: {DEFAULT_GUEST_RELEASE})"
        ),
    )
    args = ap.parse_args()
    guest_release = args.guest_release

    xnu_output = args.xnu_output.resolve() if args.xnu_output else ROOT / "build/xnu-sm8850"
    wifi_install = xnu_output / "wifi/install"
    seed_files = build_seed_files(wifi_install)

    metal = FW / "metal-addon/GPUBundles"
    wifi_fw_dir = FW / "WCN7860" if (FW / "WCN7860").is_dir() else (XNU_KIT / "firmware/vendor/baldur/WCN7860")
    wifi_fw_names = (
        "amss20.bin",
        "phy_ucode20.elf",
        "aux_ucode20.elf",
        "bdwlan.elf",
        "regdb.bin",
        "qdss_trace_config_v2.cfg",
    )
    wifi_bins = (
        "wcn7860-firmware",
        "sm8750-wifi-controls",
        "sm8750-wifi-supplicant",
        "sm8750-wifi-join",
    )
    base_files = [
        (metal / "NMAdrenoMetal.bundle/Contents/Info.plist",
         "System/Library/Extensions/NMAdrenoMetal.bundle/Contents/Info.plist", 0o644),
        (metal / "NMAdrenoMetal.bundle/Contents/MacOS/NMAdrenoMetal",
         "System/Library/Extensions/NMAdrenoMetal.bundle/Contents/MacOS/NMAdrenoMetal", 0o755),
        (metal / "NMAdrenoMetal.bundle/Contents/_CodeSignature/CodeResources",
         "System/Library/Extensions/NMAdrenoMetal.bundle/Contents/_CodeSignature/CodeResources", 0o644),
        (metal / "NativeAdrenoMetal.publish",
         "System/Library/Extensions/NativeAdrenoMetal.publish", 0o644),
        (FW / "touch/novatek_ts_fw.bin",
         "Library/Firmware/novatek/novatek_ts_fw.bin", 0o644),
        (FW / "userland/sm8750-rotated",
         "opt/baldur/libexec/sm8750-rotated", 0o755),
        (FW / "userland/baldur-osk",
         "opt/baldur/libexec/baldur-osk", 0o755),
        *((wifi_install / "usr/local/libexec" / b, f"opt/baldur/libexec/{b}", 0o755) for b in wifi_bins),
        *((wifi_fw_dir / f, f"Library/Firmware/WCN7860/{f}", 0o644) for f in wifi_fw_names),
    ]
    pen_bridge_bin = FW / "userland/baldur-pen-bridge"
    if pen_bridge_bin.is_file():
        base_files.append((pen_bridge_bin, "opt/baldur/libexec/baldur-pen-bridge", 0o755))
    elif args.xnu_output:
        raise SystemExit(f"Missing baldur-pen-bridge binary: {pen_bridge_bin}")
    pen_cli_bin = xnu_output / "utilities/install/usr/local/bin/baldur-pen"
    if pen_cli_bin.is_file():
        base_files.append((pen_cli_bin, "opt/baldur/bin/baldur-pen", 0o755))
    project_mounts = [
        "System/Library/Extensions",
        "System/Library/LaunchDaemons",
        "System/Library/LaunchAgents",
        "Library/Firmware/novatek",
        "Library/Firmware/WCN7860",
        "Library/Displays/Contents/Resources/Overrides/DisplayVendorID-610",
        "opt/baldur",
    ]
    video_fw = FW / "video/vpu40_2v.mbn"
    if video_fw.is_file():
        base_files.append((video_fw, "Library/Firmware/Sm8750Video/vpu40_2v.mbn", 0o644))
        project_mounts.append("Library/Firmware/Sm8750Video")
    # Explicit builds must stage the exact bundle used to generate the TrustCache.
    # Standalone builds without --xnu-output can still use a pre-staged bundle or omit it.
    bundle_path = Path("System/Library/Video/Plug-Ins/BaldurVideoService.bundle")
    built_service = xnu_output / "utilities/install" / bundle_path
    video_service_candidates = (built_service,) if args.xnu_output else (
        FW / "video/install" / bundle_path,
        FW / "video/BaldurVideoService.bundle",
        built_service,
    )
    video_service = next(
        (
            bundle for bundle in video_service_candidates
            if (bundle / "Contents/MacOS/BaldurVideoService").is_file()
            and (bundle / "Contents/Info.plist").is_file()
        ),
        None,
    )
    if args.xnu_output and (video_service is None or not (video_service / "Contents/_CodeSignature/CodeResources").is_file()):
        raise SystemExit(f"Missing or incomplete video service bundle: {built_service}")
    if video_service is not None:
        for src in sorted(p for p in video_service.rglob("*") if p.is_file()):
            rel = src.relative_to(video_service)
            mode = 0o755 if rel.parent.name == "MacOS" else 0o644
            base_files.append((src, (bundle_path / rel).as_posix(), mode))
        project_mounts.append(bundle_path.parent.as_posix())
    audio_fw = FW / "audio/aw882xx_acf.bin"
    if audio_fw.is_file():
        base_files.append((audio_fw, "Library/Firmware/BaldurAudio/aw882xx_acf.bin", 0o644))
        project_mounts.append("Library/Firmware/BaldurAudio")
    updated_bin = FW / "userland/baldur-updated"
    upd_plist = ROOT / "tools/baldur-update/com.baldur.updated.plist"
    if updated_bin.is_file():
        base_files.append((updated_bin, "opt/baldur/libexec/baldur-updated", 0o755))
        if upd_plist.is_file():
            base_files.append((upd_plist, "System/Library/LaunchDaemons/com.baldur.updated.plist", 0o644))

    camera = FW / "camera/install"
    extension = "usr/local/libexec/BaldurCameraExtension.systemextension"
    if (camera / extension).is_dir():
        for tool in ("baldur-torch", "baldur-camera"):
            base_files.append((camera / "usr/local/bin" / tool, f"opt/baldur/bin/{tool}", 0o755))
        for src in sorted(p for p in (camera / extension).rglob("*") if p.is_file()):
            rel = src.relative_to(camera / "usr/local/libexec")
            base_files.append((src, f"opt/baldur/libexec/{rel}", 0o755 if rel.parent.name == "MacOS" else 0o644))
        plist = SEED_DIR / "org.baldur.camera.extension.plist"
        plist.write_text((camera / "Library/LaunchDaemons" / plist.name).read_text(encoding="utf-8")
                         .replace("/usr/local/libexec/", "/opt/baldur/libexec/"), encoding="utf-8")
        os.chmod(plist, 0o644)
        base_files.append((plist, f"System/Library/LaunchDaemons/{plist.name}", 0o644))

    all_files = base_files + seed_files
    mounts_toml = ", ".join(f'"{m}"' for m in project_mounts)
    lines = [
        f"project_mounts = [{mounts_toml}]",
        "",
    ]
    for src, dst, mode in all_files:
        assert src.is_file(), f"Missing {src}"
        lines.append("[[file]]")
        lines.append('"volume" = "Project"')
        lines.append(f'"source" = "{src}"')
        lines.append(f'"path" = "{dst}"')
        lines.append(f'"mode" = {mode}')
        lines.append("")

    proj_toml = FW / "project.toml"
    proj_toml.write_text("\n".join(lines), encoding="utf-8")
    print(f"Wrote {proj_toml} ({len(all_files)} files)")

    # Rebuild scratch-project.img using xnu-kit/image/build_volumes.py
    work_dir = FW / "project-work"
    for f in ("project.img", "scratch-project.img", "Project.log", "Project-verify.log"):
        p = work_dir / f
        if p.exists():
            p.unlink()
    guest_kernel = work_dir / f"tools/guest-{guest_release}/boot/vmlinuz-{guest_release}"
    cmd = [
        sys.executable,
        str(XNU_KIT / "image/build_volumes.py"),
        "Project",
        "/tmp",
        str(work_dir),
        "--recipe", str(proj_toml),
        "--release", guest_release,
        "--kernel", str(guest_kernel),
    ]
    print("Running:", " ".join(cmd))
    subprocess.run(cmd, check=True)
    out_img = work_dir / "scratch-project.img"
    print(f"READY: {out_img} ({out_img.stat().st_size} bytes)")


if __name__ == "__main__":
    main()
