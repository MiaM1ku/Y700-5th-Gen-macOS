#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Patch, build, sign, and deploy Status Trio with AppleSmartBattery PowerTelemetryData support.
# Upstream contribution: https://github.com/fxxx23333/y700-gen5-macos-bugfixes
set -euo pipefail

if [ "$(id -u)" -ne 0 ]; then
  echo "请使用 sudo 运行本脚本，例如：sudo $0 /path/to/StatusTrio-repo" >&2
  exit 1
fi

if [ -z "${1:-}" ] || [ ! -d "$1" ]; then
  echo "用法: sudo $0 <StatusTrio源码仓库路径>" >&2
  exit 1
fi

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
PATCH_FILE="$SCRIPT_DIR/patches/status-trio-y700-power-telemetry.patch"
REPO="$(cd -- "$1" && pwd)"
APP="/Applications/Status Trio.app"
CONSOLE_USER="${SUDO_USER:-$(stat -f '%Su' /dev/console)}"
CONSOLE_HOME="$(dscl . -read "/Users/$CONSOLE_USER" NFSHomeDirectory | awk '{print $2}')"
BACKUP="$CONSOLE_HOME/Backups/Status Trio.orig.app"

if [ ! -d "$APP" ]; then
  echo "错误：未找到已安装的 $APP，请先安装原版 Status Trio.app。" >&2
  exit 1
fi

echo "==> [1/6] 应用 Y700 AppleSmartBattery 功耗遥测补丁"
cd "$REPO"
if git apply --check "$PATCH_FILE" 2>/dev/null; then
  sudo -u "$CONSOLE_USER" git apply "$PATCH_FILE"
  echo "补丁已应用"
elif git apply --reverse --check "$PATCH_FILE" 2>/dev/null; then
  echo "补丁已存在，跳过重复应用"
else
  echo "错误：补丁无法干净应用，请检查源码仓库状态。" >&2
  exit 1
fi

echo "==> [2/6] 使用完整版 Xcode 编译 Release 产物 (StatusTrioCore + StatusTrioPowerHelper)"
sudo -u "$CONSOLE_USER" swift build -c release --product StatusTrioCore
sudo -u "$CONSOLE_USER" swift build -c release --product StatusTrioPowerHelper
BIN_PATH="$(sudo -u "$CONSOLE_USER" swift build -c release --show-bin-path)"
SDK_VERSION="$(xcrun --sdk macosx --show-sdk-version)"

echo "==> [3/6] 首次备份原版 App 并停止运行中的进程"
mkdir -p "$CONSOLE_HOME/Backups"
if [ ! -d "$BACKUP" ]; then
  ditto "$APP" "$BACKUP"
  chown -R "$CONSOLE_USER:staff" "$BACKUP"
  echo "已备份原版至: $BACKUP"
fi
pkill -x StatusTrio 2>/dev/null || true
launchctl bootout system/com.lingsmbp.StatusTrio.PowerHelper 2>/dev/null || true
sleep 1

echo "==> [4/6] 替换核心库、启动器、资源包与 PowerHelper"
CORE_LIBRARY="$APP/Contents/Frameworks/libStatusTrioCore.dylib"
cp "$BIN_PATH/libStatusTrioCore.dylib" "$CORE_LIBRARY"
install_name_tool -id "@rpath/libStatusTrioCore.dylib" "$CORE_LIBRARY"
while IFS= read -r core_rpath; do
  case "$core_rpath" in
    @loader_path|/usr/lib/swift) ;;
    *) install_name_tool -delete_rpath "$core_rpath" "$CORE_LIBRARY" 2>/dev/null || true ;;
  esac
done < <(otool -l "$CORE_LIBRARY" | awk '$1 == "cmd" && $2 == "LC_RPATH" {rpath = 1} rpath && $1 == "path" { sub(/^[[:space:]]*path /, ""); sub(/ [(]offset [0-9]+[)]$/, ""); if (!seen[$0]++) print; rpath = 0 }')
if ! otool -l "$CORE_LIBRARY" | grep -Fq 'path @loader_path '; then
  install_name_tool -add_rpath '@loader_path' "$CORE_LIBRARY"
fi

CORE_MINOS="$(vtool -show-build "$CORE_LIBRARY" | awk '/^[[:space:]]*minos[[:space:]]/ && !seen++ {print $2}')"
[ -n "$CORE_MINOS" ] || CORE_MINOS="13.0"
xcrun vtool -set-build-version macos "$CORE_MINOS" "$SDK_VERSION" -replace -output "${CORE_LIBRARY}.vtool" "$CORE_LIBRARY"
mv "${CORE_LIBRARY}.vtool" "$CORE_LIBRARY"

xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min="$CORE_MINOS" -Os \
  -c "$REPO/Support/StatusTrioLauncher.c" -o /tmp/StatusTrioLauncher.o
xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min="$CORE_MINOS" \
  -Wl,-rpath,@executable_path/../Frameworks /tmp/StatusTrioLauncher.o \
  -L "$APP/Contents/Frameworks" -lStatusTrioCore -o "$APP/Contents/MacOS/StatusTrio"
rm -f /tmp/StatusTrioLauncher.o

rm -rf "$APP/Contents/Resources/StatusTrio_StatusTrioCore.bundle"
cp -R "$BIN_PATH/StatusTrio_StatusTrioCore.bundle" "$APP/Contents/Resources/"
cp "$BIN_PATH/StatusTrioPowerHelper" "$APP/Contents/Helpers/StatusTrioPowerHelper"
chmod 755 "$APP/Contents/MacOS/StatusTrio" "$APP/Contents/Helpers/StatusTrioPowerHelper" "$CORE_LIBRARY"

echo "==> [5/6] Ad-hoc 重签并校验签名"
codesign --force --sign - "$CORE_LIBRARY"
codesign --force --sign - --identifier StatusTrioPowerHelper "$APP/Contents/Helpers/StatusTrioPowerHelper"
codesign --force --sign - --identifier com.lingsmbp.StatusTrio "$APP"
codesign --verify --verbose=2 "$APP"

echo "==> [6/6] 无弹窗写入辅助功能授权、开启功率信息条并重启应用"
sudo -u "$CONSOLE_USER" defaults write com.lingsmbp.StatusTrio showsBatteryPowerInfoBar -bool true
bash "$SCRIPT_DIR/grant_tcc_no_reboot.sh" fix-status-trio
echo "全部完成！"
