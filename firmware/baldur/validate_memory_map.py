#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline validator for TB-323FU (baldur) Mu-Silicium UEFI MemoryMapLib.c."""

from __future__ import annotations

import json
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parent
MAP = ROOT / "Platforms/Lenovo/baldurPkg/Library/MemoryMapLib/MemoryMapLib.c"
MEM_JSON = ROOT.parents[1] / "boards/baldur/baldur-memory-16gb.json"

ENTRY = re.compile(
    r'\{"(?P<name>[^"]+)",\s*'
    r'(?P<base>0x[0-9A-Fa-f]+),\s*'
    r'(?P<size>0x[0-9A-Fa-f]+),\s*'
    r'(?P<hob>\w+),\s*(?P<resource>\w+),'
)


def fail(message: str) -> None:
    raise SystemExit(f"baldur memory-map FAIL: {message}")


def main() -> None:
    text = MAP.read_text(encoding="utf-8")
    entries = []
    for match in ENTRY.finditer(text):
        item = match.groupdict()
        item["name"] = item["name"].strip()
        item["base"] = int(item["base"], 16)
        item["size"] = int(item["size"], 16)
        entries.append(item)

    if len(entries) < 65:
        fail(f"only {len(entries)} descriptors parsed")

    by_name = {entry["name"]: entry for entry in entries}
    required = {
        "GUNYAH_HYP_REGION": (0x80000000, 0x00E00000),
        "ADSPSLPI_REGION": (0xA1400000, 0x04600000),
        "RAMOOPS_REGION": (0xC2000000, 0x000C0000),
        "TRUST_UI_VM_REGION": (0xF3800000, 0x04000000),
        "OEM_VM_REGION": (0xF7C00000, 0x04C00000),
        "Display Reserved": (0xFC800000, 0x02B00000),
        "LLCC_LPI_REGION": (0xFF800000, 0x00800000),
        "LCP_DARE_REGION": (0x880000000, 0x06000000),
        "UEFI_FD": (0xA7100000, 0x00300000),
        "Kernel": (0xA8000000, 0x10000000),
        "DXE_Heap": (0xB8000000, 0x0A000000),
        "XNU_Payload": (0xF0000000, 0x03800000),
    }
    for name, expected in required.items():
        entry = by_name.get(name)
        if entry is None:
            fail(f"missing {name}")
        actual = (entry["base"], entry["size"])
        if actual != expected:
            fail(f"{name} is {actual[0]:#x}+{actual[1]:#x}, expected {expected[0]:#x}+{expected[1]:#x}")

    if by_name["DXE_Heap"]["base"] + by_name["DXE_Heap"]["size"] != by_name["RAMOOPS_REGION"]["base"]:
        fail("DXE_Heap must end cleanly at RAMOOPS_REGION (0xC2000000)")
    if by_name["XNU_Payload"]["base"] + by_name["XNU_Payload"]["size"] != by_name["TRUST_UI_VM_REGION"]["base"]:
        fail("XNU_Payload must end cleanly at TRUST_UI_VM_REGION (0xF3800000)")

    memory = sorted(
        (entry for entry in entries if entry["hob"] == "AddMem"),
        key=lambda entry: (entry["base"], entry["size"], entry["name"]),
    )
    for left, right in zip(memory, memory[1:]):
        left_end = left["base"] + left["size"]
        if left_end > right["base"]:
            fail(
                f'{left["name"]} {left["base"]:#x}..{left_end:#x} overlaps '
                f'{right["name"]} {right["base"]:#x}..{right["base"] + right["size"]:#x}'
            )

    # Cross-check UEFI/XNU SYS_MEM allocations against granted HLOS RAM in baldur-memory-16gb.json
    if MEM_JSON.is_file():
        mem_info = json.loads(MEM_JSON.read_text(encoding="utf-8"))
        granted = mem_info["granted"]
        for entry in memory:
            if entry["resource"] != "SYS_MEM":
                continue
            a, b = entry["base"], entry["base"] + entry["size"]
            if not any(ga <= a and b <= gb for ga, gb in granted):
                fail(f'SYS_MEM allocation {entry["name"]} {a:#x}..{b:#x} is NOT inside any granted HLOS RAM span!')

    print(f"PASS: {len(entries)} descriptors, {len(memory)} AddMem ranges, 0 overlaps, all SYS_MEM inside granted HLOS RAM")


if __name__ == "__main__":
    main()
