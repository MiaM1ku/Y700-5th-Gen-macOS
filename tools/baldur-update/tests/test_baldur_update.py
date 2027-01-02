#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for tools/baldur-update/baldur_update.py."""

from __future__ import annotations

import hashlib
import http.server
import json
import os
from pathlib import Path
import socketserver
import subprocess
import sys
import tarfile
import tempfile
import threading
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import baldur_update as bu  # noqa: E402


def _make_mock_esp(root: Path, *, version: str = "0.2.20", ram_gb: int = 16, with_gui: bool = True) -> Path:
    unixnu = root / "EFI/UniXNU"
    payloads = unixnu / "Payloads"
    payloads.mkdir(parents=True, exist_ok=True)
    for name in ("kernel.macho", "kernel.macho.adt", "kernel.macho.trustcache", "scratch-disk.img", "kernel.macho.gpuaddon"):
        (payloads / name).write_bytes(f"old-{version}-{ram_gb}-{name}".encode("utf-8"))

    driver_block = ""
    timeout = 5
    extra_args = ""
    if with_gui:
        drv = unixnu / "Drivers"
        drv.mkdir(parents=True, exist_ok=True)
        (drv / "BaldurBootGui.efi").write_bytes(b"GUI_EFI_V1")
        (drv / "menu_assets.rgb").write_bytes(b"RGB_ASSETS_V1")
        (unixnu / "baldur_pref.cfg").write_text("TB323FU-SDAM2-v1\n", encoding="utf-8")
        driver_block = '[[driver]]\npath = "Drivers/BaldurBootGui.efi"\nconnect = true\n'
        timeout = 0
        extra_args = " baldur-menu=1"

    toml = (
        f"version = 1\n[boot]\ntimeout = {timeout}\ndefault = \"macos\"\n"
        f"[kits]\nautoload = false\n{driver_block}"
        "[[entry]]\nid = \"macos\"\ntitle = \"macOS\"\ntype = \"xnu\"\n"
        "path = \"Payloads/kernel.macho\"\ninitrd = \"Payloads/scratch-disk.img\"\n"
        f'args = "sheng-smp=1 native-ufs-root=1 data-persist=2{extra_args}"\n'
    )
    (unixnu / "unixnu.toml").write_text(toml, encoding="utf-8")
    (unixnu / "update-meta.json").write_text(json.dumps({"version": version, "ram_gb": ram_gb}), encoding="utf-8")
    return root


def _make_ota_archive(out_tar: Path, *, version: str = "0.2.25", ram_gb: int = 16) -> str:
    with tempfile.TemporaryDirectory() as td:
        stage = Path(td)
        payloads = stage / "EFI/UniXNU/Payloads"
        payloads.mkdir(parents=True, exist_ok=True)
        for name in ("kernel.macho", "kernel.macho.adt", "kernel.macho.trustcache", "scratch-disk.img", "kernel.macho.gpuaddon"):
            (payloads / name).write_bytes(f"new-{version}-{ram_gb}-{name}".encode("utf-8"))
        toml = (
            'version = 1\n[boot]\ntimeout = 5\ndefault = "macos"\n'
            '[kits]\nautoload = false\n'
            '[[entry]]\nid = "macos"\ntitle = "macOS 27.3"\ntype = "xnu"\n'
            'path = "Payloads/kernel.macho"\ninitrd = "Payloads/scratch-disk.img"\n'
            'args = "sheng-smp=1 native-ufs-root=1 data-persist=2 new-flag=1"\n'
        )
        (stage / "EFI/UniXNU/unixnu.toml").write_text(toml, encoding="utf-8")
        with tarfile.open(out_tar, "w:gz") as tf:
            tf.add(stage / "EFI", arcname="EFI")
    return bu.file_sha256(out_tar)


