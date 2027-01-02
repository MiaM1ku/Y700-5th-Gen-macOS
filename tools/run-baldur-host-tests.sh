#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run self-contained Baldur driver C++ host unit tests under ASan + UBSan + -Werror.
# Designed for both local macOS/Linux verification and GitHub Actions CI.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
XNU_KIT="$ROOT/xnu-kit"
CXX="${CXX:-c++}"
OUT="$(mktemp -d)"
export ROOT CXX OUT
trap 'rm -rf "$OUT"' EXIT

cd "$XNU_KIT"

PASS=0
run_test() {
  local name="$1"
  shift
  echo "=== [host-test] $name ==="
  "$@"
  PASS=$((PASS + 1))
}

# 1. GPU (SM8850 Adreno 840v2 OPPs, bus, ACD, TSENS5, DCVS/BW-DCVS, FNC1 ABI v2, GL surface)
run_test "baldur-gpu-sm8850" bash -c '
  "$CXX" -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/soc/gpu/BaldurGpu -Idrivers/soc/gpu \
    drivers/soc/gpu/tests/baldur-gpu-sm8850.cpp -o "$OUT/t_gpu"
  "$OUT/t_gpu"
'

# 2. Bluetooth (WCN7860 Broadcom VSCs, Extended LE translation, AirDrop BLE, A2DP/SCO)
run_test "bluetooth-hci-shim" bash -c '
  "$CXX" -std=c++17 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/soc/bluetooth \
    drivers/soc/bluetooth/tests/hci_shim.cpp -o "$OUT/t_bt"
  "$OUT/t_bt"
'

# 3. Hardware backlight (AW99706A)
run_test "baldur-backlight" bash -c '
  "$CXX" -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/board/baldur/backlight \
    drivers/board/baldur/backlight/tests/backlight.cpp -o "$OUT/t_bl"
  "$OUT/t_bl"
'

# 4. UFS storage (root partition, sleep clocks, async queue, and optional AHIT encoder)
run_test "ufs-root-publication" bash -c '
  "$CXX" -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/soc/ufs \
    drivers/soc/ufs/tests/root_publication.cpp -o "$OUT/t_ufs_pub"
  "$OUT/t_ufs_pub"
'
run_test "ufs-sleep-clocks" bash -c '
  "$CXX" -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/soc/ufs \
    drivers/soc/ufs/tests/sleep_clocks.cpp -o "$OUT/t_ufs_clk"
  "$OUT/t_ufs_clk"
'
run_test "ufs-async-queue" bash -c '
  ! grep -q "NATIVE_UFS_POLL_ONLY=1" tools/build-support/drivers.py
  "$CXX" -std=c++17 -O1 -Wall -Wextra -Werror -pthread -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/soc/ufs \
    drivers/soc/ufs/tests/async_queue.cpp -o "$OUT/t_ufs_aq"
  "$OUT/t_ufs_aq"
'
if [ -f drivers/soc/ufs/tests/root_power_ahit.cpp ]; then
  run_test "ufs-root-power-ahit" bash -c '
    "$CXX" -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
      -Idrivers/soc/ufs \
      drivers/soc/ufs/tests/root_power_ahit.cpp -o "$OUT/t_ufs_ahit"
    "$OUT/t_ufs_ahit"
  '
fi

# 5. USB DWC3 gadget, CDC-NCM, QMP Combo PHY v8, and optional USB30 cold-boot guard
run_test "usb-acm-rx" bash -c '
  "$CXX" -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/soc/usb/Sm8750Dwc3 \
    drivers/soc/usb/Sm8750Dwc3/tests/usb_gadget_host.cpp -o "$OUT/t_usb_gadget"
  "$OUT/t_usb_gadget"
'
run_test "qmp-usb3-phy" bash -c '
  "$CXX" -std=c++20 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/soc/usb/Sm8750Dwc3 \
    drivers/soc/usb/Sm8750Dwc3/tests/qmp_usb3_phy_host.cpp -o "$OUT/t_qmp_usb3"
  "$OUT/t_qmp_usb3"
