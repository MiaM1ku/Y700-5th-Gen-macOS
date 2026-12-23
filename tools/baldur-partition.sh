#!/system/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
#
# Lenovo Legion Tab Y700 5th Gen (TB-323FU / baldur)
# Safe zero-LBA-math Android-side UFS LUN0 dual-boot partitioner.
#
# Runs directly on rooted Android using the system's built-in /system/bin/sgdisk
# (no 9008 toolbox partition editor needed, no manual LBA calculations).
#
# Compatible with:
#   - Stock Lenovo ZUI  (15 protected partitions before userdata)
#   - ColorOS 17 port   (13 protected partitions before userdata)
#   - 256 GB and 512 GB UFS 4.1 SKUs (4096-byte logical sectors)
#
# Usage (from Windows CMD via adb):
#   1. Dry-run preview (default — makes NO changes):
#        adb push baldur-partition.sh /data/local/tmp/
#        adb shell "su -c 'sh /data/local/tmp/baldur-partition.sh'"
#   2. Execute split (auto-backs up GPT to /data/local/tmp/sda-gpt-backup.bin):
#        adb shell "su -c 'sh /data/local/tmp/baldur-partition.sh --apply'"
#   3. Custom macOS partition size in GiB (default 129 GiB to fit 128 GiB APFS + 4 MiB SHNGDATA):
#        adb shell "su -c 'sh /data/local/tmp/baldur-partition.sh --macos-gib 129 --apply'"
#   4. Revert macOS partitions back into userdata (dry-run by default; add --apply to write):
#        adb shell "su -c 'sh /data/local/tmp/baldur-partition.sh --revert'"
#        adb shell "su -c 'sh /data/local/tmp/baldur-partition.sh --revert --apply'"

set -eu

# All arithmetic uses 4096-byte sector units so values stay safely inside
# 32-bit signed integers even on Android mksh (max 2,147,483,647 sectors = 8 TiB).
SECTOR_BYTES=4096
SECTORS_PER_MIB=256        # 1 MiB / 4096
SECTORS_PER_GIB=262144     # 1 GiB / 4096
ALIGN_SECTORS=2048         # 8 MiB / 4096

GUID_USERDATA="1B81E7E6-F50D-419B-A739-2AEEF8DA3335"
GUID_ESP="C12A7328-F81F-11D2-BA4B-00A0C93EC93B"
GUID_NVRAM="7E0056A9-C6BC-4A77-BDBA-D5535F1C827B"
GUID_APFS="7C3457EF-0000-11AA-AA11-00306543ECAC"

DEVICE="/dev/block/sda"
BACKUP_PATH="/data/local/tmp/sda-gpt-backup.bin"
MACOS_GIB=129
ESP_MIB=1024
NVRAM_MIB=8
MIN_USERDATA_GIB=16
MODE="split"
APPLY=0
INPUT_FILE=""
SKIP_SLOT_CHECK=0

die() {
    echo "ERROR: $*" >&2
    exit 1
}

usage() {
    cat <<'EOF'
Usage: baldur-partition.sh [OPTIONS]

Options:
  --macos-gib <N>     macOS APFS partition size in GiB (default: 129; >= 129 required for 128 GiB prebuilt disk)
  --esp-mib <N>       macos_esp FAT32 size in MiB (default: 1024)
  --nvram-mib <N>     macos_nvram raw size in MiB (default: 8)
  --device <PATH>     Target LUN0 block device (default: /dev/block/sda)
  --backup <PATH>     GPT backup destination before write (default: /data/local/tmp/sda-gpt-backup.bin)
  --revert            Plan/execute removing macos_esp/macos_nvram/macos and expanding userdata back
  --apply             Actually modify the GPT (without --apply, script runs in safe dry-run mode)
  --input <FILE>      Offline dry-run test mode using captured `sgdisk --print` output (never writes)
  --skip-slot-check   Skip Android ro.boot.slot_suffix == _a check
  -h, --help          Show this help
EOF
}

