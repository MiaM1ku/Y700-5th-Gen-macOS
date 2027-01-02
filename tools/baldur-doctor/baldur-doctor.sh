#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Baldur hardware observations and sanitized diagnostic export.

read_service() {
  /usr/sbin/ioreg -a -r -d 1 -n "$1"
}

read_wifi_ps() {
  /usr/sbin/sysctl -n machdep.sm8750_wifi_ps
}

uptime_ms() {
  # The driver timestamps are based on mach_absolute_time.
  /usr/bin/perl -T -MTime::HiRes=CLOCK_UPTIME_RAW,clock_gettime -e '
    my $seconds = clock_gettime(CLOCK_UPTIME_RAW);
    exit 1 unless defined($seconds) && $seconds >= 0;
    printf "%.0f\n", int($seconds * 1000);
  '
}

normalize_uptime_ms() (
  set -o pipefail
  local value
  uptime_ms | {
    if IFS= read -r -d '' value; then
      exit 1
    fi
    value="${value%$'\n'}"
    [[ "$value" =~ ^(0|[1-9][0-9]{0,15})$ ]] || exit 1
    printf '%s' "$value"
  }
)

validated_plist() {
  /usr/bin/perl -T -MXML::Parser -e '
    use strict;
    use warnings;
    binmode STDIN;
    binmode STDOUT;
    local $/;
    my $xml = <STDIN>;
    exit 0 unless defined $xml;

    my @elements;
    my %value_tag = map { $_ => 1 } qw(array dict string integer real data date true false);
    # Use an empty external subset so no DTD is loaded and unknown entities fail.
    my $parser = XML::Parser->new(ParseParamEnt => 1, Handlers => {
      Doctype => sub {
        my ($expat, $name, $system, $public, $internal) = @_;
        die unless $name eq "plist" && !$internal;
        die if defined($system) && $system ne "http://www.apple.com/DTDs/PropertyList-1.0.dtd";
        die if defined($public) && $public !~ /\A-\/\/Apple(?: Computer)?\/\/DTD PLIST 1\.0\/\/EN\z/;
      },
      ExternEnt => sub { return "" },
      Start => sub {
        my ($expat, $tag, %attributes) = @_;
        my $parent = $elements[-1];
        if (!$parent) {
          die unless $tag eq "plist";
          die if exists($attributes{version}) && delete($attributes{version}) ne "1.0";
        } elsif ($parent->{tag} eq "plist") {
          die unless $value_tag{$tag} && ++$parent->{children} == 1;
        } elsif ($parent->{tag} eq "array") {
          die unless $value_tag{$tag};
        } elsif ($parent->{tag} eq "dict") {
          my $expect_key = $parent->{children}++ % 2 == 0;
          die unless $expect_key ? $tag eq "key" : $value_tag{$tag};
        } else {
          die;
        }
        die if %attributes;
        push @elements, { tag => $tag, children => 0, text => "" };
      },
      Char => sub {
        my ($expat, $text) = @_;
        my $element = $elements[-1] or return;
        my $tag = $element->{tag};
        $element->{text} .= $text if $tag eq "key";
        die if $tag =~ /\A(?:plist|array|dict)\z/ && $text =~ /[^ \t\n\r]/;
        die if $tag eq "true" || $tag eq "false";
      },
      End => sub {
        my ($expat, $tag) = @_;
        my $element = pop @elements;
        die if $tag eq "plist" && $element->{children} != 1;
        die if $tag eq "dict" && $element->{children} % 2;
        die if $tag eq "key" && $elements[-1]{keys}{$element->{text}}++;
      },
    });
    exit 0 unless eval { $parser->parse($xml); 1 };
    print $xml or exit 1;
  '
}