'
if [ -f drivers/soc/usb/host/Sm8750UsbHost/tests/baldur_usb30_cold_host.cpp ]; then
  run_test "usb-host-baldur-cold" bash -c '
    "$CXX" -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
      -Idrivers/soc/usb/host/Sm8750UsbHost -Idrivers/soc/usb/Sm8750Dwc3 \
      drivers/soc/usb/host/Sm8750UsbHost/tests/baldur_usb30_cold_host.cpp -o "$OUT/t_usb_cold"
    "$OUT/t_usb_cold"
  '
fi
if [ -f drivers/soc/usb/host/tests/baldur_host_sleep.cpp ]; then
  run_test "baldur-usbhost-sleep" bash -c '
    "$CXX" -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
      -Idrivers/soc/usb/host/Sm8750UsbHost \
      drivers/soc/usb/host/tests/baldur_host_sleep.cpp -o "$OUT/t_usb_sleep"
    "$OUT/t_usb_sleep"
  '
fi

# 6. SMMU stage-1 DRAM map & common log formatter
run_test "smmu-dram-stage1" bash -c '
  "$CXX" -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/common/smmu \
    drivers/common/smmu/tests/dram_stage1.cpp -o "$OUT/t_smmu"
  "$OUT/t_smmu"
'
run_test "common-log-line" bash -c '
  "$CXX" -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/common/log \
    drivers/common/log/tests/log_line.cpp -o "$OUT/t_log"
  "$OUT/t_log"
'

# 7. DisplayPort D0/D1/D2/D6 (including 10-bit RGB) + WCD port + PHY table generator
run_test "dp-d0" bash -c '
  python3 drivers/soc/dp/dp-phy-tables.py header drivers/soc/dp "$OUT/DpQmpTables.h"
  "$CXX" -std=c++20 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/soc/dp -Idrivers/common/include -I"$OUT" \
    drivers/soc/dp/tests/dp_d0_host.cpp -o "$OUT/t_dp"
  "$OUT/t_dp"
'
run_test "dp-wcd-port" bash -c '
  "$CXX" -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/soc/dp \
    drivers/soc/dp/tests/wcd_port.cpp -o "$OUT/t_dp_wcd"
  "$OUT/t_dp_wcd"
'

# 8. Display panel sleep (BaldurPanel)
if [ -f drivers/soc/display/BaldurPanel/tests/panel-sleep.cpp ]; then
  run_test "baldur-panel-sleep" bash -c '
    "$CXX" -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
      drivers/soc/display/BaldurPanel/tests/panel-sleep.cpp -o "$OUT/t_panel_sleep"
    "$OUT/t_panel_sleep"
  '
fi

# 9. Thermal envelope & governor model (Sm8750Thermal)
run_test "thermal-envelope-governor" bash -c '
  "$CXX" -std=c++17 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/soc/thermal \
    drivers/soc/thermal/tests/envelope_governor.cpp -o "$OUT/t_therm_env"
  "$OUT/t_therm_env"
  "$CXX" -std=c++17 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/soc/thermal \
    drivers/soc/thermal/governor-model.cpp -o "$OUT/t_therm_gov"
  "$OUT/t_therm_gov" >/dev/null
'

# 10. Userland power & refresh-rate policy unit tests
if [ -f "$ROOT/tools/baldur-power-policy/tests/test_hz_policy.cpp" ]; then
  run_test "baldur-power-policy-hz" bash -c '
    "$CXX" -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
      "$ROOT/tools/baldur-power-policy/tests/test_hz_policy.cpp" -o "$OUT/t_hz_policy"
    "$OUT/t_hz_policy"
  '
fi
if [ -f "$ROOT/tools/baldur-power-policy/tests/test_power_policy.cpp" ]; then
  run_test "baldur-power-policy-daemon" bash -c '
    "$CXX" -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
      "$ROOT/tools/baldur-power-policy/tests/test_power_policy.cpp" -o "$OUT/t_pwr_policy"
    "$OUT/t_pwr_policy"
  '
fi

# 11. Recently added PR #47 / #58–#61 driver host tests & tooling tests
if [ -f drivers/common/platform/tests/physical_memory_host.cpp ]; then
  run_test "platform-physical-memory" bash -c '
    "$CXX" -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
      -Idrivers/common/platform \
      drivers/common/platform/tests/physical_memory_host.cpp -o "$OUT/t_phys_mem"
    "$OUT/t_phys_mem"
  '
