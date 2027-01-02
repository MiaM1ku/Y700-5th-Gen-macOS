#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host packager: create baldur-ota-<version>-{12gb,16gb}.tar.gz + manifest.json (+ optional Ed25519 .sig)."""

from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tarfile


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(1 << 20)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def pack_stage_dir(stage_dir: Path, out_tar: Path) -> dict:
    efi_unixnu = stage_dir / "EFI/UniXNU"
    if not (efi_unixnu / "Payloads/kernel.macho").is_file():
        raise SystemExit(f"Missing EFI/UniXNU/Payloads/kernel.macho in {stage_dir}")
    out_tar.parent.mkdir(parents=True, exist_ok=True)
    with tarfile.open(out_tar, "w:gz") as tf:
        tf.add(stage_dir / "EFI", arcname="EFI")
    return {
        "filename": out_tar.name,
        "size": out_tar.stat().st_size,
        "sha256": sha256_file(out_tar),
    }


def main() -> None:
    ap = argparse.ArgumentParser(description="Pack Y700 5th Gen OTA archives and manifest.json")
    ap.add_argument("--version", required=True, help="SemVer version, e.g. 0.2.25")
    ap.add_argument("--stage-12gb", type=Path, default=None, help="Path to build/esp/stage-12gb")
    ap.add_argument("--stage-16gb", type=Path, default=None, help="Path to build/esp/stage-16gb")
    ap.add_argument("--base-url", default="", help="Base HTTPS URL prefix for archive links (empty = relative file)")
    ap.add_argument("--min-uefi-version", type=int, default=4)
    ap.add_argument("--release-notes", default="")
    ap.add_argument("--ed25519-key", type=Path, default=None, help="Optional Ed25519 private key PEM to sign manifest.json")
    ap.add_argument("--out-dir", type=Path, required=True)
    args = ap.parse_args()

    if not args.stage_12gb and not args.stage_16gb:
        raise SystemExit("Provide at least one of --stage-12gb or --stage-16gb")

    args.out_dir.mkdir(parents=True, exist_ok=True)
    variants: dict[str, dict] = {}
    for ram_gb, sdir in ((12, args.stage_12gb), (16, args.stage_16gb)):
        if not sdir:
            continue
        tar_name = f"baldur-ota-{args.version}-{ram_gb}gb.tar.gz"
        info = pack_stage_dir(sdir, args.out_dir / tar_name)
        entry = {
            "sha256": info["sha256"],
            "size": info["size"],
        }
        if args.base_url:
            entry["url"] = args.base_url.rstrip("/") + "/" + tar_name
        else:
            entry["file"] = tar_name
        variants[f"{ram_gb}gb"] = entry

    manifest = {
        "schema": 1,
        "version": args.version.removeprefix("v"),
        "min_uefi_version": args.min_uefi_version,
        "release_notes": args.release_notes,
        "variants": variants,
    }
    manifest_path = args.out_dir / "manifest.json"
    manifest_path.write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")

    if args.ed25519_key:
        import sys as _sys
        _sys.path.insert(0, str(Path(__file__).resolve().parent))
        import baldur_update as _bu  # noqa: E402
        sig_path = args.out_dir / "manifest.json.sig"
        raw_key = args.ed25519_key.read_bytes().strip()
        if len(raw_key) == 64 and all(c in b"0123456789abcdefABCDEF" for c in raw_key):
            seed = bytes.fromhex(raw_key.decode("ascii"))
        elif len(raw_key) == 32:
            seed = raw_key
        else:
            subprocess.run(
                [
                    "openssl", "pkeyutl", "-sign",
                    "-inkey", str(args.ed25519_key),
                    "-rawin", "-in", str(manifest_path),
                    "-out", str(sig_path),
                ],
                check=True,
            )
            seed = None
        if seed is not None:
            sig_path.write_bytes(_bu.ed25519_sign(seed, manifest_path.read_bytes()))
        print(f"SIGNED: {sig_path}")
    print(f"READY: {manifest_path}")


if __name__ == "__main__":
    main()