is_uint() {
    case "$1" in
        ''|*[!0-9]*) return 1 ;;
        *) return 0 ;;
    esac
}

fmt_gib() {
    _s="$1"
    _whole=$((_s / SECTORS_PER_GIB))
    _rem=$((_s % SECTORS_PER_GIB))
    _tenths=$(((_rem * 10) / SECTORS_PER_GIB))
    echo "${_whole}.${_tenths}"
}

while [ $# -gt 0 ]; do
    case "$1" in
        --macos-gib)
            [ $# -ge 2 ] || die "--macos-gib requires an argument"
            MACOS_GIB="$2"
            shift 2
            ;;
        --esp-mib)
            [ $# -ge 2 ] || die "--esp-mib requires an argument"
            ESP_MIB="$2"
            shift 2
            ;;
        --nvram-mib)
            [ $# -ge 2 ] || die "--nvram-mib requires an argument"
            NVRAM_MIB="$2"
            shift 2
            ;;
        --device)
            [ $# -ge 2 ] || die "--device requires an argument"
            DEVICE="$2"
            shift 2
            ;;
        --backup)
            [ $# -ge 2 ] || die "--backup requires an argument"
            BACKUP_PATH="$2"
            shift 2
            ;;
        --revert)
            MODE="revert"
            shift
            ;;
        --apply)
            APPLY=1
            shift
            ;;
        --input)
            [ $# -ge 2 ] || die "--input requires a file path"
            INPUT_FILE="$2"
            shift 2
            ;;
        --skip-slot-check)
            SKIP_SLOT_CHECK=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            die "Unknown option: $1 (use --help)"
            ;;
    esac
done

is_uint "$MACOS_GIB" || die "--macos-gib must be a positive integer"
is_uint "$ESP_MIB" || die "--esp-mib must be a positive integer"
is_uint "$NVRAM_MIB" || die "--nvram-mib must be a positive integer"

if [ "$MODE" = "split" ]; then
    [ "$MACOS_GIB" -ge 65 ] || die "--macos-gib must be >= 65 (recommended: 129 for the 128 GiB prebuilt disk)"
    [ "$ESP_MIB" -ge 512 ] || die "--esp-mib must be >= 512 (default: 1024)"
    [ "$NVRAM_MIB" -ge 4 ] || die "--nvram-mib must be >= 4 (default: 8)"
fi

if [ -n "$INPUT_FILE" ]; then
    [ "$APPLY" -eq 0 ] || die "--apply cannot be used with --input offline test mode"
    [ -r "$INPUT_FILE" ] || die "Cannot read --input file: $INPUT_FILE"
    SGDISK_BIN="sgdisk"
    SGDISK_OUT="$(cat "$INPUT_FILE")"
else
    # Live Android device checks
    UID_NUM="$(id -u)"
    [ "$UID_NUM" -eq 0 ] || die "Must run as root on Android (use: adb shell \"su -c 'sh $0 ...'\")"

    if [ -x /system/bin/sgdisk ]; then
        SGDISK_BIN="/system/bin/sgdisk"
    elif command -v sgdisk >/dev/null 2>&1; then
        SGDISK_BIN="$(command -v sgdisk)"
    else
        die "sgdisk not found. Run this script inside rooted Android (not Recovery)."
    fi

    [ -b "$DEVICE" ] || die "Block device not found: $DEVICE"

    if [ "$SKIP_SLOT_CHECK" -eq 0 ] && command -v getprop >/dev/null 2>&1; then
        SLOT="$(getprop ro.boot.slot_suffix 2>/dev/null || true)"
        if [ -n "$SLOT" ] && [ "$SLOT" != "_a" ]; then
            die "Current active slot is '$SLOT', expected '_a' (Android). Switch to Slot A first."
        fi
    fi

    if command -v blockdev >/dev/null 2>&1; then
        DEV_SS="$(blockdev --getss "$DEVICE" 2>/dev/null || true)"
        if [ -n "$DEV_SS" ] && [ "$DEV_SS" -ne "$SECTOR_BYTES" ]; then
            die "Unexpected logical sector size on $DEVICE: $DEV_SS (expected $SECTOR_BYTES)"
        fi
    fi

    SGDISK_OUT="$("$SGDISK_BIN" --print "$DEVICE")" || die "sgdisk --print $DEVICE failed"