parse_plist_fields() {
  local service="$1" clock="$2" mode="$3"
  if [ -x /usr/bin/osascript ]; then
    /usr/bin/osascript -l JavaScript -e '
      ObjC.import("Foundation");
      ObjC.import("CoreFoundation");

      function run(args) {
        const service = args[0];
        const clockArg = args[1];
        const extended = args[2] === "extended";
        const data = $.NSFileHandle.fileHandleWithStandardInput.readDataToEndOfFile;
        const format = Ref();
        const plist = $.NSPropertyListSerialization.propertyListWithDataOptionsFormatError(
          data, 0, format, null);
        let entry = null;
        if (!plist.isNil() && format[0] === $.NSPropertyListXMLFormat_v1_0 &&
            plist.isKindOfClass($.NSArray)) {
          const count = Number(plist.count);
          if (service === "NativeGopDisplay" && count >= 1 && count <= 8) {
            for (let i = 0; i < count; ++i) {
              const item = plist.objectAtIndex(i);
              if (!item.isKindOfClass($.NSDictionary)) continue;
              const role = item.objectForKey("NativeGopDisplayRole");
              const ext = item.objectForKey("external");
              const isExtRole = role && !role.isNil() && $.CFGetTypeID(role) === $.CFStringGetTypeID() &&
                ObjC.unwrap(role) === "external-dp";
              const isExtBool = ext && !ext.isNil() && $.CFGetTypeID(ext) === $.CFBooleanGetTypeID() &&
                ext.boolValue === true;
              if (!isExtRole && !isExtBool) {
                entry = item;
                break;
              }
            }
          } else if (count === 1) {
            const item = plist.objectAtIndex(0);
            if (item.isKindOfClass($.NSDictionary)) entry = item;
          }
        }

        const lines = [];
        function emit(key, value) {
          lines.push(key + "=" + (value === null ? "unknown" : value));
        }
        function get(key) {
          const value = entry && entry.objectForKey(key);
          return value && !value.isNil() ? value : null;
        }
        function integer(key, min, max) {
          const value = get(key);
          if (value === null || $.CFGetTypeID(value) !== $.CFNumberGetTypeID() ||
              $.CFNumberIsFloatType(value)) return null;
          const number = Number(ObjC.unwrap(value.stringValue));
          return Number.isSafeInteger(number) && number >= min && number <= max
            ? number : null;
        }
        function bool(key) {
          const value = get(key);
          return value !== null && $.CFGetTypeID(value) === $.CFBooleanGetTypeID()
            ? value.boolValue : null;
        }
        function str(key) {
          const value = get(key);
          return value !== null && $.CFGetTypeID(value) === $.CFStringGetTypeID()
            ? ObjC.unwrap(value) : null;
        }
        function choice(key, choices) {
          const text = str(key);
          return text !== null && choices.indexOf(text) >= 0 ? text : null;
        }
        function bit(key, yes, no) {
          const value = integer(key, 0, 1);
          return value === null ? null : value === 1 ? yes : no;
        }

        switch (service) {
          case "AGXAccelerator": {
            const up = integer("BaldurGpuUp", 0, 1);
            const live = up === 1;
            const gx = live ? bit("BaldurGpuGxOn", "on", "off") : null;
            const max = live ? integer("BaldurGpuMaxFreqMhz", 160, 1300) : null;
            const request = live ? integer("BaldurGpuFreqMhz", 160, max === null ? 1300 : max) : null;
            // The driver leaves this at zero if it cannot read the SMMU.
            const fsr = live ? integer("BaldurGpuCb0Fsr", 1, 0xffffffff) : null;
            emit("gpu.up", up);
            // The driver also reports zero when it cannot read the GMU.
            emit("gpu.gx_driver", gx);
            emit("gpu.ifpc", live ? bit("BaldurGpuIfpc", "enabled", "disabled") : null);
            emit("gpu.ifpc_residency_pct", live ? integer("BaldurGpuIfpcPct", 0, 100) : null);
            emit("gpu.busy_pct", live ? integer("BaldurGpuBusyPct", 0, 100) : null);
            emit("gpu.cached_request_mhz", request);
            emit("gpu.active_mhz", gx === "on" ? request : null);
            emit("gpu.cb0_fsr", fsr !== null && (fsr & ~0xc00001fe) === 0 ? fsr : null);
            emit("gpu.recoveries", live ? integer("BaldurGpuRecoveries", 0, 4294967295) : null);
            if (extended) {
              emit("gpu.stalls", live ? integer("BaldurGpuStalls", 0, 4294967295) : null);
              emit("gpu.smmu_faults", live ? integer("BaldurGpuSmmuFaults", 0, 4294967295) : null);
            }
            break;
          }
          case "BaldurPower": {
            const valid = bool("TelemetryValid");
            const refresh = integer("LastRefreshUptimeMS", 0, Number.MAX_SAFE_INTEGER);
            const sample = integer("LastValidSampleUptimeMS", 0, Number.MAX_SAFE_INTEGER);
            const now = Number(clockArg);
            let screen = null;
            if (valid === false) {
              screen = "failed";
            } else if (valid === true && refresh !== null && sample !== null &&
                       Number.isSafeInteger(now)) {
              screen = refresh === sample && now >= sample && now - sample <= 10000
                ? "passed" : "failed";
            }
            const passed = screen === "passed";
            const limit = passed ? integer("ChargeLimitPercent", 0, 100) : null;
            emit("power.telemetry_valid", valid);
            emit("power.timestamp_screen", screen);
            emit("power.external_online_observed", passed ? integer("ExternalOnline", 0, 1) : null);
            emit("power.charge_limit_pct", limit === 0 || limit >= 55 ? limit : null);
            emit("power.input_suspended", passed ? bool("InputSuspended") : null);
            break;
          }
          case "AppleSmartBattery": {
            const valid = bool("TelemetryValid");
            emit("apple.telemetry_valid", valid);
            emit("apple.raw_external_connected_observed", valid ? bool("AppleRawExternalConnected") : null);
            emit("apple.external_connected_policy", valid ? bool("ExternalConnected") : null);
            emit("apple.capacity_pct_observed", valid ? integer("CurrentCapacity", 0, 100) : null);
            emit("apple.cycles_observed", valid ? integer("CycleCount", 0, 2147483647) : null);
            // The Apple flag and the BaldurPower timestamps supply no shared generation.
            emit("apple.freshness", null);
            emit("combined.health", null);
            emit("combined.supply", null);
            emit("combined.battery", null);
            if (extended) {
              if (valid === true) {
                const rawReason = get("NotChargingReason");
                if (rawReason === null) {
                  emit("apple.not_charging_reason", "missing");
                } else {
                  emit("apple.not_charging_reason", integer("NotChargingReason", 0, 4294967295));
                }
              } else {
                emit("apple.not_charging_reason", null);
              }
            }
            break;
          }
          case "BaldurPanel":
            emit("panel.asleep", bool("BaldurPanelAsleep"));
            emit("panel.sleeps", integer("BaldurPanelSleeps", 0, 4294967295));
            if (extended) {
              emit("panel.watch_enabled", bool("BaldurPanelWatchEnabled"));
              emit("panel.watch_hook", choice("BaldurPanelWatchHook", [
                "dsi0-rdbk-unverified", "probing", "verified", "unsupported", "fault-esd", "disabled"
              ]));
            }
            break;
          case "Sm8750Thermal":
            emit("thermal.throttle_state", choice("thermal-throttle-state", [
              "nominal", "guard-no-tsens", "skin-serious", "junction-serious",
              "skin-gear", "junction-throttle", "critical"
            ]));
            if (extended) {
              emit("thermal.cpu0_level_changes", integer("cpu0-level-changes", 0, Number.MAX_SAFE_INTEGER));
              emit("thermal.cpu1_level_changes", integer("cpu1-level-changes", 0, Number.MAX_SAFE_INTEGER));
              emit("thermal.junction_limited_ms", integer("junction-limited-ms", 0, Number.MAX_SAFE_INTEGER));
              emit("thermal.skin_limited_ms", integer("skin-limited-ms", 0, Number.MAX_SAFE_INTEGER));
              emit("thermal.hottest_soc_deci_c", integer("hottest-soc-deci-c", -400, 1500));
              emit("thermal.cpu1_peak_temp_deci_c", integer("cpu1-peak-temp-deci-c", -400, 1500));
            }
            break;
          case "Sm8750Dp": {
            emit("dp.state", choice("BaldurDpState", [
              "idle", "survey-only", "unclocked", "unsupported-pin", "fsa4480-error",
              "clock-error", "qmp-error", "aux-error", "edid-error", "train-failed",
              "stream-failed", "dpu-panel-conflict", "aux-edid-ready", "streaming-tpg",
              "streaming-dpu", "pending"
            ]));
            const bpc = integer("BaldurDpActiveBpc", 0, 10);
            emit("dp.active_bpc", [0, 8, 10].indexOf(bpc) >= 0 ? bpc : null);
            break;
          }
          case "NativeGopDisplay": {
            emit("display.frames_flipped", integer("frames-flipped", 0, Number.MAX_SAFE_INTEGER));
            emit("display.frames_copied", integer("frames-copied", 0, Number.MAX_SAFE_INTEGER));
            emit("display.refresh_hz", integer("NativeGopRefreshHz", 1, 240));
            break;
          }
          case "Sm8750Video": {
            const stats = str("baldur-video-stats");
            const m = stats ? /^dec=([0-9]+)\/([0-9]+) frames=([0-9]+) enc=([0-9]+)\/([0-9]+) enc-frames=([0-9]+) zc-hits=([0-9]+)/.exec(stats) : null;
            emit("video.dec_ok", m ? Number(m[1]) : null);
            emit("video.dec_err", m ? Number(m[2]) : null);
            emit("video.frames", m ? Number(m[3]) : null);
            emit("video.enc_ok", m ? Number(m[4]) : null);
            emit("video.enc_err", m ? Number(m[5]) : null);
            emit("video.enc_frames", m ? Number(m[6]) : null);
            emit("video.zc_hits", m ? Number(m[7]) : null);
            break;
          }
          case "Sm8750AirLinkController": {
            emit("airlink.state", choice("Sm8750AirLinkState", [
              "ready", "awdl0-active", "missing-mac-address", "work-queue-unavailable",
              "corecapture-unavailable", "apple-start-failed", "missing-controller-resources",
              "medium-unavailable", "shadow-infra-init-failed", "shadow-infra-attach-failed",
              "create-event-source-failed", "radio-handoff-register-failed"
            ]));
            emit("airlink.aw_fix", bool("Sm8750AirLinkAwFix"));
            const medPub = bool("Sm8750AirLinkMediumPublished");
            const selMed = str("IOSelectedMedium");
            let medState = null;
            if (medPub === true || selMed === "00000080" || selMed === "80") {
              medState = "wifi-auto";
            } else if (selMed === "") {
              medState = "empty";
            } else if (selMed !== null) {
              medState = "set";
            }
            emit("airlink.medium", medState);
            break;
          }
          case "Sm8750AirLinkInterface": {
            const aw = str("Sm8750AirLinkAwHealth");
            const pm = aw ? /\bphase=(idle|active|suspended|draining|quiesced)\b/.exec(aw) : null;
            const rm = aw ? /\brec=([0-9]+)\b/.exec(aw) : null;
            const qm = aw ? /\bquiesce=([0-9]+)\b/.exec(aw) : null;
            emit("airlink.aw_phase", pm ? pm[1] : null);
            emit("airlink.aw_recoveries", rm ? Number(rm[1]) : null);
            emit("airlink.aw_quiesces", qm ? Number(qm[1]) : null);
            break;
          }
        }
        return lines.join("\n");
      }
    ' "$service" "$clock" "$mode"
    return $?
  fi

  # Portable fallback for non-Darwin host unit tests (uses Python stdlib plistlib with identical strict rules).
  /usr/bin/python3 -c '
import plistlib
import re
import sys

MAX_SAFE = 9007199254740991
service = sys.argv[1]
clock_arg = sys.argv[2]
extended = sys.argv[3] == "extended"
raw = sys.stdin.buffer.read()

entry = None
if raw:
    try:
        plist = plistlib.loads(raw, fmt=plistlib.FMT_XML)
    except Exception:
        plist = None
    if isinstance(plist, list):
        if service == "NativeGopDisplay" and 1 <= len(plist) <= 8:
            for item in plist:
                if not isinstance(item, dict):
                    continue
                role = item.get("NativeGopDisplayRole")
                ext = item.get("external")
                is_ext_role = type(role) is str and role == "external-dp"
                is_ext_bool = type(ext) is bool and ext is True
                if not is_ext_role and not is_ext_bool:
                    entry = item
                    break
        elif len(plist) == 1 and isinstance(plist[0], dict):
            entry = plist[0]

lines = []

def emit(key, value):
    if value is None:
        lines.append(f"{key}=unknown")
    elif type(value) is bool:
        lines.append(f"{key}=" + ("true" if value else "false"))
    else:
        lines.append(f"{key}={value}")

def get(key):
    if entry is None or key not in entry:
        return None
    return entry[key]

def integer(key, lo, hi):
    v = get(key)
    if type(v) is not int:
        return None
    return v if lo <= v <= hi else None

def boolean(key):
    v = get(key)
    return v if type(v) is bool else None

def string(key):
    v = get(key)
    return v if type(v) is str else None

def choice(key, choices):
    v = string(key)
    return v if v in choices else None

def bit(key, yes, no):
    v = integer(key, 0, 1)
    return None if v is None else (yes if v == 1 else no)

if service == "AGXAccelerator":
    up = integer("BaldurGpuUp", 0, 1)
    live = up == 1
    gx = bit("BaldurGpuGxOn", "on", "off") if live else None
    max_mhz = integer("BaldurGpuMaxFreqMhz", 160, 1300) if live else None
    req = integer("BaldurGpuFreqMhz", 160, 1300 if max_mhz is None else max_mhz) if live else None
    fsr = integer("BaldurGpuCb0Fsr", 1, 0xFFFFFFFF) if live else None
    emit("gpu.up", up)
    emit("gpu.gx_driver", gx)
    emit("gpu.ifpc", bit("BaldurGpuIfpc", "enabled", "disabled") if live else None)
    emit("gpu.ifpc_residency_pct", integer("BaldurGpuIfpcPct", 0, 100) if live else None)
    emit("gpu.busy_pct", integer("BaldurGpuBusyPct", 0, 100) if live else None)
    emit("gpu.cached_request_mhz", req)
    emit("gpu.active_mhz", req if gx == "on" else None)
    emit("gpu.cb0_fsr", fsr if (fsr is not None and (fsr & ~0xC00001FE) == 0) else None)
    emit("gpu.recoveries", integer("BaldurGpuRecoveries", 0, 4294967295) if live else None)
    if extended:
        emit("gpu.stalls", integer("BaldurGpuStalls", 0, 4294967295) if live else None)
        emit("gpu.smmu_faults", integer("BaldurGpuSmmuFaults", 0, 4294967295) if live else None)
elif service == "BaldurPower":
    valid = boolean("TelemetryValid")
    refresh = integer("LastRefreshUptimeMS", 0, MAX_SAFE)
    sample = integer("LastValidSampleUptimeMS", 0, MAX_SAFE)
    try:
        now = int(clock_arg) if re.fullmatch(r"(?:0|[1-9][0-9]{0,15})", clock_arg) else None
    except ValueError:
        now = None
    screen = None
    if valid is False:
        screen = "failed"
    elif valid is True and refresh is not None and sample is not None and now is not None and 0 <= now <= MAX_SAFE:
        screen = "passed" if (refresh == sample and now >= sample and now - sample <= 10000) else "failed"
    passed = screen == "passed"
    limit = integer("ChargeLimitPercent", 0, 100) if passed else None
    emit("power.telemetry_valid", valid)
    emit("power.timestamp_screen", screen)
    emit("power.external_online_observed", integer("ExternalOnline", 0, 1) if passed else None)
    emit("power.charge_limit_pct", limit if (limit is not None and (limit == 0 or limit >= 55)) else None)
    emit("power.input_suspended", boolean("InputSuspended") if passed else None)
elif service == "AppleSmartBattery":
    valid = boolean("TelemetryValid")
    emit("apple.telemetry_valid", valid)
    emit("apple.raw_external_connected_observed", boolean("AppleRawExternalConnected") if valid else None)
    emit("apple.external_connected_policy", boolean("ExternalConnected") if valid else None)
    emit("apple.capacity_pct_observed", integer("CurrentCapacity", 0, 100) if valid else None)
    emit("apple.cycles_observed", integer("CycleCount", 0, 2147483647) if valid else None)
    emit("apple.freshness", None)
    emit("combined.health", None)
    emit("combined.supply", None)
    emit("combined.battery", None)
    if extended:
        if valid is True:
            if entry is not None and "NotChargingReason" not in entry:
                emit("apple.not_charging_reason", "missing")
            else:
                emit("apple.not_charging_reason", integer("NotChargingReason", 0, 4294967295))
        else:
            emit("apple.not_charging_reason", None)
elif service == "BaldurPanel":
    emit("panel.asleep", boolean("BaldurPanelAsleep"))
    emit("panel.sleeps", integer("BaldurPanelSleeps", 0, 4294967295))
    if extended:
        emit("panel.watch_enabled", boolean("BaldurPanelWatchEnabled"))
        emit("panel.watch_hook", choice("BaldurPanelWatchHook", {
            "dsi0-rdbk-unverified", "probing", "verified", "unsupported", "fault-esd", "disabled"
        }))
elif service == "Sm8750Thermal":
    emit("thermal.throttle_state", choice("thermal-throttle-state", {
        "nominal", "guard-no-tsens", "skin-serious", "junction-serious",
        "skin-gear", "junction-throttle", "critical"
    }))
    if extended:
        emit("thermal.cpu0_level_changes", integer("cpu0-level-changes", 0, MAX_SAFE))
        emit("thermal.cpu1_level_changes", integer("cpu1-level-changes", 0, MAX_SAFE))
        emit("thermal.junction_limited_ms", integer("junction-limited-ms", 0, MAX_SAFE))
        emit("thermal.skin_limited_ms", integer("skin-limited-ms", 0, MAX_SAFE))
        emit("thermal.hottest_soc_deci_c", integer("hottest-soc-deci-c", -400, 1500))
        emit("thermal.cpu1_peak_temp_deci_c", integer("cpu1-peak-temp-deci-c", -400, 1500))
elif service == "Sm8750Dp":
    emit("dp.state", choice("BaldurDpState", {
        "idle", "survey-only", "unclocked", "unsupported-pin", "fsa4480-error",
        "clock-error", "qmp-error", "aux-error", "edid-error", "train-failed",
        "stream-failed", "dpu-panel-conflict", "aux-edid-ready", "streaming-tpg",
        "streaming-dpu", "pending"
    }))
    bpc = integer("BaldurDpActiveBpc", 0, 10)
    emit("dp.active_bpc", bpc if bpc in (0, 8, 10) else None)
elif service == "NativeGopDisplay":
    emit("display.frames_flipped", integer("frames-flipped", 0, MAX_SAFE))
    emit("display.frames_copied", integer("frames-copied", 0, MAX_SAFE))
    emit("display.refresh_hz", integer("NativeGopRefreshHz", 1, 240))
elif service == "Sm8750Video":
    stats = string("baldur-video-stats") or ""
    m = re.match(r"^dec=([0-9]+)/([0-9]+) frames=([0-9]+) enc=([0-9]+)/([0-9]+) enc-frames=([0-9]+) zc-hits=([0-9]+)", stats)
    emit("video.dec_ok", int(m.group(1)) if m else None)
    emit("video.dec_err", int(m.group(2)) if m else None)
    emit("video.frames", int(m.group(3)) if m else None)
    emit("video.enc_ok", int(m.group(4)) if m else None)
    emit("video.enc_err", int(m.group(5)) if m else None)
    emit("video.enc_frames", int(m.group(6)) if m else None)
    emit("video.zc_hits", int(m.group(7)) if m else None)
elif service == "Sm8750AirLinkController":
    emit("airlink.state", choice("Sm8750AirLinkState", {
        "ready", "awdl0-active", "missing-mac-address", "work-queue-unavailable",
        "corecapture-unavailable", "apple-start-failed", "missing-controller-resources",
        "medium-unavailable", "shadow-infra-init-failed", "shadow-infra-attach-failed",
        "create-event-source-failed", "radio-handoff-register-failed"
    }))
    emit("airlink.aw_fix", boolean("Sm8750AirLinkAwFix"))
    med_pub = boolean("Sm8750AirLinkMediumPublished")
    sel_med = string("IOSelectedMedium")
    med_state = None
    if med_pub is True or sel_med in ("00000080", "80"):
        med_state = "wifi-auto"
    elif sel_med == "":
        med_state = "empty"
    elif sel_med is not None:
        med_state = "set"
    emit("airlink.medium", med_state)
elif service == "Sm8750AirLinkInterface":
    aw = string("Sm8750AirLinkAwHealth") or ""
    pm = re.search(r"\bphase=(idle|active|suspended|draining|quiesced)\b", aw)
    rm = re.search(r"\brec=([0-9]+)\b", aw)
    qm = re.search(r"\bquiesce=([0-9]+)\b", aw)
    emit("airlink.aw_phase", pm.group(1) if pm else None)
    emit("airlink.aw_recoveries", int(rm.group(1)) if rm else None)
    emit("airlink.aw_quiesces", int(qm.group(1)) if qm else None)

print("\n".join(lines))
' "$service" "$clock" "$mode"
}

