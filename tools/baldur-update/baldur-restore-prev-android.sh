#!/system/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Android Root 端应急回滚脚本：当新版 macos_esp 启动失败并通过 tries=1 自动回退 Android 后，
# 将 macos_esp 中的 EFI/PREV/UniXNU 安全换回 EFI/UniXNU。
set -eu

ESP_DEV="/dev/block/by-name/macos_esp"
MNT="/data/local/tmp/baldur_esp_restore"

if [ "$(id -u)" -ne 0 ]; then
    echo "ERROR: 请以 root 权限运行 (su -c 'sh $0')" >&2
    exit 1
fi
if [ ! -e "$ESP_DEV" ]; then
    echo "ERROR: 未找到 $ESP_DEV" >&2
    exit 1
fi

mkdir -p "$MNT"
cleanup() {
    sync || true
    umount "$MNT" 2>/dev/null || true
    rmdir "$MNT" 2>/dev/null || true
}
trap cleanup EXIT

mount -t vfat -o rw "$ESP_DEV" "$MNT"

PREV="$MNT/EFI/PREV/UniXNU"
CUR="$MNT/EFI/UniXNU"
FAILED="$MNT/EFI/FAILED_UniXNU"

for f in kernel.macho kernel.macho.adt kernel.macho.trustcache scratch-disk.img; do
    if [ ! -s "$PREV/Payloads/$f" ]; then
        echo "ERROR: EFI/PREV/UniXNU 缺少必需文件 Payloads/$f，已中止恢复" >&2
        exit 1
    fi
done
if [ ! -s "$PREV/unixnu.toml" ]; then
    echo "ERROR: EFI/PREV/UniXNU 缺少 unixnu.toml，已中止恢复" >&2
    exit 1
fi

rm -rf "$FAILED"
if [ -d "$CUR" ]; then
    mv "$CUR" "$FAILED"
fi
if ! mv "$PREV" "$CUR"; then
    echo "ERROR: 恢复失败，正在还原原目录..." >&2
    if [ -d "$FAILED" ] && [ ! -d "$CUR" ]; then
        mv "$FAILED" "$CUR" || true
    fi
    exit 1
fi
if [ -d "$FAILED" ]; then
    mv "$FAILED" "$PREV" || true
fi
sync
echo "RESTORE_PREV_OK: 已将 EFI/PREV/UniXNU 恢复为当前主引导，可重新切入 macOS。"
