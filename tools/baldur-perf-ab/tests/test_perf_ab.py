#!/usr/bin/env python3
"""Unit and integration tests for baldur_perf_ab.py and baldur-doctor.sh extended health mode."""

import importlib.util
import json
import os
from pathlib import Path
import plistlib
import subprocess
import sys
import tempfile
import textwrap
import unittest


REPO_ROOT = Path(__file__).resolve().parents[3]
PERF_AB_PATH = REPO_ROOT / "tools" / "baldur-perf-ab" / "baldur_perf_ab.py"
DOCTOR_SH_PATH = REPO_ROOT / "tools" / "baldur-doctor" / "baldur-doctor.sh"

_SPEC = importlib.util.spec_from_file_location("baldur_perf_ab", PERF_AB_PATH)
assert _SPEC is not None and _SPEC.loader is not None
perf_ab = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(perf_ab)


def make_nm_prof_trace(frame_total_ms=30.0, nframes=5, spill=False):
    """Synthesize a deterministic [NM-PROF] stderr trace with realistic passes."""
    lines = []
    sub_id = 1
    fs_hex = "01fe3030" if spill else "01fe2030"
    for _ in range(nframes + 1):
        # Main heavy submit >= 25 ms marks a frame boundary.
        sys_ms = frame_total_ms * 0.55
        gmem_ms = frame_total_ms * 0.20
        cs_ms = frame_total_ms * 0.20
        other_ms = frame_total_ms * 0.05
        lines.append(
            f"[NM-PROF pid=1234 sub=#{sub_id} fence={sub_id}] "
            f"total={frame_total_ms:.2f}ms "
            f"(gmem={gmem_ms:.2f}ms sys={sys_ms:.2f}ms cs={cs_ms:.2f}ms other={other_ms:.2f}ms)"
        )
        lines.append(
            f"  #0 SYSMEM 3040x1844 mrt=1 tiles=0 draws={10 + sub_id} "
            f"c0=f92 ds=f260 bar=2 fs={fs_hex} -> {sys_ms * 1000.0:.1f} us"
        )
        lines.append(
            f"  #1 GMEM+VSC+LRZ 3040x1844 mrt=4 tiles=8 draws=42 "
            f"c0=f92 ds=f260 bar=1 fs=00802020 -> {gmem_ms * 1000.0:.1f} us"
        )
        lines.append(
            f"  #2 COMPUTE 380x231 mrt=0 tiles=0 draws=0 "
            f"c0=f0 ds=f0 bar=4 fs=00000000 -> {cs_ms * 1000.0:.1f} us"
        )
        sub_id += 1
        # Small intermediate submit.
        lines.append(
            f"[NM-PROF pid=1234 sub=#{sub_id} fence={sub_id}] "
            f"total=2.00ms (gmem=0.50ms sys=0.50ms cs=0.50ms other=0.50ms)"
        )
        lines.append(
            "  #0 COMPUTE 190x116 mrt=0 tiles=0 draws=0 c0=f0 ds=f0 bar=1 fs=00000000 -> 500.0 us"
        )
        sub_id += 1
    return "\n".join(lines) + "\n"


