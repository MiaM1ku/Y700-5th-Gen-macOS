#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Apply or revert Baldur macOS app compatibility fixes:
#   1. NMAdrenoMetal.cache/air-v3 shard subdirectory permissions (1777)
#   2. Preview.app CoreImage runtime Metal header shim
#   3. Touch tap menu fix (NSMouseEmulationPostsMouseMoved=false; true for AskLink)
#   4. ~/Applications/QQ 兼容启动.app launcher wrapper (uses /opt/baldur/bin/baldur-qq)
set -eu

PATH=/usr/bin:/bin:/usr/sbin:/sbin
export PATH

MODE="apply"
TARGET_USER="${BALDUR_USER:-baldur}"
TARGET_UID="${BALDUR_UID:-501}"
TARGET_GID="${BALDUR_GID:-20}"
USER_HOME="${BALDUR_HOME:-}"

while [ $# -gt 0 ]; do
    case "$1" in
        --boot)
            MODE="boot"
            shift
            ;;
        --apply)
            MODE="apply"
            shift
            ;;
        --revert-touch)
            MODE="revert-touch"
            shift
            ;;
        --status)
            MODE="status"
            shift
            ;;
        --user)
            [ $# -ge 2 ] || { echo "baldur-compat-fix: --user requires a username" >&2; exit 2; }
            TARGET_USER="$2"
            shift 2
            ;;
        --home)
            [ $# -ge 2 ] || { echo "baldur-compat-fix: --home requires a directory" >&2; exit 2; }
            USER_HOME="$2"
            shift 2
            ;;
        --help|-h)
            cat <<'EOF'
Usage: baldur-compat-fix [--apply | --boot | --revert-touch | --status] [--user NAME] [--home DIR]

Applies idempotent compatibility fixes for Y700 5th Gen (baldur) macOS:
  - Ensures NMAdrenoMetal AIR shader cache directories (tmp/system/user fallback) are writable
    (opt-out: BALDUR_COMPAT_SKIP_CACHE=1)
  - Installs Preview.app CoreImage Metal header shim when Preview container exists
  - Sets NSMouseEmulationPostsMouseMoved=false (keeping true for com.asklink.AskLink)
  - Creates ~/Applications/QQ 兼容启动.app when /Applications/QQ.app is installed
  - Reports read-only --status for AIR cache, baldur-pen-bridge TCC, Sm8750Video zc-hits, and app GPU compat
EOF
            exit 0
            ;;
        *)
            echo "baldur-compat-fix: unknown option: $1" >&2
            exit 2
            ;;
    esac
done

IS_ROOT=0
if [ "$(id -u)" = "0" ]; then
    IS_ROOT=1
    if [ -z "$USER_HOME" ]; then
        USER_HOME="/Users/$TARGET_USER"
    fi
    if _id_u=$(id -u "$TARGET_USER" 2>/dev/null); then
        TARGET_UID="$_id_u"
    fi
    if _id_g=$(id -g "$TARGET_USER" 2>/dev/null); then
        TARGET_GID="$_id_g"
    fi
else
    TARGET_USER=$(id -un 2>/dev/null || echo "$TARGET_USER")
    TARGET_UID=$(id -u)
    TARGET_GID=$(id -g)
    if [ -z "$USER_HOME" ]; then
        USER_HOME="$HOME"
    fi
fi

say() {
    printf 'baldur-compat-fix: %s\n' "$*"
}

fix_owner() {
    if [ "$IS_ROOT" = "1" ]; then
        /usr/sbin/chown -h "$TARGET_UID:$TARGET_GID" "$@" 2>/dev/null || :
    fi
}

fix_owner_rec() {
    if [ "$IS_ROOT" = "1" ]; then
        /usr/sbin/chown -R "$TARGET_UID:$TARGET_GID" "$@" 2>/dev/null || :
    fi
}