fi
if [ -f drivers/soc/audio/tests/audio_sleep_guard_host.cpp ]; then
  run_test "audio-sleep-guard" bash -c '
    "$CXX" -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
      -Idrivers/soc/audio \
      drivers/soc/audio/tests/audio_sleep_guard_host.cpp -o "$OUT/t_audio_sleep"
    "$OUT/t_audio_sleep"
  '
fi
if [ -f drivers/soc/audio/tests/audio_idle_guard_host.cpp ]; then
  run_test "audio-idle-guard" bash -c '
    "$CXX" -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
      -Idrivers/soc/audio \
      drivers/soc/audio/tests/audio_idle_guard_host.cpp -o "$OUT/t_audio_idle"
    "$OUT/t_audio_idle"
  '
fi
if [ -f drivers/soc/audio/tests/audio_channel_swap_host.cpp ]; then
  run_test "audio-channel-swap" bash -c '
    "$CXX" -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
      -Idrivers/soc/audio \
      drivers/soc/audio/tests/audio_channel_swap_host.cpp -o "$OUT/t_audio_swap"
    "$OUT/t_audio_swap"
  '
fi
if [ -f drivers/soc/display/BaldurPanel/tests/panel_health_watch_host.cpp ]; then
  run_test "baldur-panel-health-watch" bash -c '
    "$CXX" -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
      -Idrivers/soc/display/BaldurPanel \
      drivers/soc/display/BaldurPanel/tests/panel_health_watch_host.cpp -o "$OUT/t_panel_watch"
    "$OUT/t_panel_watch"
  '
fi
if [ -f drivers/soc/display/NativeGopDisplay/tests/display_orient_plan_host.cpp ]; then
  run_test "display-orient-plan" bash -c '
    "$CXX" -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
      -Idrivers/soc/display/NativeGopDisplay \
      drivers/soc/display/NativeGopDisplay/tests/display_orient_plan_host.cpp -o "$OUT/t_disp_orient"
    "$OUT/t_disp_orient"
  '
fi
if [ -f "$ROOT/tools/tests/test_repack_baldur_boot.py" ]; then
  run_test "repack-baldur-boot" python3 "$ROOT/tools/tests/test_repack_baldur_boot.py"
fi
if [ -f "$ROOT/tools/baldur-boot-gui/tests/test_prefs.sh" ]; then
  run_test "baldur-boot-gui-prefs" sh "$ROOT/tools/baldur-boot-gui/tests/test_prefs.sh"
fi
if [ -f "$ROOT/tools/baldur-osk/tests/baldur_osk_core_test.c" ]; then
  run_test "baldur-osk-core" bash -c '
    "${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
      -I"$ROOT/tools/baldur-osk" \
      "$ROOT/tools/baldur-osk/tests/baldur_osk_core_test.c" -lm -o "$OUT/t_osk_core"
    "$OUT/t_osk_core"
  '
fi
run_test "baldur-osk-power-wake" bash -c '
  "$CXX" -std=c++20 -Wall -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I"$ROOT/tools/baldur-osk" -Idrivers/board/baldur/input/BaldurButtons \
    "$ROOT/tools/baldur-osk/tests/power_wake_test.cpp" -o "$OUT/t_osk_power_wake"
  "$OUT/t_osk_power_wake"
'
if [ -f "$ROOT/tools/baldur-pen/tests/pen_bridge_host.c" ]; then
  run_test "baldur-pen-bridge" bash -c '
    "${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
      -I"$ROOT/tools/baldur-pen" \
      "$ROOT/tools/baldur-pen/tests/pen_bridge_host.c" -lm -o "$OUT/t_pen_bridge"
    "$OUT/t_pen_bridge"
  '
fi
if [ -f drivers/soc/thermal/tests/smc_temp.cpp ]; then
  run_test "smc-temp-bridge" bash -c '
    "$CXX" -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
      -Idrivers/soc/thermal -Idrivers/common/include \
      drivers/soc/thermal/tests/smc_temp.cpp -o "$OUT/t_smc_temp"
    "$OUT/t_smc_temp"
  '