fi

# Parse `sgdisk --print` output without awk/python (pure POSIX sh / Android mksh)
FIRST_USABLE=""
LAST_USABLE=""
LOGICAL_SS=""

PART_COUNT=0
LAST_NUM=""
LAST_START=""
LAST_END=""
LAST_NAME=""

PREV1_NUM=""
PREV1_START=""
PREV1_END=""
PREV1_NAME=""

PREV2_NUM=""
PREV2_START=""
PREV2_END=""
PREV2_NAME=""

PREV3_NUM=""
PREV3_START=""
PREV3_END=""
PREV3_NAME=""

HAS_ESP=0
HAS_NVRAM=0
HAS_MACOS=0
UD_NUM=""
UD_START=""
UD_END=""
PROT_LAST_END=""

IN_TABLE=0
TMP_PRINT="$(mktemp /data/local/tmp/baldur-gpt-print.XXXXXX 2>/dev/null || mktemp /tmp/baldur-gpt-print.XXXXXX)"
trap 'rm -f "$TMP_PRINT"' EXIT
printf '%s\n' "$SGDISK_OUT" > "$TMP_PRINT"

while IFS= read -r line; do
    case "$line" in
        *"Logical sector size:"*)
            # e.g. "Logical sector size: 4096 bytes"
            rest="${line#*Logical sector size:}"
            set -- $rest
            LOGICAL_SS="${1:-}"
            ;;
        *"First usable sector is"*"last usable sector is"*)
            # e.g. "First usable sector is 6, last usable sector is 123871226"
            rest="${line#*First usable sector is }"
            FIRST_USABLE="${rest%%,*}"
            rest2="${line#*last usable sector is }"
            set -- $rest2
            LAST_USABLE="${1:-}"
            ;;
        *"Number"*"Start (sector)"*"Name"*)
            IN_TABLE=1
            continue
            ;;
    esac

    if [ "$IN_TABLE" -eq 1 ]; then
        set -- $line
        [ $# -ge 6 ] || continue
        p_num="$1"
        p_start="$2"
        p_end="$3"
        # $4=size_num, $5=size_unit, $6=code, $7=name (optional)
        p_name="${7:-}"
        is_uint "$p_num" && is_uint "$p_start" && is_uint "$p_end" || continue

        PART_COUNT=$((PART_COUNT + 1))

        PREV3_NUM="$PREV2_NUM"; PREV3_START="$PREV2_START"; PREV3_END="$PREV2_END"; PREV3_NAME="$PREV2_NAME"
        PREV2_NUM="$PREV1_NUM"; PREV2_START="$PREV1_START"; PREV2_END="$PREV1_END"; PREV2_NAME="$PREV1_NAME"
        PREV1_NUM="$LAST_NUM";  PREV1_START="$LAST_START";  PREV1_END="$LAST_END";  PREV1_NAME="$LAST_NAME"

        LAST_NUM="$p_num"
        LAST_START="$p_start"
        LAST_END="$p_end"
        LAST_NAME="$p_name"

        case "$p_name" in
            macos_esp)   HAS_ESP=1 ;;
            macos_nvram) HAS_NVRAM=1 ;;
            macos)       HAS_MACOS=1 ;;
            userdata)
                UD_NUM="$p_num"
                UD_START="$p_start"
                UD_END="$p_end"
                PROT_LAST_END="$PREV1_END"
                ;;
        esac
    fi
done < "$TMP_PRINT"

[ -n "$FIRST_USABLE" ] && is_uint "$FIRST_USABLE" || die "Failed to parse 'First usable sector' from sgdisk output"
[ -n "$LAST_USABLE" ] && is_uint "$LAST_USABLE" || die "Failed to parse 'last usable sector' from sgdisk output"
[ "$PART_COUNT" -ge 10 ] || die "Parsed too few partitions ($PART_COUNT); refusing to touch unknown disk"