# 1. NMAdrenoMetal AIR shader cache directories + shard subdirectory permissions
#    Opt-out: BALDUR_COMPAT_SKIP_CACHE=1
repair_air_shard_dir() {
    _root="$1"
    _air="$_root/air-v3"
    _mode="$2"
    _own_user="$3"
    mkdir -p "$_air" 2>/dev/null || return 1
    chmod "$_mode" "$_root" "$_air" 2>/dev/null || :
    if [ "$_own_user" = "1" ]; then
        fix_owner "$_root" "$_air"
        find "$_air" -maxdepth 1 -type d -exec chmod "$_mode" {} + 2>/dev/null || :
        fix_owner_rec "$_root"
    else
        find "$_air" -maxdepth 1 -type d -exec chmod "$_mode" {} + 2>/dev/null || :
    fi
    return 0
}

fix_metal_cache() {
    if [ "${BALDUR_COMPAT_SKIP_CACHE:-0}" = "1" ]; then
        say "skipping AIR shader cache repair (BALDUR_COMPAT_SKIP_CACHE=1)"
        return 0
    fi

    # 1a. Primary runtime shared AIR cache (/private/var/tmp/NMAdrenoMetal.cache/air-v3)
    _tmp_cache="${BALDUR_METAL_TMP_CACHE:-/private/var/tmp/NMAdrenoMetal.cache}"
    repair_air_shard_dir "$_tmp_cache" 1777 0 || :

    # 1b. System GPUBundles AIR cache (/Library/GPUBundles/NMAdrenoMetal.cache/air-v3)
    #     Only attempt when parent /Library/GPUBundles exists and is writable.
    _sys_cache="${BALDUR_METAL_SYS_CACHE:-/Library/GPUBundles/NMAdrenoMetal.cache}"
    _sys_parent=$(dirname "$_sys_cache")
    if [ -d "$_sys_parent" ] && [ -w "$_sys_parent" ]; then
        repair_air_shard_dir "$_sys_cache" 1777 0 || :
    fi

    # 1c. Per-user shared Metal & AIR fallback caches (mode 0700 required by SharedShaderCache.h)
    if [ -n "$USER_HOME" ] && [ -d "$USER_HOME" ]; then
        _ucaches="$USER_HOME/Library/Caches"
        if mkdir -p "$_ucaches/org.baldur.metal/ir3" 2>/dev/null; then
            chmod 700 "$_ucaches/org.baldur.metal" "$_ucaches/org.baldur.metal/ir3" 2>/dev/null || :
            fix_owner "$_ucaches"
            fix_owner_rec "$_ucaches/org.baldur.metal"
        fi
        repair_air_shard_dir "$_ucaches/NMAdrenoMetal.cache" 700 1 || :
    fi
}

# 2. Preview.app CoreImage runtime Metal header compatibility shim
PREVIEW_SYS_HDR="/System/Library/Frameworks/CoreImage.framework/Versions/A/Headers/CIKernelMetalLib.h"
PREVIEW_PRIV_HASH="a92af79b0bcaa63db58192a7b9954f11a60ba2f76fddf404677622416bfdca5a"

file_sha256() {
    if command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$1" 2>/dev/null | cut -c1-64
    elif command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" 2>/dev/null | cut -c1-64
    else
        echo ""
    fi
}

fix_preview_coreimage() {
    [ -f "$PREVIEW_SYS_HDR" ] || return 0
    _pdata="$USER_HOME/Library/Containers/com.apple.Preview/Data"
    [ -d "$_pdata" ] && [ ! -L "$_pdata" ] || return 0

    _head="$_pdata/CIKernelMetalLib.h"
    _priv="$_pdata/CIKernelMetalLibPrivate.h"

    if [ ! -e "$_head" ] && [ ! -L "$_head" ]; then
        if /bin/ln -s "$PREVIEW_SYS_HDR" "$_head" 2>/dev/null; then
            fix_owner "$_head"
            say "installed Preview CIKernelMetalLib.h symlink"
        fi
    fi

    if [ ! -e "$_priv" ] && [ ! -L "$_priv" ]; then
        _tmp="$_pdata/.baldur-preview.$$"
        (
            umask 077
            cat >"$_tmp" <<'HEADER'
// baldur: only accept the declarations already embedded by the Core Image runtime.
#if !defined(CIKERNELMETALLIB_H) || !defined(CIKERNELMETALLIBPRIVATE_H)
#error Missing embedded Core Image runtime headers
#endif
#ifndef __BUILDING_RUNTIME_COMPILE_HEADER__
#define __BUILDING_RUNTIME_COMPILE_HEADER__ 1
#endif
#ifndef _BUILDING_CORE_IMAGE_LIB_
#define _BUILDING_CORE_IMAGE_LIB_ 1
#endif
HEADER
        ) || { /bin/rm -f "$_tmp" 2>/dev/null || :; return 0; }
        /bin/chmod 600 "$_tmp" 2>/dev/null || :
        fix_owner "$_tmp"
        if /bin/ln "$_tmp" "$_priv" 2>/dev/null; then
            /bin/rm -f "$_tmp" 2>/dev/null || :
            say "installed Preview CIKernelMetalLibPrivate.h shim"
        else
            /bin/rm -f "$_tmp" 2>/dev/null || :
        fi
    fi
}