class TestBaldurUpdate(unittest.TestCase):
    def test_semver_comparison(self) -> None:
        self.assertEqual(bu.compare_semver("0.2.20", "0.2.25"), -1)
        self.assertEqual(bu.compare_semver("0.2.25", "0.2.25"), 0)
        self.assertEqual(bu.compare_semver("1.0.0", "0.9.9"), 1)
        self.assertEqual(bu.compare_semver("0.2.25-rc.1", "0.2.25"), -1)

    def test_merge_unixnu_toml_preserves_gui_and_menu_flag(self) -> None:
        old_toml = (
            'version = 1\n[boot]\ntimeout = 0\ndefault = "macos"\n'
            '[[driver]]\npath = "Drivers/BaldurBootGui.efi"\nconnect = true\n'
            '[[entry]]\nid = "macos"\nargs = "data-persist=2 baldur-menu=1"\n'
        )
        new_toml = (
            'version = 1\n[boot]\ntimeout = 5\ndefault = "macos"\n'
            '[[entry]]\nid = "macos"\nargs = "sheng-smp=1 data-persist=2 new-flag=1"\n'
        )
        merged = bu.merge_unixnu_toml(new_toml, old_toml)
        self.assertIn("timeout = 0", merged)
        self.assertIn("BaldurBootGui.efi", merged)
        self.assertIn("baldur-menu=1", merged)
        self.assertIn("new-flag=1", merged)

    def test_manifest_update_preserves_user_assets_and_rollback(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            esp = _make_mock_esp(root / "esp", version="0.2.20", ram_gb=16, with_gui=True)
            rel = root / "release"
            rel.mkdir()
            tar16 = rel / "baldur-ota-0.2.25-16gb.tar.gz"
            sha16 = _make_ota_archive(tar16, version="0.2.25", ram_gb=16)
            manifest = {
                "schema": 1,
                "version": "0.2.25",
                "min_uefi_version": 4,
                "variants": {
                    "16gb": {"file": tar16.name, "sha256": sha16, "size": tar16.stat().st_size},
                },
            }
            mpath = rel / "manifest.json"
            mpath.write_text(json.dumps(manifest), encoding="utf-8")

            src = bu.ManifestSource(str(mpath), cache_dir=root / "cache")
            res = bu.perform_update(src, esp_dir=esp, cache_dir=root / "cache", ram_gb=16)
            self.assertTrue(res["ok"])
            self.assertEqual(res["version"], "0.2.25")

            # New payloads deployed
            self.assertEqual((esp / "EFI/UniXNU/Payloads/kernel.macho").read_bytes(), b"new-0.2.25-16-kernel.macho")
            # Old payloads backed up in EFI/PREV
            self.assertEqual((esp / "EFI/PREV/UniXNU/Payloads/kernel.macho").read_bytes(), b"old-0.2.20-16-kernel.macho")
            # User BaldurBootGui & pref & baldur-menu=1 preserved
            self.assertEqual((esp / "EFI/UniXNU/Drivers/BaldurBootGui.efi").read_bytes(), b"GUI_EFI_V1")
            self.assertEqual((esp / "EFI/UniXNU/Drivers/menu_assets.rgb").read_bytes(), b"RGB_ASSETS_V1")
            self.assertEqual((esp / "EFI/UniXNU/baldur_pref.cfg").read_text(encoding="utf-8"), "TB323FU-SDAM2-v1\n")
            merged_toml = (esp / "EFI/UniXNU/unixnu.toml").read_text(encoding="utf-8")
            self.assertIn("baldur-menu=1", merged_toml)
            self.assertIn("timeout = 0", merged_toml)
            self.assertIn("BaldurBootGui.efi", merged_toml)

            # Rollback restores 0.2.20 and preserves 0.2.25 in PREV
            rb = bu.perform_rollback(esp_dir=esp, cache_dir=root / "cache")
            self.assertTrue(rb["ok"])
            self.assertEqual(rb["version"], "0.2.20")
            self.assertEqual((esp / "EFI/UniXNU/Payloads/kernel.macho").read_bytes(), b"old-0.2.20-16-kernel.macho")
            self.assertEqual((esp / "EFI/PREV/UniXNU/Payloads/kernel.macho").read_bytes(), b"new-0.2.25-16-kernel.macho")

    def test_ram_mismatch_and_sha256_tamper_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            esp = _make_mock_esp(root / "esp", version="0.2.20", ram_gb=12, with_gui=False)
            tar16 = root / "baldur-macos-esp-16gb.tar.gz"
            _make_ota_archive(tar16, version="0.2.25", ram_gb=16)

            # 12GB tablet must reject 16GB package
            src_bad_ram = bu.RawEspImageSource(str(tar16), cache_dir=root / "cache")
            with self.assertRaises(ValueError):
                bu.perform_update(src_bad_ram, esp_dir=esp, cache_dir=root / "cache", ram_gb=12)

            # Tampered SHA-256 must be rejected
            tar12 = root / "baldur-ota-0.2.25-12gb.tar.gz"
            _make_ota_archive(tar12, version="0.2.25", ram_gb=12)
            mpath = root / "manifest.json"
            mpath.write_text(json.dumps({
                "schema": 1,
                "version": "0.2.25",
                "variants": {"12gb": {"file": tar12.name, "sha256": "0" * 64}},
            }), encoding="utf-8")
            src_tamper = bu.ManifestSource(str(mpath), cache_dir=root / "cache")
            with self.assertRaises(ValueError):
                bu.perform_update(src_tamper, esp_dir=esp, cache_dir=root / "cache", ram_gb=12)

    def test_ed25519_signature_verification(self) -> None:
        import base64
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            seed = bytes(range(32))
            pub_raw = bu.ed25519_public_from_seed(seed)
            # Test standard SubjectPublicKeyInfo PEM encoding
            der = bytes.fromhex("302a300506032b6570032100") + pub_raw
            pem = b"-----BEGIN PUBLIC KEY-----\n" + base64.encodebytes(der) + b"-----END PUBLIC KEY-----\n"
            pub = root / "ed25519.pub"
            pub.write_bytes(pem)
            manifest = root / "manifest.json"
            sig = root / "manifest.json.sig"
            manifest.write_text('{"schema":1,"version":"0.2.25","variants":{}}\n', encoding="utf-8")
            sig.write_bytes(bu.ed25519_sign(seed, manifest.read_bytes()))

            # Valid signature passes
            bu.verify_ed25519_signature(manifest, sig, pub)
            # Tampering manifest invalidates signature
            manifest.write_text('{"schema":1,"version":"0.2.26","variants":{}}\n', encoding="utf-8")
            with self.assertRaises(ValueError):
                bu.verify_ed25519_signature(manifest, sig, pub)

    def test_http_range_resume_download(self) -> None:
        payload = os.urandom(512 * 1024)
        expected_sha = hashlib.sha256(payload).hexdigest()

        class RangeHandler(http.server.BaseHTTPRequestHandler):
            def log_message(self, fmt: str, *args: object) -> None:
                pass

            def do_GET(self) -> None:
                rng = self.headers.get("Range")
                if rng and rng.startswith("bytes="):
                    start = int(rng.split("=", 1)[1].split("-", 1)[0])
                    chunk = payload[start:]
                    self.send_response(206)
                    self.send_header("Content-Length", str(len(chunk)))
                    self.send_header("Content-Range", f"bytes {start}-{len(payload) - 1}/{len(payload)}")
                    self.end_headers()
                    self.wfile.write(chunk)
                else:
                    self.send_response(200)
                    self.send_header("Content-Length", str(len(payload)))
                    self.end_headers()
                    self.wfile.write(payload)

        with socketserver.TCPServer(("127.0.0.1", 0), RangeHandler) as httpd:
            port = httpd.server_address[1]
            t = threading.Thread(target=httpd.serve_forever, daemon=True)
            t.start()
            try:
                with tempfile.TemporaryDirectory() as td:
                    dest = Path(td) / "blob.bin"
                    partial = dest.with_name("blob.bin.partial")
                    # Pre-seed first 200 KiB as interrupted download
                    partial.write_bytes(payload[:200 * 1024])
                    bu.download_with_resume(
                        f"http://127.0.0.1:{port}/blob.bin",
                        dest,
                        proxy="direct",
                        expected_sha256=expected_sha,
                    )
                    self.assertEqual(dest.read_bytes(), payload)
            finally:
                httpd.shutdown()

    def test_commit_verification_failure_triggers_atomic_rollback(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            esp = _make_mock_esp(root / "esp", version="0.2.20", ram_gb=16, with_gui=True)
            candidate = esp / "EFI/.stage/UniXNU"
            (candidate / "Payloads").mkdir(parents=True)
            (candidate / "Payloads/kernel.macho").write_bytes(b"corrupt-new")

            def _fail_verify() -> None:
                raise RuntimeError("simulated readback mismatch")

            with self.assertRaises(RuntimeError):
                bu._atomic_publish_unixnu(candidate, esp / "EFI/UniXNU", verify_fn=_fail_verify)

            # Original EFI/UniXNU must be restored intact
            self.assertEqual((esp / "EFI/UniXNU/Payloads/kernel.macho").read_bytes(), b"old-0.2.20-16-kernel.macho")


if __name__ == "__main__":
    unittest.main()