normalize_service() {
  local service="$1" mode="${2:-basic}" snapshot clock=unknown
  # Read through EOF without stripping newlines or silently discarding NULs.
  if IFS= read -r -d '' snapshot; then
    return 1
  fi
  if [ "$service" = BaldurPower ] && [ -n "$snapshot" ]; then
    clock="$(normalize_uptime_ms 2>/dev/null)" || clock=unknown
  fi

  {
    if [ -n "$snapshot" ]; then
      printf '%s' "$snapshot" | validated_plist
    fi
  } | parse_plist_fields "$service" "$clock" "$mode"
}

collect_service() (
  set -o pipefail
  local fields mode="${2:-basic}"
  if fields="$(read_service "$1" | normalize_service "$1" "$mode")"; then
    printf '%s\n' "$fields"
  else
    normalize_service "$1" "$mode" </dev/null
  fi
) 2>/dev/null

normalize_wifi_ps() (
  set -o pipefail
  local value
  read_wifi_ps | {
    if IFS= read -r -d '' value; then
      exit 1
    fi
    case "$value" in
      0|$'0\n') printf '0' ;;
      1|$'1\n') printf '1' ;;
      *) exit 1 ;;
    esac
  }
)

normalize_uint_output() {
  local value="$1"
  value="${value%$'\n'}"
  if [[ "$value" =~ ^(0|[1-9][0-9]{0,9})$ ]]; then
    printf '%s' "$value"
  else
    printf 'unknown'
  fi
}