# 3. Touch tap menu fix (NSMouseEmulationPostsMouseMoved)
#    Never overwrites a user-modified key with a different value.
apply_touch_key() {
    _domain="$1"
    _want="$2"   # 0 or 1
    _action="$3" # set or revert
    _key="NSMouseEmulationPostsMouseMoved"
    _plist=""

    if [ "$_domain" = "-g" ]; then
        if [ "$IS_ROOT" = "1" ]; then
            _plist="$USER_HOME/Library/Preferences/.GlobalPreferences.plist"
            _scope="$USER_HOME/Library/Preferences/.GlobalPreferences"
        else
            _scope="-g"
        fi
    else
        _dir="$USER_HOME/Library/Containers/$_domain/Data/Library/Preferences"
        _plist="$_dir/$_domain.plist"
        [ -f "$_plist" ] && [ ! -L "$_plist" ] || return 0
        _scope="$_plist"
    fi

    if _have=$(/usr/bin/defaults read "$_scope" "$_key" 2>/dev/null); then
        if [ "$_action" = "revert" ]; then
            if [ "$_have" = "$_want" ]; then
                /usr/bin/defaults delete "$_scope" "$_key" 2>/dev/null || :
                if [ -n "$_plist" ] && [ -f "$_plist" ]; then
                    fix_owner "$_plist"
                fi
                say "reverted $_domain $_key"
            fi
        fi
        return 0
    fi

    [ "$_action" = "set" ] || return 0
    if [ "$_want" = "1" ]; then
        _flag="true"
    else
        _flag="false"
    fi
    if /usr/bin/defaults write "$_scope" "$_key" -bool "$_flag" 2>/dev/null; then
        if [ -n "$_plist" ] && [ -f "$_plist" ]; then
            fix_owner "$_plist"
            if [ "$_domain" = "-g" ]; then
                /bin/chmod 644 "$_plist" 2>/dev/null || :
            else
                /bin/chmod 600 "$_plist" 2>/dev/null || :
            fi
        fi
        say "set $_domain $_key=$_flag"
    fi
}

fix_touch_menus() {
    _action="$1"
    _marker="$USER_HOME/Library/Preferences/.baldur_touch_menu_v1"
    if [ "$MODE" = "boot" ] && [ "$_action" = "set" ] && [ -f "$_marker" ]; then
        return 0
    fi
    if [ ! -d "$USER_HOME/Library/Preferences" ]; then
        return 0
    fi
    for _dom in -g com.tencent.qq com.bytedance.douyin.desktop com.soda.music; do
        apply_touch_key "$_dom" 0 "$_action"
    done
    apply_touch_key "com.asklink.AskLink" 1 "$_action"

    if [ "$_action" = "set" ]; then
        /usr/bin/touch "$_marker" 2>/dev/null || :
        fix_owner "$_marker"
    elif [ "$_action" = "revert" ]; then
        /bin/rm -f "$_marker" 2>/dev/null || :
    fi
}

