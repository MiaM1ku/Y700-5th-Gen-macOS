#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate, validate, and optionally install per-device EFI/DARWIN/IDENTITY.BIN (v2)
for Lenovo Legion Tab Y700 5th Gen (TB-323FU / baldur).

Matches xnu-kit/boot/darwin/DarwinBundle.c darwin_identity_parse() byte-for-byte:
  offset  bytes  field
       0      4  magic "DRID"
       4      2  version, little-endian: 2
       6      2  zero
       8      8  ECID: /chosen/unique-chip-id (little-endian u64), non-zero
      16      6  Wi-Fi MAC (and NVRAM ROM): unicast, non-zero
      22      6  zero
      28     10  serial number: 10 uppercase ASCII alphanumeric characters
      38     17  MLB: 17 uppercase ASCII alphanumeric characters
      55      5  zero
      60      4  CRC-32 (IEEE 802.3) of bytes 0..59, little-endian

Invariant: Changing ECID invalidates IOPlatformUUID, Bluetooth link keys, Data
Protection Keychain, and FairPlay/ADI state. Keep one persistent IDENTITY.BIN
per tablet across ESP upgrades.
"""
from __future__ import annotations

import argparse
import os
import secrets
import struct
import subprocess
import sys
import zlib
from pathlib import Path

FILE = "EFI/DARWIN/IDENTITY.BIN"
MAGIC = b"DRID"
VERSION = 2
BYTES = 64
SERIAL_LEN = 10
MLB_LEN = 17
# Apple-style Crockford-like uppercase alphabet (omits I, L, O, U for readability).
ALPHABET = "0123456789ABCDEFGHJKMNPQRSTVWXYZ"
_VALID = frozenset(b"0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ")


def _check_ecid_mac(ecid: bytes, mac: bytes) -> None:
    if len(ecid) != 8 or not any(ecid):
        raise ValueError("ECID must be 8 bytes and non-zero")
    if len(mac) != 6 or (mac[0] & 1) or not any(mac):
        raise ValueError("Wi-Fi MAC must be a 6-byte unicast non-zero address")


def _check_token(value: str | bytes, length: int, label: str) -> bytes:
    raw = value.encode("ascii") if isinstance(value, str) else bytes(value)
    if len(raw) != length or any(b not in _VALID for b in raw):
        raise ValueError(f"{label} must be {length} uppercase ASCII alphanumeric chars")
    return raw


def _random_token(length: int) -> str:
    return "".join(secrets.choice(ALPHABET) for _ in range(length))


def pack_identity(ecid: bytes, mac: bytes, serial: str, mlb: str) -> bytes:
    _check_ecid_mac(ecid, mac)
    serial_b = _check_token(serial, SERIAL_LEN, "serial")
    mlb_b = _check_token(mlb, MLB_LEN, "MLB")
    body = (
        MAGIC
        + struct.pack("<HH", VERSION, 0)
        + bytes(ecid)
        + bytes(mac)
        + bytes(6)
        + serial_b
        + mlb_b
        + bytes(5)
    )
    assert len(body) == 60
    return body + struct.pack("<I", zlib.crc32(body) & 0xFFFFFFFF)


def unpack_identity(data: bytes) -> tuple[bytes, bytes, str, str]:
    if len(data) != BYTES or data[:4] != MAGIC:
        raise ValueError("Not a valid v2 IDENTITY.BIN (bad size or magic)")
    ver, res = struct.unpack_from("<HH", data, 4)
    if ver != VERSION or res or any(data[22:28]) or any(data[55:60]):
        raise ValueError("Not a valid v2 IDENTITY.BIN (bad header/padding)")
    expected_crc = zlib.crc32(data[:60]) & 0xFFFFFFFF
    actual_crc = struct.unpack_from("<I", data, 60)[0]
    if actual_crc != expected_crc:
        raise ValueError(f"CRC-32 mismatch: got 0x{actual_crc:08x}, want 0x{expected_crc:08x}")
    ecid, mac = bytes(data[8:16]), bytes(data[16:22])
    _check_ecid_mac(ecid, mac)
    serial = _check_token(data[28:38], SERIAL_LEN, "serial").decode("ascii")
    mlb = _check_token(data[38:55], MLB_LEN, "MLB").decode("ascii")
    return ecid, mac, serial, mlb


def generate_identity(
    ecid_hex: str | None = None,
    mac_str: str | None = None,
    serial: str | None = None,
    mlb: str | None = None,
) -> bytes:
    if ecid_hex:
        ecid = bytes.fromhex(ecid_hex.replace("0x", "").replace(":", "").replace("-", ""))
    else:
        ecid = bytes(8)
        while not any(ecid):
            ecid = secrets.token_bytes(8)

    if mac_str:
        mac = bytes.fromhex(mac_str.replace(":", "").replace("-", ""))
    else:
        m = bytearray(secrets.token_bytes(6))
        m[0] = (m[0] | 0x02) & ~0x01  # locally administered unicast
        mac = bytes(m)

    ser = serial.upper() if serial else _random_token(SERIAL_LEN)
    m_lb = mlb.upper() if mlb else _random_token(MLB_LEN)
    return pack_identity(ecid, mac, ser, m_lb)


def format_summary(data: bytes) -> str:
    ecid, mac, serial, mlb = unpack_identity(data)
    ecid_u64 = struct.unpack("<Q", ecid)[0]
    mac_s = ":".join(f"{b:02x}" for b in mac)
    return f"v2 ECID=0x{ecid_u64:016x} MAC={mac_s} Serial={serial} MLB={mlb}"


def write_new_identity(path: Path, data: bytes) -> None:
    """Publish a complete, synced identity without exposing a partial file at PATH."""
    path.parent.mkdir(parents=True, exist_ok=True)
    pending = path.with_name(path.name + ".new")
    with pending.open("wb") as stream:
        stream.write(data)
        stream.flush()
        os.fsync(stream.fileno())
    os.chmod(pending, 0o600)
    pending.replace(path)


def install_via_adb(identity_path: Path, force: bool = False) -> None:
    data = identity_path.read_bytes()
    unpack_identity(data)

    slot = subprocess.check_output(
        ["adb", "shell", "getprop ro.boot.slot_suffix"], text=True
    ).strip()
    if slot != "_a":
        raise RuntimeError(f"Refusing to write macos_esp from slot '{slot}' (must be Android _a)")

    subprocess.check_call(["adb", "push", str(identity_path), "/data/local/tmp/IDENTITY.BIN"])
    overwrite_flag = "1" if force else "0"
    remote_script = f"""