if [ -n "$LOGICAL_SS" ] && [ "$LOGICAL_SS" -ne "$SECTOR_BYTES" ]; then
    die "Disk logical sector size is $LOGICAL_SS bytes, expected $SECTOR_BYTES bytes"
fi

echo "=== Baldur (TB-323FU) Android UFS LUN0 Partition Tool ==="
echo "Device         : $DEVICE (4096 B/sector, usable $FIRST_USABLE..$LAST_USABLE)"
echo "Mode           : $MODE $([ "$APPLY" -eq 1 ] && echo '[APPLY — WILL WRITE GPT]' || echo '[DRY-RUN — NO CHANGES]')"

if [ "$MODE" = "revert" ]; then
    [ "$HAS_ESP" -eq 1 ] && [ "$HAS_NVRAM" -eq 1 ] && [ "$HAS_MACOS" -eq 1 ] \
        || die "Cannot revert: macos_esp / macos_nvram / macos are not all present"
    [ "$PREV3_NAME" = "userdata" ] && [ "$PREV2_NAME" = "macos_esp" ] && [ "$PREV1_NAME" = "macos_nvram" ] && [ "$LAST_NAME" = "macos" ] \
        || die "Refusing to revert: expected trailing 4 partitions to be userdata, macos_esp, macos_nvram, macos (found: $PREV3_NAME, $PREV2_NAME, $PREV1_NAME, $LAST_NAME)"

    NEW_UD_SECTORS=$((LAST_USABLE - PREV3_START + 1))
    NEW_UD_GIB="$(fmt_gib "$NEW_UD_SECTORS")"

    echo "Protected      : #$((1))..#$((PREV3_NUM - 1)) (0..$PROT_LAST_END) — UNTOUCHED"
    echo "Will remove    : #$PREV2_NUM (macos_esp), #$PREV1_NUM (macos_nvram), #$LAST_NUM (macos)"
    echo "Will restore   : #$PREV3_NUM userdata -> $PREV3_START..$LAST_USABLE (~${NEW_UD_GIB} GiB)"
    echo ""
    echo "Planned sgdisk command:"
    echo "  $SGDISK_BIN --set-alignment=1 --delete=$LAST_NUM --delete=$PREV1_NUM --delete=$PREV2_NUM --delete=$PREV3_NUM --new=$PREV3_NUM:$PREV3_START:$LAST_USABLE --change-name=$PREV3_NUM:userdata --typecode=$PREV3_NUM:$GUID_USERDATA $DEVICE"

    if [ "$APPLY" -eq 0 ]; then
        echo ""
        echo "DRY-RUN OK. Re-run with --revert --apply to actually restore userdata."
        exit 0
    fi

    echo ""
    echo "[1/3] Backing up current GPT to $BACKUP_PATH ..."
    "$SGDISK_BIN" --backup="$BACKUP_PATH" "$DEVICE"
    [ -s "$BACKUP_PATH" ] || die "GPT backup failed or empty: $BACKUP_PATH"
    chmod 644 "$BACKUP_PATH" 2>/dev/null || true

    echo "[2/3] Removing macOS partitions and expanding userdata ..."
    "$SGDISK_BIN" \
        --set-alignment=1 \
        --delete="$LAST_NUM" \
        --delete="$PREV1_NUM" \
        --delete="$PREV2_NUM" \
        --delete="$PREV3_NUM" \
        --new="$PREV3_NUM:$PREV3_START:$LAST_USABLE" \
        --change-name="$PREV3_NUM:userdata" \
        --typecode="$PREV3_NUM:$GUID_USERDATA" \
        "$DEVICE"

    echo "[3/3] Verifying updated GPT tail:"
    "$SGDISK_BIN" --print "$DEVICE" | tail -n 8
    echo ""
    echo "REVERT_OK! Next steps:"
    echo "  1. Reboot into Recovery: adb reboot recovery"
    echo "  2. Format Data / Factory Reset once so Android recreates userdata on full capacity."
    exit 0