# 4. Create ~/Applications/QQ 兼容启动.app when /Applications/QQ.app is installed
fix_qq_launcher() {
    _qq_app="${BALDUR_QQ_APP:-/Applications/QQ.app}"
    [ -d "$_qq_app" ] || return 0
    [ -d "$USER_HOME" ] || return 0

    _apps_dir="$USER_HOME/Applications"
    _bundle="$_apps_dir/QQ 兼容启动.app"
    _plist="$_bundle/Contents/Info.plist"
    _exec="$_bundle/Contents/MacOS/baldur-qq"
    _res="$_bundle/Contents/Resources"

    # Do not overwrite an existing non-baldur app bundle.
    if [ -e "$_bundle" ]; then
        if [ ! -f "$_plist" ] || ! /usr/bin/grep -Fq "org.baldur.qq-compat" "$_plist" 2>/dev/null; then
            return 0
        fi
    fi

    /bin/mkdir -p "$_bundle/Contents/MacOS" "$_res" 2>/dev/null || return 0
    cat >"$_plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleExecutable</key><string>baldur-qq</string>
    <key>CFBundleIdentifier</key><string>org.baldur.qq-compat</string>
    <key>CFBundleName</key><string>QQ 兼容启动</string>
    <key>CFBundleDisplayName</key><string>QQ 兼容启动</string>
    <key>CFBundlePackageType</key><string>APPL</string>
    <key>CFBundleIconFile</key><string>icon.icns</string>
    <key>CFBundleVersion</key><string>1</string>
    <key>LSUIElement</key><true/>
</dict>
</plist>
PLIST
    cat >"$_exec" <<'SCRIPT'
#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
exec /opt/baldur/bin/baldur-qq "$@"
SCRIPT
    /bin/chmod 644 "$_plist" 2>/dev/null || :
    /bin/chmod 755 "$_exec" 2>/dev/null || :

    # Copy QQ's own icon locally at runtime if available (no third-party icon stored in repo).
    if [ ! -f "$_res/icon.icns" ]; then
        _icon_name=$(/usr/bin/defaults read "$_qq_app/Contents/Info" CFBundleIconFile 2>/dev/null || true)
        case "$_icon_name" in
            ""|*.icns) ;;
            *) _icon_name="${_icon_name}.icns" ;;
        esac
        for _cand in \
            "$_qq_app/Contents/Resources/$_icon_name" \
            "$_qq_app/Contents/Resources/icon.icns" \
            "$_qq_app/Contents/Resources/AppIcon.icns"; do
            if [ -n "$_cand" ] && [ -f "$_cand" ]; then
                /bin/cp "$_cand" "$_res/icon.icns" 2>/dev/null || :
                /bin/chmod 644 "$_res/icon.icns" 2>/dev/null || :
                break
            fi
        done
    fi

    fix_owner "$_apps_dir"
    fix_owner_rec "$_bundle"
    say "ensured $_bundle"
}

report_cache_dir() {
    _label="$1"
    _dir="$2"
    if [ -d "$_dir" ]; then
        _w="no"
        if [ -w "$_dir" ]; then
            _w="yes"
        fi
        _cnt=$(find "$_dir" -maxdepth 2 -type f 2>/dev/null | wc -l | tr -d ' ')
        _perm=$(ls -ld "$_dir" 2>/dev/null | awk '{print $1, $3 ":" $4}')
        echo "AIR cache [$_label]: present dir=$_dir writable=$_w entries=${_cnt:-0} perm=[${_perm:-?}]"
    else
        echo "AIR cache [$_label]: missing dir=$_dir writable=no entries=0"
    fi
}