collect_host_health_signatures() {
  local diag_dir="${BALDUR_DOCTOR_DIAG_DIR:-/Library/Logs/DiagnosticReports}"
  local cc_dir="${BALDUR_DOCTOR_CC_WIFI_DIR:-/Library/Logs/CrashReporter/CoreCapture/WiFi}"
  local pen_log="${BALDUR_DOCTOR_PEN_LOG:-/var/log/baldur-pen-bridge.log}"
  local bt_log="${BALDUR_DOCTOR_BT_LOG:-}"
  local nm_log="${BALDUR_DOCTOR_NM_LOG:-}"

  /usr/bin/perl -e '
    use strict;
    use warnings;

    my ($diag_dir, $cc_dir, $pen_log, $bt_log, $nm_log) = @ARGV;

    sub count_diag {
      my ($dir) = @_;
      return ("unknown", "unknown", "unknown") unless defined($dir) && -d $dir;
      my ($stalls, $mtl, $mact) = (0, 0, 0);
      for my $sub ($dir, "$dir/Retired") {
        next unless -d $sub;
        opendir(my $dh, $sub) or next;
        while (my $name = readdir($dh)) {
          next if $name eq "." || $name eq ".." || $name =~ /\.core_analytics\z/;
          if ($name =~ /\Ashutdown_stall/ || $name =~ /\.shutdownStall\z/) {
            $stalls++;
          } elsif ($name =~ /\AMTLAssetUpgraderD/ && $name =~ /\.(?:ips|crash|diag|spin)\z/) {
            $mtl++;
          } elsif ($name =~ /\Amobileactivationd/ && $name =~ /\.(?:ips|crash|diag|spin)\z/) {
            $mact++;
          }
        }
        closedir($dh);
      }
      return ($stalls, $mtl, $mact);
    }

    sub count_cc_awdl {
      my ($dir) = @_;
      return "unknown" unless defined($dir) && -d $dir;
      my $n = 0;
      opendir(my $dh, $dir) or return "unknown";
      while (my $name = readdir($dh)) {
        next if $name eq "." || $name eq "..";
        $n++ if index($name, "AWDL AW Start events missing") >= 0;
      }
      closedir($dh);
      return $n;
    }

    sub check_pen_tcc {
      my ($path) = @_;
      return "unknown" unless defined($path) && -f $path && !-l $path;
      open(my $fh, "<", $path) or return "unknown";
      my ($denied, $ready) = (0, 0);
      while (my $line = <$fh>) {
        $denied = 1 if index($line, "Missing kTCCServicePostEvent") >= 0;
        $ready = 1 if index($line, "BALDUR_PEN_BRIDGE_READY") >= 0;
      }
      close($fh);
      return $denied ? "denied" : ($ready ? "ok" : "unknown");
    }

    sub count_regex_in_file {
      my ($path, $re) = @_;
      return "unknown" unless defined($path) && length($path) && -f $path && !-l $path;
      open(my $fh, "<", $path) or return "unknown";
      my $n = 0;
      while (my $line = <$fh>) {
        $n++ if $line =~ $re;
      }
      close($fh);
      return $n;
    }

    my ($stalls, $mtl, $mact) = count_diag($diag_dir);
    my $cc_awdl = count_cc_awdl($cc_dir);
    my $pen_tcc = check_pen_tcc($pen_log);
    my $bt_err = count_regex_in_file($bt_log, qr/0xfce9/i);
    my $nm_dir0 = count_regex_in_file($nm_log, qr/nmv2-air-cache[^\n]*\bdir=0\b/);

    print "airlink.cc_aw_missing_dumps=$cc_awdl\n";
    print "bt.vsc_0xfce9_errors=$bt_err\n";
    print "diag.shutdown_stalls=$stalls\n";
    print "diag.mtl_asset_upgrader_crashes=$mtl\n";
    print "diag.mobileactivationd_crashes=$mact\n";
    print "diag.nmv2_air_cache_dir0=$nm_dir0\n";
    print "diag.pen_bridge_tcc=$pen_tcc\n";
  ' -- "$diag_dir" "$cc_dir" "$pen_log" "$bt_log" "$nm_log" 2>/dev/null
}