set -e
MNT=/data/local/tmp/esp_id_mnt
mkdir -p "$MNT"
umount "$MNT" 2>/dev/null || true
mount -t vfat /dev/block/by-name/macos_esp "$MNT"
trap 'umount "$MNT" 2>/dev/null || true; rmdir "$MNT" 2>/dev/null || true' EXIT
mkdir -p "$MNT/EFI/DARWIN"
if [ -f "$MNT/EFI/DARWIN/IDENTITY.BIN" ] && [ "{overwrite_flag}" != "1" ]; then
    echo "EXISTING_IDENTITY_PRESERVED"
else
    cp /data/local/tmp/IDENTITY.BIN "$MNT/EFI/DARWIN/IDENTITY.BIN"
    sync
    echo "IDENTITY_INSTALLED"
fi
ls -la "$MNT/EFI/DARWIN/IDENTITY.BIN"
rm -f /data/local/tmp/IDENTITY.BIN
"""
    subprocess.run(
        ["adb", "shell", "-T", "su -c 'sh -s'"],
        input=remote_script,
        text=True,
        check=True,
    )


def main() -> int:
    ap = argparse.ArgumentParser(description="Generate/validate/install Baldur EFI/DARWIN/IDENTITY.BIN")
    sub = ap.add_subparsers(dest="cmd", required=True)

    g = sub.add_parser("generate", help="Generate a new 64-byte v2 IDENTITY.BIN")
    g.add_argument("-o", "--output", type=Path, required=True)
    g.add_argument("--ecid", help="16-hex-char ECID (little-endian bytes)")
    g.add_argument("--mac", help="Wi-Fi MAC (e.g. 02:11:22:33:44:55)")
    g.add_argument("--serial", help="10-char uppercase alphanumeric serial")
    g.add_argument("--mlb", help="17-char uppercase alphanumeric MLB")
    g.add_argument("--force", action="store_true", help="Overwrite existing output file")

    e = sub.add_parser("ensure", help="Reuse an existing host identity or generate it when missing")
    e.add_argument("-o", "--output", type=Path, required=True)

    v = sub.add_parser("verify", help="Verify an existing IDENTITY.BIN")
    v.add_argument("path", type=Path)

    i = sub.add_parser("install-adb", help="Install IDENTITY.BIN to macos_esp via ADB (Android _a)")
    i.add_argument("path", type=Path)
    i.add_argument("--force", action="store_true", help="Overwrite existing IDENTITY.BIN on ESP")

    args = ap.parse_args()
    if args.cmd == "generate":
        if args.output.exists() and not args.force:
            print(f"Refusing to overwrite existing {args.output} (pass --force)", file=sys.stderr)
            return 1
        data = generate_identity(args.ecid, args.mac, args.serial, args.mlb)
        write_new_identity(args.output, data)
        print(f"Wrote {args.output} ({len(data)} bytes): {format_summary(data)}")
        return 0
    if args.cmd == "ensure":
        if args.output.exists():
            data = args.output.read_bytes()
            unpack_identity(data)
            print(f"Reusing {args.output} ({len(data)} bytes): {format_summary(data)}")
            return 0
        data = generate_identity()
        write_new_identity(args.output, data)
        print(f"Wrote {args.output} ({len(data)} bytes): {format_summary(data)}")
        return 0
    if args.cmd == "verify":
        data = args.path.read_bytes()
        print(f"OK: {format_summary(data)}")
        return 0
    if args.cmd == "install-adb":
        install_via_adb(args.path, force=args.force)
        return 0
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