show_status() {
    echo "=== Baldur Compat Status (home=$USER_HOME) ==="
    _pdata="$USER_HOME/Library/Containers/com.apple.Preview/Data"
    if [ -L "$_pdata/CIKernelMetalLib.h" ] && [ -f "$_pdata/CIKernelMetalLibPrivate.h" ]; then
        _h=$(file_sha256 "$_pdata/CIKernelMetalLibPrivate.h")
        echo "Preview CoreImage shim: installed (sha256=$_h expected=$PREVIEW_PRIV_HASH)"
    else
        echo "Preview CoreImage shim: not installed (container exists=$([ -d "$_pdata" ] && echo yes || echo no))"
    fi
    if command -v defaults >/dev/null 2>&1; then
        if [ "$IS_ROOT" = "1" ]; then
            _gval=$(defaults read "$USER_HOME/Library/Preferences/.GlobalPreferences" NSMouseEmulationPostsMouseMoved 2>/dev/null || echo "<unset>")
        else
            _gval=$(defaults read -g NSMouseEmulationPostsMouseMoved 2>/dev/null || echo "<unset>")
        fi
    else
        _gval="<defaults-unavailable>"
    fi
    echo "Touch menu NSMouseEmulationPostsMouseMoved (global): $_gval"
    if [ -d "$USER_HOME/Applications/QQ 兼容启动.app" ]; then
        echo "QQ compat launcher: installed ($USER_HOME/Applications/QQ 兼容启动.app)"
    else
        echo "QQ compat launcher: not installed (/Applications/QQ.app exists=$([ -d /Applications/QQ.app ] && echo yes || echo no))"
    fi

    # Read-only AIR shader cache diagnostics
    echo "AIR cache opt-out (BALDUR_COMPAT_SKIP_CACHE): ${BALDUR_COMPAT_SKIP_CACHE:-0}"
    _tmp_cache="${BALDUR_METAL_TMP_CACHE:-/private/var/tmp/NMAdrenoMetal.cache}"
    _sys_cache="${BALDUR_METAL_SYS_CACHE:-/Library/GPUBundles/NMAdrenoMetal.cache}"
    report_cache_dir "tmp-air-v3" "$_tmp_cache/air-v3"
    report_cache_dir "sys-air-v3" "$_sys_cache/air-v3"
    report_cache_dir "user-metal" "$USER_HOME/Library/Caches/org.baldur.metal"
    report_cache_dir "user-air-v3" "$USER_HOME/Library/Caches/NMAdrenoMetal.cache/air-v3"

    # Read-only baldur-pen-bridge TCC PostEvent diagnostic
    _pen_log="${BALDUR_PEN_LOG:-/var/log/baldur-pen-bridge.log}"
    if [ -f "$_pen_log" ]; then
        if grep -Fq "Missing kTCCServicePostEvent" "$_pen_log" 2>/dev/null; then
            echo "Pen bridge TCC (kTCCServicePostEvent): MISSING (grant Accessibility to baldur-pen-bridge in System Settings -> Privacy & Security)"
        elif grep -Fq "BALDUR_PEN_BRIDGE_READY" "$_pen_log" 2>/dev/null; then
            echo "Pen bridge TCC (kTCCServicePostEvent): ready (log=$_pen_log)"
        else
            echo "Pen bridge TCC (kTCCServicePostEvent): unknown (log=$_pen_log)"
        fi
    else
        echo "Pen bridge TCC (kTCCServicePostEvent): log not found ($_pen_log)"
    fi

    # Read-only Sm8750Video hardware decode/encode & zc-hits status
    _vstats=""
    if [ -n "${BALDUR_VIDEO_STATS_FILE:-}" ] && [ -f "${BALDUR_VIDEO_STATS_FILE:-}" ]; then
        _vstats=$(grep -m1 "baldur-video-stats" "$BALDUR_VIDEO_STATS_FILE" 2>/dev/null || true)
    elif command -v ioreg >/dev/null 2>&1; then
        _vstats=$(ioreg -rc Sm8750Video -w0 2>/dev/null | grep -m1 "baldur-video-stats" || true)
    fi
    if [ -n "$_vstats" ]; then
        _zc=$(printf '%s\n' "$_vstats" | sed -n 's/.*zc-hits=\([0-9][0-9]*\).*/\1/p')
        echo "Sm8750Video stats: $_vstats"
        echo "Sm8750Video zc-hits: ${_zc:-unknown}"
    else
        echo "Sm8750Video stats: unavailable (ioreg/Sm8750Video not present)"
    fi

    # Read-only productivity app GPU compatibility overview
    _apps_found=""
    for _app in "Google Chrome.app" "Visual Studio Code.app" "WeChat.app" "QQ.app"; do
        if [ -d "/Applications/$_app" ]; then
            _apps_found="${_apps_found:+$_apps_found, }$_app"
        fi
    done
    echo "Productivity apps detected: ${_apps_found:-none}"
    echo "Chromium/Electron GPU compat flags: --use-gl=angle --use-angle=metal --enable-gpu-rasterization"
}

case "$MODE" in
    boot|apply)
        fix_metal_cache
        fix_preview_coreimage
        fix_touch_menus set
        fix_qq_launcher
        ;;
    revert-touch)
        fix_touch_menus revert
        ;;
    status)
        show_status
        ;;
esac
