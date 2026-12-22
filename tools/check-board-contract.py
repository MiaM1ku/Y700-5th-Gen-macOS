#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline consistency checker for y700-5th-macos (TB-323FU / baldur) initial project."""

from __future__ import annotations

import hashlib
import json
import subprocess
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def fail(msg: str) -> None:
    raise SystemExit(f"check-board-contract FAIL: {msg}")


def main() -> None:
    board = tomllib.loads((ROOT / "boards/baldur/board.toml").read_text(encoding="utf-8"))
    gop = tomllib.loads((ROOT / "boards/baldur/gop.toml").read_text(encoding="utf-8"))
    mem = json.loads((ROOT / "boards/baldur/baldur-memory-16gb.json").read_text(encoding="utf-8"))

    # 1. Display geometry consistency
    w, h = board["display"]["panel"]["active"]
    gw = gop["arm-io"]["gop-display"]["u32"]["framebuffer-width"]
    gh = gop["arm-io"]["gop-display"]["u32"]["framebuffer-height"]
    gs = gop["arm-io"]["gop-display"]["u32"]["framebuffer-stride"]
    if (w, h) != (gw, gh):
        fail(f"panel active {(w, h)} != gop {(gw, gh)}")
    if gs != gw * 4:
        fail(f"gop stride {gs} != width*4 ({gw * 4})")

    # 2. Protected partitions strictly below userdata_first_lba and non-overlapping
    ud = board["installer"]["userdata_first_lba"]
    prot = sorted(board["installer"]["protected"], key=lambda p: p["first"])
    for a, b in zip(prot, prot[1:]):
        if a["last"] >= b["first"]:
            fail(f"protected partition overlap: {a['name']} and {b['name']}")
    if prot[-1]["last"] >= ud:
        fail(f"last protected partition {prot[-1]['name']} ({prot[-1]['last']}) >= userdata_first_lba ({ud})")

    # 3. SecParti.cfg present
    secparti = ROOT / "firmware/baldur/vendor/SecParti.cfg"
    if not secparti.is_file() or secparti.stat().st_size == 0:
        fail("missing firmware/baldur/vendor/SecParti.cfg")
    sec_sha = hashlib.sha256(secparti.read_bytes()).hexdigest()

    # 4. Run UEFI MemoryMap validator
    res = subprocess.run(
        [sys.executable, str(ROOT / "firmware/baldur/validate_memory_map.py")],
        capture_output=True,
        text=True,
        check=False,
    )
    if res.returncode != 0:
        fail(f"validate_memory_map.py failed:\n{res.stdout}\n{res.stderr}")

    print(f"PASS: board.toml + gop.toml ({gw}x{gh}, stride {gs})")
    print(f"PASS: {len(prot)} protected UFS partitions, userdata_first_lba={ud}")
    print(f"PASS: baldur-memory-16gb.json ({len(mem['granted'])} granted spans, {len(mem['named_reserved'])} reserved)")
    print(f"PASS: SecParti.cfg ({secparti.stat().st_size} B, sha256={sec_sha[:16]}...)")
    print(res.stdout.strip())


if __name__ == "__main__":
    main()