generate_report() {
  local mode="${1:-basic}" service wifi
  if [ "${BALDUR_DOCTOR_BASIC:-0}" = "1" ]; then
    mode="basic"
  fi

  for service in AGXAccelerator BaldurPower AppleSmartBattery BaldurPanel; do
    collect_service "$service" "$mode" || return 1
  done
  wifi="$(normalize_wifi_ps)" || wifi=unknown
  printf 'wifi.ps_requested=%s\n' "$wifi"
  for service in Sm8750Thermal Sm8750Dp; do
    collect_service "$service" "$mode" || return 1
  done

  if [ "$mode" = "extended" ]; then
    for service in NativeGopDisplay Sm8750Video Sm8750AirLinkController Sm8750AirLinkInterface; do
      collect_service "$service" "$mode" || return 1
    done
    collect_host_health_signatures || return 1
  fi
}

format_report_json() {
  local mode="$1"
  /usr/bin/python3 -c '
import json
import re
import sys

mode = sys.argv[1]
fields = {}
for raw in sys.stdin.read().splitlines():
    if "=" not in raw:
        continue
    k, v = raw.split("=", 1)
    if v == "true":
        fields[k] = True
    elif v == "false":
        fields[k] = False
    elif re.fullmatch(r"-?(?:0|[1-9][0-9]*)", v):
        fields[k] = int(v)
    else:
        fields[k] = v
print(json.dumps({"schema": "baldur-doctor/v2", "mode": mode, "fields": fields}, indent=2, sort_keys=True))
' "$mode"
}

