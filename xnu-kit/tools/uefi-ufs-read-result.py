#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Recover a CRC-checked UFS probe result from a ramoops console or raw snapshot."""
import argparse
from pathlib import Path
import struct
import zlib


def decode(data, start):
    record = bytearray(128)
    for offset in range(len(record)):
        locations = [start + 4096 + 512 * i + offset for i in range(17)]
        if locations[-1] + 128 >= len(data):
            return None
        for bit in range(8):
            mask = 1 << bit
            votes = sum((1 if data[p] & mask else -1) for p in locations
                        if (data[p] ^ data[p + 128]) & mask)
            if votes == 0:
                return None
            if votes > 0:
                record[offset] |= mask
    if record[:7] != b"UFSESP " or zlib.crc32(record[:124]) != struct.unpack_from("<I", record, 124)[0]:
        return None
    return record[:124].split(b"\0", 1)[0].decode("ascii")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("snapshot", type=Path)
    parser.add_argument("--console-offset", type=lambda v: int(v, 0), default=0,
                        help="offset of the console PRZ when reading a complete ramoops snapshot")
    args = parser.parse_args()
    data = args.snapshot.read_bytes()
    # Archived console files omit the 12-byte persistent_ram_buffer header.
    for offset in (args.console_offset, args.console_offset + 12):
        result = decode(data, offset)
        if result:
            print(result.rstrip())
            return
    parser.exit(1, "No CRC-valid UFS probe record in this snapshot\n")


if __name__ == "__main__":
    main()
