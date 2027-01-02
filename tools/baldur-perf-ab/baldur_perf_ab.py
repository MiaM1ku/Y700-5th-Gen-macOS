#!/usr/bin/env python3
"""Unified Silicon A/B Telemetry, Crash & [NM-PROF] Verification Gate for baldur.

Zero external dependencies (Python 3 stdlib only). Ingests baseline (A) vs
candidate (B) capture directories or single files containing any combination of:
  1. [NM-PROF] stderr traces (steady-state ms/frame, FPS, sys/gmem/cs/other,
     Top 12 normalized passes, fs= register/spill/ilen decode, exact % delta).
  2. ioreg / sysctl / baldur-doctor telemetry snapshots.
  3. Sibling track JSON benchmark outputs (baldur-membench, baldur-smooth,
     baldur-vt-verify, baldur-prod-bench).
  4. DiagnosticReports & CoreCapture crash/spin/stall counts.

Outputs Markdown and/or JSON with an explicit PASS/FAIL regression gate.
"""

import argparse
from collections import defaultdict
import json
import os
from pathlib import Path
import re
import sys

SCHEMA_VERSION = "baldur-perf-ab/v1"

NM_PROF_HDR_RE = re.compile(
    r"\[NM-PROF pid=\d+ sub=#(\d+) fence=\d+\] total=([0-9.]+)ms "
    r"\(gmem=([0-9.]+)ms sys=([0-9.]+)ms cs=([0-9.]+)ms other=([0-9.]+)ms\)"
)
NM_PROF_PASS_RE = re.compile(
    r"^\s*#\d+\s+(\S+)\s+(.*?)\s*->\s*([0-9.]+)\s*us\s*$"
)
NM_PROF_FS_RE = re.compile(r"fs=([0-9a-fA-F]{8})")

IOREG_NODE_RE = re.compile(r"\+-o\s+([^<]+?)\s+<class\s+([^,>]+)")
IOREG_KV_RE = re.compile(r'^\s*[|\s]*"([^"]+)"\s*=\s*(.+?)\s*$')
SYSCTL_KV_RE = re.compile(r"^([a-zA-Z0-9_.-]+)\s*[:=]\s*(.+?)\s*$")
DOCTOR_KV_RE = re.compile(r"^([a-z0-9_.]+)=([A-Za-z0-9_.:/-]+)$")

MAX_TEXT_SCAN_BYTES = 128 * 1024 * 1024

TEXT_EXTENSIONS = {".stderr", ".log", ".txt", ".out", ".prof"}

# Crash / stall categories tracked across DiagnosticReports and CoreCapture.
CRASH_CATEGORIES = (
    "shutdown_stall",
    "MTLAssetUpgraderD",
    "mobileactivationd",
    "Client-Mac-Shipping",
    "baldur-osk",
    "awdl_aw_missing",
    "panic",
    "other_crashes",
)

STRICT_CRITICAL_CRASHES = (
    "shutdown_stall",
    "MTLAssetUpgraderD",
    "Client-Mac-Shipping",
    "awdl_aw_missing",
    "panic",
)

# Directionality for sibling JSON benchmark metrics:
# True -> higher is better; False -> lower is better.
LOWER_IS_BETTER_TOKENS = (
    "ms",
    "us",
    "ns",
    "latency",
    "jank",
    "drop",
    "dropped",
    "stutter",
    "stall",
    "err",
    "error",
    "fail",
    "time",
    "duration",
    "spill",
    "jitter",
    "miss",
    "missed",
    "churn",
    "power_mw",
    "temp",
)
HIGHER_IS_BETTER_TOKENS = (
    "fps",
    "gbps",
    "mbps",
    "kbps",
    "bandwidth",
    "throughput",
    "score",
    "ops",
    "zc_hits",
    "zero_copy",
    "hit_rate",
    "speedup",
    "efficiency",
    "frames",
)

SIBLING_BENCH_KINDS = (
    ("baldur-membench", ("membench", "baldur_membench", "baldur-membench")),
    ("baldur-smooth", ("smooth", "baldur_smooth", "baldur-smooth")),
    ("baldur-vt-verify", ("vt-verify", "vt_verify", "vtverify")),
    ("baldur-prod-bench", ("prod-bench", "prod_bench", "prodbench")),
)


def decode_fs(hexstr):
    """Decode NativeMetal fs=32-bit hex word into (full_regs, spill, ilen)."""
    val = int(hexstr, 16)
    return {
        "full": val & 0xFF,
        "spill": (val >> 12) & 1,
        "ilen": (val >> 16) & 0xFFFF,
    }


def format_fs(fs_info):
    return f"full={fs_info['full']} spill={fs_info['spill']} ilen={fs_info['ilen']}"


def pct_delta(base_val, cand_val):
    """Compute signed percent delta (cand - base) / base * 100, or None."""
    if base_val is None or cand_val is None:
        return None
    if base_val == 0:
        if cand_val == 0:
            return 0.0
        return None
    return ((cand_val - base_val) / float(base_val)) * 100.0


def fmt_num(val, digits=2):
    if val is None:
        return "n/a"
    if isinstance(val, bool):
        return "true" if val else "false"
    if isinstance(val, int):
        return str(val)
    if isinstance(val, str):
        return val
    return f"{val:.{digits}f}"


def fmt_pct(val):
    if val is None:
        return "n/a"
    sign = "+" if val > 0 else ""
    return f"{sign}{val:.2f}%"


