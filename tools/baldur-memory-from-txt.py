#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Convert tb323fu-linux memory-map-*.txt into baldur-memory.json-compatible JSON."""

from __future__ import annotations

import argparse
import json
import re
from pathlib import Path

PAGE = 4096
MEM_RE = re.compile(r"^(0x[0-9a-fA-F]+)-(0x[0-9a-fA-F]+)\s+")
RES_RE = re.compile(r"^(\S+)\s+(0x[0-9a-fA-F]+)-(0x[0-9a-fA-F]+)(?:\s+(.*))?$")


def merge(intervals: list[list[int]]) -> list[list[int]]:
    out: list[list[int]] = []
    for start, end in sorted(intervals):
        if start >= end:
            continue
        if out and start <= out[-1][1]:
            out[-1][1] = max(end, out[-1][1])
        else:
            out.append([start, end])
    return out


def subtract(ranges: list[list[int]], holes: list[list[int]]) -> list[list[int]]:
    result: list[list[int]] = []
    for a, b in merge(ranges):
        for c, d in merge(holes):
            if d <= a or c >= b:
                continue
            if a < c:
                result.append([a, c])
            a = max(a, d)
        if a < b:
            result.append([a, b])
    return result


def parse_txt(path: Path) -> dict:
    section = None
    granted: list[list[int]] = []
    reserved: list[list[int]] = []
    named_reserved: list[dict] = []

    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line:
            continue
        if line.startswith("# /memory"):
            section = "memory"
            continue
        if line.startswith("# /reserved-memory"):
            section = "reserved"
            continue
        if line.startswith("#"):
            continue
        if section == "memory":
            m = MEM_RE.match(line)
            if m:
                granted.append([int(m.group(1), 16), int(m.group(2), 16)])
        elif section == "reserved":
            m = RES_RE.match(line)
            if m:
                name, s, e, flags = m.group(1), int(m.group(2), 16), int(m.group(3), 16), (m.group(4) or "").strip()
                reserved.append([s, e])
                named_reserved.append({"name": name, "start": s, "end": e, "size": e - s, "flags": flags})

    granted = merge(granted)
    # Reconstruct coarse physical DDR banks covering all granted ranges:
    # Low 32-bit DDR: 0x80000000..0x100000000 (2 GiB)
    # High DDR:       0x880000000..0xC00000000 (14 GiB) -> total 16 GiB
    banks = [
        [0x80000000, 0x100000000],
        [0x880000000, 0xC00000000],
    ]
    if subtract(granted, banks):
        raise ValueError("Some granted ranges fall outside reconstructed DDR banks")

    held = merge([[a & -PAGE, (b + PAGE - 1) & -PAGE] for a, b in reserved])
    free = merge([[(a + PAGE - 1) & -PAGE, b & -PAGE] for a, b in subtract(granted, held)])
    effective_reserved = subtract(granted, free)

    return {
        "source": str(path.name),
        "banks": banks,
        "granted": granted,
        "reserved": effective_reserved,
        "named_reserved": named_reserved,
    }


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--input", type=Path, required=True)
    ap.add_argument("--output", type=Path, required=True)
    args = ap.parse_args()
    data = parse_txt(args.input)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
    total_granted_mib = sum(b - a for a, b in data["granted"]) / (1024 * 1024)
    print(f"Wrote {args.output}: {len(data['banks'])} DDR banks, {len(data['granted'])} granted spans ({total_granted_mib:.2f} MiB), {len(data['named_reserved'])} reserved nodes")


if __name__ == "__main__":
    main()