fi
if [ -f drivers/soc/thermal/tests/channels.cpp ]; then
  run_test "thermal-pmic-adc-channels" bash -c '
    python3 drivers/soc/thermal/board-header.py boards/baldur/board.toml "$OUT/BaldurThermalConnectors.h"
    "$CXX" -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
      -I"$OUT" -Idrivers/soc/thermal -Idrivers/common/include \
      drivers/soc/thermal/tests/channels.cpp -o "$OUT/t_thermal_channels"
    "$OUT/t_thermal_channels"
  '
fi

# 12. v0.3.0 Sandboxed Video Service, UFS Coherent DMA, DP Zero-Copy/Clock/Audio, Peripherals & Core Driver Suites
run_test "baldur-video-service-plist" python3 userland/baldur-video-service/tests/test_video_service.py
run_test "baldur-video-service-factory" bash -c '
  "${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Wshadow -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    userland/baldur-video-service/tests/service_factory_host.c -o "$OUT/t_video_svc"
  "$OUT/t_video_svc"
'
run_test "ufs-coherent-dma" bash -c '
  "$CXX" -std=c++17 -O1 -Wall -Wextra -Werror -Wno-unused-function -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/soc/ufs \
    drivers/soc/ufs/tests/coherent_dma_host.cpp -o "$OUT/t_ufs_coh"
  "$OUT/t_ufs_coh"
'
run_test "dp-baldur-engine" bash -c '
  python3 drivers/soc/dp/dp-phy-tables.py header drivers/soc/dp "$OUT/DpQmpTables.h"
  "$CXX" -std=c++20 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/soc/dp -Idrivers/common/include -I"$OUT" \
    drivers/soc/dp/tests/baldur_dp_host.cpp drivers/common/smmu/Sm8750SmmuLock.cpp -o "$OUT/t_baldur_dp"
  "$OUT/t_baldur_dp"
'
run_test "dp-direct-smmu" bash -c '
  python3 drivers/soc/dp/dp-phy-tables.py header drivers/soc/dp "$OUT/DpQmpTables.h"
  "$CXX" -std=c++20 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/soc/dp -Idrivers/common/include -I"$OUT" \
    drivers/soc/dp/tests/dp_direct_smmu_host.cpp drivers/common/smmu/Sm8750SmmuLock.cpp -o "$OUT/t_dp_direct"
  "$OUT/t_dp_direct"
'
run_test "dp-clock" bash -c '
  "$CXX" -std=c++20 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/soc/dp -Idrivers/common/include \
    drivers/soc/dp/tests/dp_clock_host.cpp -o "$OUT/t_dp_clock"
  "$OUT/t_dp_clock"
'
run_test "dp-sound" bash -c '
  "$CXX" -std=c++20 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/soc/audio -Idrivers/soc/dp -Idrivers/common/include \
    drivers/soc/audio/tests/dp_sound_host.cpp -o "$OUT/t_dp_sound"
  "$OUT/t_dp_sound"
'
run_test "baldur-ring" bash -c '
  "$CXX" -std=c++20 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/board/baldur/ring -Idrivers/common/include \
    drivers/board/baldur/ring/tests/ring_host.cpp -o "$OUT/t_ring"
  "$OUT/t_ring"
'
run_test "baldur-haptics" bash -c '
  "${CC:-cc}" -std=c11 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -c drivers/board/baldur/haptics/GeniI2c.c -o "$OUT/geni_i2c.o"
  "$CXX" -std=c++20 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/board/baldur/haptics \
    drivers/board/baldur/haptics/tests/haptics_host.cpp "$OUT/geni_i2c.o" -o "$OUT/t_haptics"
  "$OUT/t_haptics"
'
run_test "audio-speaker-effect-7biquad" bash -c '
  "$CXX" -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/soc/audio/hal drivers/soc/audio/tests/speaker_effect_host.cpp -lm -o "$OUT/t_spk"
  "$OUT/t_spk"
'
run_test "power-pon-log" bash -c '
  "$CXX" -std=c++20 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/soc/power drivers/soc/power/tests/pon_log.cpp -o "$OUT/t_pon"
  "$OUT/t_pon"