default_bundle_path() {
  local stamp
  stamp="$(/bin/date '+%Y%m%d-%H%M%S')" || return 1
  [[ "$stamp" =~ ^[0-9]{8}-[0-9]{6}$ ]] || return 1
  printf '/tmp/baldur-doctor-%s.tar.gz\n' "$stamp"
}

canonical_archive() (
  set -o pipefail
  unset GZIP
  # Write exactly one USTAR header, one payload, and two end-of-archive blocks.
  /usr/bin/perl -T -e '
    use strict;
    use warnings;
    binmode STDIN;
    binmode STDOUT;
    local $/;
    my $report = <STDIN>;
    exit 1 unless defined($report) && length($report) > 0;
    my $size = length($report);

    my $header = pack("a100 a8 a8 a8 a12 a12 a8 a1 a100 a6 a2 a32 a32 a8 a8 a155 a12",
        "report.txt", "0000600", "0000000", "0000000",
        sprintf("%011o", $size), "00000000000", " " x 8, "0", "",
        "ustar", "00", "", "", "0000000", "0000000", "", "");
    substr($header, 148, 8) = sprintf("%06o\0 ", unpack("%32C*", $header));
    print $header, $report, "\0" x ((512 - $size % 512) % 512 + 1024)
        or exit 1;
    close STDOUT or exit 1;
  ' | /usr/bin/gzip -n -c
)

