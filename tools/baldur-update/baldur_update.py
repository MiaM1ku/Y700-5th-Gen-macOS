#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Y700 5th Gen (TB-323FU / baldur) in-macOS atomic OTA updater.

Supports:
  - Dual-mode sources:
      1) ManifestSource: local or HTTPS manifest.json + Payloads tar.gz archive
      2) RawEspImageSource: local or HTTPS baldur-macos-esp-{12gb,16gb}.img(.gz)
      3) PrelinkSource: reserved extension hook for Phase-3 board-archive local prelink
  - Mandatory SHA-256 verification + optional Ed25519 manifest signature verification
  - System proxy auto-inheritance (scutil --proxy) with direct fallback & HTTP Range resume
  - Automatic 12GB / 16GB RAM variant detection & mismatch refusal
  - Same-volume atomic ESP swap (EFI/UniXNU <-> EFI/PREV/UniXNU) with full SHA-256 readback
  - Preserves BaldurBootGui.efi, menu_assets.rgb, preference files, and user unixnu.toml flags
  - Bidirectional rollback (--rollback / rollback subcommand)
  - 1-byte commit-critical handshake (BALDUR_OTA_HANDSHAKE=1) for race-free daemon cancellation
"""

from __future__ import annotations

import argparse
from collections.abc import Callable
from contextlib import suppress
import ctypes
import errno
import fcntl
import gzip
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import secrets
import shutil
import signal
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request

DEFAULT_CACHE_DIR = Path("/private/var/db/baldur-update")
DEFAULT_LOCK_PATH = DEFAULT_CACHE_DIR / ".lock"
DEFAULT_CURRENT_UEFI_VERSION = 4
_DISKUTIL = "/usr/sbin/diskutil"
_HDIUTIL = "/usr/bin/hdiutil"
_OPENSSL = "/usr/bin/openssl"
_SCUTIL = "/usr/sbin/scutil"
_SYSCTL = "/usr/sbin/sysctl"

REQUIRED_PAYLOADS = (
    "kernel.macho",
    "kernel.macho.adt",
    "kernel.macho.trustcache",
    "scratch-disk.img",
)
OPTIONAL_PAYLOADS = (
    "kernel.macho.gpuaddon",
)
PRESERVED_ROOT_FILES = (
    "baldur_pref.cfg",
    "baldur_gui.cfg",
    "baldur_os.cfg",
)
PRESERVED_DRIVER_FILES = (
    "BaldurBootGui.efi",
    "menu_assets.rgb",
)

ProgressCb = Callable[[int, str], None]
DetailCb = Callable[..., None]

_CANCEL_REQUESTED = False
_IN_COMMIT_CRITICAL = False


class UpdateCancelledError(RuntimeError):
    """Raised when cancellation is requested at a safe boundary."""


def _handle_cancel_signal(_signum: int, _frame: object) -> None:
    global _CANCEL_REQUESTED
    _CANCEL_REQUESTED = True


def _check_cancel_point() -> None:
    if _CANCEL_REQUESTED and not _IN_COMMIT_CRITICAL:
        raise UpdateCancelledError("已取消更新，已下载进度已保存")


def _encode_token(val: object, limit: int = 120) -> str:
    text = str(val).replace("\r", " ").replace("\n", " ").replace("\t", " ").strip()
    out: list[str] = []
    used = 0
    for ch in text:
        enc = "%25" if ch == "%" else "%20" if ch == " " else "%3D" if ch == "=" else ch
        eb = len(enc.encode("utf-8"))
        if used + eb > limit:
            break
        out.append(enc)
        used += eb
    return "".join(out)


def _default_progress(pct: int, stage: str) -> None:
    print(f"PROGRESS {pct} {stage}", flush=True)


def _default_detail(**fields: object) -> None:
    parts: list[str] = []
    for key in ("phase", "version", "file", "done", "total", "resumed", "bps", "retry", "max_retry", "exact", "msg"):
        if key not in fields or fields[key] is None:
            continue
        val = fields[key]
        if isinstance(val, bool):
            continue
        if isinstance(val, int):
            parts.append(f"{key}={val}")
        else:
            tok = _encode_token(val, limit=160 if key == "msg" else 88)
            if tok:
                parts.append(f"{key}={tok}")
    if parts:
        print("PROGRESS_DETAIL " + " ".join(parts), flush=True)


def file_sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(1 << 20)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def parse_semver(ver: str) -> tuple[tuple[int, int, int], tuple[str, ...] | None]:
    v = ver.strip().removeprefix("v").split("+", 1)[0]
    if "-" in v:
        core_s, pre_s = v.split("-", 1)
        pre = tuple(pre_s.split("."))
    else:
        core_s, pre = v, None
    parts = core_s.split(".")
    if len(parts) != 3 or not all(p.isdecimal() for p in parts):
        raise ValueError(f"无效版本号: {ver}")
    return (int(parts[0]), int(parts[1]), int(parts[2])), pre


def compare_semver(a: str, b: str) -> int:
    ca, pa = parse_semver(a)
    cb, pb = parse_semver(b)
    if ca != cb:
        return -1 if ca < cb else 1
    if pa is None and pb is None:
        return 0
    if pa is None:
        return 1
    if pb is None:
        return -1
    for xa, xb in zip(pa, pb):
        na, nb = xa.isdigit(), xb.isdigit()
        if na and nb:
            ia, ib = int(xa), int(xb)
            if ia != ib:
                return -1 if ia < ib else 1
        elif na != nb:
            return -1 if na else 1
        elif xa != xb:
            return -1 if xa < xb else 1
    if len(pa) != len(pb):
        return -1 if len(pa) < len(pb) else 1
    return 0


def detect_macos_system_proxy() -> str | None:
    if sys.platform != "darwin":
        return None
    try:
        proc = subprocess.run([_SCUTIL, "--proxy"], capture_output=True, text=True, timeout=3, check=False)
    except (OSError, subprocess.SubprocessError):
        return None
    if proc.returncode != 0 or not proc.stdout:
        return None
    kv: dict[str, str] = {}
    for raw in proc.stdout.splitlines():
        if ":" not in raw:
            continue
        k, _, v = raw.partition(":")
        kv[k.strip()] = v.strip()
    for prefix in ("HTTPS", "HTTP"):
        if kv.get(f"{prefix}Enable") != "1":
            continue
        host = kv.get(f"{prefix}Proxy", "").strip()
        port_s = kv.get(f"{prefix}Port", "").strip()
        if not host or not re.fullmatch(r"[A-Za-z0-9._:\[\]-]+", host):
            continue
        if not port_s.isdecimal() or not (1 <= int(port_s) <= 65535):
            continue
        if ":" in host and not host.startswith("["):
            host = f"[{host}]"
        return f"http://{host}:{port_s}"
    return None


def build_opener(proxy: str | None) -> urllib.request.OpenerDirector:
    if proxy == "direct":
        return urllib.request.build_opener(urllib.request.ProxyHandler({}))
    if proxy:
        return urllib.request.build_opener(urllib.request.ProxyHandler({"http": proxy, "https": proxy}))
    return urllib.request.build_opener()


def is_retryable_error(exc: BaseException) -> bool:
    if isinstance(exc, urllib.error.HTTPError):
        return exc.code in (408, 429, 500, 502, 503, 504)
    return isinstance(exc, (urllib.error.URLError, TimeoutError, ConnectionError, OSError))


def download_with_resume(
    url: str,
    dest: Path,
    *,
    proxy: str | None = None,
    expected_sha256: str | None = None,
    allow_resume: bool = True,
    max_retries: int = 6,
    retry_base_delay: float = 1.0,
    timeout: int = 30,
    progress_cb: Callable[[int, int, int, int], None] | None = None,
    retry_cb: Callable[[int, int, str], None] | None = None,
) -> Path:
    """Download URL to dest with .partial Range resume, proxy-to-direct fallback, and SHA-256 verification."""
    dest.parent.mkdir(parents=True, exist_ok=True)
    if dest.is_file() and expected_sha256 and file_sha256(dest).lower() == expected_sha256.lower():
        size = dest.stat().st_size
        if progress_cb:
            progress_cb(size, size, size, 0)
        return dest

    partial = dest.with_name(dest.name + ".partial")
    if not allow_resume:
        partial.unlink(missing_ok=True)
    effective_proxy = proxy
    auto_proxy = False
    if effective_proxy is None:
        detected = detect_macos_system_proxy()
        if detected:
            effective_proxy = detected
            auto_proxy = True

    last_err: BaseException | None = None
    for attempt in range(max(1, max_retries + 1)):
        _check_cancel_point()
        opener = build_opener(effective_proxy)
        resumed = partial.stat().st_size if partial.is_file() else 0
        headers = {"User-Agent": "baldur-update/1.0"}
        if resumed > 0:
            headers["Range"] = f"bytes={resumed}-"
        req = urllib.request.Request(url, headers=headers)
        try:
            with opener.open(req, timeout=timeout) as resp:
                status = getattr(resp, "status", 200)
                if status == 416 and resumed > 0:
                    partial.unlink(missing_ok=True)
                    resumed = 0
                    continue
                if status == 200 and resumed > 0:
                    # Server ignored Range; restart from 0
                    resumed = 0
                elif status not in (200, 206):
                    raise urllib.error.HTTPError(url, status, f"HTTP {status}", resp.headers, None)
                cl = resp.headers.get("Content-Length")
                total = (resumed + int(cl)) if (cl and cl.isdecimal()) else 0
                mode = "ab" if (status == 206 and resumed > 0) else "wb"
                done = resumed
                t0 = time.monotonic()
                last_emit = 0.0
                with partial.open(mode) as out:
                    while True:
                        _check_cancel_point()
                        buf = resp.read(256 * 1024)
                        if not buf:
                            break
                        out.write(buf)
                        done += len(buf)
                        now = time.monotonic()
                        if progress_cb and (now - last_emit >= 0.2 or (total and done >= total)):
                            last_emit = now
                            bps = int(max(0, done - resumed) / max(0.001, now - t0))
                            progress_cb(done, total, resumed, bps)
            if expected_sha256:
                actual = file_sha256(partial)
                if actual.lower() != expected_sha256.lower():
                    partial.unlink(missing_ok=True)
                    raise ValueError(f"下载校验失败 ({dest.name}): 期望 {expected_sha256[:12]}... 实际 {actual[:12]}...")
            partial.replace(dest)
            return dest
        except UpdateCancelledError:
            raise
        except Exception as exc:
            last_err = exc
            if auto_proxy and is_retryable_error(exc):
                effective_proxy = "direct"
                auto_proxy = False
                if retry_cb:
                    retry_cb(attempt + 1, max_retries, "系统代理连接失败，切换直连")
                continue
            if attempt >= max_retries or not is_retryable_error(exc):
                raise
            delay = min(15.0, retry_base_delay * (2 ** min(attempt, 4)))
            if retry_cb:
                retry_cb(attempt + 1, max_retries, str(exc))
            end_t = time.monotonic() + delay
            while time.monotonic() < end_t:
                _check_cancel_point()
                time.sleep(0.1)
    assert last_err is not None
    raise last_err


# Minimal RFC 8032 Ed25519 verifier (pure stdlib Python, works on stock macOS LibreSSL without Homebrew/OpenSSL 3)
_ED_Q = (1 << 255) - 19
_ED_L = (1 << 252) + 27742317777372353535851937790883648493
_ED_D = (-121665 * pow(121666, _ED_Q - 2, _ED_Q)) % _ED_Q
_ED_I = pow(2, (_ED_Q - 1) // 4, _ED_Q)


def _ed_xrecover(y: int) -> int:
    xx = (y * y - 1) * pow(_ED_D * y * y + 1, _ED_Q - 2, _ED_Q) % _ED_Q
    x = pow(xx, (_ED_Q + 3) // 8, _ED_Q)
    if (x * x - xx) % _ED_Q != 0:
        x = (x * _ED_I) % _ED_Q
    if (x * x - xx) % _ED_Q != 0:
        raise ValueError("Ed25519 点解码失败")
    return _ED_Q - x if (x & 1) else x


_ED_BY = (4 * pow(5, _ED_Q - 2, _ED_Q)) % _ED_Q
_ED_BX = _ed_xrecover(_ED_BY)
_ED_B = (_ED_BX % _ED_Q, _ED_BY % _ED_Q, 1, (_ED_BX * _ED_BY) % _ED_Q)


def _ed_add(p: tuple[int, int, int, int], q: tuple[int, int, int, int]) -> tuple[int, int, int, int]:
    x1, y1, z1, t1 = p
    x2, y2, z2, t2 = q
    a = ((y1 - x1) * (y2 - x2)) % _ED_Q
    b = ((y1 + x1) * (y2 + x2)) % _ED_Q
    c = (2 * t1 * t2 * _ED_D) % _ED_Q
    d = (2 * z1 * z2) % _ED_Q
    e, f, g, h = (b - a) % _ED_Q, (d - c) % _ED_Q, (d + c) % _ED_Q, (b + a) % _ED_Q
    return (e * f) % _ED_Q, (g * h) % _ED_Q, (f * g) % _ED_Q, (e * h) % _ED_Q


def _ed_mul(p: tuple[int, int, int, int], e: int) -> tuple[int, int, int, int]:
    r = (0, 1, 1, 0)
    a = p
    while e > 0:
        if e & 1:
            r = _ed_add(r, a)
        a = _ed_add(a, a)
        e >>= 1
    return r


def _ed_encode_point(p: tuple[int, int, int, int]) -> bytes:
    x, y, z, _ = p
    zi = pow(z, _ED_Q - 2, _ED_Q)
    x = (x * zi) % _ED_Q
    y = (y * zi) % _ED_Q
    out = bytearray(y.to_bytes(32, "little"))
    out[31] |= (x & 1) << 7
    return bytes(out)


def _ed_decode_point(s: bytes) -> tuple[int, int, int, int]:
    if len(s) != 32:
        raise ValueError("Ed25519 点长度无效")
    y = int.from_bytes(s, "little") & ((1 << 255) - 1)
    if y >= _ED_Q:
        raise ValueError("Ed25519 y 坐标越界")
    x = _ed_xrecover(y)
    if (x & 1) != (s[31] >> 7):
        x = _ED_Q - x
    return x, y, 1, (x * y) % _ED_Q


def ed25519_public_from_seed(seed: bytes) -> bytes:
    if len(seed) != 32:
        raise ValueError("Ed25519 私钥种子必须为 32 字节")
    h = hashlib.sha512(seed).digest()
    a = int.from_bytes(h[:32], "little")
    a &= (1 << 254) - 8
    a |= 1 << 254
    return _ed_encode_point(_ed_mul(_ED_B, a))


def ed25519_sign(seed: bytes, msg: bytes) -> bytes:
    if len(seed) != 32:
        raise ValueError("Ed25519 私钥种子必须为 32 字节")
    h = hashlib.sha512(seed).digest()
    a = int.from_bytes(h[:32], "little")
    a &= (1 << 254) - 8
    a |= 1 << 254
    pub = _ed_encode_point(_ed_mul(_ED_B, a))
    r = int.from_bytes(hashlib.sha512(h[32:] + msg).digest(), "little") % _ED_L
    r_enc = _ed_encode_point(_ed_mul(_ED_B, r))
    k = int.from_bytes(hashlib.sha512(r_enc + pub + msg).digest(), "little") % _ED_L
    s = (r + k * a) % _ED_L
    return r_enc + s.to_bytes(32, "little")


def _load_ed25519_pubkey_bytes(pubkey_path: Path) -> bytes:
    import base64
    raw = pubkey_path.read_bytes().strip()
    if raw.startswith(b"-----BEGIN"):
        b64 = b"".join(line for line in raw.splitlines() if not line.startswith(b"-----"))
        der = base64.b64decode(b64)
        # SubjectPublicKeyInfo for Ed25519 ends with the 32-byte raw key
        if len(der) == 44 and der[:12] == bytes.fromhex("302a300506032b6570032100"):
            return der[12:]
        raise ValueError("不支持的 Ed25519 PEM 公钥格式")
    if len(raw) == 64 and all(c in b"0123456789abcdefABCDEF" for c in raw):
        return bytes.fromhex(raw.decode("ascii"))
    if len(raw) == 32:
        return raw
    raise ValueError("不支持的 Ed25519 公钥格式（需 32 字节原始公钥、64 位十六进制或 SPKI PEM）")


def verify_ed25519_signature(data_path: Path, sig_path: Path, pubkey_path: Path) -> None:
    if not pubkey_path.is_file():
        raise ValueError(f"缺少 Ed25519 公钥文件: {pubkey_path}")
    if not sig_path.is_file():
        raise ValueError(f"缺少 Ed25519 签名文件: {sig_path}")
    pub_bytes = _load_ed25519_pubkey_bytes(pubkey_path)
    sig = sig_path.read_bytes()
    if len(sig) != 64:
        raise ValueError("Ed25519 签名长度必须为 64 字节")
    msg = data_path.read_bytes()
    s_int = int.from_bytes(sig[32:], "little")
    if s_int >= _ED_L:
        raise ValueError("Ed25519 签名标量越界")
    pt_a = _ed_decode_point(pub_bytes)
    pt_r = _ed_decode_point(sig[:32])
    k = int.from_bytes(hashlib.sha512(sig[:32] + pub_bytes + msg).digest(), "little") % _ED_L
    lhs = _ed_encode_point(_ed_mul(_ED_B, s_int))
    rhs = _ed_encode_point(_ed_add(pt_r, _ed_mul(pt_a, k)))
    if lhs != rhs:
        raise ValueError("Ed25519 签名验证失败")


def detect_ram_gb(esp_root: Path | None = None, explicit_ram_gb: int | None = None) -> int:
    """Detect whether this TB-323FU is the 12GB or 16GB RAM variant."""
    if explicit_ram_gb is not None:
        if explicit_ram_gb not in (12, 16):
            raise ValueError(f"不支持的内存档位: {explicit_ram_gb}GB（仅支持 12 或 16）")
        return explicit_ram_gb

    # 1. Check installed update-meta.json if present
    if esp_root is not None:
        meta_path = esp_root / "EFI/UniXNU/update-meta.json"
        if meta_path.is_file():
            with suppress(Exception):
                meta = json.loads(meta_path.read_text(encoding="utf-8"))
                if meta.get("ram_gb") in (12, 16):
                    return int(meta["ram_gb"])

    # 2. Query live macOS hw.memsize (16GB reports ~13.6 GiB usable; 12GB reports ~9.6 GiB usable)
    if sys.platform == "darwin":
        try:
            out = subprocess.run([_SYSCTL, "-n", "hw.memsize"], capture_output=True, text=True, check=True).stdout.strip()
            mem_bytes = int(out)
            # Threshold at 11 GiB cleanly separates 12GB (~9.6 GiB) from 16GB (~13.6 GiB)
            return 16 if mem_bytes >= 11 * (1024 ** 3) else 12
        except (OSError, ValueError, subprocess.SubprocessError):
            pass

    raise RuntimeError("无法自动识别本机内存档位（12GB/16GB），请使用 --ram-gb 指定")


def _disk_info(dev: str) -> dict:
    proc = subprocess.run([_DISKUTIL, "info", "-plist", dev], capture_output=True, check=False)
    if proc.returncode != 0 or not proc.stdout:
        return {}
    try:
        return plistlib.loads(proc.stdout)
    except Exception:
        return {}


def _unmount_disk(dev: str) -> None:
    subprocess.run([_DISKUTIL, "unmount", dev], capture_output=True, check=False)


def _is_valid_esp_root(mount_path: Path) -> bool:
    unixnu = mount_path / "EFI/UniXNU"
    if (unixnu / "Payloads/kernel.macho").is_file() and (unixnu / "unixnu.toml").is_file():
        return True
    prev = mount_path / "EFI/PREV/UniXNU"
    return (prev / "Payloads/kernel.macho").is_file() and (prev / "unixnu.toml").is_file()


def locate_baldur_esp_mount() -> tuple[Path, str | None, bool]:
    """Locate and mount the Baldur ESP (macos_esp) FAT32 partition in running macOS."""
    if sys.platform != "darwin":
        raise RuntimeError("自动定位 macos_esp 仅支持在 macOS 内运行，请使用 --esp-dir 指定目录")
    out = subprocess.run([_DISKUTIL, "list", "-plist"], capture_output=True, check=True).stdout
    listing = plistlib.loads(out)
    candidates: list[tuple[int, str, str | None]] = []
    for disk in listing.get("AllDisksAndPartitions", []):
        for entry in (disk, *(disk.get("Partitions") or [])):
            dev = entry.get("DeviceIdentifier", "")
            if not isinstance(dev, str) or not re.fullmatch(r"disk[0-9]+(?:s[0-9]+)*", dev):
                continue
            vol_name = str(entry.get("VolumeName") or "").upper()
            content = str(entry.get("Content") or "").upper()
            size = int(entry.get("Size") or 0)
            # Prioritize exact MACOS_ESP label or ~1 GiB FAT32/ESP device
            prio = 9
            if vol_name in ("MACOS_ESP", "BALDUR ESP", "BALDUR_ESP"):
                prio = 0
            elif "FAT" in content or "EFI" in content or (512 * 1024 * 1024 <= size <= 2 * 1024 * 1024 * 1024):
                info = _disk_info(dev)
                media = str(info.get("MediaName") or "").upper()
                vname2 = str(info.get("VolumeName") or "").upper()
                if "BALDUR ESP" in media or vname2 in ("MACOS_ESP", "BALDUR ESP", "BALDUR_ESP"):
                    prio = 0
                elif "FAT" in str(info.get("FilesystemType") or "").upper() or "MSDOS" in str(info.get("FilesystemType") or "").upper():
                    prio = 1
            if prio < 9:
                candidates.append((prio, dev, entry.get("MountPoint")))

    for _, dev, mount in sorted(candidates, key=lambda item: item[0]):
        mounted_by_us = False
        try:
            if not mount:
                info = _disk_info(dev)
                mount = info.get("MountPoint")
            if not mount:
                res = subprocess.run([_DISKUTIL, "mount", "nobrowse", dev], capture_output=True, check=False)
                if res.returncode != 0:
                    continue
                mounted_by_us = True
                mount = _disk_info(dev).get("MountPoint")
            if not mount or not Path(mount).is_absolute():
                continue
            mp = Path(mount)
            if _is_valid_esp_root(mp):
                owned, mounted_by_us = mounted_by_us, False
                return mp, dev, owned
        finally:
            if mounted_by_us:
                _unmount_disk(dev)
    raise RuntimeError("未找到包含 EFI/UniXNU 的 Baldur ESP (macos_esp) 分区，请确认已运行支持 NativeEspDisk 的内核")


def _parse_unixnu_user_customizations(old_toml: str) -> dict[str, object]:
    """Extract user-installed BaldurBootGui driver block, timeout=0, and baldur-menu=1 flag."""
    has_gui_driver = "BaldurBootGui.efi" in old_toml
    timeout_zero = bool(re.search(r"^\s*timeout\s*=\s*0\b", old_toml, re.MULTILINE))
    has_baldur_menu = "baldur-menu=1" in old_toml
    gui_driver_block = None
    if has_gui_driver:
        for m in re.finditer(r"(\[\[driver\]\][\s\S]*?)(?=\n\[\[|\Z)", old_toml):
            if "BaldurBootGui.efi" in m.group(1):
                gui_driver_block = m.group(1).strip()
                break
    return {
        "has_gui_driver": has_gui_driver,
        "gui_driver_block": gui_driver_block,
        "timeout_zero": timeout_zero,
        "has_baldur_menu": has_baldur_menu,
    }


def merge_unixnu_toml(new_toml: str, old_toml: str | None) -> str:
    """Merge user-customized BaldurBootGui driver & baldur-menu=1 into the new unixnu.toml."""
    if not old_toml:
        return new_toml
    custom = _parse_unixnu_user_customizations(old_toml)
    merged = new_toml

    # 1. Preserve timeout = 0 when BaldurBootGui is active
    if custom["has_gui_driver"] and custom["timeout_zero"]:
        merged = re.sub(r"^(\s*timeout\s*=\s*)\d+", r"\g<1>0", merged, count=1, flags=re.MULTILINE)

    # 2. Preserve BaldurBootGui.efi [[driver]] block if not already present in new_toml
    gui_block = custom["gui_driver_block"]
    if gui_block and "BaldurBootGui.efi" not in merged:
        entry_match = re.search(r"^\[\[entry\]\]", merged, re.MULTILINE)
        if entry_match:
            pos = entry_match.start()
            merged = merged[:pos].rstrip() + "\n" + str(gui_block) + "\n" + merged[pos:]
        else:
            merged = merged.rstrip() + "\n" + str(gui_block) + "\n"

    # 3. Preserve baldur-menu=1 inside macos entry args (enforcing UniXNU <250B limit)
    if custom["has_baldur_menu"]:
        def _inject_menu(match: re.Match[str]) -> str:
            block = match.group(0)
            if 'id = "macos"' not in block or "baldur-menu=1" in block:
                return block
            def _append_arg(am: re.Match[str]) -> str:
                val = am.group(2).strip()
                new_val = (val + " baldur-menu=1").strip()
                if len(new_val.encode("utf-8")) >= 250:
                    return am.group(0)
                return f'{am.group(1)}"{new_val}"'
            return re.sub(r'^(\s*args\s*=\s*)"([^"]*)"', _append_arg, block, count=1, flags=re.MULTILINE)

        merged = re.sub(r"\[\[entry\]\][\s\S]*?(?=\n\[\[entry\]\]|\Z)", _inject_menu, merged)

    return merged


def _swap_dirs(first: Path, second: Path) -> bool:
    if sys.platform != "darwin":
        return False
    swap = getattr(ctypes.CDLL(None, use_errno=True), "renamex_np", None)
    if not swap:
        return False
    swap.argtypes = (ctypes.c_char_p, ctypes.c_char_p, ctypes.c_uint)
    if swap(os.fsencode(first), os.fsencode(second), 0x02) == 0:
        return True
    code = ctypes.get_errno()
    if code in {errno.ENOTSUP, errno.EOPNOTSUPP, errno.ENOSYS, errno.EINVAL}:
        return False
    raise OSError(code, os.strerror(code))


def _atomic_publish_unixnu(
    candidate: Path,
    current: Path,
    *,
    verify_fn: Callable[[], None] | None = None,
) -> None:
    """Atomically move current -> EFI/PREV/UniXNU and candidate -> EFI/UniXNU with rollback on failure."""
    global _IN_COMMIT_CRITICAL
    efi_dir = current.parent
    prev_dir = efi_dir / "PREV"
    previous = prev_dir / "UniXNU"
    if prev_dir.is_symlink() or previous.is_symlink():
        raise ValueError("EFI/PREV 路径无效（不允许符号链接）")
    prev_dir.mkdir(exist_ok=True)
    retired = prev_dir / (".retired-" + secrets.token_hex(6))

    prev_crit = _IN_COMMIT_CRITICAL
    _IN_COMMIT_CRITICAL = True
    try:
        if previous.exists():
            previous.replace(retired)
        swapped = False
        committed = False
        try:
            if sys.platform == "darwin":
                candidate.replace(previous)
                try:
                    swapped = _swap_dirs(previous, current)
                    if swapped:
                        committed = True
                finally:
                    if not swapped:
                        previous.replace(candidate)
            if not swapped:
                current.replace(previous)
                try:
                    candidate.replace(current)
                    committed = True
                except BaseException:
                    if not current.exists() and previous.exists():
                        previous.replace(current)
                    raise
            if hasattr(os, "sync"):
                os.sync()
            if verify_fn is not None:
                verify_fn()
        except BaseException as orig_exc:
            if committed and previous.exists():
                with suppress(Exception):
                    if current.exists():
                        failed_tmp = efi_dir / (".failed-" + secrets.token_hex(4))
                        current.replace(failed_tmp)
                        previous.replace(current)
                        shutil.rmtree(failed_tmp, ignore_errors=True)
                    else:
                        previous.replace(current)
            if retired.exists() and not previous.exists():
                with suppress(Exception):
                    retired.replace(previous)
            if hasattr(os, "sync"):
                os.sync()
            raise orig_exc
    finally:
        _IN_COMMIT_CRITICAL = prev_crit

    if retired.exists():
        shutil.rmtree(retired, ignore_errors=True)


def _verify_payloads_dir(payloads_dir: Path) -> dict[str, str]:
    hashes: dict[str, str] = {}
    for name in REQUIRED_PAYLOADS:
        p = payloads_dir / name
        if not p.is_file() or p.stat().st_size == 0:
            raise ValueError(f"缺少必需启动载荷或文件为空: {name}")
        hashes[name] = file_sha256(p)
    for name in OPTIONAL_PAYLOADS:
        p = payloads_dir / name
        if p.is_file() and p.stat().st_size > 0:
            hashes[name] = file_sha256(p)
    return hashes


def _safe_extract_tar(archive: Path, dest: Path) -> None:
    dest_resolved = dest.resolve()
    with tarfile.open(archive, "r:*") as tf:
        for member in tf.getmembers():
            if member.issym() or member.islnk() or member.isdev():
                raise ValueError(f"拒绝解包不安全的归档条目: {member.name}")
            target = (dest / member.name).resolve()
            if dest_resolved != target and dest_resolved not in target.parents:
                raise ValueError(f"归档路径越界: {member.name}")
        tf.extractall(dest)


class UpdateSource:
    """Base abstraction for update sources (Manifest, RawESP, and future Prelink)."""

    def resolve_metadata(self, ram_gb: int) -> dict:
        raise NotImplementedError

    def prepare_payloads(
        self,
        ram_gb: int,
        stage_dir: Path,
        *,
        progress: ProgressCb,
        detail: DetailCb,
    ) -> dict:
        raise NotImplementedError


class ManifestSource(UpdateSource):
    """Loads manifest.json (local or HTTPS) + downloads/verifies matching 12gb/16gb tar.gz archive."""

    def __init__(
        self,
        manifest_ref: str,
        *,
        cache_dir: Path,
        proxy: str | None = None,
        pubkey_path: Path | None = None,
        require_signature: bool = False,
        max_retries: int = 6,
    ) -> None:
        self.manifest_ref = manifest_ref
        self.cache_dir = cache_dir
        self.proxy = proxy
        self.pubkey_path = pubkey_path
        self.require_signature = require_signature
        self.max_retries = max_retries
        self._manifest: dict | None = None
        self._manifest_path: Path | None = None

    def _is_url(self, ref: str) -> bool:
        return ref.startswith(("http://", "https://"))

    def _load_manifest(self) -> dict:
        if self._manifest is not None:
            return self._manifest
        if self._is_url(self.manifest_ref):
            mpath = self.cache_dir / "manifest.json"
            download_with_resume(
                self.manifest_ref,
                mpath,
                proxy=self.proxy,
                allow_resume=False,
                max_retries=min(4, self.max_retries),
            )
            sig_url = self.manifest_ref + ".sig"
            sig_path = self.cache_dir / "manifest.json.sig"
            sig_found = False
            try:
                download_with_resume(sig_url, sig_path, proxy=self.proxy, allow_resume=False, max_retries=1)
                sig_found = True
            except Exception:
                sig_path.unlink(missing_ok=True)
        else:
            mpath = Path(self.manifest_ref).resolve()
            if not mpath.is_file():
                raise FileNotFoundError(f"未找到 manifest 文件: {mpath}")
            sig_path = mpath.with_name(mpath.name + ".sig")
            sig_found = sig_path.is_file()

        if self.require_signature or (sig_found and self.pubkey_path is not None):
            if self.pubkey_path is None:
                raise ValueError("已开启强验签或存在签名文件，但未指定 Ed25519 公钥 (--public-key)")
            verify_ed25519_signature(mpath, sig_path, self.pubkey_path)

        data = json.loads(mpath.read_text(encoding="utf-8"))
        if data.get("schema") != 1 or not isinstance(data.get("variants"), dict):
            raise ValueError("manifest.json 格式无效（需要 schema=1 与 variants 字典）")
        parse_semver(str(data.get("version", "")))
        self._manifest = data
        self._manifest_path = mpath
        return data

    def resolve_metadata(self, ram_gb: int) -> dict:
        data = self._load_manifest()
        key = f"{ram_gb}gb"
        if key not in data["variants"]:
            raise ValueError(f"manifest 中缺少与本机匹配的 {key} 变体")
        variant = data["variants"][key]
        return {
            "version": str(data["version"]).removeprefix("v"),
            "min_uefi_version": int(data.get("min_uefi_version", 1)),
            "release_notes": str(data.get("release_notes", "")),
            "variant": variant,
        }

    def prepare_payloads(
        self,
        ram_gb: int,
        stage_dir: Path,
        *,
        progress: ProgressCb,
        detail: DetailCb,
    ) -> dict:
        meta = self.resolve_metadata(ram_gb)
        version = meta["version"]
        variant = meta["variant"]
        expected_sha = str(variant.get("sha256", "")).strip().lower()
        if not re.fullmatch(r"[0-9a-f]{64}", expected_sha):
            raise ValueError("manifest 变体缺少合法的 64 位 SHA-256 摘要")
        url_or_path = str(variant.get("url") or variant.get("file") or "")
        if not url_or_path:
            raise ValueError("manifest 变体缺少 url 或 file 字段")

        progress(10, "download")
        if self._is_url(url_or_path):
            fname = Path(urllib.parse.urlparse(url_or_path).path).name or f"baldur-ota-{version}-{ram_gb}gb.tar.gz"
            arc_path = self.cache_dir / f"v{version}-{ram_gb}gb-{fname}"

            def _dl_prog(done: int, total: int, resumed: int, bps: int) -> None:
                pct = 10 + (45 * done // max(1, total)) if total else 20
                progress(min(55, pct), "download")
                detail(
                    phase="download", version=version, file=fname,
                    done=done, total=total, resumed=resumed, bps=bps,
                    exact=min(55, pct), msg="正在下载更新包",
                )

            def _dl_retry(attempt: int, limit: int, reason: str) -> None:
                detail(
                    phase="download", version=version, file=fname,
                    retry=attempt, max_retry=limit, msg=f"网络波动，第 {attempt}/{limit} 次重试: {reason}",
                )

            download_with_resume(
                url_or_path,
                arc_path,
                proxy=self.proxy,
                expected_sha256=expected_sha,
                max_retries=self.max_retries,
                progress_cb=_dl_prog,
                retry_cb=_dl_retry,
            )
        else:
            base = self._manifest_path.parent if self._manifest_path else Path.cwd()
            arc_path = (base / url_or_path).resolve()
            if not arc_path.is_file():
                raise FileNotFoundError(f"未找到更新归档: {arc_path}")
            if file_sha256(arc_path).lower() != expected_sha:
                raise ValueError(f"本地更新归档 SHA-256 校验失败: {arc_path.name}")

        progress(60, "extract")
        detail(phase="extract", version=version, file=arc_path.name, exact=60, msg="正在解压并校验载荷")
        extract_dir = stage_dir / "extracted"
        extract_dir.mkdir(parents=True, exist_ok=True)
        _safe_extract_tar(arc_path, extract_dir)

        # Support archive layouts: Payloads/... or EFI/UniXNU/Payloads/...
        if (extract_dir / "EFI/UniXNU/Payloads").is_dir():
            src_root = extract_dir / "EFI/UniXNU"
        elif (extract_dir / "Payloads").is_dir():
            src_root = extract_dir
        else:
            raise ValueError("更新归档缺少 Payloads/ 目录")

        return {
            "version": version,
            "min_uefi_version": meta["min_uefi_version"],
            "src_unixnu": src_root,
            "src_darwin": extract_dir / "EFI/DARWIN" if (extract_dir / "EFI/DARWIN").is_dir() else None,
        }


class RawEspImageSource(UpdateSource):
    """Consumes a local/HTTPS baldur-macos-esp-{12gb,16gb}.img(.gz) or direct Payloads tar.gz."""

    def __init__(
        self,
        file_ref: str,
        *,
        cache_dir: Path,
        proxy: str | None = None,
        expected_sha256: str | None = None,
        version_hint: str = "0.0.0-local",
    ) -> None:
        self.file_ref = file_ref
        self.cache_dir = cache_dir
        self.proxy = proxy
        self.expected_sha256 = expected_sha256
        self.version_hint = version_hint

    def _validate_filename_ram(self, name: str, ram_gb: int) -> None:
        lower = name.lower()
        if "12gb" in lower and ram_gb != 12:
            raise ValueError(f"内存档位不匹配：本机为 {ram_gb}GB，禁止刷入 12GB 镜像 ({name})")
        if "16gb" in lower and ram_gb != 16:
            raise ValueError(f"内存档位不匹配：本机为 {ram_gb}GB，禁止刷入 16GB 镜像 ({name})")

    def resolve_metadata(self, ram_gb: int) -> dict:
        name = Path(urllib.parse.urlparse(self.file_ref).path).name
        self._validate_filename_ram(name, ram_gb)
        return {
            "version": self.version_hint,
            "min_uefi_version": DEFAULT_CURRENT_UEFI_VERSION,
            "release_notes": f"本地/直链镜像: {name}",
        }

    def prepare_payloads(
        self,
        ram_gb: int,
        stage_dir: Path,
        *,
        progress: ProgressCb,
        detail: DetailCb,
    ) -> dict:
        meta = self.resolve_metadata(ram_gb)
        if self.file_ref.startswith(("http://", "https://")):
            fname = Path(urllib.parse.urlparse(self.file_ref).path).name or "baldur-esp.img.gz"
            local_file = self.cache_dir / fname
            download_with_resume(
                self.file_ref, local_file, proxy=self.proxy, expected_sha256=self.expected_sha256
            )
        else:
            local_file = Path(self.file_ref).resolve()
            if not local_file.is_file():
                raise FileNotFoundError(f"未找到文件: {local_file}")
            if self.expected_sha256 and file_sha256(local_file).lower() != self.expected_sha256.lower():
                raise ValueError("文件 SHA-256 校验失败")

        lower = local_file.name.lower()
        if lower.endswith((".tar.gz", ".tgz", ".tar")):
            progress(60, "extract")
            detail(phase="extract", version=meta["version"], file=local_file.name, exact=60, msg="正在解压本地归档")
            extract_dir = stage_dir / "extracted"
            extract_dir.mkdir(parents=True, exist_ok=True)
            _safe_extract_tar(local_file, extract_dir)
            src_root = extract_dir / "EFI/UniXNU" if (extract_dir / "EFI/UniXNU/Payloads").is_dir() else extract_dir
            return {
                "version": meta["version"],
                "min_uefi_version": meta["min_uefi_version"],
                "src_unixnu": src_root,
                "src_darwin": extract_dir / "EFI/DARWIN" if (extract_dir / "EFI/DARWIN").is_dir() else None,
            }

        # Raw FAT32 ESP image (.img or .img.gz)
        progress(45, "decompress")
        detail(phase="decompress", version=meta["version"], file=local_file.name, exact=45, msg="正在解压 ESP 镜像")
        if lower.endswith(".gz"):
            raw_img = stage_dir / "esp.img"
            with gzip.open(local_file, "rb") as gz, raw_img.open("wb") as out:
                shutil.copyfileobj(gz, out, length=1 << 20)
        else:
            raw_img = local_file

        if sys.platform != "darwin":
            raise RuntimeError("直接解析原始 .img 镜像需要 macOS hdiutil 环境，请使用 tar.gz 归档或 manifest")

        mount_pt = stage_dir / "esp_mnt"
        mount_pt.mkdir(parents=True, exist_ok=True)
        subprocess.run(
            [_HDIUTIL, "attach", "-nobrowse", "-readonly", "-mountpoint", str(mount_pt), str(raw_img)],
            check=True,
            capture_output=True,
        )
        try:
            copy_dir = stage_dir / "extracted"
            shutil.copytree(mount_pt / "EFI", copy_dir / "EFI")
        finally:
            subprocess.run([_HDIUTIL, "detach", str(mount_pt), "-force"], capture_output=True, check=False)

        return {
            "version": meta["version"],
            "min_uefi_version": meta["min_uefi_version"],
            "src_unixnu": copy_dir / "EFI/UniXNU",
            "src_darwin": copy_dir / "EFI/DARWIN" if (copy_dir / "EFI/DARWIN").is_dir() else None,
        }


class PrelinkSource(UpdateSource):
    """Reserved Phase-3 extension point for GitHub board-archive + local KernelCache prelink."""

    def resolve_metadata(self, ram_gb: int) -> dict:
        raise NotImplementedError("Phase-3 板级本地预链接后端尚未启用，请使用 ManifestSource 或 RawEspImageSource")

    def prepare_payloads(self, ram_gb: int, stage_dir: Path, *, progress: ProgressCb, detail: DetailCb) -> dict:
        raise NotImplementedError("Phase-3 板级本地预链接后端尚未启用")


def read_esp_status(esp_root: Path, ram_gb: int) -> dict:
    meta_path = esp_root / "EFI/UniXNU/update-meta.json"
    meta: dict = {}
    if meta_path.is_file():
        with suppress(Exception):
            meta = json.loads(meta_path.read_text(encoding="utf-8"))
    prev_ok = (esp_root / "EFI/PREV/UniXNU/Payloads/kernel.macho").is_file()
    prev_version = None
    prev_meta = esp_root / "EFI/PREV/UniXNU/update-meta.json"
    if prev_meta.is_file():
        with suppress(Exception):
            prev_version = json.loads(prev_meta.read_text(encoding="utf-8")).get("version")
    return {
        "ok": True,
        "esp_dir": str(esp_root),
        "ram_gb": ram_gb,
        "version": meta.get("version", "unknown"),
        "installed_at": meta.get("installed_at"),
        "has_prev": prev_ok,
        "prev_version": prev_version,
        "has_boot_gui": (esp_root / "EFI/UniXNU/Drivers/BaldurBootGui.efi").is_file(),
    }


def _acquire_lock(lock_path: Path):
    lock_path.parent.mkdir(parents=True, exist_ok=True)
    fp = lock_path.open("a+")
    try:
        fcntl.flock(fp.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        fp.close()
        raise RuntimeError("另一个更新任务正在运行中，请稍后再试")
    return fp


def perform_update(
    source: UpdateSource,
    *,
    esp_dir: Path | None = None,
    cache_dir: Path = DEFAULT_CACHE_DIR,
    ram_gb: int | None = None,
    current_uefi_version: int = DEFAULT_CURRENT_UEFI_VERSION,
    dry_run: bool = False,
    force: bool = False,
    progress_cb: ProgressCb | None = None,
    detail_cb: DetailCb | None = None,
) -> dict:
    progress = progress_cb or _default_progress
    detail = detail_cb or _default_detail
    cache_dir.mkdir(parents=True, exist_ok=True)
    lock_fp = _acquire_lock(cache_dir / ".lock")
    mounted_dev: str | None = None
    mounted_by_us = False
    try:
        progress(2, "esp")
        detail(phase="esp", exact=2, msg="正在定位 Baldur ESP 启动分区")
        if esp_dir is not None:
            esp_root = Path(esp_dir).resolve()
        else:
            esp_root, mounted_dev, mounted_by_us = locate_baldur_esp_mount()

        detected_ram = detect_ram_gb(esp_root, explicit_ram_gb=ram_gb)
        cur_status = read_esp_status(esp_root, detected_ram)
        meta = source.resolve_metadata(detected_ram)
        target_ver = meta["version"]
        min_uefi = int(meta.get("min_uefi_version", 1))
        if min_uefi > current_uefi_version:
            raise RuntimeError(
                f"目标版本 v{target_ver} 需要 UEFI v{min_uefi}（当前为 v{current_uefi_version}），"
                "请切回 Android 按文档重打包并更新 boot_b 后再升级"
            )

        if not force and cur_status["version"] != "unknown" and target_ver != "0.0.0-local":
            with suppress(ValueError):
                if compare_semver(target_ver, cur_status["version"]) == 0:
                    progress(100, "up_to_date")
                    detail(phase="complete", version=target_ver, exact=100, msg="当前已是最新版本")
                    return {"ok": True, "up_to_date": True, "version": target_ver, "ram_gb": detected_ram}

        if dry_run:
            progress(100, "dry_run")
            detail(phase="complete", version=target_ver, exact=100, msg="预检通过（dry-run）")
            return {
                "ok": True,
                "dry_run": True,
                "version": target_ver,
                "ram_gb": detected_ram,
                "esp_dir": str(esp_root),
            }

        with tempfile.TemporaryDirectory(prefix="baldur-ota-", dir=cache_dir) as tmp_str:
            stage_tmp = Path(tmp_str)
            prepared = source.prepare_payloads(detected_ram, stage_tmp, progress=progress, detail=detail)
            src_unixnu: Path = prepared["src_unixnu"]
            src_payloads = src_unixnu / "Payloads"
            expected_hashes = _verify_payloads_dir(src_payloads)

            # Prepare same-volume staging directory on ESP
            _check_cancel_point()
            progress(78, "stage")
            detail(phase="stage", version=target_ver, exact=78, msg="正在 ESP 同卷组装候选引导并保留用户配置")
            efi_dir = esp_root / "EFI"
            cur_unixnu = efi_dir / "UniXNU"
            if not cur_unixnu.is_dir():
                raise ValueError("当前 ESP 缺少 EFI/UniXNU 目录")

            stage_parent = efi_dir / (".baldur-stage-" + secrets.token_hex(6))
            candidate = stage_parent / "UniXNU"
            try:
                (candidate / "Payloads").mkdir(parents=True, exist_ok=True)
                for fname in expected_hashes:
                    shutil.copyfile(src_payloads / fname, candidate / "Payloads" / fname)

                # Copy new Drivers/ if any, then preserve user BaldurBootGui.efi & menu_assets.rgb
                if (src_unixnu / "Drivers").is_dir():
                    shutil.copytree(src_unixnu / "Drivers", candidate / "Drivers", dirs_exist_ok=True)
                cur_drivers = cur_unixnu / "Drivers"
                if cur_drivers.is_dir():
                    (candidate / "Drivers").mkdir(parents=True, exist_ok=True)
                    for df in PRESERVED_DRIVER_FILES:
                        if (cur_drivers / df).is_file():
                            shutil.copyfile(cur_drivers / df, candidate / "Drivers" / df)

                # Preserve user preference cfg files
                for pf in PRESERVED_ROOT_FILES:
                    if (cur_unixnu / pf).is_file():
                        shutil.copyfile(cur_unixnu / pf, candidate / pf)

                # Merge unixnu.toml
                old_toml = (cur_unixnu / "unixnu.toml").read_text(encoding="utf-8") if (cur_unixnu / "unixnu.toml").is_file() else None
                new_toml_raw = (src_unixnu / "unixnu.toml").read_text(encoding="utf-8") if (src_unixnu / "unixnu.toml").is_file() else (old_toml or "")
                if not new_toml_raw:
                    raise ValueError("更新包与当前 ESP 均缺少 unixnu.toml")
                merged_toml = merge_unixnu_toml(new_toml_raw, old_toml)
                (candidate / "unixnu.toml").write_text(merged_toml, encoding="utf-8")
                expected_toml_sha = file_sha256(candidate / "unixnu.toml")

                # Write update-meta.json
                meta_out = {
                    "version": target_ver,
                    "ram_gb": detected_ram,
                    "installed_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
                    "payload_sha256": expected_hashes,
                }
                (candidate / "update-meta.json").write_text(json.dumps(meta_out, indent=2) + "\n", encoding="utf-8")

                # Optional EFI/DARWIN/baldur-sensors.pack
                src_darwin = prepared.get("src_darwin")
                if src_darwin and (src_darwin / "baldur-sensors.pack").is_file():
                    (efi_dir / "DARWIN").mkdir(parents=True, exist_ok=True)
                    shutil.copyfile(src_darwin / "baldur-sensors.pack", efi_dir / "DARWIN/baldur-sensors.pack")

                # Commit-critical handshake with daemon
                _check_cancel_point()
                progress(90, "commit")
                detail(phase="commit", version=target_ver, exact=90, msg="正在备份旧版到 EFI/PREV 并原子提交新版本")
                if os.environ.get("BALDUR_OTA_HANDSHAKE") == "1":
                    ch = sys.stdin.read(1)
                    if ch != "G":
                        raise UpdateCancelledError("已取消更新，未修改启动分区")

                def _verify_committed() -> None:
                    progress(95, "verify")
                    detail(phase="verify", version=target_ver, exact=95, msg="正在回读校验已写入的启动载荷")
                    for fname, want in expected_hashes.items():
                        got = file_sha256(cur_unixnu / "Payloads" / fname)
                        if got != want:
                            raise RuntimeError(f"提交后回读校验失败: Payloads/{fname}")
                    if file_sha256(cur_unixnu / "unixnu.toml") != expected_toml_sha:
                        raise RuntimeError("提交后回读校验失败: unixnu.toml")

                _atomic_publish_unixnu(candidate, cur_unixnu, verify_fn=_verify_committed)
            finally:
                shutil.rmtree(stage_parent, ignore_errors=True)

        progress(100, "complete")
        detail(phase="complete", version=target_ver, exact=100, msg="更新已部署并校验通过，重启后生效")
        return {
            "ok": True,
            "version": target_ver,
            "ram_gb": detected_ram,
            "esp_dir": str(esp_root),
            "reboot_required": True,
        }
    finally:
        if mounted_by_us and mounted_dev:
            _unmount_disk(mounted_dev)
        with suppress(Exception):
            fcntl.flock(lock_fp.fileno(), fcntl.LOCK_UN)
            lock_fp.close()


def perform_rollback(
    *,
    esp_dir: Path | None = None,
    cache_dir: Path = DEFAULT_CACHE_DIR,
    progress_cb: ProgressCb | None = None,
    detail_cb: DetailCb | None = None,
) -> dict:
    """Bidirectionally swap EFI/UniXNU <-> EFI/PREV/UniXNU after verifying PREV completeness."""
    progress = progress_cb or _default_progress
    detail = detail_cb or _default_detail
    cache_dir.mkdir(parents=True, exist_ok=True)
    lock_fp = _acquire_lock(cache_dir / ".lock")
    mounted_dev: str | None = None
    mounted_by_us = False
    try:
        progress(10, "esp")
        detail(phase="esp", exact=10, msg="正在定位 Baldur ESP 启动分区")
        if esp_dir is not None:
            esp_root = Path(esp_dir).resolve()
        else:
            esp_root, mounted_dev, mounted_by_us = locate_baldur_esp_mount()

        efi_dir = esp_root / "EFI"
        current = efi_dir / "UniXNU"
        previous = efi_dir / "PREV/UniXNU"
        if not previous.is_dir():
            raise ValueError("未找到 EFI/PREV/UniXNU 备份，无法回滚")
        if not (previous / "unixnu.toml").is_file():
            raise ValueError("EFI/PREV/UniXNU 缺少 unixnu.toml")
        prev_hashes = _verify_payloads_dir(previous / "Payloads")

        progress(50, "rollback")
        detail(phase="rollback", exact=50, msg="正在原子切回上一版本引导")
        global _IN_COMMIT_CRITICAL
        prev_crit = _IN_COMMIT_CRITICAL
        _IN_COMMIT_CRITICAL = True
        try:
            swapped = False
            if current.exists() and sys.platform == "darwin":
                swapped = _swap_dirs(previous, current)
            if not swapped:
                tmp_slot = efi_dir / (".rollback-" + secrets.token_hex(6))
                if current.exists():
                    current.replace(tmp_slot)
                try:
                    previous.replace(current)
                    if tmp_slot.exists():
                        tmp_slot.replace(previous)
                except BaseException:
                    if not current.exists() and tmp_slot.exists():
                        tmp_slot.replace(current)
                    raise
            if hasattr(os, "sync"):
                os.sync()
            for fname, want in prev_hashes.items():
                if file_sha256(current / "Payloads" / fname) != want:
                    raise RuntimeError(f"回滚后回读校验失败: Payloads/{fname}")
        finally:
            _IN_COMMIT_CRITICAL = prev_crit

        restored_ver = "unknown"
        meta_path = current / "update-meta.json"
        if meta_path.is_file():
            with suppress(Exception):
                restored_ver = json.loads(meta_path.read_text(encoding="utf-8")).get("version", "unknown")

        progress(100, "complete")
        detail(phase="complete", version=restored_ver, exact=100, msg="已回滚到上一版本，重启后生效")
        return {"ok": True, "rolled_back": True, "version": restored_ver, "reboot_required": True}
    finally:
        if mounted_by_us and mounted_dev:
            _unmount_disk(mounted_dev)
        with suppress(Exception):
            fcntl.flock(lock_fp.fileno(), fcntl.LOCK_UN)
            lock_fp.close()


def main(argv: list[str] | None = None) -> int:
    signal.signal(signal.SIGTERM, _handle_cancel_signal)
    signal.signal(signal.SIGINT, _handle_cancel_signal)

    ap = argparse.ArgumentParser(prog="baldur-update", description="Y700 5代 macOS 内原子在线更新工具")
    ap.add_argument("--esp-dir", type=Path, default=None, help="手动指定已挂载的 ESP 根目录（用于测试或自定义挂载）")
    ap.add_argument("--cache-dir", type=Path, default=DEFAULT_CACHE_DIR, help="下载缓存与锁目录")
    ap.add_argument("--ram-gb", type=int, choices=(12, 16), default=None, help="显式指定内存档位（默认自动识别）")
    ap.add_argument("--json", action="store_true", help="以 JSON 格式输出最终结果")
    sub = ap.add_subparsers(dest="cmd", required=True)

    sub.add_parser("status", help="查看当前安装版本与回滚槽状态")

    p_chk = sub.add_parser("check", help="检查 manifest 是否有新版本")
    p_chk.add_argument("--manifest", required=True, help="manifest.json 的本地路径或 HTTPS URL")
    p_chk.add_argument("--proxy", default=None)
    p_chk.add_argument("--public-key", type=Path, default=None)
    p_chk.add_argument("--require-signature", action="store_true")

    p_upd = sub.add_parser("update", help="下载、校验并原子部署更新到 macos_esp")
    grp = p_upd.add_mutually_exclusive_group(required=True)
    grp.add_argument("--manifest", help="manifest.json 的本地路径或 HTTPS URL")
    grp.add_argument("--file", help="本地/HTTPS 的 Payloads .tar.gz 或 baldur-macos-esp-{12gb,16gb}.img(.gz)")
    p_upd.add_argument("--sha256", default=None, help="--file 模式下可选的期望 SHA-256")
    p_upd.add_argument("--version", default="0.0.0-local", help="--file 模式下的版本标签")
    p_upd.add_argument("--proxy", default=None)
    p_upd.add_argument("--public-key", type=Path, default=None)
    p_upd.add_argument("--require-signature", action="store_true")
    p_upd.add_argument("--dry-run", action="store_true")
    p_upd.add_argument("--force", action="store_true", help="即使版本号相同也强制重刷")

    sub.add_parser("rollback", help="将 EFI/UniXNU 与 EFI/PREV/UniXNU 双向回滚互换")

    args = ap.parse_args(argv)
    try:
        if args.cmd == "status":
            mounted_dev, owned = None, False
            if args.esp_dir:
                esp_root = args.esp_dir.resolve()
            else:
                esp_root, mounted_dev, owned = locate_baldur_esp_mount()
            try:
                ram = detect_ram_gb(esp_root, explicit_ram_gb=args.ram_gb)
                res = read_esp_status(esp_root, ram)
            finally:
                if owned and mounted_dev:
                    _unmount_disk(mounted_dev)
        elif args.cmd == "check":
            mounted_dev, owned = None, False
            if args.esp_dir:
                esp_root = args.esp_dir.resolve()
            else:
                esp_root, mounted_dev, owned = locate_baldur_esp_mount()
            try:
                ram = detect_ram_gb(esp_root, explicit_ram_gb=args.ram_gb)
                cur = read_esp_status(esp_root, ram)
            finally:
                if owned and mounted_dev:
                    _unmount_disk(mounted_dev)
            args.cache_dir.mkdir(parents=True, exist_ok=True)
            src = ManifestSource(
                args.manifest,
                cache_dir=args.cache_dir,
                proxy=args.proxy,
                pubkey_path=args.public_key,
                require_signature=args.require_signature,
            )
            remote = src.resolve_metadata(ram)
            has_update = True
            if cur["version"] != "unknown":
                with suppress(ValueError):
                    has_update = compare_semver(remote["version"], cur["version"]) > 0
            res = {
                "ok": True,
                "current_version": cur["version"],
                "latest_version": remote["version"],
                "has_update": has_update,
                "ram_gb": ram,
                "min_uefi_version": remote["min_uefi_version"],
                "release_notes": remote["release_notes"],
            }
        elif args.cmd == "update":
            if args.manifest:
                src: UpdateSource = ManifestSource(
                    args.manifest,
                    cache_dir=args.cache_dir,
                    proxy=args.proxy,
                    pubkey_path=args.public_key,
                    require_signature=args.require_signature,
                )
            else:
                src = RawEspImageSource(
                    args.file,
                    cache_dir=args.cache_dir,
                    proxy=args.proxy,
                    expected_sha256=args.sha256,
                    version_hint=args.version,
                )
            res = perform_update(
                src,
                esp_dir=args.esp_dir,
                cache_dir=args.cache_dir,
                ram_gb=args.ram_gb,
                dry_run=args.dry_run,
                force=args.force,
            )
        else:
            res = perform_rollback(esp_dir=args.esp_dir, cache_dir=args.cache_dir)

        if args.json:
            print(json.dumps(res, ensure_ascii=False), flush=True)
        return 0
    except UpdateCancelledError as exc:
        if args.json:
            print(json.dumps({"ok": False, "cancelled": True, "error": str(exc)}, ensure_ascii=False), flush=True)
        else:
            print(f"CANCELLED: {exc}", file=sys.stderr, flush=True)
        return 2
    except Exception as exc:
        if args.json:
            print(json.dumps({"ok": False, "error": str(exc)}, ensure_ascii=False), flush=True)
        else:
            print(f"ERROR: {exc}", file=sys.stderr, flush=True)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
