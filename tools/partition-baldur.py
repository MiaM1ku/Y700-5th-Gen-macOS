#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Universal TB-323FU (Y700 5th Gen) dual-boot partition planner for Stock Lenovo ZUI & ColorOS 17.

Reads `sgdisk --print /dev/block/sda` (from a live device or captured text) and plans a safe
8 MiB-aligned split of `userdata` into:
  - userdata     (all remaining space for Android — ~321 GiB on 512 GB with 128 GiB macOS)
  - macos_esp    (1 GiB, FAT32 EFI System Partition, GUID C12A7328-F81F-11D2-BA4B-00A0C93EC93B)
  - macos_nvram  (8 MiB, fixed project GUID)
  - macos        (default 129 GiB, Apple APFS + 4 MiB SHNGDATA header, GUID 7C3457EF-0000-11AA-AA11-00306543ECAC)

Works identically on:
  - Stock Lenovo ZUI (15 protected partitions before userdata, incl. lenovocust/lenovoraw)
  - ColorOS 17 port  (13 protected partitions before userdata)
  - Both 256 GB and 512 GB UFS SKUs
  - Rooted Android (`adb shell su`, using built-in `/system/bin/sgdisk`)

For zero-touch on-device execution directly on rooted Android, see `tools/baldur-partition.sh`.
"""

from __future__ import annotations

import argparse
import re
from pathlib import Path

SECTOR_BYTES = 4096
ALIGN_SECTORS = (8 * 1024 * 1024) // SECTOR_BYTES  # 8 MiB = 2048 sectors

GUID_ESP = "C12A7328-F81F-11D2-BA4B-00A0C93EC93B"
GUID_NVRAM = "7E0056A9-C6BC-4A77-BDBA-D5535F1C827B"
GUID_APFS = "7C3457EF-0000-11AA-AA11-00306543ECAC"
GUID_USERDATA = "1B81E7E6-F50D-419B-A739-2AEEF8DA3335"

PART_RE = re.compile(r"^\s*(\d+)\s+(\d+)\s+(\d+)\s+([0-9.]+\s+\S+)\s+([0-9A-Fa-f]{4})\s+(\S+)\s*$")
USABLE_RE = re.compile(r"First usable sector is (\d+), last usable sector is (\d+)")


def align_down(lba: int) -> int:
    return (lba // ALIGN_SECTORS) * ALIGN_SECTORS


def parse_sgdisk(text: str) -> tuple[int, int, list[dict]]:
    m = USABLE_RE.search(text)
    if not m:
        raise ValueError("Could not find 'First usable sector ... last usable sector' in sgdisk output")
    first_usable, last_usable = int(m.group(1)), int(m.group(2))
    parts = []
    for line in text.splitlines():
        pm = PART_RE.match(line)
        if pm:
            parts.append({
                "num": int(pm.group(1)),
                "start": int(pm.group(2)),
                "end": int(pm.group(3)),
                "size_str": pm.group(4),
                "code": pm.group(5),
                "name": pm.group(6),
            })
    if not parts:
        raise ValueError("No partitions parsed from sgdisk output")
    return first_usable, last_usable, parts


def plan_layout(first_usable: int, last_usable: int, parts: list[dict], macos_gib: int, esp_mib: int, nvram_mib: int) -> dict:
    existing_names = {p["name"] for p in parts}
    if {"macos_esp", "macos_nvram", "macos"} & existing_names:
        raise ValueError("macOS partitions already exist on this disk; refusing to re-split")
    ud = parts[-1]
    if ud["name"] != "userdata":
        raise ValueError(f"Expected last partition to be 'userdata', found '{ud['name']}'")

    esp_sectors = (esp_mib * 1024 * 1024) // SECTOR_BYTES
    nvram_sectors = (nvram_mib * 1024 * 1024) // SECTOR_BYTES
    macos_sectors = (macos_gib * 1024 * 1024 * 1024) // SECTOR_BYTES

    # Place macOS partitions at the aligned tail of userdata; keep userdata start untouched.
    macos_end = align_down(last_usable + 1) - 1
    macos_start = macos_end - macos_sectors + 1
    nvram_end = macos_start - 1
    nvram_start = nvram_end - nvram_sectors + 1
    esp_end = nvram_start - 1
    esp_start = esp_end - esp_sectors + 1
    new_ud_end = esp_start - 1

    new_ud_gib = ((new_ud_end - ud["start"] + 1) * SECTOR_BYTES) / (1024 ** 3)
    if new_ud_gib < 16.0:
        raise ValueError(f"Remaining Android userdata too small: {new_ud_gib:.2f} GiB (minimum 16 GiB)")

    base_num = ud["num"]
    return {
        "protected_count": len(parts) - 1,
        "protected_last_lba": parts[-2]["end"] if len(parts) >= 2 else first_usable - 1,
        "userdata": {"num": base_num, "start": ud["start"], "end": new_ud_end, "gib": new_ud_gib},
        "macos_esp": {"num": base_num + 1, "start": esp_start, "end": esp_end, "mib": esp_mib},
        "macos_nvram": {"num": base_num + 2, "start": nvram_start, "end": nvram_end, "mib": nvram_mib},
        "macos": {"num": base_num + 3, "start": macos_start, "end": macos_end, "gib": macos_gib},
    }


def render_commands(plan: dict, device: str = "/dev/block/sda") -> list[str]:
    u = plan["userdata"]
    e = plan["macos_esp"]
    n = plan["macos_nvram"]
    m = plan["macos"]
    return [
        f"# 1. Backup current LUN0 GPT before making any change",
        f"sgdisk --backup=/data/local/tmp/sda-gpt-backup.bin {device}",
        f"# 2. Resize userdata ({u['gib']:.2f} GiB) and create macos_esp / macos_nvram / macos",
        (
            f"sgdisk"
            f" --set-alignment=1"
            f" --delete={u['num']}"
            f" --new={u['num']}:{u['start']}:{u['end']} --change-name={u['num']}:userdata --typecode={u['num']}:{GUID_USERDATA}"
            f" --new={e['num']}:{e['start']}:{e['end']} --change-name={e['num']}:macos_esp --typecode={e['num']}:{GUID_ESP}"
            f" --new={n['num']}:{n['start']}:{n['end']} --change-name={n['num']}:macos_nvram --typecode={n['num']}:{GUID_NVRAM}"
            f" --new={m['num']}:{m['start']}:{m['end']} --change-name={m['num']}:macos --typecode={m['num']}:{GUID_APFS}"
            f" {device}"
        ),
        f"# 3. Pull /data/local/tmp/sda-gpt-backup.bin to PC, then reboot to Recovery and Format Data once",
        f"#    After booting back into Android, /dev/block/by-name/macos_{{esp,nvram}} and macos will appear.",
    ]


def main() -> None:
    ap = argparse.ArgumentParser(description="Plan universal Android + macOS dual-boot GPT for TB-323FU")
    ap.add_argument("--sgdisk-file", type=Path, required=True, help="Captured output of `sgdisk --print /dev/block/sda`")
    ap.add_argument("--macos-gib", type=int, default=129, help="macOS APFS partition size in GiB (default: 129; >= 129 for 128 GiB prebuilt disk + SHNGDATA)")
    ap.add_argument("--esp-mib", type=int, default=1024, help="macos_esp size in MiB (default: 1024)")
    ap.add_argument("--nvram-mib", type=int, default=8, help="macos_nvram size in MiB (default: 8)")
    args = ap.parse_args()

    first_u, last_u, parts = parse_sgdisk(args.sgdisk_file.read_text(encoding="utf-8"))
    plan = plan_layout(first_u, last_u, parts, args.macos_gib, args.esp_mib, args.nvram_mib)

    print(f"Protected partitions before userdata: {plan['protected_count']} (0..{plan['protected_last_lba']}, UNTOUCHED)")
    print(f"  #{plan['userdata']['num']:2d} userdata     : {plan['userdata']['start']}..{plan['userdata']['end']} ({plan['userdata']['gib']:.2f} GiB -> Android)")
    print(f"  #{plan['macos_esp']['num']:2d} macos_esp    : {plan['macos_esp']['start']}..{plan['macos_esp']['end']} ({plan['macos_esp']['mib']} MiB -> FAT32)")
    print(f"  #{plan['macos_nvram']['num']:2d} macos_nvram  : {plan['macos_nvram']['start']}..{plan['macos_nvram']['end']} ({plan['macos_nvram']['mib']} MiB)")
    print(f"  #{plan['macos']['num']:2d} macos        : {plan['macos']['start']}..{plan['macos']['end']} ({plan['macos']['gib']} GiB -> Apple APFS)")
    print("\nCommands to run on rooted Android (adb shell su):")
    for cmd in render_commands(plan):
        print(" ", cmd)


if __name__ == "__main__":
    main()