def make_ioreg_snapshot(
    *,
    gpu_stalls=0,
    gpu_smmu_faults=0,
    gpu_recoveries=0,
    frames_flipped=0,
    frames_copied=32471,
    zc_hits=0,
    not_charging_reason=None,
    watch_hook="dsi0-rdbk-unverified",
    airlink_medium="",
    cpu0_changes=315763,
    cpu1_changes=201826,
    junction_limited_ms=456385,
):
    ncr_line = (
        f'    | |   "NotChargingReason" = {not_charging_reason}\n'
        if not_charging_reason is not None
        else ""
    )
    return textwrap.dedent(
        f"""\
        +-o Root  <class IORegistryEntry, id 0x100000100>
          +-o NativeGopDisplay@ext  <class NativeGopDisplay, id 0x100000101>
          |   "NativeGopDisplayRole" = "external-dp"
          |   "external" = Yes
          |   "frames-flipped" = 99999
          |   "frames-copied" = 88888
          +-o NativeGopDisplay@panel  <class NativeGopDisplay, id 0x100000102>
          |   "frames-flipped" = {frames_flipped}
          |   "frames-copied" = {frames_copied}
          |   "NativeGopBeam" = "paced"
          +-o AGXAccelerator  <class AGXAccelerator, id 0x100000103>
          |   "BaldurGpuStalls" = {gpu_stalls}
          |   "BaldurGpuSmmuFaults" = {gpu_smmu_faults}
          |   "BaldurGpuRecoveries" = {gpu_recoveries}
          |   "BaldurGpuUp" = 1
          |   "BaldurGpuIfpcPct" = 100
          +-o Sm8750Thermal  <class Sm8750Thermal, id 0x100000104>
          |   "cpu0-level-changes" = {cpu0_changes}
          |   "cpu1-level-changes" = {cpu1_changes}
          |   "junction-limited-ms" = {junction_limited_ms}
          |   "skin-limited-ms" = 0
          |   "hottest-soc-deci-c" = 310
          |   "cpu1-peak-temp-deci-c" = 1058
          +-o Sm8750Video  <class Sm8750Video, id 0x100000105>
          |   "baldur-video-stats" = "dec=21/0 frames=6399 enc=4/0 enc-frames=1971 zc-hits={zc_hits}"
          +-o AppleSmartBattery  <class AppleSmartBattery, id 0x100000106>
        {ncr_line}  |   "CurrentCapacity" = 80
          +-o BaldurPanel  <class BaldurPanel, id 0x100000107>
          |   "BaldurPanelWatchHook" = "{watch_hook}"
          |   "BaldurPanelWatchEnabled" = No
          |   "BaldurPanelSleeps" = 2
          +-o Sm8750AirLinkController  <class Sm8750AirLinkController, id 0x100000108>
          |   "Sm8750AirLinkState" = "awdl0-active"
          |   "IOSelectedMedium" = "{airlink_medium}"
          |   "Sm8750AirLinkAwFix" = Yes
          +-o Sm8750AirLinkInterface  <class Sm8750AirLinkInterface, id 0x100000109>
              "Sm8750AirLinkAwHealth" = "en=1 phase=active ka=4 warn=0 stall=0 rec=0 qui=0"
        """
    )


