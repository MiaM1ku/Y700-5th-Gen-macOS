#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""End-to-end host tests for tools/boot-switch/linux/stage-uefi-linux."""
import errno
import json
import os
from pathlib import Path
import runpy
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

REPO = Path(__file__).resolve().parents[2]
STAGE_TOOL = REPO / "tools/boot-switch/linux/stage-uefi-linux"
FIXTURE_DTB = REPO / "tests/linux_uefi/fixtures/sm8750-baldur.dtb"
STAGE_MOD = runpy.run_path(str(STAGE_TOOL))
PAGE = 4096


def pad(data: bytes) -> bytes:
    return data + bytes((-len(data)) % PAGE)


def make_boot_v4(kernel: bytes, ramdisk: bytes = b"", cmdline: bytes = b"") -> bytes:
    hdr = bytearray(PAGE)
    hdr[:8] = b"ANDROID!"
    struct.pack_into("<4I", hdr, 8, len(kernel), len(ramdisk), 0, 1580)
    struct.pack_into("<I", hdr, 40, 4)
    hdr[44:44 + len(cmdline)] = cmdline
    return bytes(hdr) + (pad(kernel) if kernel else b"") + (pad(ramdisk) if ramdisk else b"")


def write_staging(staging: Path, release: str = "6.19.10-baldur", handover: bool = True) -> tuple[bytes, bytes, bytes, str]:
    staging.mkdir(parents=True, exist_ok=True)
    linux = bytearray(PAGE)
    linux[0:2] = b"MZ"
    struct.pack_into("<I", linux, 0x3C, 0x80)
    linux[56:60] = b"ARMd"
    linux[0x80:0x84] = b"PE\0\0"
    struct.pack_into("<H", linux, 0x84, 0xAA64)
    linux[0x100:0x100 + len(release)] = release.encode("ascii")

    vendor_rd = b"VENDOR_RD:" + release.encode("ascii")
    generic_rd = b"GENERIC_RD:" + release.encode("ascii")
    dtb = FIXTURE_DTB.read_bytes()
    vhdr = bytearray(PAGE)
    vhdr[:8] = b"VNDRBOOT"
    struct.pack_into("<5I", vhdr, 8, 4, PAGE, 0, 0, len(vendor_rd))
    vhdr[28:61] = b"baldur.root=PARTLABEL=linux_rootfs"
    struct.pack_into("<IIQIIII", vhdr, 2096, 2128, len(dtb), 0, 108, 1, 108, 0)

    (staging / "boot.img").write_bytes(make_boot_v4(bytes(linux), b"", b"console=tty0 quiet"))
    (staging / "init_boot.img").write_bytes(make_boot_v4(b"", generic_rd))
    (staging / "vendor_boot.img").write_bytes(bytes(vhdr) + pad(vendor_rd) + pad(dtb) + bytes(PAGE))
    (staging / "kernel.json").write_text(
        json.dumps({"kernel_release": release, "abl_display_handover": handover}), encoding="utf-8"
    )
    return bytes(linux), vendor_rd + generic_rd, dtb, "console=tty0 quiet baldur.root=PARTLABEL=linux_rootfs"


class LinuxUefiStagingTests(unittest.TestCase):
    def test_stage_switch_and_checkpoint(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            boot_dir = root / "boot/baldur"
            env = dict(os.environ, BALDUR_SWITCH_ACTIVATE="0")

            linux1, initrd1, dtb1, cmd1 = write_staging(root / "stg1", "6.19.10-1")
            r1 = subprocess.run(
                [sys.executable, str(STAGE_TOOL), "--root", str(root), str(root / "stg1")],
                env=env, text=True, capture_output=True, check=True,
            )
            self.assertIn("skipped ext4 journal checkpoint", r1.stderr)
            self.assertEqual(os.readlink(boot_dir), "baldur.a")
            self.assertEqual((boot_dir / "vmlinuz").read_bytes(), linux1)
            self.assertEqual((boot_dir / "initrd.img").read_bytes(), initrd1)
            self.assertEqual((boot_dir / "dtb").read_bytes(), dtb1)
            self.assertEqual((boot_dir / "cmdline").read_text(encoding="utf-8"), cmd1 + "\n")
            self.assertFalse((boot_dir / "kernel.json").exists())

            linux2, _, _, _ = write_staging(root / "stg2", "6.19.10-2")
            subprocess.run([sys.executable, str(STAGE_TOOL), "--root", str(root), str(root / "stg2")], env=env, check=True)
            self.assertEqual(os.readlink(boot_dir), "baldur.b")
            # Previous slot stays intact across the symlink flip until the next upgrade reuses it.
            self.assertEqual((root / "boot/baldur.a/vmlinuz").read_bytes(), linux1)
            self.assertEqual((boot_dir / "vmlinuz").read_bytes(), linux2)

            calls = []
            with mock.patch.dict(os.environ, {"BALDUR_SWITCH_ACTIVATE": "1"}), mock.patch.object(
                STAGE_MOD["fcntl"], "ioctl", side_effect=lambda _fd, req, arg: calls.append((req, bytes(arg))) or 0
            ):
                STAGE_MOD["checkpoint_dir"](root / "boot")
            self.assertEqual(calls, [(0x4004662B, b"\x00\x00\x00\x00")])

            with mock.patch.dict(os.environ, {"BALDUR_SWITCH_ACTIVATE": "1"}), mock.patch.object(
                STAGE_MOD["fcntl"], "ioctl", side_effect=OSError(errno.EPERM, "Operation not permitted")
            ), self.assertRaises(RuntimeError):
                STAGE_MOD["checkpoint_dir"](root / "boot")

            write_staging(root / "no-ho", handover=False)
            self.assertNotEqual(
                subprocess.run([sys.executable, str(STAGE_TOOL), "--root", str(root), str(root / "no-ho")], env=env, capture_output=True).returncode, 0
            )
            real_dir = root / "real_dir"
            real_dir.mkdir()
            self.assertNotEqual(
                subprocess.run([sys.executable, str(STAGE_TOOL), "--boot-dir", str(real_dir), str(root / "stg1")], env=env, capture_output=True).returncode, 0
            )
            self.assertTrue(real_dir.is_dir())


if __name__ == "__main__":
    unittest.main()
