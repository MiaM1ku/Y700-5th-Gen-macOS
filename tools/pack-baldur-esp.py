#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the 1 GiB FAT32 macos_esp partition image for Lenovo Legion Tab Y700 5th Gen (TB-323FU / baldur).

Stages:
  - EFI/UniXNU/unixnu.toml
  - EFI/UniXNU/Payloads/kernel.macho             (prelinked macOS 27.3 mac17j kernelcollection.bin)
  - EFI/UniXNU/Payloads/kernel.macho.adt         (SM8850 baldur ADT with UFS 4.1, GOP, APFS UUIDs, TrustCache, asmb)
  - EFI/UniXNU/Payloads/kernel.macho.trustcache  (Apple Static + Cryptex TrustCache)
  - EFI/UniXNU/Payloads/scratch-disk.img         (32-byte packed Data seed for data-persist=2)
"""

from __future__ import annotations

import argparse
import json
import shutil
import struct
import subprocess
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
XNU_KIT = ROOT / "xnu-kit"
ESP_MIB = 1024
ESP_BYTES = ESP_MIB * 1024 * 1024


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--kernel", type=Path, default=ROOT / "build/xnu/kernelcollection.bin")
    ap.add_argument("--volumes-dir", type=Path, default=ROOT / "build/macos-volumes/volumes")
    ap.add_argument("--output", type=Path, default=ROOT / "build/esp/baldur-macos-esp.img")
    ap.add_argument("--unique-chip-id", default="0000000042414C44")
    ap.add_argument("--reset-after", type=int, default=0, help="Auto-reset seconds (0 = continuous)")
    ap.add_argument("--trustcache", type=Path, default=None, help="Override trustcache path")
    ap.add_argument("--project-image", type=Path, default=None, help="Packed APFS project image appended to scratch-disk.img")
    args = ap.parse_args()

    disk_json = args.volumes_dir / "disk.json"
    default_tc = ROOT / "build/baldur-fw/baldur.trustcache"
    trustcache = args.trustcache or (default_tc if default_tc.is_file() else args.volumes_dir / "apple.trustcache")
    default_proj = ROOT / "build/baldur-fw/project-work/scratch-project.img"
    project_image = args.project_image or (default_proj if default_proj.is_file() else None)
    scratch = args.volumes_dir / "scratch-disk.img"
    for p in (args.kernel, disk_json, trustcache, scratch):
        if not p.is_file():
            raise SystemExit(f"Missing required input: {p}")

    meta = json.loads(disk_json.read_text(encoding="utf-8"))
    vols = {v["name"]: v for v in meta["main"]["volumes"]}
    root_uuid = vols["Macintosh HD"]["uuid"].upper()
    data_uuid = vols["Data"]["uuid"].upper()
    preboot_uuid = vols["Preboot"]["uuid"].upper()

    out_dir = args.output.parent
    out_dir.mkdir(parents=True, exist_ok=True)

    # 1. Compile baldur-adt.dts -> baldur-adt.dtb
    dtb_path = out_dir / "baldur-adt.dtb"
    subprocess.run([
        "docker", "run", "--rm",
        "-v", f"{ROOT}:/root_proj",
        "baldur-uefi-build:ubuntu2404",
        "bash", "-c",
        "which dtc >/dev/null 2>&1 || (apt-get update -qq && apt-get install -y -qq device-tree-compiler >/dev/null); "
        "dtc -q -I dts -O dtb -o /root_proj/build/esp/baldur-adt.dtb /root_proj/boards/baldur/baldur-adt.dts"
    ], check=True)

    # 2. Generate full macOS 27.3 desktop ADT for baldur using xnu-kit
    # devicetree.py (Apple Silicon V3 NVRAM 'NVV3' 64 KiB + nvram-raw=0).
    sys.path.insert(0, str(XNU_KIT / "boot/adt"))
    from unixnu import devicetree  # noqa: E402

    board = tomllib.loads((ROOT / "boards/baldur/board.toml").read_text(encoding="utf-8"))
    gop = tomllib.loads((ROOT / "boards/baldur/gop.toml").read_text(encoding="utf-8"))

    # Match baldur-adt.dts memory@8c0000000 (13 GiB clean high-DDR bank):
    # - 12.75 GiB (0x330000000) managed window (leaves 256 MiB headroom for UEFI DXE; requires updated boot_b DarwinBoot)
    board.setdefault("payload", {})["dram_size"] = "0x340000000"
    p_adt = board["payload"].setdefault("adt", {})
    p_adt["owned_memory_size"] = "0x330000000"
    p_adt["root_match_volume_uuid"] = root_uuid
    p_adt["packed_data_ramdisk"] = True
    p_adt["persistent_data"] = True

    adt = board.setdefault("adt", {})
    adt.setdefault("root", {}).setdefault("string", {}).update({
        "model": "Mac17,11",
        "target-type": "K114c",
        "target-sub-type": "K114cAP",
        "compatible": "K114cAP",
    })
    chosen = adt.setdefault("chosen", {})
    chosen.setdefault("string", {}).update({
        "osenvironment": "main",
        "crypto-hash-method": "sha2-384",
        "owner-preboot-uuid": preboot_uuid,
        "boot-uuid": data_uuid,
        "system-firmware-version": "Y700-5th-SM8850",
        "firmware-version": "DarwinBoot-baldur",
        "dram-type": "LPDDR5X",
        "baldur-boot-args": (
            "vm_compressor=4 droidvm-timebase-hz=24000000 "
            "panic_on_crash_disabled=1 "
            "native-gop-display-status=1 native-gop-display-builtin=1 native-gop-display-copy=3 native-gop-display-hz=165 stdio-log=WindowServer"
            + (
                " project-image=1 gpuprobe=7 iceagx_client=1 baldur-touch=1"
                " baldur-adsp=1 baldur-battery=1 sm8750-sensors=4 sm8750-sensors-axes=a-x+y+z sm8750-rotate=3 tu-cb=0 ci-mps=0"
                " baldur-buttons=2 baldur-backlight=2"
                " baldur-usbhost=1 sm8750-usbhost=6 sm8750-usbhost-a2=1 sm8750-usbhost-smmu=2 sm8750-usbhost-spmi=0 sm8750-usbhost-probe=0 sm8750-usbhost-delay=15"
                " baldur-wifi=1 sm8750-wifi=8 sm8750-wifi-blind=1 sm8750-wifi-l8status=0"
                " sm8750-wifi-iova=1 sm8750-wifi-apple80211=1 sm8750-wifi-native-boot=1"
                " sm8750-wifi-phy=3 sm8750-wifi-sheng=0x7b"
                " baldur-bt=1 sm8750-bt=1"
                " sm8750-rtc=1 baldur-thermal=1 baldur-cpufreq=1 baldur-cpuidle=1"
                " baldur-video=6 baldur-video-vt=1 baldur-audio=3"
                if project_image else ""
            )
        ),
    })
    chosen.setdefault("u32", {}).update({
        "board-id": 4,
        "security-domain": 1,
        "kernel-ctrr-to-be-enabled": 0,
        "display-scale": 2,
    })
    chosen.setdefault("bytes", {}).update({
        "boot-manifest-hash": "00" * 48,
        "syscfg-v2-data": "ff" * 24,
        "mac-address-wifi0": "025049414e01",
        "darwinboot-memory-outside": "00" * (16 * 16),
        "darwinboot-memory-outside-kept": (
            struct.pack("<QQ", 0x8C0000000, 0x40000000)
            + struct.pack("<QQ", 0xA00000000, 0x200000000)
        ).hex(),
    })
    # Extract /chosen child nodes (e.g. asmb) so devicetree.py typed_properties()
    # only sees property tables, then attach them via patched_node("chosen").
    chosen["asmb"] = {
        "u64": {"lp-sip0": 2},
        "u32": {"lp-sip1": 1},
    }
    chosen_children = []
    for k in list(chosen.keys()):
        if k not in devicetree.PROPERTY_TYPES:
            chosen_children.append(devicetree.platform_node(k, chosen.pop(k)))
    adt.setdefault("defaults", {}).setdefault("u32", {}).update({
        "sleep-disabled": 1,
        "vmm-present": 0,
        "no-effaceable-storage": 1,
        "kern.maxvnodes": 32768,
    })
    adt.setdefault("product", {}).setdefault("u32", {}).update({
        "udid-version": 2,
    })
    adt.setdefault("product", {}).setdefault("string", {}).update({
        "product-name": "Lenovo Legion Tab Y700 5th Gen",
        "product-soc-name": "Snapdragon 8 Elite Gen 5",
        "fdr-product-type": "Mac17,11",
        "sub-product-type": "Mac17,11",
        "artwork-display-gamut": "sRGB",
    })

    extra = [devicetree.platform_node(name, tbl) for name, tbl in gop.get("arm-io", {}).items()]
    extra.append(devicetree.node("sm8750-bt", [("bt-address", bytes.fromhex("025049414e02"))]))
    extra.append(devicetree.node("bluetooth", [
        ("device_type", b"bluetooth\0"),
        ("transport-encoding", struct.pack("<I", 1)),
        ("transport-speed", struct.pack("<I", 3200000)),
    ]))
    orig_node = devicetree.node
    def patched_node(name, properties=(), children=()):
        if name == "arm-io":
            return orig_node(name, properties, [*children, *extra])
        if name == "chosen":
            return orig_node(name, properties, [*children, *chosen_children])
        return orig_node(name, properties, children)
    devicetree.node = patched_node
    try:
        adt_bytes = devicetree.generate(
            dtb_path,
            board,
            unique_chip_id=args.unique_chip_id,
            data=True,
            trust=True,
            addon=bool(project_image),
        )
    finally:
        devicetree.node = orig_node

    # 3. Stage EFI tree
    stage_dir = out_dir / "stage"
    shutil.rmtree(stage_dir, ignore_errors=True)
    payloads_dir = stage_dir / "EFI/UniXNU/Payloads"
    payloads_dir.mkdir(parents=True)
    shutil.copyfile(args.kernel, payloads_dir / "kernel.macho")
    (payloads_dir / "kernel.macho.adt").write_bytes(adt_bytes)
    shutil.copyfile(trustcache, payloads_dir / "kernel.macho.trustcache")
    # Keep scratch-disk.img as the single 32-byte DBRDISK1 Data seed so flashed boot_b's
    # PackedRamdisk.h accepts it cleanly; carry the 29 MiB packed Project APFS image inside
    # Payloads/kernel.macho.gpuaddon ("NGPUADD2PROJ_4K\0" + 4K-aligned payload), read by NativeRamBlock.
    (payloads_dir / "scratch-disk.img").write_bytes(scratch.read_bytes())
    if project_image:
        proj_bytes = project_image.read_bytes()
        total_len = 4096 + len(proj_bytes)
        assert total_len <= 64 * 1024 * 1024, f"gpuaddon exceeds DarwinBoot 64 MiB limit ({total_len} B)"
        hdr = b"NGPUADD2PROJ_4K\x00" + struct.pack("<Q", total_len) + bytes(4096 - 24)
        (payloads_dir / "kernel.macho.gpuaddon").write_bytes(hdr + proj_bytes)

    sensors_pack = ROOT / "build/baldur-fw/baldur-sensors-fallback.pack"
    if sensors_pack.is_file():
        darwin_dir = stage_dir / "EFI/DARWIN"
        darwin_dir.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(sensors_pack, darwin_dir / "baldur-sensors.pack")

    buttons_efi = ROOT / "build/uefi/BaldurButtonsDxe.efi"
    driver_toml = ""
    if buttons_efi.is_file():
        drv_dir = stage_dir / "EFI/UniXNU/Drivers"
        drv_dir.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(buttons_efi, drv_dir / "BaldurButtonsDxe.efi")
        driver_toml = (
            '[[driver]]\n'
            'path = "Drivers/BaldurButtonsDxe.efi"\n'
            'connect = true\n'
        )

    # Keep unixnu.toml args strictly under 255 bytes (UniXNU parser limit);
    # remaining kernel-only flags live in ADT /chosen/baldur-boot-args (k27 0066).
    # Drop native-gop-display-builtin=1 (no backlight kext yet); trace WindowServer
    # stdout/stderr/exec/exit to see why first frame has not arrived.
    boot_args = (
        "sheng-smp=1 baldur-skip-legacy=1 native-ufs-root=1 "
        "data-persist=2 offline-apfs-load=1 rootauth=0 acm_fastsim=1 "
        "pstore-console=0xc2040000 pstore-console-size=0x38000 "
        "pstore-console-zone=0x40000"
    )
    if args.reset_after:
        boot_args += f" baldur-reset-after={args.reset_after}"
    assert len(boot_args) < 250, f"unixnu.toml boot_args too long ({len(boot_args)} B)"

    unixnu_toml = (
        'version = 1\n'
        '[boot]\n'
        'timeout = 5\n'
        'default = "macos"\n'
        '[kits]\n'
        'autoload = false\n'
        + driver_toml +
        '[[entry]]\n'
        'id = "macos"\n'
        'title = "macOS 27.3 (Y700 5th Gen)"\n'
        'type = "xnu"\n'
        'path = "Payloads/kernel.macho"\n'
        'initrd = "Payloads/scratch-disk.img"\n'
        f'args = "{boot_args}"\n'
        '[[entry]]\n'
        'id = "android"\n'
        'title = "Restart to Android"\n'
        'type = "action"\n'
        'action = "reset"\n'
        '[[entry]]\n'
        'id = "shutdown"\n'
        'title = "Shutdown"\n'
        'type = "action"\n'
        'action = "shutdown"\n'
    )
    (stage_dir / "EFI/UniXNU/unixnu.toml").write_text(unixnu_toml, encoding="utf-8")

    # 4. Build 1 GiB FAT32 image with 4096-byte sectors (exact match for UFS LUN0 sda15)
    subprocess.run([
        "docker", "run", "--rm",
        "-v", f"{out_dir}:/out",
        "baldur-uefi-build:ubuntu2404",
        "bash", "-c",
        f"which mcopy >/dev/null 2>&1 || (apt-get update -qq && apt-get install -y -qq mtools dosfstools >/dev/null); "
        f"rm -f /out/{args.output.name} && truncate -s {ESP_BYTES} /out/{args.output.name} && "
        f"mkfs.vfat -F 32 -S 4096 -s 1 -n MACOS_ESP /out/{args.output.name} >/dev/null && "
        f"mcopy -s -i /out/{args.output.name} /out/stage/EFI ::/"
    ], check=True)
    print(f"READY: {args.output} ({ESP_MIB} MiB, ADT={len(adt_bytes)} B, root={root_uuid}, data={data_uuid})")


if __name__ == "__main__":
    main()