create_archive() {
  canonical_archive < "$1" > "$2"
}

regular_archive() {
  /usr/bin/perl -T -MFcntl=:mode -e '
    my @info = lstat($ARGV[0]);
    exit(!(@info && S_ISREG($info[2]) && $info[3] == 1));
  ' -- "$1"
}

check_destination() {
  /usr/bin/perl -T -MErrno=ENOENT -MFcntl=:mode -e '
    my @info = lstat($ARGV[0]);
    exit(@info ? !(S_ISREG($info[2]) && $info[3] == 1) : $! != ENOENT);
  ' -- "$1"
}

publish_archive() {
  /usr/bin/perl -T -MErrno=ENOENT -MFcntl=:mode -e '
    my ($source, $dest) = map { /\A([^\0]+)\z/ ? $1 : exit 1 } @ARGV;
    my @source = lstat($source);
    exit 1 unless @source && S_ISREG($source[2]) && $source[3] == 1;
    my @dest = lstat($dest);
    exit 1 if @dest ? !(S_ISREG($dest[2]) && $dest[3] == 1) : $! != ENOENT;
    exit(!rename($source, $dest));
  ' -- "$1" "$2"
}

check_directory() {
  /usr/bin/perl -T -MCwd=getcwd -e '
    my $dir = $ARGV[0];
    $dir = getcwd() . "/" . $dir unless $dir =~ m{^/};
    my $current = "";
    for my $component (split m{/+}, $dir) {
        next if $component eq "" || $component eq ".";
        if ($component eq "..") {
            $current =~ s{/[^/]+\z}{};
            next;
        }
        $current .= "/" . $component;
        if (-l $current) {
            # Darwin provides these standard aliases for real system directories.
            my $target = readlink($current);
            exit 1 unless ($current eq "/tmp" || $current eq "/var") &&
                defined($target) && ($target eq "private$current" || $target eq "/private$current");
            $current = "/private$current";
        }
        exit 1 unless -d $current;
    }
  ' -- "$1"
}

