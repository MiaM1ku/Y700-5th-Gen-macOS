#!/usr/bin/env python3
"""
coff2efi.py — Strict, self-verifying AArch64 COFF (.obj) -> UEFI PE32+ (.efi) linker.

Matches BaldurButtonsDxe.efi PE32+ layout:
  Machine = 0xAA64 (ARM64)
  Magic   = 0x20B  (PE32+)
  Subsys  = 11     (EFI_BOOT_SERVICE_DRIVER)
  SectionAlignment = 0x1000, FileAlignment = 0x200
"""

import struct
import sys

PAGE_ALIGN = 0x1000
FILE_ALIGN = 0x200

# ARM64 COFF relocation types
IMAGE_REL_ARM64_ABSOLUTE       = 0x0000
IMAGE_REL_ARM64_ADDR32         = 0x0001
IMAGE_REL_ARM64_ADDR32NB       = 0x0002
IMAGE_REL_ARM64_BRANCH26       = 0x0003
IMAGE_REL_ARM64_PAGEBASE_REL21 = 0x0004
IMAGE_REL_ARM64_REL21          = 0x0005
IMAGE_REL_ARM64_PAGEOFFSET_12A = 0x0006
IMAGE_REL_ARM64_PAGEOFFSET_12L = 0x0007
IMAGE_REL_ARM64_ADDR64         = 0x000E
IMAGE_REL_ARM64_BRANCH19       = 0x000F
IMAGE_REL_ARM64_BRANCH14       = 0x0010
IMAGE_REL_ARM64_REL32          = 0x0011

IMAGE_SCN_CNT_CODE               = 0x00000020
IMAGE_SCN_CNT_INITIALIZED_DATA   = 0x00000040
IMAGE_SCN_CNT_UNINITIALIZED_DATA = 0x00000080
IMAGE_SCN_LNK_INFO               = 0x00000200
IMAGE_SCN_LNK_REMOVE             = 0x00000800
IMAGE_SCN_MEM_DISCARDABLE        = 0x02000000
IMAGE_SCN_MEM_EXECUTE            = 0x20000000
IMAGE_SCN_MEM_READ               = 0x40000000
IMAGE_SCN_MEM_WRITE              = 0x80000000


def align_up(v, a):
    return (v + a - 1) & ~(a - 1)


def read_name(raw8, strtab):
    if raw8[:4] == b"\x00\x00\x00\x00":
        off = struct.unpack_from("<I", raw8, 4)[0]
        end = strtab.index(b"\x00", off)
        return strtab[off:end].decode("ascii", "replace")
    s = raw8.rstrip(b"\x00").decode("ascii", "replace")
    if s.startswith("/"):
        off = int(s[1:])
        end = strtab.index(b"\x00", off)
        return strtab[off:end].decode("ascii", "replace")
    return s


def pe_checksum(data: bytes) -> int:
    # Standard PE checksum (sum of 16-bit words folded + file length)
    padded = data + (b"\x00" if len(data) & 1 else b"")
    s = 0
    for i in range(0, len(padded), 2):
        s += padded[i] | (padded[i + 1] << 8)
        s = (s & 0xFFFF) + (s >> 16)
    s = (s & 0xFFFF) + (s >> 16)
    return (s + len(data)) & 0xFFFFFFFF