'
run_test "video-load" bash -c '
  python3 drivers/soc/video/video-pin.py boards/baldur/board.toml pins/vendor-firmware.lock.toml "$OUT/BaldurVideoBoard.h"
  "$CXX" -std=c++20 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I"$OUT" -Idrivers/soc/video -Idrivers/soc/video/vt \
    drivers/soc/video/tests/load_host.cpp -o "$OUT/t_video_load"
  "$OUT/t_video_load"
'
run_test "video-enc" bash -c '
  set -euo pipefail
  python3 drivers/soc/video/video-pin.py boards/baldur/board.toml pins/vendor-firmware.lock.toml "$OUT/BaldurVideoBoard.h"
  "$CXX" -std=c++20 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I"$OUT" -Idrivers/soc/video \
    drivers/soc/video/tests/enc_host.cpp -o "$OUT/t_video_enc"
  "$OUT/t_video_enc"
'
run_test "power-reserve" bash -c '
  "$CXX" -std=c++17 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/soc/power \
    drivers/soc/power/tests/reserve.cpp -o "$OUT/t_power_reserve"
  "$OUT/t_power_reserve"
'
run_test "policy-host" bash -c '
  "$CXX" -std=c++20 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/common/policy/Sm8750Policy -Idrivers/soc/thermal \
    drivers/common/policy/Sm8750Policy/tests/policy_host.cpp -o "$OUT/t_policy"
  "$OUT/t_policy"
'
run_test "wifi-sae" bash -c '
  "${CC:-cc}" -std=c11 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    userland/wifi-services/sm8750-wifi-supplicant/tests/sae_host.c -o "$OUT/t_wifi_sae"
  "$OUT/t_wifi_sae"
'
run_test "ramblock-persist-tail-grow" bash -c '
  "$CXX" -std=c++17 -O1 -Wall -Wextra -Werror -Wno-unused-function -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/common/ramblock \
    drivers/common/ramblock/tests/persist_tail_grow.cpp -o "$OUT/t_ramblock_grow"
  "$OUT/t_ramblock_grow"
'
run_test "ramblock-persist-writeback" bash -c '
  "$CXX" -std=c++17 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/common/ramblock \
    drivers/common/ramblock/tests/persist_writeback.cpp -o "$OUT/t_ramblock_wb"
  "$OUT/t_ramblock_wb"
'
run_test "ramblock-data-unmap" bash -c '
  "$CXX" -std=c++17 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/common/ramblock \
    drivers/common/ramblock/tests/data-unmap.cpp -o "$OUT/t_ramblock_unmap"
  "$OUT/t_ramblock_unmap"
'
run_test "baldur-touch-wake" bash -c '
  "$CXX" -std=c++17 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/board/baldur/touch \
    drivers/board/baldur/touch/tests/wake.cpp -o "$OUT/t_touch_wake"
  "$OUT/t_touch_wake"
'
run_test "baldur-touch-dt2w" bash -c '
  "$CXX" -std=c++17 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Idrivers/board/baldur/touch \
    drivers/board/baldur/touch/tests/dt2w_host.cpp -o "$OUT/t_touch_dt2w"
  "$OUT/t_touch_dt2w"
'
run_test "baldur-s2idle-touch-pdc" bash -c '
  python3 - kernel/patches/xnu-12377.121.6/local/baldur-s2idle-touch-dt2w.patch "$OUT/baldur_touch_dt2w.h" <<"PY"
import pathlib, sys
src = pathlib.Path(sys.argv[1]).read_text(encoding="utf-8").splitlines()
out, taking = [], False
for line in src:
    if line.startswith("+++ b/osfmk/arm64/baldur_touch_dt2w.h"):
        taking = True
        continue
    if taking and line.startswith("diff --git "):
        break
    if taking and line.startswith("+") and not line.startswith("+++"):
        out.append(line[1:])
assert out, "failed to extract baldur_touch_dt2w.h from patch"
pathlib.Path(sys.argv[2]).write_text("\n".join(out) + "\n", encoding="utf-8")
PY
  "$CXX" -std=c++17 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I"$OUT" -Idrivers/board/baldur/touch \
    drivers/board/baldur/touch/tests/s2idle_pdc_host.cpp -o "$OUT/t_touch_s2idle_pdc"
  "$OUT/t_touch_s2idle_pdc"
'

echo "ALL $PASS BALDUR HOST UNIT TESTS PASSED."
