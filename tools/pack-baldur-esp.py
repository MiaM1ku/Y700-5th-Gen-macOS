#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the 1 GiB FAT32 macos_esp partition image for Lenovo Legion Tab Y700 5th Gen (TB-323FU / baldur).

Stages:
  - EFI/UniXNU/unixnu.toml
  - EFI/UniXNU/Drivers/ (buttons and bilingual picker with RGB assets for full images)
  - EFI/UniXNU/Payloads/kernel.macho             (prelinked macOS 27.3 mac17j kernelcollection.bin)
  - EFI/UniXNU/Payloads/kernel.macho.adt         (SM8850 baldur ADT with UFS 4.1, GOP, APFS UUIDs, TrustCache, asmb)
  - EFI/UniXNU/Payloads/kernel.macho.trustcache  (Apple Static + Cryptex TrustCache)
  - EFI/UniXNU/Payloads/scratch-disk.img         (32-byte packed Data seed for data-persist=2)
"""

from __future__ import annotations

import argparse
import json
import re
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


# Verified 2 MiB-aligned free HLOS RAM spans below 4 GiB (from live-fdt.dtb baldur-memory-16gb.json),
# strictly disjoint from all firmware/TZ/ADSP/TrustUI/OEM_VM/Display/Ramoops reservations,
# all UEFI FD/Kernel/DXE_Heap/XNU_Payload regions, AND the dedicated 32 MiB external DP scanout
# carveout at 0xEE000000..0xF0000000 (634 MiB total adopted into XNU VM).
LOW_2G_OUTSIDE_SPANS: tuple[tuple[int, int], ...] = (
    (0x9D000000, 0x02C00000),  # 44 MiB
    (0xA5A00000, 0x01600000),  # 22 MiB
    (0xC2200000, 0x15600000),  # 342 MiB (above ramoops 0xC2000000..0xC20C0000 with guard)
    (0xDFE00000, 0x0E200000),  # 226 MiB (0xEE000000..0xF0000000 reserved for 32 MiB ext DP scanout)
)
# Verified 2 MiB-aligned free HLOS RAM spans below 4 GiB from live-fdt-24gb.dtb (baldur-memory-24gb.json,
# SM8850P_24+1024_13): splits 0xC2200000..0xD7800000 around Gunyah hypervisor_extended_heap_region@0xc3dd0000
# (0xC3DD0000..0xC4800000, no-map), adopting 622 MiB total into XNU VM.
LOW_2G_OUTSIDE_SPANS_24GB: tuple[tuple[int, int], ...] = (
    (0x9D000000, 0x02C00000),  # 44 MiB
    (0xA5A00000, 0x01600000),  # 22 MiB
    (0xC2200000, 0x01A00000),  # 26 MiB (above ramoops 0xC2000000..0xC20C0000, below hyp_ext_heap 0xC3DD0000)
    (0xC4800000, 0x13000000),  # 304 MiB (above hyp_ext_heap 0xC3DD0000..0xC4800000, below xbl_ramdump 0xD7800000)
    (0xDFE00000, 0x0E200000),  # 226 MiB (0xEE000000..0xF0000000 reserved for 32 MiB ext DP scanout)
)
EXT_DP_SCANOUT_BASE = 0xEE000000
EXT_DP_SCANOUT_SIZE = 0x02000000  # 32 MiB: fits 3072x1920x4 (22.5 MiB) & 3840x2160x4 (31.6 MiB)

RAM_PROFILES: dict[int, dict[str, object]] = {
    24: {
        # 24 GB TB-323FU (24+1024): low 2 GiB (0x80000000..0x100000000) + high 22 GiB (0x880000000..0xE00000000).
        # Clean contiguous high-DDR bank above 0x8C0000000 is 21 GiB (0x540000000);
        # 20.9375 GiB (0x53C000000) managed window leaves 64 MiB top-down headroom for UEFI DXE,
        # plus 622 MiB adopted from low 2 GiB via darwinboot-memory-outside (~21.54 GiB usable).
        # Requires matching 24 GB UEFI boot_b (RAM_High_21G @ 0x8C0000000 + 0x540000000, DarwinWindowSizeValid <= 24 GiB).
        "dts_reg": "<0x8 0xc0000000 0x5 0x40000000>",
        "dram_size": 0x540000000,
        "total_dram_size": 0x600000000,
        "dram_banks": [(0x80000000, 0x80000000), (0x880000000, 0x580000000)],
        "owned_memory_size": 0x53C000000,
        "outside": LOW_2G_OUTSIDE_SPANS_24GB,
        "outside_kept": [(0xC3DD0000, 0x00A30000), (0x8C0000000, 0x140000000), (0xA00000000, 0x400000000)],
    },
    16: {
        # 16 GB TB-323FU: low 2 GiB (0x80000000..0x100000000) + high 14 GiB (0x880000000..0xC00000000).
        # Clean contiguous high-DDR bank above 0x8C0000000 is 13 GiB (0x340000000);
        # 12.9375 GiB (0x33C000000) managed window leaves 64 MiB top-down headroom for UEFI DXE,
        # plus 666 MiB adopted from low 2 GiB via darwinboot-memory-outside (~13.59 GiB total).
        "dts_reg": "<0x8 0xc0000000 0x3 0x40000000>",
        "dram_size": 0x340000000,
        "total_dram_size": 0x400000000,
        "dram_banks": [(0x80000000, 0x80000000), (0x880000000, 0x380000000)],
        "owned_memory_size": 0x33C000000,
        "outside": LOW_2G_OUTSIDE_SPANS,
        "outside_kept": [(0x8C0000000, 0x40000000), (0xA00000000, 0x200000000)],
    },
    12: {
        # 12 GB TB-323FU: low 2 GiB (0x80000000..0x100000000) + high 10 GiB (0x880000000..0xB00000000).
        # Clean contiguous high-DDR bank above 0x8C0000000 is 9 GiB (0x240000000);
        # 8.9375 GiB (0x23C000000) managed window leaves 64 MiB top-down headroom for UEFI DXE,
        # plus 666 MiB adopted from low 2 GiB via darwinboot-memory-outside (~9.59 GiB total).
        # Requires matching 12 GB UEFI boot_b (RAM_High_9G @ 0x8C0000000 + 0x240000000).
        "dts_reg": "<0x8 0xc0000000 0x2 0x40000000>",
        "dram_size": 0x240000000,
        "total_dram_size": 0x300000000,
        "dram_banks": [(0x80000000, 0x80000000), (0x880000000, 0x280000000)],
        "owned_memory_size": 0x23C000000,
        "outside": LOW_2G_OUTSIDE_SPANS,
        "outside_kept": [(0x8C0000000, 0x40000000), (0xA00000000, 0x100000000)],
    },
}

USERLAND_CRITICAL_BOOT_ARGS = (
    "sm8750-rotate=3",
    "sm8750-wifi-native-boot=1",
)


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--kernel", type=Path, default=ROOT / "build/xnu/kernelcollection.bin")
    ap.add_argument("--volumes-dir", type=Path, default=ROOT / "build/macos-volumes/volumes")
    ap.add_argument("--output", type=Path, default=None)
    ap.add_argument("--ram-gb", type=int, choices=sorted(RAM_PROFILES), default=16,
                    help="Target TB-323FU RAM variant in GiB (12 = 8.94 GiB, 16 = 12.94 GiB, 24 = 20.94 GiB main window + low-2G outside)")
    ap.add_argument("--unique-chip-id", default="0000000042414C44")
    ap.add_argument("--reset-after", type=int, default=0, help="Auto-reset seconds (0 = continuous)")
    ap.add_argument("--with", dest="with_drivers", action="append", default=[],
                    choices=("torch", "camera", "panel-sleep", "wifi-link", "ufs-suspend", "buttons-sleep", "wifi-sleepoff", "touch-dt2w"),
                    help="Turn on this opt-in driver or power feature (repeatable; panel-sleep is now enabled by default)")
    ap.add_argument("--ufs-ahit", type=int, default=5,
                    help="UFS auto-hibernate idle timer in ms (native-ufs-ahit=MS, 1..100000; default 5, 0 = off)")
    ap.add_argument("--without", action="append", default=[],
                    choices=("sdhc", "sdhc-rw", "gpu-ifpc", "gpu-minbw", "panel-sleep", "dp-rgb10", "dp-audio",
                             "backlight-auto", "audio-idle-quiesce", "haptics", "ring", "boot-gui", "menu-memory"),
                    help="Disable a default feature (repeatable). boot-gui restores UniXNU. "
                         "menu-memory omits the TB323FU SDAM2 preference marker.")
    ap.add_argument("--trustcache", type=Path, default=None, help="Override trustcache path")
    ap.add_argument("--project-image", type=Path, default=None, help="Packed APFS project image appended to scratch-disk.img")
    ap.add_argument("--usb-mode", choices=("dual-role", "host", "device"), default="dual-role",
                    help="USB controller policy: dual-role (DWC3 CDC-NCM + AppleUSBXHCI handoff), host (standalone), or device (CDC-NCM only)")
    args = ap.parse_args()

    if args.ufs_ahit != 0 and not (1 <= args.ufs_ahit <= 100000):
        raise SystemExit("--ufs-ahit must be 0 (off) or in 1..100000 ms")

    if args.output is None:
        default_name = "baldur-macos-esp.img" if args.ram_gb == 16 else f"baldur-macos-esp-{args.ram_gb}gb.img"
        args.output = ROOT / "build/esp" / default_name
    else:
        args.output = args.output.resolve()
    ram_cfg = RAM_PROFILES[args.ram_gb]

    disk_json = args.volumes_dir / "disk.json"
    default_tc = ROOT / "build/baldur-fw/baldur.trustcache"
    trustcache = args.trustcache or (default_tc if default_tc.is_file() else args.volumes_dir / "apple.trustcache")
    default_proj = ROOT / "build/baldur-fw/project-work/scratch-project.img"
    project_image = args.project_image or (default_proj if default_proj.is_file() else None)
    scratch = args.volumes_dir / "scratch-disk.img"
    for p in (args.kernel, disk_json, trustcache, scratch):
        if not p.is_file():
            raise SystemExit(f"Missing required input: {p}")

    buttons_efi = ROOT / "build/uefi/BaldurButtonsDxe.efi"
    gui_dir = ROOT / "tools/baldur-boot-gui"
    picker_efi = gui_dir / "BaldurBootGui.efi"
    picker_assets = gui_dir / "src/menu_assets.rgb"
    # Keep minimal, kernel-only images on the original UniXNU path.
    use_gui = project_image is not None and "boot-gui" not in args.without
    if use_gui:
        for driver in (buttons_efi, picker_efi):
            if not driver.is_file() or driver.stat().st_size == 0:
                raise SystemExit(f"Missing or empty boot driver: {driver} (use --without boot-gui for UniXNU)")
        # Match deploy_picker.sh's RGB888 layout check against menu_assets.h before building either RAM variant.
        picker_header = gui_dir / "src/menu_assets.h"
        expected_assets_size = 24_206_562
        if picker_header.is_file():
            m = re.search(
                r"moving_tip\s*=\s*\{\s*(\d+)\s*,\s*\d+\s*,\s*\d+\s*,\s*(\d+)\s*,\s*(\d+)\s*\}",
                picker_header.read_text(encoding="ascii"),
            )
            if not m:
                raise SystemExit(f"Invalid menu assets header (moving_tip missing): {picker_header}")
            expected_assets_size = int(m.group(1)) + 3 * int(m.group(2)) * int(m.group(3))
        if not picker_assets.is_file() or picker_assets.stat().st_size != expected_assets_size:
            raise SystemExit(
                f"Missing or invalid menu assets: {picker_assets} (expected {expected_assets_size} B)"
            )

    meta = json.loads(disk_json.read_text(encoding="utf-8"))
    vols = {v["name"]: v for v in meta["main"]["volumes"]}
    root_uuid = vols["Macintosh HD"]["uuid"].upper()
    data_uuid = vols["Data"]["uuid"].upper()
    preboot_uuid = vols["Preboot"]["uuid"].upper()

    out_dir = args.output.parent
    out_dir.mkdir(parents=True, exist_ok=True)

    # 1. Compile baldur-adt.dts (with target RAM variant memory@8c0000000 span) -> baldur-adt-<N>gb.dtb
    dts_src = (ROOT / "boards/baldur/baldur-adt.dts").read_text(encoding="utf-8")
    base_reg = str(RAM_PROFILES[16]["dts_reg"])
    target_reg = str(ram_cfg["dts_reg"])
    if base_reg not in dts_src:
        raise SystemExit(f"Expected {base_reg} in boards/baldur/baldur-adt.dts")
    dts_variant = out_dir / f"baldur-adt-{args.ram_gb}gb.dts"
    dts_variant.write_text(dts_src.replace(base_reg, target_reg, 1), encoding="utf-8")
    dtb_path = out_dir / f"baldur-adt-{args.ram_gb}gb.dtb"
    subprocess.run([
        "docker", "run", "--rm",
        "-v", f"{out_dir}:/out",
        "baldur-uefi-build:ubuntu2404",
        "bash", "-c",
        "which dtc >/dev/null 2>&1 || (apt-get update -qq && apt-get install -y -qq device-tree-compiler >/dev/null); "
        f"dtc -q -I dts -O dtb -o /out/{dtb_path.name} /out/{dts_variant.name}"
    ], check=True)

    # 2. Generate full macOS 27.3 desktop ADT for baldur using xnu-kit
    # devicetree.py (Apple Silicon V3 NVRAM 'NVV3' 64 KiB + nvram-raw=0).
    sys.path.insert(0, str(XNU_KIT / "boot/adt"))
    from unixnu import devicetree  # noqa: E402

    board = tomllib.loads((ROOT / "boards/baldur/board.toml").read_text(encoding="utf-8"))
    gop = tomllib.loads((ROOT / "boards/baldur/gop.toml").read_text(encoding="utf-8"))

    # Match target RAM variant clean high-DDR span above 0x8C0000000:
    # - 24 GB: 21 GiB (0x540000000) bank, 20.9375 GiB (0x53C000000) managed window
    # - 16 GB: 13 GiB (0x340000000) bank, 12.9375 GiB (0x33C000000) managed window
    # - 12 GB:  9 GiB (0x240000000) bank,  8.9375 GiB (0x23C000000) managed window
    dram_size = int(ram_cfg["dram_size"])
    owned_size = int(ram_cfg["owned_memory_size"])
    board.setdefault("payload", {})["dram_size"] = hex(dram_size)
    p_adt = board["payload"].setdefault("adt", {})
    p_adt["owned_memory_size"] = hex(owned_size)
    p_adt["root_match_volume_uuid"] = root_uuid
    p_adt["packed_data_ramdisk"] = True
    p_adt["persistent_data"] = True

    usb_mode_args = {
        "dual-role": (
            " baldur-usb=1 sm8750-usb=2 sm8750-usb-net=1 sm8750-usb-net-txflow=1"
            " sm8750-usb-handoff=1 sm8750-usb-smmu=2"
            " baldur-usbhost=1 sm8750-usbhost=4 sm8750-usbhost-handoff=6"
            " sm8750-usbhost-a2=1 sm8750-usbhost-smmu=2"
        ),
        "host": (
            " baldur-usbhost=1 sm8750-usbhost=6 sm8750-usbhost-a2=1"
            " sm8750-usbhost-smmu=2 sm8750-usbhost-spmi=0 sm8750-usbhost-probe=0"
            " sm8750-usbhost-delay=15"
        ),
        "device": (
            " baldur-usb=1 sm8750-usb=2 sm8750-usb-net=1 sm8750-usb-net-txflow=1"
            " sm8750-usb-smmu=2"
        ),
    }[args.usb_mode]

    with_set = set(args.with_drivers)
    buttons_sleep_val = 1 if "buttons-sleep" in with_set else 0
    wifi_sleepoff_val = 1 if "wifi-sleepoff" in with_set else 0
    touch_dt2w_val = 1 if "touch-dt2w" in with_set else 0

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
                " baldur-adsp=1 baldur-battery=1 sm8750-sensors=4 sm8750-sensors-axes=a-x+y+z sm8750-rotate=3"
                " baldur-buttons=2 baldur-backlight=2"
                " baldur-wifi=1 sm8750-wifi=8 sm8750-wifi-blind=1 sm8750-wifi-l8status=0"
                " sm8750-wifi-iova=1 sm8750-wifi-apple80211=1 sm8750-wifi-native-boot=1"
                " sm8750-wifi-phy=3 sm8750-wifi-sheng=0x7b"
                " baldur-bt=1 sm8750-bt=1"
                " sm8750-rtc=1 baldur-thermal=1 baldur-cpufreq=1"
                f" baldur-cpuidle=1 baldur-s2idle=1 baldur-s2idle-state=1 baldur-buttons-sleep={buttons_sleep_val} sm8750-wifi-sleepoff={wifi_sleepoff_val} baldur-touch-dt2w={touch_dt2w_val}"
                " baldur-port-events=1 baldur-dp=4 native-gop-display-ext=1"
                f" native-gop-display-ext-fb={EXT_DP_SCANOUT_BASE:#x}"
                f" native-gop-display-ext-size={EXT_DP_SCANOUT_SIZE:#x}"
                " baldur-video=6 baldur-video-vt=1 baldur-audio=3"
                " agx-glbundle=2 agx-nmone=0 agx-nmfb=0 agx-nmv2=/"
                + "".join(f" {arg}" for name, arg in (
                    ("torch", "baldur-torch=2"),
                    ("camera", "baldur-camera=1"),
                    ("wifi-link", "sm8750-wifi-link=2"),
                    ("ufs-suspend", "native-ufs-suspend=1"),
                ) if name in with_set)
                + ("" if "panel-sleep" in args.without else " sm8750-dpu-panel=1")
                + ("" if "dp-rgb10" in args.without else " baldur-dp-rgb10=1")
                + ("" if "dp-audio" in args.without else " baldur-dp-audio=1")
                + ("" if "backlight-auto" in args.without else " baldur-backlight-auto=1")
                + ("" if "audio-idle-quiesce" in args.without else " baldur-audio-idle-quiesce=1")
                + ("" if "haptics" in args.without else " baldur-haptics=2")
                + ("" if "ring" in args.without else " baldur-ring=2")
                + (f" native-ufs-ahit={args.ufs_ahit}" if args.ufs_ahit > 0 else "")
                + ("" if "sdhc" in args.without else (" baldur-sdhc=1" + ("" if "sdhc-rw" in args.without else " baldur-sdhc-rw=1"))) +
                # The station dozes between beacons once idle (machdep.sm8750_wifi_ps switches it live).
                " sm8750-wifi-ps=1"
                + usb_mode_args
                # The GMU takes the power off the GPU core between two frames, as Android's kernel lets it.
                + ("" if "gpu-ifpc" in args.without else " gpu-ifpc=1")
                + ("" if "gpu-minbw" in args.without else " gpu-minbw=1")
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
    outside_raw = b"".join(struct.pack("<QQ", base, size) for base, size in ram_cfg["outside"])
    assert len(ram_cfg["outside"]) <= 16, "Exceeds XNU ARM_VM_OUTSIDE_RANGES (16)"
    chosen.setdefault("bytes", {}).update({
        "boot-manifest-hash": "00" * 48,
        "syscfg-v2-data": "ff" * 24,
        # Placeholder: the kernel derives each tablet's own address (drivers/common/include/BaldurUnitSeed.h).
        "mac-address-wifi0": "025049414e01",
        "darwinboot-dram-banks": b"".join(
            struct.pack("<QQ", base, size) for base, size in ram_cfg["dram_banks"]
        ).hex(),
        "darwinboot-memory-outside": outside_raw.ljust(16 * 16, b"\0").hex(),
        "darwinboot-memory-outside-kept": b"".join(
            struct.pack("<QQ", base, size) for base, size in ram_cfg["outside_kept"]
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
            # Replace dram-base / dram-size with full multi-bank DDR range (0x80000000..end) so
            # XNU arm_vm_outside_init() accepts low-2GiB darwinboot-memory-outside spans while
            # darwinboot-dram-banks prevents the inter-bank hole from being treated as DRAM.
            total_dram = int(ram_cfg["total_dram_size"])
            patched_props = []
            for k, v in properties:
                if k == "dram-base":
                    patched_props.append((k, struct.pack("<Q", 0x80000000)))
                elif k == "dram-size":
                    patched_props.append((k, struct.pack("<Q", total_dram)))
                else:
                    patched_props.append((k, v))
            return orig_node(name, patched_props, [*children, *chosen_children])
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
    stage_name = f"stage-{args.ram_gb}gb"
    stage_dir = out_dir / stage_name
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

    drv_dir = stage_dir / "EFI/UniXNU/Drivers"
    driver_toml = ""
    if buttons_efi.is_file():
        drv_dir.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(buttons_efi, drv_dir / "BaldurButtonsDxe.efi")
        driver_toml = (
            '[[driver]]\n'
            'path = "Drivers/BaldurButtonsDxe.efi"\n'
            'connect = true\n'
        )

    if use_gui:
        shutil.copyfile(picker_efi, drv_dir / picker_efi.name)
        shutil.copyfile(picker_assets, drv_dir / picker_assets.name)
        if "menu-memory" not in args.without:
            (stage_dir / "EFI/UniXNU/baldur_pref.cfg").write_bytes(b"TB323FU-SDAM2-v1\n")
        driver_toml += (
            '[[driver]]\n'
            'path = "Drivers/BaldurBootGui.efi"\n'
            'connect = false\n'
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
    if use_gui:
        boot_args += " baldur-menu=1"
    if args.reset_after:
        boot_args += f" baldur-reset-after={args.reset_after}"
    assert len(boot_args) < 250, f"unixnu.toml boot_args too long ({len(boot_args)} B)"
    merged_boot_args = boot_args + " " + chosen["string"]["baldur-boot-args"]
    if project_image:
        for flag in USERLAND_CRITICAL_BOOT_ARGS:
            idx = merged_boot_args.find(flag)
            assert idx >= 0 and idx + len(flag) <= 1023, (
                f"Userland boot-arg '{flag}' exceeds 1023-byte kern.bootargs clip "
                f"(end={idx + len(flag) if idx >= 0 else -1}, total={len(merged_boot_args)})"
            )

    unixnu_toml = (
        'version = 1\n'
        '[boot]\n'
        f'timeout = {0 if use_gui else 5}\n'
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
    )
    if not use_gui:
        unixnu_toml += (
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
        f"mcopy -s -i /out/{args.output.name} /out/{stage_name}/EFI ::/"
    ], check=True)
    print(
        f"READY: {args.output} ({ESP_MIB} MiB, RAM={args.ram_gb}GB, "
        f"dram={dram_size:#x}, owned={owned_size:#x}, ADT={len(adt_bytes)} B, "
        f"boot_args={len(merged_boot_args)} B, root={root_uuid}, data={data_uuid})"
    )


if __name__ == "__main__":
    main()