class PerfAbTest(unittest.TestCase):
    def test_decode_fs_and_nm_prof_pass_improvement(self):
        fs = perf_ab.decode_fs("01fe3030")
        self.assertEqual(fs, {"full": 48, "spill": 1, "ilen": 510})
        fs_clean = perf_ab.decode_fs("01fe2030")
        self.assertEqual(fs_clean, {"full": 48, "spill": 0, "ilen": 510})

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            a_file = root / "base.stderr"
            b_file = root / "cand.stderr"
            a_file.write_text(make_nm_prof_trace(40.0, nframes=6, spill=True), encoding="utf-8")
            b_file.write_text(make_nm_prof_trace(30.0, nframes=6, spill=False), encoding="utf-8")

            base = perf_ab.ingest_capture(a_file)
            cand = perf_ab.ingest_capture(b_file)
            res = perf_ab.evaluate_ab(base, cand)

            self.assertTrue(res["passed"])
            self.assertEqual(base["nm_prof"]["spill_unique_shaders"], 1)
            self.assertEqual(cand["nm_prof"]["spill_unique_shaders"], 0)
            self.assertLess(res["nm_prof_diff"]["ms_per_frame_delta_pct"], -20.0)
            self.assertGreater(res["nm_prof_diff"]["fps_delta_pct"], 25.0)
            md = perf_ab.render_markdown(res)
            self.assertIn("PASS", md)
            self.assertIn("full=48 spill=1 ilen=510", md)

    def test_nm_prof_regression_fails_gate_and_respects_strict_and_no_fail(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            a_file = root / "a.stderr"
            b_file = root / "b.stderr"
            # +2.2% regression: passes standard (3.0%), fails strict (1.5%).
            a_file.write_text(make_nm_prof_trace(30.0, nframes=5), encoding="utf-8")
            b_file.write_text(make_nm_prof_trace(30.7, nframes=5), encoding="utf-8")

            rc_std = subprocess.run(
                [sys.executable, str(PERF_AB_PATH), str(a_file), str(b_file), "--format", "json"],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(rc_std.returncode, 0)
            data_std = json.loads(rc_std.stdout)
            self.assertTrue(data_std["passed"])

            rc_strict = subprocess.run(
                [
                    sys.executable,
                    str(PERF_AB_PATH),
                    str(a_file),
                    str(b_file),
                    "--strict",
                    "--format",
                    "json",
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(rc_strict.returncode, 1)
            data_strict = json.loads(rc_strict.stdout)
            self.assertFalse(data_strict["passed"])
            self.assertTrue(any("[NM-PROF]" in f for f in data_strict["failures"]))

            rc_nofail = subprocess.run(
                [
                    sys.executable,
                    str(PERF_AB_PATH),
                    str(a_file),
                    str(b_file),
                    "--strict",
                    "--no-fail",
                    "--format",
                    "json",
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(rc_nofail.returncode, 0)
            self.assertFalse(json.loads(rc_nofail.stdout)["passed"])

    def test_ioreg_disambiguates_internal_display_and_gates_gpu_faults(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            a_dir = root / "A"
            b_dir = root / "B"
            a_dir.mkdir()
            b_dir.mkdir()

            (a_dir / "ioreg.txt").write_text(
                make_ioreg_snapshot(
                    gpu_stalls=0,
                    gpu_smmu_faults=0,
                    frames_flipped=0,
                    frames_copied=32471,
                    zc_hits=0,
                    not_charging_reason=None,
                    watch_hook="dsi0-rdbk-unverified",
                    airlink_medium="",
                ),
                encoding="utf-8",
            )
            (b_dir / "ioreg.txt").write_text(
                make_ioreg_snapshot(
                    gpu_stalls=2,
                    gpu_smmu_faults=1,
                    frames_flipped=5000,
                    frames_copied=100,
                    zc_hits=42,
                    not_charging_reason=0,
                    watch_hook="dsi0-rdbk-verified",
                    airlink_medium="00000080",
                ),
                encoding="utf-8",
            )

            base = perf_ab.ingest_capture(a_dir)
            cand = perf_ab.ingest_capture(b_dir)

            # Internal panel node selected, NOT external-dp (99999/88888).
            self.assertEqual(base["telemetry"]["display_frames_flipped"], 0)
            self.assertEqual(base["telemetry"]["display_frames_copied"], 32471)
            self.assertEqual(base["telemetry"]["apple_not_charging_reason"], "missing")
            self.assertEqual(base["telemetry"]["airlink_medium"], "empty")

            self.assertEqual(cand["telemetry"]["display_frames_flipped"], 5000)
            self.assertEqual(cand["telemetry"]["video_zc_hits"], 42)
            self.assertEqual(cand["telemetry"]["apple_not_charging_reason"], 0)
            self.assertEqual(cand["telemetry"]["airlink_medium"], "00000080")

            res = perf_ab.evaluate_ab(base, cand)
            self.assertFalse(res["passed"])
            self.assertTrue(any("BaldurGpuStalls=2" in f for f in res["failures"]))
            self.assertTrue(any("BaldurGpuSmmuFaults=1" in f for f in res["failures"]))

    def test_sibling_benchmarks_and_crashes_gate(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            a_dir = root / "A"
            b_dir = root / "B"
            (a_dir / "DiagnosticReports").mkdir(parents=True)
            (a_dir / "CoreCapture" / "WiFi" / "[2027-01-01]=AWDL AW Start events missing").mkdir(
                parents=True
            )
            (b_dir / "DiagnosticReports").mkdir(parents=True)
            (b_dir / "CoreCapture" / "WiFi").mkdir(parents=True)

            # Baseline has 1 shutdown_stall + 1 AWDL dump; candidate eliminates both.
            (a_dir / "DiagnosticReports" / "shutdown_stall_1.shutdownStall").write_text("", encoding="utf-8")

            # Sibling Track B / E / G JSONs.
            (a_dir / "baldur-membench.json").write_text(
                json.dumps({"tool": "baldur-membench", "pass": True, "copy_gbps": 24.0, "latency_ns": 82.0}),
                encoding="utf-8",
            )
            (b_dir / "baldur-membench.json").write_text(
                json.dumps({"tool": "baldur-membench", "pass": True, "copy_gbps": 26.5, "latency_ns": 76.0}),
                encoding="utf-8",
            )
            (a_dir / "baldur-smooth.json").write_text(
                json.dumps({"tool": "baldur-smooth", "pass": True, "fps": 120.0, "p99_ms": 14.5}),
                encoding="utf-8",
            )
            (b_dir / "baldur-smooth.json").write_text(
                json.dumps({"tool": "baldur-smooth", "pass": True, "fps": 144.0, "p99_ms": 9.2}),
                encoding="utf-8",
            )
            (a_dir / "baldur-vt-verify.json").write_text(
                json.dumps({"tool": "baldur-vt-verify", "pass": True, "decode_fps": 60.0, "zc_hits": 0}),
                encoding="utf-8",
            )
            (b_dir / "baldur-vt-verify.json").write_text(
                json.dumps({"tool": "baldur-vt-verify", "pass": True, "decode_fps": 60.0, "zc_hits": 120}),
                encoding="utf-8",
            )
            (a_dir / "baldur-prod-bench.json").write_text(
                json.dumps({"tool": "baldur-prod-bench", "pass": True, "score": 1000.0}),
                encoding="utf-8",
            )
            (b_dir / "baldur-prod-bench.json").write_text(
                json.dumps({"tool": "baldur-prod-bench", "pass": True, "score": 1080.0}),
                encoding="utf-8",
            )

            res_ok = perf_ab.evaluate_ab(
                perf_ab.ingest_capture(a_dir),
                perf_ab.ingest_capture(b_dir),
                strict=True,
            )
            self.assertTrue(res_ok["passed"], res_ok["failures"])
            self.assertEqual(res_ok["crash_diff"]["awdl_aw_missing"]["delta"], -1)
            self.assertEqual(res_ok["crash_diff"]["shutdown_stall"]["delta"], -1)

            # Now introduce a new Client-Mac-Shipping crash and a membench regression in B.
            (b_dir / "DiagnosticReports" / "Client-Mac-Shipping_2027-01-02.diag").write_text(
                "", encoding="utf-8"
            )
            (b_dir / "baldur-membench.json").write_text(
                json.dumps({"tool": "baldur-membench", "pass": True, "copy_gbps": 20.0, "latency_ns": 95.0}),
                encoding="utf-8",
            )
            (b_dir / "baldur-vt-verify.json").write_text(
                json.dumps({"tool": "baldur-vt-verify", "pass": False, "decode_fps": 60.0}),
                encoding="utf-8",
            )

            res_fail = perf_ab.evaluate_ab(
                perf_ab.ingest_capture(a_dir),
                perf_ab.ingest_capture(b_dir),
            )
            self.assertFalse(res_fail["passed"])
            self.assertTrue(any("Client-Mac-Shipping" in f for f in res_fail["failures"]))
            self.assertTrue(any("baldur-membench.copy_gbps" in f for f in res_fail["failures"]))
            self.assertTrue(any("baldur-vt-verify reported pass=false" in f for f in res_fail["failures"]))

    def test_cli_outputs_files_and_handles_missing_path(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            a = root / "a.txt"
            b = root / "b.txt"
            a.write_text(make_ioreg_snapshot(), encoding="utf-8")
            b.write_text(make_ioreg_snapshot(airlink_medium="00000080"), encoding="utf-8")
            md_out = root / "out.md"
            js_out = root / "out.json"

            proc = subprocess.run(
                [
                    sys.executable,
                    str(PERF_AB_PATH),
                    "-a",
                    str(a),
                    "-b",
                    str(b),
                    "--format",
                    "both",
                    "--markdown-out",
                    str(md_out),
                    "--json-out",
                    str(js_out),
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertTrue(md_out.is_file())
            self.assertTrue(js_out.is_file())
            self.assertEqual(json.loads(js_out.read_text(encoding="utf-8"))["schema"], "baldur-perf-ab/v1")

            missing = subprocess.run(
                [sys.executable, str(PERF_AB_PATH), str(root / "nope"), str(b)],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(missing.returncode, 2)


class DoctorExtendedIntegrationTest(unittest.TestCase):
    """Exercise baldur-doctor.sh --extended, --json, BALDUR_DOCTOR_BASIC=1, and redaction."""

    def _build_fixture_env(self, root):
        fixtures = root / "fixtures"
        fixtures.mkdir()

        def write_plist(name, payload):
            (fixtures / f"{name}.plist").write_bytes(plistlib.dumps(payload))

        write_plist(
            "AGXAccelerator",
            [
                {
                    "BaldurGpuUp": 1,
                    "BaldurGpuDown": 0,
                    "BaldurGpuIfpcEnabled": True,
                    "BaldurGpuIfpcPct": 98,
                    "BaldurGpuRecoveries": 0,
                    "BaldurGpuStalls": 0,
                    "BaldurGpuSmmuFaults": 0,
                    "BaldurGpuCb0Fsr": 0,
                    "SerialNumber": "SECRET_SERIAL_DO_NOT_LEAK",
                }
            ],
        )
        write_plist(
            "BaldurPower",
            [
                {
                    "TelemetryValid": True,
                    "LastRefreshUptimeMS": 950,
                    "LastValidSampleUptimeMS": 950,
                    "ExternalOnline": 1,
                    "ChargeLimitPercent": 80,
                    "InputSuspended": False,
                }
            ],
        )
        write_plist(
            "AppleSmartBattery",
            [
                {
                    "TelemetryValid": True,
                    "AppleRawExternalConnected": True,
                    "ExternalConnected": True,
                    "IsCharging": False,
                    "CurrentCapacity": 85,
                    "CycleCount": 3,
                    "InstantAmperage": 200,
                    "Voltage": 4100,
                    "BatterySerialNumber": "SECRET_BAT_TOKEN_999",
                }
            ],
        )
        write_plist(
            "BaldurPanel",
            [
                {
                    "BaldurPanelAsleep": False,
                    "BaldurPanelSleeps": 2,
                    "BaldurPanelWatchEnabled": False,
                    "BaldurPanelWatchHook": "dsi0-rdbk-unverified",
                }
            ],
        )
        write_plist(
            "Sm8750Thermal",
            [
                {
                    "thermal-throttle-state": "nominal",
                    "cpu0-level-changes": 315763,
                    "cpu1-level-changes": 201826,
                    "junction-limited-ms": 456385,
                    "skin-limited-ms": 0,
                    "hottest-soc-deci-c": 310,
                    "cpu1-peak-temp-deci-c": 1058,
                }
            ],
        )
        write_plist("Sm8750Dp", [{"BaldurDpState": "idle", "BaldurDpActiveBpc": 0}])
        write_plist(
            "NativeGopDisplay",
            [
                {
                    "NativeGopDisplayRole": "external-dp",
                    "external": True,
                    "frames-flipped": 99999,
                    "frames-copied": 88888,
                },
                {
                    "frames-flipped": 120,
                    "frames-copied": 32471,
                    "NativeGopRefreshHz": 144,
                },
            ],
        )
        write_plist(
            "Sm8750Video",
            [
                {
                    "baldur-video-stats": "dec=21/0 frames=6399 enc=4/0 enc-frames=1971 zc-hits=7",
                }
            ],
        )
        write_plist(
            "Sm8750AirLinkController",
            [
                {
                    "Sm8750AirLinkState": "awdl0-active",
                    "Sm8750AirLinkAwFix": True,
                    "Sm8750AirLinkMediumPublished": True,
                    "IOSelectedMedium": "00000080",
                    "IOMACAddress": b"\xde\xad\xbe\xef\x00\x01",
                }
            ],
        )
        write_plist(
            "Sm8750AirLinkInterface",
            [
                {
                    "Sm8750AirLinkAwHealth": (
                        "fix=1 phase=active slot=2 ch=6 aw=10 ka=10 prog=4 "
                        "warn=0 rec=1 quiesce=0 slp=0 wake=0"
                    ),
                }
            ],
        )

        # DiagnosticReports + CoreCapture + logs with deliberate PII markers.
        diag_dir = root / "DiagnosticReports"
        (diag_dir / "Retired").mkdir(parents=True)
        (diag_dir / "shutdown_stall_1.shutdownStall").write_text("SECRET_PII_TOKEN", encoding="utf-8")
        (diag_dir / "shutdown_stall_2.shutdownStall").write_text("SECRET_PII_TOKEN", encoding="utf-8")
        (diag_dir / "MTLAssetUpgraderD_2027.ips").write_text("SECRET_PII_TOKEN", encoding="utf-8")
        (diag_dir / "Retired" / "mobileactivationd_2027.ips").write_text("SECRET_PII_TOKEN", encoding="utf-8")

        cc_dir = root / "CoreCaptureWiFi"
        (cc_dir / "[2027-01-01]=AWDL AW Start events missing").mkdir(parents=True)

        pen_log = root / "baldur-pen-bridge.log"
        pen_log.write_text(
            "Missing kTCCServicePostEvent permission; refusing to seize stylus. SECRET_PEN_TOKEN\n",
            encoding="utf-8",
        )
        bt_log = root / "bt.log"
        bt_log.write_text(
            "HCI VSC 0xfce9 failed status=0x12 SECRET_BT_ADDR\n"
            "HCI VSC 0xfce9 timeout\n",
            encoding="utf-8",
        )
        nm_log = root / "nm.log"
        nm_log.write_text(
            "nmv2-air-cache dir=0 entries=0 SECRET_USER_PATH\n",
            encoding="utf-8",
        )

        env = os.environ.copy()
        env.update(
            {
                "FIXTURES_DIR": str(fixtures),
                "BALDUR_DOCTOR_DIAG_DIR": str(diag_dir),
                "BALDUR_DOCTOR_CC_WIFI_DIR": str(cc_dir),
                "BALDUR_DOCTOR_PEN_LOG": str(pen_log),
                "BALDUR_DOCTOR_BT_LOG": str(bt_log),
                "BALDUR_DOCTOR_NM_LOG": str(nm_log),
            }
        )
        return env

    def _run_doctor(self, env, args):
        harness = textwrap.dedent(
            f"""\
            source "{DOCTOR_SH_PATH}"
            read_service() {{ cat "$FIXTURES_DIR/$1.plist"; }}
            read_wifi_ps() {{ printf '1\\n'; }}
            uptime_ms() {{ printf '1000\\n'; }}
            main "$@"
            """
        )
        return subprocess.run(
            ["/usr/bin/env", "bash", "-c", harness, "baldur-doctor-test", *args],
            env=env,
            capture_output=True,
            text=True,
            check=False,
        )

    def test_extended_json_redaction_basic_optout_and_perf_ab_pipeline(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            env = self._build_fixture_env(root)

            # 1. Extended JSON mode surfaces all tablet-log health signatures without PII.
            res_ext = self._run_doctor(env, ["--extended", "--json"])
            self.assertEqual(res_ext.returncode, 0, res_ext.stderr)
            for secret in (
                "SECRET_SERIAL_DO_NOT_LEAK",
                "SECRET_BAT_TOKEN_999",
                "SECRET_PII_TOKEN",
                "SECRET_PEN_TOKEN",
                "SECRET_BT_ADDR",
                "SECRET_USER_PATH",
            ):
                self.assertNotIn(secret, res_ext.stdout)

            doc = json.loads(res_ext.stdout)
            self.assertEqual(doc["schema"], "baldur-doctor/v2")
            self.assertEqual(doc["mode"], "extended")
            f = doc["fields"]
            self.assertEqual(f["gpu.stalls"], 0)
            self.assertEqual(f["gpu.smmu_faults"], 0)
            self.assertEqual(f["apple.not_charging_reason"], "missing")
            self.assertEqual(f["panel.watch_enabled"], False)
            self.assertEqual(f["panel.watch_hook"], "dsi0-rdbk-unverified")
            self.assertEqual(f["thermal.cpu0_level_changes"], 315763)
            self.assertEqual(f["thermal.junction_limited_ms"], 456385)
            self.assertEqual(f["display.frames_flipped"], 120)
            self.assertEqual(f["display.frames_copied"], 32471)
            self.assertEqual(f["display.refresh_hz"], 144)
            self.assertEqual(f["video.zc_hits"], 7)
            self.assertEqual(f["airlink.state"], "awdl0-active")
            self.assertEqual(f["airlink.aw_fix"], True)
            self.assertEqual(f["airlink.medium"], "wifi-auto")
            self.assertEqual(f["airlink.aw_phase"], "active")
            self.assertEqual(f["airlink.aw_recoveries"], 1)
            self.assertEqual(f["airlink.aw_quiesces"], 0)
            self.assertEqual(f["airlink.cc_aw_missing_dumps"], 1)
            self.assertEqual(f["bt.vsc_0xfce9_errors"], 2)
            self.assertEqual(f["diag.shutdown_stalls"], 2)
            self.assertEqual(f["diag.mtl_asset_upgrader_crashes"], 1)
            self.assertEqual(f["diag.mobileactivationd_crashes"], 1)
            self.assertEqual(f["diag.nmv2_air_cache_dir0"], 1)
            self.assertEqual(f["diag.pen_bridge_tcc"], "denied")

            # 2. BALDUR_DOCTOR_BASIC=1 strictly forces legacy 29-key text output.
            env_basic = env.copy()
            env_basic["BALDUR_DOCTOR_BASIC"] = "1"
            env_basic["BALDUR_DOCTOR_EXTENDED"] = "1"
            res_basic = self._run_doctor(env_basic, ["--extended"])
            self.assertEqual(res_basic.returncode, 0, res_basic.stderr)
            basic_lines = res_basic.stdout.strip().splitlines()
            self.assertEqual(len(basic_lines), 29)
            self.assertNotIn("diag.shutdown_stalls=", res_basic.stdout)
            self.assertNotIn("airlink.medium=", res_basic.stdout)

            # 3. End-to-end pipeline: doctor JSON feeds directly into baldur_perf_ab.py.
            a_dir = root / "cap_a"
            b_dir = root / "cap_b"
            a_dir.mkdir()
            b_dir.mkdir()
            (a_dir / "doctor.json").write_text(res_ext.stdout, encoding="utf-8")
            doc_b = json.loads(res_ext.stdout)
            doc_b["fields"]["airlink.cc_aw_missing_dumps"] = 0
            doc_b["fields"]["diag.shutdown_stalls"] = 0
            doc_b["fields"]["diag.mtl_asset_upgrader_crashes"] = 0
            doc_b["fields"]["video.zc_hits"] = 50
            (b_dir / "doctor.json").write_text(json.dumps(doc_b), encoding="utf-8")

            gate = perf_ab.evaluate_ab(
                perf_ab.ingest_capture(a_dir),
                perf_ab.ingest_capture(b_dir),
                strict=True,
            )
            self.assertTrue(gate["passed"], gate["failures"])
            self.assertEqual(gate["telemetry_diff"]["video_zc_hits"]["candidate"], 50)
            self.assertEqual(gate["telemetry_diff"]["airlink_aw_fix"]["candidate"], 1)
            self.assertEqual(gate["telemetry_diff"]["diag_pen_bridge_tcc"]["candidate"], "denied")
            self.assertEqual(gate["crash_diff"]["awdl_aw_missing"]["delta"], -1)


if __name__ == "__main__":
    unittest.main()