fi

# MODE == split
if [ "$HAS_ESP" -eq 1 ] || [ "$HAS_NVRAM" -eq 1 ] || [ "$HAS_MACOS" -eq 1 ]; then
    die "macOS partitions already exist on $DEVICE (macos_esp=$HAS_ESP macos_nvram=$HAS_NVRAM macos=$HAS_MACOS). Refusing to re-split."
fi

[ "$LAST_NAME" = "userdata" ] || die "Expected last partition on $DEVICE to be 'userdata', found '$LAST_NAME' (#$LAST_NUM). Refusing to modify."
[ -n "$PROT_LAST_END" ] && is_uint "$PROT_LAST_END" || die "Could not determine end of protected partition before userdata"
[ "$UD_START" -gt "$PROT_LAST_END" ] || die "Sanity check failed: userdata start ($UD_START) <= previous partition end ($PROT_LAST_END)"

PROT_COUNT=$((PART_COUNT - 1))
if [ "$PROT_COUNT" -eq 15 ]; then
    ROM_HINT="Stock Lenovo ZUI (15 protected partitions)"
elif [ "$PROT_COUNT" -eq 13 ]; then
    ROM_HINT="ColorOS 17 port (13 protected partitions)"
else
    ROM_HINT="Custom/other layout ($PROT_COUNT protected partitions)"
fi

if [ "$MACOS_GIB" -lt 129 ]; then
    echo "WARNING: --macos-gib=$MACOS_GIB is < 129 GiB. The prebuilt 128 GiB APFS disk + 4 MiB SHNGDATA header requires >= 129 GiB!" >&2
fi

ESP_SECTORS=$((ESP_MIB * SECTORS_PER_MIB))
NVRAM_SECTORS=$((NVRAM_MIB * SECTORS_PER_MIB))
MACOS_SECTORS=$((MACOS_GIB * SECTORS_PER_GIB))

# Place macOS partitions at the 8 MiB-aligned tail of userdata; keep userdata start untouched.
ALIGNED_END=$(( ((LAST_USABLE + 1) / ALIGN_SECTORS) * ALIGN_SECTORS ))
MACOS_END=$((ALIGNED_END - 1))
MACOS_START=$((MACOS_END - MACOS_SECTORS + 1))
NVRAM_END=$((MACOS_START - 1))
NVRAM_START=$((NVRAM_END - NVRAM_SECTORS + 1))
ESP_END=$((NVRAM_START - 1))
ESP_START=$((ESP_END - ESP_SECTORS + 1))
NEW_UD_END=$((ESP_START - 1))

[ "$NEW_UD_END" -gt "$UD_START" ] || die "Insufficient space on $DEVICE for requested --macos-gib=$MACOS_GIB"

NEW_UD_SECTORS=$((NEW_UD_END - UD_START + 1))
NEW_UD_GIB_INT=$((NEW_UD_SECTORS / SECTORS_PER_GIB))
[ "$NEW_UD_GIB_INT" -ge "$MIN_USERDATA_GIB" ] || die "Remaining Android userdata too small (${NEW_UD_GIB_INT} GiB < ${MIN_USERDATA_GIB} GiB minimum)"

NUM_UD="$UD_NUM"
NUM_ESP=$((UD_NUM + 1))
NUM_NVRAM=$((UD_NUM + 2))
NUM_MACOS=$((UD_NUM + 3))

OLD_UD_GIB="$(fmt_gib $((UD_END - UD_START + 1)))"
NEW_UD_GIB="$(fmt_gib "$NEW_UD_SECTORS")"