bundle_report() (
  set -o pipefail
  umask 077
  unset CDPATH
  local destination="$1" report="$2" directory leaf staging
  case "$destination" in
    */*) directory="${destination%/*}"; leaf="${destination##*/}"; directory="${directory:-/}" ;;
    *) directory=.; leaf="$destination" ;;
  esac
  case "$leaf" in ''|.|..) return 1 ;; esac

  # Keep all subsequent relative operations rooted in the destination directory.
  check_directory "$directory" && cd -P -- "$directory" || return 1
  destination="./$leaf"
  check_destination "$destination" || return 1
  staging="$(/usr/bin/mktemp -d ./.baldur-doctor.XXXXXXXX)" || return 1
  trap '/bin/rm -rf -- "$staging"' EXIT
  trap 'exit 1' HUP INT TERM

  printf '%s\n' "$report" > "$staging/report.txt" &&
    create_archive "$staging/report.txt" "$staging/archive.tar.gz" &&
    regular_archive "$staging/archive.tar.gz" &&
    printf '%s\n' "$report" | canonical_archive | /usr/bin/cmp -s "$staging/archive.tar.gz" - &&
    publish_archive "$staging/archive.tar.gz" "$destination"
)

main() (
  export PATH="/usr/bin:/bin:/usr/sbin:/sbin"
  export LC_ALL=C
  local mode="basic" want_json=0 want_bundle=0 bundle_path="" report default_path=0

  if [ "${BALDUR_DOCTOR_EXTENDED:-0}" = "1" ]; then
    mode="extended"
  fi

  while [ "$#" -gt 0 ]; do
    case "$1" in
      -h|--help)
        if [ "$want_json" -eq 0 ] && [ "$want_bundle" -eq 0 ] && [ "$mode" = "basic" ] && [ "$#" -eq 1 ]; then
          printf 'Usage: baldur-doctor.sh [--bundle [OUT.tar.gz]]\n'
          return 0
        fi
        printf 'Usage: baldur-doctor.sh [--bundle [OUT.tar.gz]]\n' >&2
        return 2
        ;;
      --extended|--health)
        mode="extended"
        shift
        ;;
      --basic)
        mode="basic"
        shift
        ;;
      --json)
        want_json=1
        shift
        ;;
      --bundle)
        if [ "$want_bundle" -eq 1 ]; then
          printf 'Usage: baldur-doctor.sh [--bundle [OUT.tar.gz]]\n' >&2
          return 2
        fi
        want_bundle=1
        shift
        if [ "$#" -gt 0 ]; then
          case "$1" in
            --extended|--health|--basic|--json)
              ;;
            -*|'')
              printf 'Usage: baldur-doctor.sh [--bundle [OUT.tar.gz]]\n' >&2
              return 2
              ;;
            *)
              bundle_path="$1"
              shift
              ;;
          esac
        fi
        ;;
      *)
        printf 'Usage: baldur-doctor.sh [--bundle [OUT.tar.gz]]\n' >&2
        return 2
        ;;
    esac
  done

  if [ "${BALDUR_DOCTOR_BASIC:-0}" = "1" ]; then
    mode="basic"
  fi

  if [ "$want_bundle" -eq 1 ]; then
    if [ "$want_json" -eq 1 ]; then
      printf 'Usage: baldur-doctor.sh [--bundle [OUT.tar.gz]]\n' >&2
      return 2
    fi
    if [ -z "$bundle_path" ]; then
      default_path=1
      if ! bundle_path="$(default_bundle_path 2>/dev/null)"; then
        printf 'Diagnostic bundle failed.\n' >&2
        return 1
      fi
    fi
    if ! report="$(generate_report "$mode" 2>/dev/null)" ||
       ! bundle_report "$bundle_path" "$report" >/dev/null 2>&1; then
      printf 'Diagnostic bundle failed.\n' >&2
      return 1
    fi
    printf '%s\n' "$report"
    printf 'Sanitized diagnostic bundle saved.\n'
    if [ "$default_path" -eq 1 ] &&
       [[ "$bundle_path" =~ ^/tmp/baldur-doctor-[0-9]{8}-[0-9]{6}\.tar\.gz$ ]]; then
      printf 'Bundle path %s\n' "$bundle_path"
    fi
    return 0
  fi

  if ! report="$(generate_report "$mode" 2>/dev/null)"; then
    printf 'Diagnostic report failed.\n' >&2
    return 1
  fi
  if [ "$want_json" -eq 1 ]; then
    printf '%s\n' "$report" | format_report_json "$mode" || {
      printf 'Diagnostic report failed.\n' >&2
      return 1
    }
    return 0
  fi
  printf '%s\n' "$report"
  return 0
)

if [ "${BASH_SOURCE[0]}" = "$0" ]; then
  main "$@"
fi