def link_coff_to_efi(obj_path: str, out_path: str, entry_name: str = "EfiMain"):
    buf = open(obj_path, "rb").read()
    machine, nsec, ts, sym_off, nsym, optsz, chars = struct.unpack_from("<HHIIIHH", buf, 0)
    if machine != 0xAA64:
        raise ValueError(f"Expected ARM64 COFF (0xAA64), got 0x{machine:04x}")
    if optsz != 0:
        raise ValueError(f"Unexpected optional header size {optsz}")

    strtab_off = sym_off + nsym * 18
    strtab = buf[strtab_off:]

    # Parse sections
    sections = []
    sec_hdr_off = 20
    for idx in range(nsec):
        o = sec_hdr_off + idx * 40
        name = read_name(buf[o:o + 8], strtab)
        vsz, va, rsz, rptr, relptr, _, nrel, _, schars = struct.unpack_from("<IIIIIIHHI", buf, o + 8)
        if schars & 0x01000000:  # LNK_NRELOC_OVFL
            raise ValueError(f"Section {name} has overflow relocations (not supported)")
        raw = bytearray(buf[rptr:rptr + rsz]) if rptr and rsz else bytearray(vsz)
        rels = []
        for r in range(nrel):
            ro = relptr + r * 10
            r_va, r_sym, r_type = struct.unpack_from("<IIH", buf, ro)
            rels.append((r_va, r_sym, r_type))
        sections.append({
            "idx": idx + 1,  # 1-based COFF section number
            "name": name,
            "raw": raw,
            "vsz": max(vsz, len(raw)),
            "rels": rels,
            "chars": schars,
        })

    # Parse symbols
    symbols = {}
    i = 0
    while i < nsym:
        so = sym_off + i * 18
        name = read_name(buf[so:so + 8], strtab)
        val, secnum, symtype, sclass, naux = struct.unpack_from("<IhHBB", buf, so + 8)
        symbols[i] = {
            "name": name,
            "val": val,
            "secnum": secnum,
            "type": symtype,
            "sclass": sclass,
        }
        i += 1 + naux

    # Classify kept sections into .text, .rdata, .data (+ .bss appended to .data)
    buckets = {".text": [], ".rdata": [], ".data": []}
    for s in sections:
        n = s["name"]
        sc = s["chars"]
        if (sc & IMAGE_SCN_MEM_DISCARDABLE) or (sc & IMAGE_SCN_LNK_REMOVE) or (sc & IMAGE_SCN_LNK_INFO):
            continue
        if n.startswith(".debug") or n in (".llvm_addrsig", ".drectve", ".pdata", ".xdata"):
            continue
        if n == ".text" or n.startswith(".text$") or (sc & IMAGE_SCN_CNT_CODE):
            buckets[".text"].append(s)
        elif n == ".bss" or n.startswith(".bss$") or (sc & IMAGE_SCN_CNT_UNINITIALIZED_DATA):
            buckets[".data"].append(s)
        elif (sc & IMAGE_SCN_MEM_WRITE) or n == ".data" or n.startswith(".data$"):
            buckets[".data"].append(s)
        else:
            buckets[".rdata"].append(s)

    # Merge each bucket with 16-byte internal alignment
    out_secs = []
    sec_rva_map = {}  # COFF 1-based secnum -> (bucket_name, offset_in_bucket)
    cur_rva = PAGE_ALIGN

    for bname, bchars in [
        (".text",  IMAGE_SCN_CNT_CODE | IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_READ),
        (".rdata", IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ),
        (".data",  IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE),
    ]:
        items = buckets[bname]
        if not items:
            continue
        blob = bytearray()
        vsize = 0
        # Put initialized sections first, uninitialized (.bss) last
        init_items = [s for s in items if not (s["chars"] & IMAGE_SCN_CNT_UNINITIALIZED_DATA)]
        bss_items  = [s for s in items if (s["chars"] & IMAGE_SCN_CNT_UNINITIALIZED_DATA)]
        for s in init_items:
            off = align_up(len(blob), 16)
            blob.extend(b"\x00" * (off - len(blob)))
            sec_rva_map[s["idx"]] = (bname, cur_rva + off, off)
            blob.extend(s["raw"])
            vsize = len(blob)
        for s in bss_items:
            off = align_up(vsize, 16)
            sec_rva_map[s["idx"]] = (bname, cur_rva + off, off)
            vsize = off + s["vsz"]
            # Zero-fill into raw too so UEFI loader has deterministic zeroes
            blob.extend(b"\x00" * (vsize - len(blob)))

        if vsize == 0:
            continue
        out_secs.append({
            "name": bname,
            "rva": cur_rva,
            "vsz": vsize,
            "data": blob,
            "chars": bchars,
            "src_secs": init_items + bss_items,
        })
        cur_rva += align_up(vsize, PAGE_ALIGN)

    sec_by_name = {s["name"]: s for s in out_secs}

    # Resolve symbol RVAs (including common/external defined in this TU)
    def sym_rva(sym_idx):
        sym = symbols[sym_idx]
        if sym["secnum"] <= 0:
            # Try finding a defined symbol with the same name
            for other in symbols.values():
                if other["name"] == sym["name"] and other["secnum"] > 0:
                    sym = other
                    break
            else:
                raise RuntimeError(f"UNRESOLVED EXTERNAL SYMBOL: {sym['name']}")
        if sym["secnum"] not in sec_rva_map:
            raise RuntimeError(f"Symbol {sym['name']} refers to dropped section #{sym['secnum']}")
        _, base_rva, _ = sec_rva_map[sym["secnum"]]
        return base_rva + sym["val"]

    # Find entry point
    entry_rva = None
    for idx, sym in symbols.items():
        if sym["name"] == entry_name and sym["secnum"] > 0:
            entry_rva = sym_rva(idx)
            break
    if entry_rva is None:
        raise RuntimeError(f"Entry symbol '{entry_name}' not found!")

    # Apply ARM64 relocations & collect PE base relocations (DIR64)
    base_reloc_rvas = []
    reloc_counts = {}

    for osec in out_secs:
        data = osec["data"]
        for s in osec["src_secs"]:
            _, s_rva, s_off = sec_rva_map[s["idx"]]
            for r_va, r_sym, r_type in s["rels"]:
                reloc_counts[r_type] = reloc_counts.get(r_type, 0) + 1
                p_off = s_off + r_va
                p_rva = s_rva + r_va
                t_rva = sym_rva(r_sym)

                if r_type == IMAGE_REL_ARM64_ABSOLUTE:
                    continue
                elif r_type == IMAGE_REL_ARM64_BRANCH26:
                    insn = struct.unpack_from("<I", data, p_off)[0]
                    disp = (t_rva - p_rva) >> 2
                    if not (-(1 << 25) <= disp < (1 << 25)):
                        raise RuntimeError(f"BRANCH26 out of range at 0x{p_rva:x}")
                    insn = (insn & 0xFC000000) | (disp & 0x03FFFFFF)
                    struct.pack_into("<I", data, p_off, insn)
                elif r_type == IMAGE_REL_ARM64_PAGEBASE_REL21:
                    insn = struct.unpack_from("<I", data, p_off)[0]
                    # Extract any existing addend in ADRP imm21? In COFF clang puts 0, still honor it
                    immlo_old = (insn >> 29) & 0x3
                    immhi_old = (insn >> 5) & 0x7FFFF
                    addend_pages = (immhi_old << 2) | immlo_old
                    if addend_pages & (1 << 20):
                        addend_pages -= (1 << 21)
                    target_page = (t_rva + (addend_pages << 12)) & ~0xFFF
                    pc_page = p_rva & ~0xFFF
                    diff_pages = (target_page - pc_page) >> 12
                    if not (-(1 << 20) <= diff_pages < (1 << 20)):
                        raise RuntimeError(f"PAGEBASE_REL21 out of range at 0x{p_rva:x}")
                    u = diff_pages & 0x1FFFFF
                    immlo = u & 0x3
                    immhi = (u >> 2) & 0x7FFFF
                    insn = (insn & 0x9F00001F) | (immlo << 29) | (immhi << 5)
                    struct.pack_into("<I", data, p_off, insn)
                elif r_type == IMAGE_REL_ARM64_REL21:
                    insn = struct.unpack_from("<I", data, p_off)[0]
                    diff = t_rva - p_rva
                    if not (-(1 << 20) <= diff < (1 << 20)):
                        raise RuntimeError(f"REL21 out of range at 0x{p_rva:x}")
                    u = diff & 0x1FFFFF
                    insn = (insn & 0x9F00001F) | ((u & 0x3) << 29) | (((u >> 2) & 0x7FFFF) << 5)
                    struct.pack_into("<I", data, p_off, insn)
                elif r_type == IMAGE_REL_ARM64_PAGEOFFSET_12A:
                    insn = struct.unpack_from("<I", data, p_off)[0]
                    old_imm = (insn >> 10) & 0xFFF
                    off12 = (t_rva + old_imm) & 0xFFF
                    insn = (insn & ~(0xFFF << 10)) | (off12 << 10)
                    struct.pack_into("<I", data, p_off, insn)
                elif r_type == IMAGE_REL_ARM64_PAGEOFFSET_12L:
                    insn = struct.unpack_from("<I", data, p_off)[0]
                    size = (insn >> 30) & 0x3
                    is_vec128 = ((insn >> 26) & 1) == 1 and ((insn >> 23) & 1) == 1 and size == 0
                    shift = 4 if is_vec128 else size
                    old_imm = ((insn >> 10) & 0xFFF) << shift
                    off12 = (t_rva + old_imm) & 0xFFF
                    if off12 & ((1 << shift) - 1):
                        raise RuntimeError(f"Unaligned PAGEOFFSET_12L at 0x{p_rva:x}: off12=0x{off12:x} shift={shift}")
                    insn = (insn & ~(0xFFF << 10)) | ((off12 >> shift) << 10)
                    struct.pack_into("<I", data, p_off, insn)
                elif r_type == IMAGE_REL_ARM64_ADDR64:
                    addend = struct.unpack_from("<Q", data, p_off)[0]
                    struct.pack_into("<Q", data, p_off, t_rva + addend)
                    base_reloc_rvas.append(p_rva)
                elif r_type == IMAGE_REL_ARM64_ADDR32NB:
                    addend = struct.unpack_from("<I", data, p_off)[0]
                    struct.pack_into("<I", data, p_off, (t_rva + addend) & 0xFFFFFFFF)
                elif r_type == IMAGE_REL_ARM64_REL32:
                    addend = struct.unpack_from("<i", data, p_off)[0]
                    struct.pack_into("<i", data, p_off, (t_rva + addend) - (p_rva + 4))
                elif r_type == IMAGE_REL_ARM64_BRANCH19:
                    insn = struct.unpack_from("<I", data, p_off)[0]
                    disp = (t_rva - p_rva) >> 2
                    insn = (insn & 0xFF00001F) | ((disp & 0x7FFFF) << 5)
                    struct.pack_into("<I", data, p_off, insn)
                elif r_type == IMAGE_REL_ARM64_BRANCH14:
                    insn = struct.unpack_from("<I", data, p_off)[0]
                    disp = (t_rva - p_rva) >> 2
                    insn = (insn & 0xFFF8001F) | ((disp & 0x3FFF) << 5)
                    struct.pack_into("<I", data, p_off, insn)
                else:
                    raise RuntimeError(f"Unsupported ARM64 relocation type 0x{r_type:04x} at 0x{p_rva:x}")

    # Build .reloc section (even if empty, UEFI loaders accept empty or populated .reloc)
    reloc_blob = bytearray()
    if base_reloc_rvas:
        pages = {}
        for rva in sorted(set(base_reloc_rvas)):
            pg = rva & ~0xFFF
            pages.setdefault(pg, []).append(rva & 0xFFF)
        for pg, offs in sorted(pages.items()):
            entries = [(10 << 12) | o for o in offs]  # IMAGE_REL_BASED_DIR64 = 10
            if len(entries) & 1:
                entries.append(0)  # IMAGE_REL_BASED_ABSOLUTE padding
            blk_sz = 8 + len(entries) * 2
            reloc_blob.extend(struct.pack("<II", pg, blk_sz))
            for e in entries:
                reloc_blob.extend(struct.pack("<H", e))
    else:
        # Minimal valid 12-byte dummy relocation block (0 relocs) so every UEFI PE loader is happy
        reloc_blob.extend(struct.pack("<IIHH", 0, 12, 0, 0))

    reloc_rva = cur_rva
    out_secs.append({
        "name": ".reloc",
        "rva": reloc_rva,
        "vsz": len(reloc_blob),
        "data": reloc_blob,
        "chars": IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_DISCARDABLE | IMAGE_SCN_MEM_READ,
    })
    cur_rva += align_up(len(reloc_blob), PAGE_ALIGN)

    size_of_image = cur_rva
    size_of_headers = FILE_ALIGN  # 0x200 (or 0x400 if >5 sections; we have <=4 sections: DOS(0x80)+PE(0x18)+Opt(0xF0)+4*40(0xA0)=0x228 -> 0x400!)
    size_of_headers = 0x400

    # Compute raw file layout
    file_off = size_of_headers
    for s in out_secs:
        s["raw_ptr"] = file_off
        s["raw_sz"] = align_up(len(s["data"]), FILE_ALIGN)
        file_off += s["raw_sz"]

    # Build DOS + PE32+ headers (matching BaldurButtonsDxe.efi)
    hdr = bytearray(size_of_headers)
    # DOS header
    hdr[0:2] = b"MZ"
    pe_off = 0x80
    struct.pack_into("<I", hdr, 0x3C, pe_off)
    # PE signature + COFF header
    hdr[pe_off:pe_off + 4] = b"PE\x00\x00"
    struct.pack_into("<HHIIIHH", hdr, pe_off + 4,
                     0xAA64,          # Machine = ARM64
                     len(out_secs),   # NumberOfSections
                     0,               # TimeDateStamp
                     0, 0,            # Symbols
                     240,             # SizeOfOptionalHeader (PE32+ with 16 data dirs)
                     0x2022)          # Characteristics: EXECUTABLE | LARGE_ADDRESS_AWARE | DLL

    # Optional Header PE32+ (240 bytes)
    opt = pe_off + 24
    code_sz = sec_by_name[".text"]["raw_sz"] if ".text" in sec_by_name else 0
    data_sz = sum(s["raw_sz"] for s in out_secs if s["name"] != ".text")
    code_base = sec_by_name[".text"]["rva"] if ".text" in sec_by_name else PAGE_ALIGN

    struct.pack_into("<HBBIIIIIQIIHHHHHHIIIIHHQQQQII", hdr, opt,
                     0x020B,          # Magic = PE32+
                     14, 0,           # Linker version
                     code_sz,         # SizeOfCode
                     data_sz,         # SizeOfInitializedData
                     0,               # SizeOfUninitializedData
                     entry_rva,       # AddressOfEntryPoint
                     code_base,       # BaseOfCode
                     0,               # ImageBase = 0 (matches BaldurButtonsDxe.efi)
                     PAGE_ALIGN,      # SectionAlignment = 0x1000
                     FILE_ALIGN,      # FileAlignment = 0x200
                     0, 0, 0, 0, 0, 0,# OS/Image/Subsys versions
                     0,               # Win32VersionValue
                     size_of_image,   # SizeOfImage
                     size_of_headers, # SizeOfHeaders
                     0,               # CheckSum (filled after assembly)
                     11,              # Subsystem = EFI_BOOT_SERVICE_DRIVER
                     0x0160,          # DllCharacteristics: HIGH_ENTROPY_VA | DYNAMIC_BASE | NX_COMPAT
                     0, 0, 0, 0,      # Stack/Heap sizes
                     0,               # LoaderFlags
                     16)              # NumberOfRvaAndSizes

    # DataDirectory[5] = Base Relocation Table
    dd_off = opt + 112
    struct.pack_into("<II", hdr, dd_off + 5 * 8, reloc_rva, len(reloc_blob))

    # Section Headers
    sh_off = opt + 240
    for idx, s in enumerate(out_secs):
        o = sh_off + idx * 40
        nm = s["name"].encode("ascii")[:8].ljust(8, b"\x00")
        hdr[o:o + 8] = nm
        struct.pack_into("<IIIIIIHHI", hdr, o + 8,
                         s["vsz"], s["rva"], s["raw_sz"], s["raw_ptr"],
                         0, 0, 0, 0, s["chars"])

    # Assemble full PE image
    out = bytearray(hdr)
    for s in out_secs:
        out.extend(s["data"])
        out.extend(b"\x00" * (s["raw_sz"] - len(s["data"])))

    csum = pe_checksum(bytes(out))
    struct.pack_into("<I", out, opt + 64, csum)

    with open(out_path, "wb") as f:
        f.write(out)

    print(f"LINKED {out_path} ({len(out)} B): entry=0x{entry_rva:x}, sizeOfImage=0x{size_of_image:x}, checksum=0x{csum:08x}")
    print(f"  Relocations applied: { {hex(k): v for k, v in sorted(reloc_counts.items())} }, DIR64 base relocs={len(base_reloc_rvas)}")
    for s in out_secs:
        print(f"  SEC {s['name']:8s}: rva=0x{s['rva']:x} vsz=0x{s['vsz']:x} raw=0x{s['raw_ptr']:x} rsz=0x{s['raw_sz']:x}")


if __name__ == "__main__":
    if len(sys.argv) < 3:
        print("Usage: coff2efi.py <input.obj> <output.efi> [entry_symbol]")
        sys.exit(1)
    link_coff_to_efi(sys.argv[1], sys.argv[2], sys.argv[3] if len(sys.argv) > 3 else "EfiMain")