echo "Detected layout: $ROM_HINT"
echo "Protected      : #1..#$PROT_COUNT (0..$PROT_LAST_END) — UNTOUCHED"
echo "Original       : #$NUM_UD userdata  $UD_START..$UD_END (~${OLD_UD_GIB} GiB)"
echo ""
echo "Planned layout :"
echo "  #$NUM_UD userdata     : $UD_START..$NEW_UD_END (~${NEW_UD_GIB} GiB -> Android)"
echo "  #$NUM_ESP macos_esp    : $ESP_START..$ESP_END (${ESP_MIB} MiB -> FAT32 ESP)"
echo "  #$NUM_NVRAM macos_nvram  : $NVRAM_START..$NVRAM_END (${NVRAM_MIB} MiB -> Raw NVRAM / Diag)"
echo "  #$NUM_MACOS macos        : $MACOS_START..$MACOS_END (${MACOS_GIB} GiB -> Apple APFS + SHNGDATA)"
echo ""
echo "Planned sgdisk command:"
echo "  $SGDISK_BIN --set-alignment=1 --delete=$NUM_UD --new=$NUM_UD:$UD_START:$NEW_UD_END --change-name=$NUM_UD:userdata --typecode=$NUM_UD:$GUID_USERDATA --new=$NUM_ESP:$ESP_START:$ESP_END --change-name=$NUM_ESP:macos_esp --typecode=$NUM_ESP:$GUID_ESP --new=$NUM_NVRAM:$NVRAM_START:$NVRAM_END --change-name=$NUM_NVRAM:macos_nvram --typecode=$NUM_NVRAM:$GUID_NVRAM --new=$NUM_MACOS:$MACOS_START:$MACOS_END --change-name=$NUM_MACOS:macos --typecode=$NUM_MACOS:$GUID_APFS $DEVICE"

if [ "$APPLY" -eq 0 ]; then
    echo ""
    echo "DRY-RUN OK. No changes were written."
    echo "Back up your Android personal files first (userdata will be formatted once in Recovery),"
    echo "then re-run with --apply:"
    echo "  adb shell \"su -c 'sh /data/local/tmp/baldur-partition.sh --macos-gib $MACOS_GIB --apply'\""
    exit 0
fi

echo ""
echo "[1/3] Backing up original LUN0 GPT to $BACKUP_PATH ..."
"$SGDISK_BIN" --backup="$BACKUP_PATH" "$DEVICE"
[ -s "$BACKUP_PATH" ] || die "GPT backup failed or empty: $BACKUP_PATH"
chmod 644 "$BACKUP_PATH" 2>/dev/null || true

echo "[2/3] Writing new GPT table (touching ONLY #$NUM_UD userdata and appending #$NUM_ESP..#$NUM_MACOS) ..."
"$SGDISK_BIN" \
    --set-alignment=1 \
    --delete="$NUM_UD" \
    --new="$NUM_UD:$UD_START:$NEW_UD_END" --change-name="$NUM_UD:userdata" --typecode="$NUM_UD:$GUID_USERDATA" \
    --new="$NUM_ESP:$ESP_START:$ESP_END" --change-name="$NUM_ESP:macos_esp" --typecode="$NUM_ESP:$GUID_ESP" \
    --new="$NUM_NVRAM:$NVRAM_START:$NVRAM_END" --change-name="$NUM_NVRAM:macos_nvram" --typecode="$NUM_NVRAM:$GUID_NVRAM" \
    --new="$NUM_MACOS:$MACOS_START:$MACOS_END" --change-name="$NUM_MACOS:macos" --typecode="$NUM_MACOS:$GUID_APFS" \
    "$DEVICE"

echo "[3/3] Verifying updated GPT tail:"
"$SGDISK_BIN" --print "$DEVICE" | tail -n 8
echo ""
echo "PARTITION_OK! Next steps:"
echo "  1. Pull the GPT backup to your PC immediately:"
echo "       adb pull $BACKUP_PATH sda-gpt-backup.bin"
echo "  2. Reboot into Recovery and Format Data / Factory Reset once:"
echo "       adb reboot recovery"
echo "     (Skyward Recovery: Wipe -> Format Data -> yes; Stock ZUI Recovery: Wipe data / Factory reset)"
echo "  3. Boot back into Android, re-enable USB debugging & Root, then verify:"
echo "       adb shell \"su -c 'ls -l /dev/block/by-name/macos_esp /dev/block/by-name/macos_nvram /dev/block/by-name/macos'\""