def parse_nm_prof_stream(lines, last_n=400):
    """Parse [NM-PROF] submits from an iterable of text lines."""
    raw_sub = []
    cur_hdr = None
    cur_lines = []
    for line in lines:
        m = NM_PROF_HDR_RE.search(line)
        if m:
            if cur_hdr is not None:
                raw_sub.append((cur_hdr, cur_lines))
            cur_hdr = {
                "sub": int(m.group(1)),
                "total": float(m.group(2)),
                "gmem": float(m.group(3)),
                "sys": float(m.group(4)),
                "cs": float(m.group(5)),
                "other": float(m.group(6)),
            }
            cur_lines = []
        elif cur_hdr is not None:
            pm = NM_PROF_PASS_RE.match(line)
            if pm:
                cur_lines.append(
                    (pm.group(1), pm.group(2).strip(), float(pm.group(3)) / 1000.0)
                )
    if cur_hdr is not None:
        raw_sub.append((cur_hdr, cur_lines))

    if not raw_sub:
        return None

    tail = raw_sub[-last_n:] if len(raw_sub) > last_n else raw_sub
    big_subs = [i for i, (h, _) in enumerate(tail) if h["total"] >= 25.0]
    if len(big_subs) >= 3:
        tail = tail[big_subs[0] : big_subs[-1]]
        nframes = len(big_subs) - 1
    else:
        nframes = max(1, len(tail) // 8)

    tot = sum(h["total"] for h, _ in tail)
    gmem = sum(h["gmem"] for h, _ in tail)
    sysm = sum(h["sys"] for h, _ in tail)
    cs = sum(h["cs"] for h, _ in tail)
    oth = sum(h["other"] for h, _ in tail)

    ms_per_frame = tot / nframes if nframes > 0 else 0.0
    fps = (1000.0 * nframes / tot) if tot > 0 else 0.0

    agg = defaultdict(lambda: [0.0, 0])
    spill_pass_instances = 0
    spill_unique_shaders = set()
    max_full_regs = 0
    max_ilen = 0

    for _, items in tail:
        for kind, desc, ms in items:
            norm = re.sub(r"draws=\d+", "draws=*", desc)
            norm = re.sub(r"bar=\d+", "bar=*", norm)
            norm = re.sub(r"\s+", " ", norm).strip()
            key = f"{kind} {norm}"
            agg[key][0] += ms
            agg[key][1] += 1
            fm = NM_PROF_FS_RE.search(key)
            if fm:
                fs = decode_fs(fm.group(1))
                if fs["full"] > max_full_regs:
                    max_full_regs = fs["full"]
                if fs["ilen"] > max_ilen:
                    max_ilen = fs["ilen"]
                if fs["spill"]:
                    spill_pass_instances += 1
                    spill_unique_shaders.add(fm.group(1).lower())

    top_raw = sorted(agg.items(), key=lambda kv: -kv[1][0])[:12]
    top_passes = []
    for key, (ms_sum, cnt) in top_raw:
        entry = {
            "key": key,
            "ms_per_frame": round(ms_sum / nframes, 4),
            "pct_total": round((ms_sum * 100.0 / tot) if tot > 0 else 0.0, 2),
            "count": cnt,
        }
        fm = NM_PROF_FS_RE.search(key)
        if fm:
            entry["fs"] = decode_fs(fm.group(1))
        top_passes.append(entry)

    def _pct(part):
        return round((part * 100.0 / tot) if tot > 0 else 0.0, 2)

    return {
        "submits_total": len(raw_sub),
        "steady_submits": len(tail),
        "est_frames": nframes,
        "ms_per_frame": round(ms_per_frame, 4),
        "fps": round(fps, 3),
        "sys_ms": round(sysm / nframes, 4),
        "sys_pct": _pct(sysm),
        "cs_ms": round(cs / nframes, 4),
        "cs_pct": _pct(cs),
        "gmem_ms": round(gmem / nframes, 4),
        "gmem_pct": _pct(gmem),
        "other_ms": round(oth / nframes, 4),
        "other_pct": _pct(oth),
        "spill_pass_instances": spill_pass_instances,
        "spill_unique_shaders": len(spill_unique_shaders),
        "max_full_regs": max_full_regs,
        "max_ilen": max_ilen,
        "top_passes": top_passes,
    }


def parse_video_stats_string(raw):
    """Parse Sm8750Video baldur-video-stats string into typed ints."""
    out = {}
    m = re.search(r"\bdec=(\d+)/(\d+)\b", raw)
    if m:
        out["video_dec_ok"] = int(m.group(1))
        out["video_dec_err"] = int(m.group(2))
    m = re.search(r"\bframes=(\d+)\b", raw)
    if m:
        out["video_frames"] = int(m.group(1))
    m = re.search(r"\benc=(\d+)/(\d+)\b", raw)
    if m:
        out["video_enc_ok"] = int(m.group(1))
        out["video_enc_err"] = int(m.group(2))
    m = re.search(r"\benc-frames=(\d+)\b", raw)
    if m:
        out["video_enc_frames"] = int(m.group(1))
    m = re.search(r"\bzc-hits=(\d+)\b", raw)
    if m:
        out["video_zc_hits"] = int(m.group(1))
    return out


def _unquote_ioreg_value(raw):
    val = raw.strip()
    if len(val) >= 2 and val[0] == '"' and val[-1] == '"':
        return val[1:-1]
    return val


def _parse_int(val):
    s = str(val).strip()
    if re.fullmatch(r"-?\d+", s):
        return int(s)
    return None


def _parse_bool(val):
    s = str(val).strip().lower()
    if s in ("yes", "true", "1"):
        return True
    if s in ("no", "false", "0"):
        return False
    return None


def parse_ioreg_text(lines):
    """Parse `ioreg -lw0` / `ioreg -r` text output into node-scoped telemetry."""
    nodes = []
    cur_class = None
    cur_name = None
    cur_props = {}

    def flush():
        nonlocal cur_class, cur_name, cur_props
        if cur_class is not None or cur_props:
            nodes.append((cur_name or "", cur_class or "", cur_props))
        cur_class = None
        cur_name = None
        cur_props = {}

    for line in lines:
        nm = IOREG_NODE_RE.search(line)
        if nm:
            flush()
            cur_name = nm.group(1).strip()
            cur_class = nm.group(2).strip()
            continue
        km = IOREG_KV_RE.match(line)
        if km:
            cur_props[km.group(1)] = _unquote_ioreg_value(km.group(2))
    flush()

    tel = {}
    gop_candidates = []
    battery_seen = False

    for name, cls, props in nodes:
        if cls == "AGXAccelerator" or "BaldurGpuStalls" in props or "BaldurGpuSmmuFaults" in props:
            for src_k, dst_k in (
                ("BaldurGpuStalls", "gpu_stalls"),
                ("BaldurGpuSmmuFaults", "gpu_smmu_faults"),
                ("BaldurGpuRecoveries", "gpu_recoveries"),
                ("BaldurGpuUp", "gpu_up"),
                ("BaldurGpuIfpcPct", "gpu_ifpc_pct"),
            ):
                if src_k in props:
                    iv = _parse_int(props[src_k])
                    if iv is not None:
                        tel[dst_k] = iv

        if cls == "Sm8750Thermal" or "cpu0-level-changes" in props or "junction-limited-ms" in props:
            for src_k, dst_k in (
                ("cpu0-level-changes", "thermal_cpu0_level_changes"),
                ("cpu1-level-changes", "thermal_cpu1_level_changes"),
                ("junction-limited-ms", "thermal_junction_limited_ms"),
                ("skin-limited-ms", "thermal_skin_limited_ms"),
                ("hottest-soc-deci-c", "thermal_hottest_soc_deci_c"),
                ("cpu1-peak-temp-deci-c", "thermal_cpu1_peak_temp_deci_c"),
            ):
                if src_k in props:
                    iv = _parse_int(props[src_k])
                    if iv is not None:
                        tel[dst_k] = iv

        if cls == "NativeGopDisplay" or "frames-copied" in props or "frames-flipped" in props:
            is_ext = (
                props.get("NativeGopDisplayRole") == "external-dp"
                or _parse_bool(props.get("external", "")) is True
            )
            if "frames-copied" in props or "frames-flipped" in props:
                gop_candidates.append((is_ext, props))

        if cls == "Sm8750Video" or "baldur-video-stats" in props:
            raw_vs = props.get("baldur-video-stats")
            if raw_vs:
                tel.update(parse_video_stats_string(raw_vs))

        if cls == "AppleSmartBattery" or name == "AppleSmartBattery":
            battery_seen = True
            if "NotChargingReason" in props:
                iv = _parse_int(props["NotChargingReason"])
                tel["apple_not_charging_reason"] = iv if iv is not None else props["NotChargingReason"]
            elif "apple_not_charging_reason" not in tel:
                tel["apple_not_charging_reason"] = "missing"

        if cls == "BaldurPanel" or "BaldurPanelWatchHook" in props:
            if "BaldurPanelWatchHook" in props:
                tel["panel_watch_hook"] = props["BaldurPanelWatchHook"]
            if "BaldurPanelWatchEnabled" in props:
                bv = _parse_bool(props["BaldurPanelWatchEnabled"])
                if bv is not None:
                    tel["panel_watch_enabled"] = 1 if bv else 0
            if "BaldurPanelSleeps" in props:
                iv = _parse_int(props["BaldurPanelSleeps"])
                if iv is not None:
                    tel["panel_sleeps"] = iv

        if cls == "Sm8750AirLinkController" or "Sm8750AirLinkState" in props:
            if "Sm8750AirLinkState" in props:
                tel["airlink_state"] = props["Sm8750AirLinkState"]
            if "IOSelectedMedium" in props:
                tel["airlink_medium"] = props["IOSelectedMedium"] or "empty"
            if "Sm8750AirLinkAwFix" in props:
                bv = _parse_bool(props["Sm8750AirLinkAwFix"])
                if bv is not None:
                    tel["airlink_aw_fix"] = 1 if bv else 0

        if cls == "Sm8750AirLinkInterface" or "Sm8750AirLinkAwHealth" in props:
            if "Sm8750AirLinkAwHealth" in props:
                tel["airlink_aw_health"] = props["Sm8750AirLinkAwHealth"]

    if gop_candidates:
        # Prefer internal panel node (not external-dp).
        chosen = None
        for is_ext, props in gop_candidates:
            if not is_ext:
                chosen = props
                break
        if chosen is None:
            chosen = gop_candidates[0][1]
        for src_k, dst_k in (
            ("frames-flipped", "display_frames_flipped"),
            ("frames-copied", "display_frames_copied"),
        ):
            if src_k in chosen:
                iv = _parse_int(chosen[src_k])
                if iv is not None:
                    tel[dst_k] = iv

    if battery_seen and "apple_not_charging_reason" not in tel:
        tel["apple_not_charging_reason"] = "missing"

    return tel


def parse_sysctl_text(lines):
    """Extract safe, non-PII numeric/kernel sysctl signals."""
    tel = {}
    safe_int_keys = {
        "hw.ncpu": "sysctl_hw_ncpu",
        "hw.activecpu": "sysctl_hw_activecpu",
        "hw.memsize": "sysctl_hw_memsize",
        "machdep.xcpm.cpu_thermal_level": "sysctl_cpu_thermal_level",
        "machdep.xcpm.gpu_thermal_level": "sysctl_gpu_thermal_level",
        "machdep.xcpm.io_thermal_level": "sysctl_io_thermal_level",
    }
    for line in lines:
        m = SYSCTL_KV_RE.match(line.strip())
        if not m:
            continue
        k, v = m.group(1), m.group(2)
        if k in safe_int_keys:
            iv = _parse_int(v)
            if iv is not None:
                tel[safe_int_keys[k]] = iv
        elif k == "kern.osrelease":
            if re.fullmatch(r"[0-9.]+", v):
                tel["sysctl_osrelease"] = v
    return tel


def parse_doctor_report_lines(lines):
    """Parse baldur-doctor key=value report lines into canonical telemetry."""
    kv = {}
    for line in lines:
        s = line.strip()
        m = DOCTOR_KV_RE.match(s)
        if m:
            kv[m.group(1)] = m.group(2)
    return _map_doctor_kv_to_telemetry(kv)


def _map_doctor_kv_to_telemetry(kv):
    tel = {}
    int_map = {
        "gpu.stalls": "gpu_stalls",
        "gpu.smmu_faults": "gpu_smmu_faults",
        "gpu.recoveries": "gpu_recoveries",
        "gpu.ifpc_pct": "gpu_ifpc_pct",
        "thermal.cpu0_level_changes": "thermal_cpu0_level_changes",
        "thermal.cpu1_level_changes": "thermal_cpu1_level_changes",
        "thermal.junction_limited_ms": "thermal_junction_limited_ms",
        "thermal.skin_limited_ms": "thermal_skin_limited_ms",
        "thermal.hottest_soc_deci_c": "thermal_hottest_soc_deci_c",
        "thermal.cpu1_peak_temp_deci_c": "thermal_cpu1_peak_temp_deci_c",
        "display.frames_flipped": "display_frames_flipped",
        "display.frames_copied": "display_frames_copied",
        "video.dec_ok": "video_dec_ok",
        "video.dec_err": "video_dec_err",
        "video.frames": "video_frames",
        "video.enc_ok": "video_enc_ok",
        "video.enc_err": "video_enc_err",
        "video.enc_frames": "video_enc_frames",
        "video.zc_hits": "video_zc_hits",
        "airlink.cc_aw_missing_dumps": "doctor_awdl_aw_missing",
        "bt.vsc_0xfce9_errors": "bt_vsc_0xfce9_errors",
        "diag.shutdown_stalls": "doctor_shutdown_stalls",
        "diag.mtl_asset_upgrader_crashes": "doctor_mtl_asset_upgrader_crashes",
        "diag.mobileactivationd_crashes": "doctor_mobileactivationd_crashes",
        "diag.nmv2_air_cache_dir0": "diag_nmv2_air_cache_dir0",
    }
    bool_map = {
        "panel.watch_enabled": "panel_watch_enabled",
        "airlink.aw_fix": "airlink_aw_fix",
    }
    str_map = {
        "panel.watch_hook": "panel_watch_hook",
        "airlink.state": "airlink_state",
        "airlink.medium": "airlink_medium",
        "airlink.aw_phase": "airlink_aw_phase",
        "thermal.throttle": "thermal_throttle",
        "diag.pen_bridge_tcc": "diag_pen_bridge_tcc",
    }
    for src, dst in int_map.items():
        if src in kv and kv[src] != "unknown":
            iv = _parse_int(kv[src])
            if iv is not None:
                tel[dst] = iv
    for src, dst in bool_map.items():
        if src in kv and kv[src] != "unknown":
            bv = _parse_bool(kv[src])
            if bv is not None:
                tel[dst] = 1 if bv else 0
    for src, dst in str_map.items():
        if src in kv and kv[src] != "unknown":
            tel[dst] = str(kv[src])
    if "apple.not_charging_reason" in kv and kv["apple.not_charging_reason"] != "unknown":
        raw = str(kv["apple.not_charging_reason"])
        iv = _parse_int(raw)
        tel["apple_not_charging_reason"] = iv if iv is not None else raw
    return tel


def identify_sibling_bench(path, data):
    """Identify whether a JSON payload belongs to Track B/E/G sibling tools."""
    if not isinstance(data, dict):
        return None
    if data.get("schema") == "baldur-doctor/v2" or (
        data.get("mode") in ("basic", "extended") and isinstance(data.get("fields"), dict)
    ):
        return "baldur-doctor"
    candidates = [
        path.name.lower(),
        str(data.get("tool", "")).lower(),
        str(data.get("benchmark", "")).lower(),
        str(data.get("name", "")).lower(),
        str(data.get("suite", "")).lower(),
        str(data.get("schema", "")).lower(),
    ]
    joined = " ".join(candidates)
    for canonical, needles in SIBLING_BENCH_KINDS:
        for needle in needles:
            if needle in joined:
                return canonical
    return None


def _flatten_numeric_metrics(obj, prefix=""):
    """Extract scalar numeric metrics from a benchmark JSON dictionary."""
    out = {}
    skip_keys = {"schema", "version", "timestamp", "pid", "seed", "iterations", "samples", "runs"}
    if not isinstance(obj, dict):
        return out
    for k, v in obj.items():
        kl = str(k).lower()
        if kl in skip_keys:
            continue
        full_key = f"{prefix}.{k}" if prefix else str(k)
        if isinstance(v, bool):
            continue
        if isinstance(v, (int, float)):
            out[full_key] = float(v)
        elif isinstance(v, dict):
            # Recurse into metrics/summary/results sub-objects (max depth 2).
            if prefix.count(".") < 2:
                out.update(_flatten_numeric_metrics(v, full_key))
    return out


def metric_higher_is_better(metric_name):
    """Return True if higher is better, False if lower is better, None if neutral."""
    kl = metric_name.lower()
    tokens = [t for t in re.split(r"[^a-z0-9]+", kl) if t]
    for tok in LOWER_IS_BETTER_TOKENS:
        if tok in tokens or kl.endswith(f"_{tok}") or kl.endswith(f".{tok}"):
            return False
    for tok in HIGHER_IS_BETTER_TOKENS:
        if tok in tokens or kl.endswith(f"_{tok}") or kl.endswith(f".{tok}"):
            return True
    return None


def parse_sibling_bench_json(data):
    """Extract pass status and numeric metrics from a sibling track JSON."""
    passed = None
    for k in ("pass", "passed", "ok", "success"):
        if isinstance(data.get(k), bool):
            passed = data[k]
            break
    if passed is None and isinstance(data.get("status"), str):
        st = data["status"].strip().lower()
        if st in ("pass", "passed", "ok"):
            passed = True
        elif st in ("fail", "failed", "error"):
            passed = False
    metrics = _flatten_numeric_metrics(data)
    return {
        "passed": passed,
        "metrics": metrics,
    }


def classify_crash_entry(name, is_dir):
    """Classify a DiagnosticReports file or CoreCapture WiFi dir entry."""
    lower = name.lower()
    if "awdl aw start events missing" in lower:
        return "awdl_aw_missing"
    if is_dir:
        return None
    if lower.endswith(".shutdownstall") or lower.startswith("shutdown_stall"):
        return "shutdown_stall"
    if lower.startswith("mtlassetupgraderd"):
        return "MTLAssetUpgraderD"
    if lower.startswith("mobileactivationd"):
        return "mobileactivationd"
    if lower.startswith("client-mac-shipping"):
        return "Client-Mac-Shipping"
    if lower.startswith("baldur-osk"):
        return "baldur-osk"
    if lower.endswith(".panic") or lower.startswith("panic-"):
        return "panic"
    if lower.endswith(".ips") or lower.endswith(".crash"):
        return "other_crashes"
    return None


def _iter_capture_files(root_path):
    """Yield (path, is_dir) safely without following symlinks outside root."""
    if root_path.is_file():
        yield root_path, False
        return
    for dirpath, dirnames, filenames in os.walk(root_path, followlinks=False):
        dp = Path(dirpath)
        keep_dirs = []
        for dname in sorted(dirnames):
            yield dp / dname, True
            if classify_crash_entry(dname, True) is None:
                keep_dirs.append(dname)
        dirnames[:] = keep_dirs
        for fname in sorted(filenames):
            yield dp / fname, False


def _looks_like_text_file(path):
    ext = path.suffix.lower()
    if ext in TEXT_EXTENSIONS or path.name in ("ioreg", "sysctl", "report"):
        return True
    return False


def ingest_capture(target, last_n=400):
    """Ingest a capture file or directory into a structured A/B snapshot."""
    root = Path(target)
    if not root.exists():
        raise FileNotFoundError(f"Capture path does not exist: {target}")

    nm_prof_files = []
    nm_all_lines = []
    telemetry = {}
    benchmarks = {}
    crashes = {k: 0 for k in CRASH_CATEGORIES}
    crash_sources_seen = False

    entries = list(_iter_capture_files(root))
    single_file = root.is_file()

    for path, is_dir in entries:
        cat = classify_crash_entry(path.name, is_dir)
        if cat is not None:
            crashes[cat] += 1
            crash_sources_seen = True
            continue
        if is_dir:
            low_d = path.name.lower()
            if low_d in ("diagnosticreports", "corecapture"):
                crash_sources_seen = True
            continue

        try:
            st = path.stat()
        except OSError:
            continue
        if st.st_size > MAX_TEXT_SCAN_BYTES:
            continue

        # JSON files: sibling benchmarks or baldur-doctor JSON.
        if path.suffix.lower() == ".json":
            try:
                raw_json = json.loads(path.read_text(encoding="utf-8", errors="replace"))
            except (OSError, json.JSONDecodeError):
                continue
            kind = identify_sibling_bench(path, raw_json)
            if kind == "baldur-doctor" and isinstance(raw_json.get("fields"), dict):
                telemetry.update(_map_doctor_kv_to_telemetry(raw_json["fields"]))
            elif kind is not None:
                benchmarks[kind] = parse_sibling_bench_json(raw_json)
            continue

        if not (single_file or _looks_like_text_file(path)):
            continue

        # Skip huge DiagnosticReports .diag/.spin text files from telemetry scans.
        if path.suffix.lower() in (".diag", ".spin", ".ips", ".crash", ".shutdownstall"):
            continue

        try:
            with path.open("r", encoding="utf-8", errors="replace") as fh:
                head = [fh.readline() for _ in range(80)]
                head_text = "".join(head)
        except OSError:
            continue

        has_nm = "[NM-PROF pid=" in head_text
        has_ioreg = "+-o " in head_text or '"BaldurGpuStalls"' in head_text or '"frames-copied"' in head_text
        has_doctor = "doctor.schema=" in head_text
        has_sysctl = bool(
            re.search(r"^(?:kern|hw|user|machdep)\.[a-z0-9_.]+:", head_text, re.MULTILINE)
        )

        # For single files or .stderr files, check full file if [NM-PROF] appears after header noise.
        if not has_nm and (single_file or path.suffix.lower() == ".stderr"):
            try:
                with path.open("r", encoding="utf-8", errors="replace") as fh:
                    for line in fh:
                        if "[NM-PROF pid=" in line:
                            has_nm = True
                            break
            except OSError:
                continue

        if has_nm:
            nm_prof_files.append(path.name)
            try:
                with path.open("r", encoding="utf-8", errors="replace") as fh:
                    for line in fh:
                        if "[NM-PROF pid=" in line or NM_PROF_PASS_RE.match(line):
                            nm_all_lines.append(line)
            except OSError:
                pass

        if has_ioreg:
            try:
                with path.open("r", encoding="utf-8", errors="replace") as fh:
                    telemetry.update(parse_ioreg_text(fh))
            except OSError:
                pass
        elif has_doctor:
            try:
                with path.open("r", encoding="utf-8", errors="replace") as fh:
                    telemetry.update(parse_doctor_report_lines(fh))
            except OSError:
                pass
        elif has_sysctl:
            try:
                with path.open("r", encoding="utf-8", errors="replace") as fh:
                    telemetry.update(parse_sysctl_text(fh))
            except OSError:
                pass

    # Merge doctor-reported crash counts if no raw DiagnosticReports/CoreCapture dir was scanned.
    if not crash_sources_seen:
        doc_map = (
            ("doctor_shutdown_stalls", "shutdown_stall"),
            ("doctor_mtl_asset_upgrader_crashes", "MTLAssetUpgraderD"),
            ("doctor_mobileactivationd_crashes", "mobileactivationd"),
            ("doctor_awdl_aw_missing", "awdl_aw_missing"),
        )
        for src, dst in doc_map:
            if src in telemetry:
                crashes[dst] = max(crashes[dst], int(telemetry[src]))
                crash_sources_seen = True

    nm_summary = parse_nm_prof_stream(nm_all_lines, last_n=last_n) if nm_all_lines else None

    return {
        "source_name": root.name,
        "nm_prof": nm_summary,
        "nm_prof_files": sorted(nm_prof_files),
        "telemetry": telemetry,
        "benchmarks": benchmarks,
        "crashes": crashes,
        "crash_sources_seen": crash_sources_seen,
    }


def evaluate_ab(
    base,
    cand,
    *,
    strict=False,
    max_ms_regress_pct=None,
    max_bench_regress_pct=None,
):
    """Compare baseline vs candidate snapshots and compute PASS/FAIL gate."""
    ms_thresh = (
        max_ms_regress_pct
        if max_ms_regress_pct is not None
        else (1.5 if strict else 3.0)
    )
    bench_thresh = (
        max_bench_regress_pct
        if max_bench_regress_pct is not None
        else (2.0 if strict else 5.0)
    )

    failures = []
    warnings = []

    bt = base["telemetry"]
    ct = cand["telemetry"]

    # 1. Hard GPU safety checks.
    gpu_stalls = ct.get("gpu_stalls")
    if isinstance(gpu_stalls, int) and gpu_stalls > 0:
        failures.append(f"Candidate BaldurGpuStalls={gpu_stalls} (> 0)")

    gpu_smmu = ct.get("gpu_smmu_faults")
    if isinstance(gpu_smmu, int) and gpu_smmu > 0:
        failures.append(f"Candidate BaldurGpuSmmuFaults={gpu_smmu} (> 0)")

    gpu_rec = ct.get("gpu_recoveries")
    if strict and isinstance(gpu_rec, int) and gpu_rec > 0:
        failures.append(f"Strict mode: Candidate BaldurGpuRecoveries={gpu_rec} (> 0)")

    # 2. Telemetry health regressions.
    base_ncr = bt.get("apple_not_charging_reason")
    cand_ncr = ct.get("apple_not_charging_reason")
    if base_ncr not in (None, "missing") and cand_ncr == "missing":
        msg = "AppleSmartBattery NotChargingReason regressed to missing"
        if strict:
            failures.append(f"Strict mode: {msg}")
        else:
            warnings.append(msg)
    elif cand_ncr == "missing":
        warnings.append("Candidate AppleSmartBattery NotChargingReason is missing")

    base_hook = bt.get("panel_watch_hook")
    cand_hook = ct.get("panel_watch_hook")
    if base_hook and "verified" in str(base_hook) and "unverified" not in str(base_hook):
        if cand_hook and "unverified" in str(cand_hook):
            msg = f"BaldurPanelWatchHook regressed ({base_hook} -> {cand_hook})"
            if strict:
                failures.append(f"Strict mode: {msg}")
            else:
                warnings.append(msg)

    if ct.get("airlink_medium") == "empty":
        warnings.append("Candidate Sm8750AirLinkController IOSelectedMedium is empty")

    # 3. Crash / spin / stall regressions.
    bc = base["crashes"]
    cc = cand["crashes"]
    crash_deltas = {}
    for cat in CRASH_CATEGORIES:
        bval = bc.get(cat, 0)
        cval = cc.get(cat, 0)
        delta = cval - bval
        crash_deltas[cat] = {"baseline": bval, "candidate": cval, "delta": delta}
        if delta > 0:
            failures.append(f"New {cat} crashes/stalls appeared ({bval} -> {cval}, +{delta})")
        elif strict and cat in STRICT_CRITICAL_CRASHES and cval > 0:
            failures.append(f"Strict mode: Candidate still has {cat}={cval} (> 0)")

    # 4. [NM-PROF] comparison.
    nm_diff = None
    bnm = base["nm_prof"]
    cnm = cand["nm_prof"]
    if bnm and cnm:
        ms_delta_pct = pct_delta(bnm["ms_per_frame"], cnm["ms_per_frame"])
        fps_delta_pct = pct_delta(bnm["fps"], cnm["fps"])
        sys_delta_pct = pct_delta(bnm["sys_ms"], cnm["sys_ms"])
        cs_delta_pct = pct_delta(bnm["cs_ms"], cnm["cs_ms"])
        gmem_delta_pct = pct_delta(bnm["gmem_ms"], cnm["gmem_ms"])
        other_delta_pct = pct_delta(bnm["other_ms"], cnm["other_ms"])
        nm_diff = {
            "ms_per_frame_delta_pct": round(ms_delta_pct, 3) if ms_delta_pct is not None else None,
            "fps_delta_pct": round(fps_delta_pct, 3) if fps_delta_pct is not None else None,
            "sys_ms_delta_pct": round(sys_delta_pct, 3) if sys_delta_pct is not None else None,
            "cs_ms_delta_pct": round(cs_delta_pct, 3) if cs_delta_pct is not None else None,
            "gmem_ms_delta_pct": round(gmem_delta_pct, 3) if gmem_delta_pct is not None else None,
            "other_ms_delta_pct": round(other_delta_pct, 3) if other_delta_pct is not None else None,
            "spill_unique_delta": cnm["spill_unique_shaders"] - bnm["spill_unique_shaders"],
            "max_full_regs_delta": cnm["max_full_regs"] - bnm["max_full_regs"],
        }
        if ms_delta_pct is not None and ms_delta_pct > ms_thresh:
            failures.append(
                f"[NM-PROF] ms/frame regressed {ms_delta_pct:+.2f}% "
                f"({bnm['ms_per_frame']:.2f} -> {cnm['ms_per_frame']:.2f} ms, "
                f"limit +{ms_thresh:.2f}%)"
            )
        if cnm["spill_unique_shaders"] > bnm["spill_unique_shaders"]:
            warnings.append(
                f"[NM-PROF] Unique spilling shaders increased "
                f"({bnm['spill_unique_shaders']} -> {cnm['spill_unique_shaders']})"
            )

    # 5. Sibling benchmark JSON comparison (Track B / E / G).
    bench_comparisons = {}
    all_bench_names = sorted(set(base["benchmarks"].keys()) | set(cand["benchmarks"].keys()))
    for bname in all_bench_names:
        bb = base["benchmarks"].get(bname)
        cb = cand["benchmarks"].get(bname)
        if cb and cb.get("passed") is False:
            failures.append(f"Sibling benchmark {bname} reported pass=false")
        comp_metrics = {}
        if bb and cb:
            shared_keys = sorted(set(bb["metrics"].keys()) & set(cb["metrics"].keys()))
            for mk in shared_keys:
                bv = bb["metrics"][mk]
                cv = cb["metrics"][mk]
                dp = pct_delta(bv, cv)
                hib = metric_higher_is_better(mk)
                regressed = False
                if dp is not None and hib is not None:
                    # Positive regression magnitude means worse performance.
                    reg_pct = -dp if hib else dp
                    if reg_pct > bench_thresh:
                        regressed = True
                        failures.append(
                            f"Benchmark {bname}.{mk} regressed {reg_pct:+.2f}% "
                            f"({bv:.3f} -> {cv:.3f}, limit +{bench_thresh:.2f}%)"
                        )
                comp_metrics[mk] = {
                    "baseline": bv,
                    "candidate": cv,
                    "delta_pct": round(dp, 3) if dp is not None else None,
                    "higher_is_better": hib,
                    "regressed": regressed,
                }
        bench_comparisons[bname] = {
            "baseline_passed": bb["passed"] if bb else None,
            "candidate_passed": cb["passed"] if cb else None,
            "metrics": comp_metrics,
        }

    # 6. Telemetry deltas for reporting.
    tel_keys = sorted(set(bt.keys()) | set(ct.keys()))
    telemetry_comparisons = {}
    for k in tel_keys:
        bv = bt.get(k)
        cv = ct.get(k)
        dp = None
        if isinstance(bv, (int, float)) and isinstance(cv, (int, float)):
            if not isinstance(bv, bool) and not isinstance(cv, bool):
                dp = pct_delta(bv, cv)
        telemetry_comparisons[k] = {
            "baseline": bv,
            "candidate": cv,
            "delta_pct": round(dp, 3) if dp is not None else None,
        }

    return {
        "schema": SCHEMA_VERSION,
        "passed": len(failures) == 0,
        "strict": strict,
        "thresholds": {
            "max_ms_regress_pct": ms_thresh,
            "max_bench_regress_pct": bench_thresh,
        },
        "failures": failures,
        "warnings": warnings,
        "baseline": base,
        "candidate": cand,
        "nm_prof_diff": nm_diff,
        "telemetry_diff": telemetry_comparisons,
        "benchmark_diff": bench_comparisons,
        "crash_diff": crash_deltas,
    }


def render_markdown(result, label_a="Baseline (A)", label_b="Candidate (B)"):
    """Render a crisp Markdown A/B verification report."""
    verdict = "PASS" if result["passed"] else "FAIL"
    lines = [
        f"# Baldur Silicon A/B Perf & Health Gate — {verdict}",
        "",
        f"- **Baseline**: `{label_a}` (`{result['baseline']['source_name']}`)",
        f"- **Candidate**: `{label_b}` (`{result['candidate']['source_name']}`)",
        f"- **Mode**: `{'strict' if result['strict'] else 'standard'}` "
        f"(ms/f limit `+{result['thresholds']['max_ms_regress_pct']:.2f}%`, "
        f"bench limit `+{result['thresholds']['max_bench_regress_pct']:.2f}%`)",
        f"- **Verdict**: **{verdict}**",
        "",
    ]

    if result["failures"]:
        lines.append("## Gate Failures")
        for f in result["failures"]:
            lines.append(f"- FAIL: {f}")
        lines.append("")

    if result["warnings"]:
        lines.append("## Warnings")
        for w in result["warnings"]:
            lines.append(f"- WARN: {w}")
        lines.append("")

    bnm = result["baseline"]["nm_prof"]
    cnm = result["candidate"]["nm_prof"]
    if bnm or cnm:
        lines.append("## `[NM-PROF]` Frame & Pass Breakdown")
        lines.append("")
        lines.append(f"| Metric | {label_a} | {label_b} | Delta |")
        lines.append("|---|---:|---:|---:|")
        nm_rows = (
            ("Steady submits", "steady_submits", 0),
            ("Estimated frames", "est_frames", 0),
            ("ms / frame", "ms_per_frame", 2),
            ("FPS", "fps", 2),
            ("sys (ms/f)", "sys_ms", 2),
            ("cs (ms/f)", "cs_ms", 2),
            ("gmem (ms/f)", "gmem_ms", 2),
            ("other (ms/f)", "other_ms", 2),
            ("Spill unique shaders", "spill_unique_shaders", 0),
            ("Spill pass instances", "spill_pass_instances", 0),
            ("Max FS full regs", "max_full_regs", 0),
            ("Max FS ilen", "max_ilen", 0),
        )
        for title, key, digits in nm_rows:
            bv = bnm[key] if bnm else None
            cv = cnm[key] if cnm else None
            dp = pct_delta(bv, cv) if (bv is not None and cv is not None) else None
            lines.append(
                f"| {title} | {fmt_num(bv, digits)} | {fmt_num(cv, digits)} | {fmt_pct(dp)} |"
            )
        lines.append("")

        for lbl, nm in ((label_a, bnm), (label_b, cnm)):
            if not nm or not nm["top_passes"]:
                continue
            lines.append(f"### Top 12 Passes — {lbl}")
            lines.append("")
            lines.append("| ms/f | % | n | Pass | FS Decode |")
            lines.append("|---:|---:|---:|---|---|")
            for p in nm["top_passes"]:
                fs_str = format_fs(p["fs"]) if "fs" in p else "-"
                lines.append(
                    f"| {p['ms_per_frame']:.2f} | {p['pct_total']:.1f}% | "
                    f"{p['count']} | `{p['key']}` | `{fs_str}` |"
                )
            lines.append("")

    if result["telemetry_diff"]:
        lines.append("## Telemetry (`ioreg` / `sysctl` / `baldur-doctor`)")
        lines.append("")
        lines.append(f"| Signal | {label_a} | {label_b} | Delta |")
        lines.append("|---|---:|---:|---:|")
        for k, row in result["telemetry_diff"].items():
            lines.append(
                f"| `{k}` | `{fmt_num(row['baseline'])}` | "
                f"`{fmt_num(row['candidate'])}` | {fmt_pct(row['delta_pct'])} |"
            )
        lines.append("")

    if result["benchmark_diff"]:
        lines.append("## Sibling Track Benchmarks (Track B / E / G)")
        lines.append("")
        lines.append(f"| Benchmark | Metric | {label_a} | {label_b} | Delta | Status |")
        lines.append("|---|---|---:|---:|---:|---|")
        for bname, brow in result["benchmark_diff"].items():
            bpass = brow["baseline_passed"]
            cpass = brow["candidate_passed"]
            if bpass is not None or cpass is not None:
                st = "FAIL" if cpass is False else "OK"
                lines.append(
                    f"| `{bname}` | `passed` | `{fmt_num(bpass)}` | `{fmt_num(cpass)}` | n/a | {st} |"
                )
            for mk, mrow in brow["metrics"].items():
                st = "REGRESS" if mrow["regressed"] else "OK"
                lines.append(
                    f"| `{bname}` | `{mk}` | {fmt_num(mrow['baseline'], 3)} | "
                    f"{fmt_num(mrow['candidate'], 3)} | {fmt_pct(mrow['delta_pct'])} | {st} |"
                )
        lines.append("")

    has_crashes = (
        result["baseline"]["crash_sources_seen"]
        or result["candidate"]["crash_sources_seen"]
        or any(
            row["baseline"] > 0 or row["candidate"] > 0
            for row in result["crash_diff"].values()
        )
    )
    if has_crashes:
        lines.append("## DiagnosticReports & CoreCapture Crashes / Stalls")
        lines.append("")
        lines.append(f"| Category | {label_a} | {label_b} | Delta |")
        lines.append("|---|---:|---:|---:|")
        for cat in CRASH_CATEGORIES:
            row = result["crash_diff"][cat]
            sign = "+" if row["delta"] > 0 else ""
            lines.append(
                f"| `{cat}` | {row['baseline']} | {row['candidate']} | {sign}{row['delta']} |"
            )
        lines.append("")

    return "\n".join(lines)


def build_arg_parser():
    p = argparse.ArgumentParser(
        prog="baldur_perf_ab.py",
        description="Unified silicon A/B telemetry, crash & [NM-PROF] regression gate.",
    )
    p.add_argument("pos_baseline", nargs="?", help="Baseline (A) capture dir or file.")
    p.add_argument("pos_candidate", nargs="?", help="Candidate (B) capture dir or file.")
    p.add_argument("-a", "--baseline", dest="opt_baseline", help="Baseline (A) capture dir or file.")
    p.add_argument("-b", "--candidate", dest="opt_candidate", help="Candidate (B) capture dir or file.")
    p.add_argument("--label-a", default="Baseline (A)", help="Display label for baseline.")
    p.add_argument("--label-b", default="Candidate (B)", help="Display label for candidate.")
    p.add_argument("--last-n", type=int, default=400, help="Steady-state tail submits for [NM-PROF].")
    p.add_argument("--strict", action="store_true", help="Tighten perf thresholds and fail on critical crashes.")
    p.add_argument("--no-fail", action="store_true", help="Always exit 0 even when the gate fails.")
    p.add_argument(
        "--max-ms-regress-pct",
        type=float,
        default=None,
        help="Max allowed [NM-PROF] ms/frame regression %% (default 3.0, strict 1.5).",
    )
    p.add_argument(
        "--max-bench-regress-pct",
        type=float,
        default=None,
        help="Max allowed sibling benchmark regression %% (default 5.0, strict 2.0).",
    )
    p.add_argument(
        "--format",
        choices=("markdown", "json", "both"),
        default="markdown",
        help="Stdout output format (default: markdown).",
    )
    p.add_argument("--markdown-out", help="Write Markdown report to this path.")
    p.add_argument("--json-out", help="Write JSON report to this path.")
    return p


def main(argv=None):
    parser = build_arg_parser()
    args = parser.parse_args(argv)

    base_path = args.opt_baseline or args.pos_baseline
    cand_path = args.opt_candidate or args.pos_candidate
    if not base_path or not cand_path:
        parser.error("both baseline and candidate paths are required")
    if args.last_n <= 0:
        parser.error("--last-n must be positive")

    try:
        base = ingest_capture(base_path, last_n=args.last_n)
        cand = ingest_capture(cand_path, last_n=args.last_n)
    except FileNotFoundError as exc:
        sys.stderr.write(f"error: {exc}\n")
        return 2

    result = evaluate_ab(
        base,
        cand,
        strict=args.strict,
        max_ms_regress_pct=args.max_ms_regress_pct,
        max_bench_regress_pct=args.max_bench_regress_pct,
    )

    md_text = render_markdown(result, label_a=args.label_a, label_b=args.label_b)
    json_text = json.dumps(result, indent=2, sort_keys=True) + "\n"

    if args.markdown_out:
        Path(args.markdown_out).write_text(md_text, encoding="utf-8")
    if args.json_out:
        Path(args.json_out).write_text(json_text, encoding="utf-8")

    if args.format == "markdown":
        sys.stdout.write(md_text)
    elif args.format == "json":
        sys.stdout.write(json_text)
    else:
        sys.stdout.write(md_text)
        sys.stdout.write("\n```json\n")
        sys.stdout.write(json_text)
        sys.stdout.write("```\n")

    if not result["passed"] and not args.no_fail:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
