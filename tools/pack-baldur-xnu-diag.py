#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Pack a RAM-only XNU 27.3 diagnostic boot_a image for Lenovo Legion Y700 5th Gen (TB-323FU / baldur).

Does NOT touch any UFS partitions or Android userdata.
Requires:
  - y700-5th-macos/build/uefi/SILICIUM_UEFI.fd (with UniXNU + DarwinBoot + UniXNURamDiskDxe)
  - y700-5th-macos/build/xnu/builder/out/k27/kernel.macho (compiled XNU 27.3 kernel)
  - ./boot_b.img (target tablet's own live boot backup for locked-BL efisp v4 repack)
"""

from __future__ import annotations

import argparse
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
WORKSPACE = ROOT.parent
UNIXNU = ROOT / "build/uefi/UniXNU"

FD_BASE = 0xA7100000
FD_SIZE = 0x00300000
PAYLOAD_HANDOFF = 0xF0000000
PAYLOAD_DEST = 0xF0001000
PAYLOAD_MAGIC = 0x554E49584E555241

SHIM_ASM = r"""
.text
.global _Head
_Head:
    adr     x1, _Payload
    b       _Start
    .quad   0x0                     /* text_offset = 0 */
    .quad   TOTAL_IMAGE_SIZE        /* image_size */
    .quad   0xa                     /* flags: LE, 4K pages, anywhere */
    .quad   0
    .quad   0
    .quad   0
    .ascii  "ARM\x64"
    .long   0

_Start:
    /* Preserve x0 (FDT) in x19 */
    mov     x19, x0

    /* 1. Copy embedded FAT32 payload (at _Payload + FD_SIZE) -> PAYLOAD_DEST (0xF0001000) */
    ldr     x6, =PAYLOAD_BYTES
    cbz     x6, _SkipPayload
    ldr     x7, =FD_SIZE
    add     x4, x1, x7              /* src = _Payload + FD_SIZE */
    ldr     x5, =PAYLOAD_DEST       /* dst = 0xF0001000 */
    mov     x8, x6
_CopyPay:
    ldp     x2, x3, [x4], #16
    stp     x2, x3, [x5], #16
    subs    x8, x8, #16
    b.hi    _CopyPay

    /* Write handoff {PAYLOAD_MAGIC, PAYLOAD_BYTES} to PAYLOAD_HANDOFF (0xF0000000) */
    ldr     x9, =PAYLOAD_HANDOFF
    ldr     x10, =PAYLOAD_MAGIC
    stp     x10, x6, [x9]

_SkipPayload:
    /* 2. Copy UEFI FD (at _Payload, size FD_SIZE) -> FD_BASE (0xA7100000) */
    mov     x4, x1
    ldr     x5, =FD_BASE
    ldr     x6, =FD_SIZE
_CopyFd:
    ldp     x2, x3, [x4], #16
    stp     x2, x3, [x5], #16
    subs    x6, x6, #16
    b.ne    _CopyFd

    dsb     sy
    ic      iallu
    dsb     sy
    isb

    mov     x0, x19
    ldr     x5, =FD_BASE
    br      x5

.ltorg
.balign 16
_Payload:
"""


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--stock-boot", type=Path, default=WORKSPACE / "boot_b.img")
    ap.add_argument("--uefi-fd", type=Path, default=ROOT / "build/uefi/SILICIUM_UEFI.fd")
    ap.add_argument("--kernel", type=Path, default=ROOT / "build/xnu/kernelcollection.bin")
    ap.add_argument("--output", type=Path, default=ROOT / "build/uefi/boot-baldur-kc-diag.img")
    ap.add_argument("--unique-chip-id", default="0000000042414C44")
    ap.add_argument("--reset-after", type=int, default=90, help="Auto-reset after N seconds (default 90s)")
    ap.add_argument("--pack-fat", action="store_true", default=True, help="Compress FAT32 into UNXNFAT1")
    args = ap.parse_args()

    for p in (args.stock_boot, args.uefi_fd, args.kernel):
        if not p.is_file():
            raise SystemExit(f"Missing required input: {p}")

    out_dir = ROOT / "build/xnu-diag"
    out_dir.mkdir(parents=True, exist_ok=True)

    # 1. Compile baldur-adt.dts -> baldur-adt.dtb inside Docker (has dtc or install it once)
    dtb_path = out_dir / "baldur-adt.dtb"
    subprocess.run([
        "docker", "run", "--rm",
        "-v", f"{ROOT}:/root_proj",
        "baldur-uefi-build:ubuntu2404",
        "bash", "-c",
        "which dtc >/dev/null 2>&1 || (apt-get update -qq && apt-get install -y -qq device-tree-compiler >/dev/null); "
        "dtc -q -I dts -O dtb -o /root_proj/build/xnu-diag/baldur-adt.dtb /root_proj/boards/baldur/baldur-adt.dts"
    ], check=True)

    # 2. Generate Apple Device Tree (kernel.macho.adt) via UniXNU devicetree.py
    sys.path.insert(0, str(UNIXNU / "scripts"))
    from unixnu import devicetree  # noqa: E402

    board = tomllib.loads((ROOT / "boards/baldur/board.toml").read_text(encoding="utf-8"))
    gop = tomllib.loads((ROOT / "boards/baldur/gop.toml").read_text(encoding="utf-8"))
    board.setdefault("payload", {})["dram_size"] = "0x140000000"
    board["payload"].setdefault("adt", {})["owned_memory_size"] = "0x100000000"

    extra = [devicetree.platform_node(name, tbl) for name, tbl in gop.get("arm-io", {}).items()]
    orig_node = devicetree.node
    def patched_node(name, properties=(), children=()):
        return orig_node(name, properties, [*children, *extra] if name == "arm-io" else children)
    devicetree.node = patched_node
    try:
        adt_bytes = devicetree.generate(dtb_path, board, unique_chip_id=args.unique_chip_id)
    finally:
        devicetree.node = orig_node

    adt_path = out_dir / "kernel.macho.adt"
    adt_path.write_bytes(adt_bytes)
    print(f"[1/4] Generated SM8850 baldur ADT: {adt_path} ({len(adt_bytes)} bytes)")

    # 3. Build 28 MiB FAT32 RAM payload (using mtools inside Docker so no root mount needed)
    stage_dir = out_dir / "stage"
    shutil.rmtree(stage_dir, ignore_errors=True)
    payloads_dir = stage_dir / "EFI/UniXNU/Payloads"
    payloads_dir.mkdir(parents=True)
    shutil.copyfile(args.kernel, payloads_dir / "kernel.macho")
    shutil.copyfile(adt_path, payloads_dir / "kernel.macho.adt")

    boot_args = (
        f"-v debug=0x144 keepsyms=1 "
        f"pstore-console=0xc2040000 pstore-console-size=0x40000 "
        f"baldur-reset-after={args.reset_after}"
    )
    unixnu_toml = (
        'version = 1\n'
        '[boot]\n'
        'timeout = 3\n'
        'default = "xnu"\n'
        '[kits]\n'
        'autoload = false\n'
        '[[entry]]\n'
        'id = "xnu"\n'
        'title = "macOS 27.3 XNU (Y700 5th Gen Diag)"\n'
        'type = "xnu"\n'
        'path = "Payloads/kernel.macho"\n'
        f'args = "{boot_args}"\n'
        '[[entry]]\n'
        'id = "reset"\n'
        'title = "Restart"\n'
        'type = "action"\n'
        'action = "reset"\n'
    )
    (stage_dir / "EFI/UniXNU/unixnu.toml").write_text(unixnu_toml, encoding="utf-8")

    payload_raw = out_dir / "payload.fat"
    kernel_mib = (args.kernel.stat().st_size + 1048575) // 1048576
    fat_mib = max(36, ((kernel_mib + 16 + 7) // 8) * 8)
    fat_bytes = fat_mib * 1024 * 1024
    subprocess.run([
        "docker", "run", "--rm",
        "-v", f"{out_dir}:/out",
        "baldur-uefi-build:ubuntu2404",
        "bash", "-c",
        f"which mcopy >/dev/null 2>&1 || (apt-get update -qq && apt-get install -y -qq mtools dosfstools >/dev/null); "
        f"rm -f /out/payload.fat && truncate -s {fat_bytes} /out/payload.fat && "
        f"mkfs.vfat -F 32 -s 1 -n BALDURXNU /out/payload.fat >/dev/null && "
        f"mcopy -s -i /out/payload.fat /out/stage/EFI ::/"
    ], check=True)

    if args.pack_fat:
        from unixnu import ramdisk  # noqa: E402
        tiano_dir = ROOT / "build/uefi/Mu-Silicium/Mu_Basecore/BaseTools/Bin/Mu-Basetools_extdep/Linux-x86"
        os.environ["PATH"] = f"{tiano_dir}:{os.environ.get('PATH', '')}"
        payload_fat = out_dir / "payload.unxnfat1"
        ramdisk.encode(payload_raw, payload_fat)
        # Pad to 16-byte multiple for BootShim ldp/stp loop
        raw_p = payload_fat.read_bytes()
        if len(raw_p) % 16:
            raw_p += bytes(16 - (len(raw_p) % 16))
            payload_fat.write_bytes(raw_p)
        payload_bytes = len(raw_p)
        print(f"[2/4] Built UNXNFAT1 compressed FAT32 payload: {payload_fat} ({fat_mib} MiB -> {payload_bytes / 1048576:.2f} MiB)")
    else:
        payload_fat = payload_raw
        payload_bytes = fat_bytes
        print(f"[2/4] Built FAT32 RAM payload: {payload_fat} ({fat_mib} MiB)")

    # 4. Assemble position-independent BootShim + UEFI FD + FAT32 payload
    shim_s = out_dir / "BaldurBootShim.S"
    shim_s.write_text(SHIM_ASM, encoding="utf-8")
    total_img_size = ((FD_SIZE + payload_bytes + 0x100000) // 0x100000) * 0x100000
    subprocess.run([
        "docker", "run", "--rm",
        "-v", f"{out_dir}:/out",
        "baldur-uefi-build:ubuntu2404",
        "bash", "-c",
        f"clang --target=aarch64-linux-gnu -c /out/BaldurBootShim.S -o /out/BaldurBootShim.elf "
        f"-DFD_BASE={FD_BASE:#x} -DFD_SIZE={FD_SIZE:#x} "
        f"-DPAYLOAD_HANDOFF={PAYLOAD_HANDOFF:#x} -DPAYLOAD_DEST={PAYLOAD_DEST:#x} "
        f"-DPAYLOAD_MAGIC={PAYLOAD_MAGIC:#x} -DPAYLOAD_BYTES={payload_bytes:#x} "
        f"-DTOTAL_IMAGE_SIZE={total_img_size:#x} && "
        f"llvm-objcopy -O binary /out/BaldurBootShim.elf /out/BaldurBootShim.bin"
    ], check=True)

    shim_bin = (out_dir / "BaldurBootShim.bin").read_bytes()
    fd_bin = args.uefi_fd.read_bytes()
    fat_bin = payload_fat.read_bytes()
    assert len(fd_bin) == FD_SIZE, f"FD size {len(fd_bin)} != {FD_SIZE}"
    combined_kernel = out_dir / "baldur-xnu-diag-kernel.img"
    combined_kernel.write_bytes(shim_bin + fd_bin + fat_bin)
    print(f"[3/4] Combined kernel+UEFI+FAT payload: {combined_kernel} ({combined_kernel.stat().st_size / 1048576:.2f} MiB)")

    # 5. Repack into 96 MiB locked-BL v4 boot image using live boot_b.img
    subprocess.run([
        sys.executable,
        str(WORKSPACE / "tb323fu-linux/tools/boot-repack-kernel.py"),
        str(args.stock_boot),
        str(combined_kernel),
        str(args.output),
    ], check=True)
    print(f"[4/4] READY TO FLASH: {args.output} ({args.output.stat().st_size / 1048576:.2f} MiB)")


if __name__ == "__main__":
    main()
