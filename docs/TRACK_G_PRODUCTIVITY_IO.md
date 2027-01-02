# Track G: Productivity & Work Software I/O Optimization (`baldur` / TB-323FU)

Branch: `opt/track-g-prod-io` (based on `v0.3.8` / `origin/main` = `08d805e`).

This track targets developer, office, conferencing, and media-workflow responsiveness on Lenovo Legion Tab Y700 5th Gen (`TB-323FU` / SM8850 / `baldur`) across four subsystems, with zero file overlap against open upstream PRs (`#74`–`#117`, specifically avoiding `#105`, `#109`, and `#114`).

## 1. Evidence & Root Causes

| Area | Telemetry / Upstream Evidence | Root Cause | Track G Fix |
| :--- | :--- | :--- | :--- |
| **G1: UFS 4.1 IRQ & QoS** | AsterPad `02-ufs-queue.patch`; heavy APFS bursts (`git`, `clang`, `mds_stores`) | `UfsAsyncEngine::Deliveries` allocated `UfsAsyncCompletion calls[32]` (~1,288 B) directly on the primary IRQ stack; `checkTimeouts()` triggered host reset even if a doorbell had already completed; `UfsCpuQos` had no continuous burst hold cap or `native-ufs-qos=0` opt-out. | Moved `FailedCalls` off the IRQ stack (`sizeof(Deliveries)` 1,800 B -> **516 B**, saving **1,288 B**), marked `finishRecovery()` `noinline` with 32-bit `prep` bitmask, reaped completed doorbells before timeout recovery, and added bounded burst hold cap (`250 ms`), underflow guard, and `native-ufs-qos=0` opt-out. |
| **G2: Audio PCM Rounding** | AsterPad `01-pcm-rounding.patch` (upstream `#793`) | `baldur_output_scale_sample()` used truncating division toward zero, silencing quiet samples (e.g. `+/-400` at 6% volume -> `0`) and adding asymmetric quantization distortion during voice calls and low-volume playback. | Symmetric nearest-integer fixed-point rounding (`product +/- half`) with gain clamping and `baldur-audio-pcm-round=0` opt-out; verified 0-LSB error across all `101 x 65,536 = 6,619,136` `(percent, sample)` pairs. |
| **G3: Iris VPU 4.0 Buffers & Zero-Copy** | Linux `tb323fu` patch `0255`; live `ioreg.txt` `Sm8750Video` `dec=21/0 frames=6399 enc=4/0 enc-frames=1971 zc-hits=0` | 1) Iris VPU 4.0 allocated AV1 IBC `BUF_PARTIAL` on H.264/HEVC/VP9 sessions (**66,670,592 B** wasted at 8K, **16,818,176 B** at 4K). 2) `zerocopy::Slots::reset()` wiped `hits`/`misses`/`evictions` inside `unbindAllExternalBuffers()` **before** `Sm8750Video.cpp:1690` accumulated `gVideoStats.zcHits`, forcing `zc-hits=0`; `DirectAttributes` omitted whole-page `allocationBytes`; `tryHit()` rejected safe 4 KiB-aligned subset reuse. | Gated `BUF_PARTIAL` on VPU 4.0 strictly to AV1 (`scratchCount()=4` for AVC/HEVC/VP9, `5` for AV1), preserved `hits/misses/evictions` across `Slots::reset()`, added `DirectAttributes::allocationBytes`, 4 KiB-aligned subset `tryHit()`, `evaluateDirectPlan()` NV12/P010 validator, and standalone VideoToolbox HW verification harness `tools/baldur-vt-verify/baldur_vt_verify.m`. |
| **G4: App Compat, Clipboard & Bench** | `unified_6h_compact.log`: `nmv2-air-cache: dir=0 writable=0 cold=192`; `baldur-pen-bridge.log`: `Missing kTCCServicePostEvent` | Missing/unwritable AIR shader cache paths stalled Chromium/Electron/VS Code/WeChat/QQ shader warmup; `clip_bridge.swift` polled pasteboard at fixed 4 Hz even with no peer connected and reconnected at fixed 2 s intervals. | Enhanced `tools/baldur-compat-fix.sh` to repair tmp/system/user AIR & Metal cache dirs (preserving `0700` for `org.baldur.metal`), added read-only `--status` checks (AIR cache, pen-bridge TCC, `Sm8750Video zc-hits`, app GPU compat), added adaptive polling + exponential backoff + socket keepalive/SIGPIPE hardening to `clip_bridge.swift`, and created C11 `baldur-prod-bench`. |

## 2. Modified & Created Files

### Kernel Driver Headers & Host Tests
- [UfsAsyncQueue.h](../xnu-kit/drivers/soc/ufs/UfsAsyncQueue.h) — IRQ stack reduction (`Deliveries` = 516 B, `FailedCalls` = 1,288 B off-IRQ), `noinline` `finishRecovery`, 32-bit `prep` bitmask, timeout reap-before-recover.
- [UfsCpuQos.h](../xnu-kit/drivers/soc/ufs/UfsCpuQos.h) — bounded continuous hold cap (`250 ms`), `1 ms` post-cap tail linger, lockless `inflight` underflow guard, `native-ufs-qos=0` boot-arg opt-out.
- [ufs_async_qos_host.cpp](../xnu-kit/drivers/soc/ufs/tests/ufs_async_qos_host.cpp) — ASan+UBSan tests for stack size, reap-before-recover, bitmask replay, bounded QoS cap, underflow guard, and opt-outs.
- [OutputVolume.h](../xnu-kit/drivers/soc/audio/OutputVolume.h) — symmetric fixed-point Q15 PCM rounding + gain clamping + `baldur-audio-pcm-round=0` opt-out.
- [pcm_rounding_host.cpp](../xnu-kit/drivers/soc/audio/tests/pcm_rounding_host.cpp) — exhaustive `6,619,136`-pair exactness, odd-symmetry, RMS error, monotonicity, clamp, and opt-out tests.
- [VideoBuffers.h](../xnu-kit/drivers/soc/video/VideoBuffers.h) — VPU 4.0 AV1-only `BUF_PARTIAL` gating (`66.7 MB` saved at 8K, `16.8 MB` at 4K) + `baldur-video-av1-buf-opt=0` opt-out.
- [VideoZeroCopy.h](../xnu-kit/drivers/soc/video/VideoZeroCopy.h) — preserve `hits`/`misses`/`evictions` across `Slots::reset()`, `DirectAttributes::allocationBytes`, 4 KiB-aligned subset `tryHit()`, `evaluateDirectPlan()` NV12/P010 safety validator, `baldur-video-zc-opt=0` opt-out.
- [video_buf_zc_host.cpp](../xnu-kit/drivers/soc/video/tests/video_buf_zc_host.cpp) — VPU 4.0 IOVA savings + AV1 preservation + zero-copy hit/subset/reset/NV12/P010 safety & refusal matrix tests.

### Userland Tools, Harnesses & Tests
- [baldur_vt_verify.m](../tools/baldur-vt-verify/baldur_vt_verify.m) & [test_vt_verify_host.c](../tools/baldur-vt-verify/tests/test_vt_verify_host.c) — standalone VideoToolbox HW decode/encode/transfer harness + IOReg `Sm8750Video` before/after delta verifier + Linux pure-C unit tests.
- [baldur-compat-fix.sh](../tools/baldur-compat-fix.sh) — AIR/Metal shader cache repair (`BALDUR_COMPAT_SKIP_CACHE=1` opt-out) + read-only `--status` diagnostics for AIR cache, pen-bridge TCC, `Sm8750Video zc-hits`, and Chromium/Electron GPU flags.
- [clip_bridge.swift](../tools/baldur-clip-bridge/clip_bridge.swift) — adaptive idle polling, exponential reconnect backoff (`1..30 s`), `SO_NOSIGPIPE`/`SO_KEEPALIVE`, shared log formatter, graceful `SIGINT`/`SIGTERM`.
- [baldur_prod_bench.c](../tools/baldur-prod-bench/baldur_prod_bench.c) & [test_prod_bench_host.c](../tools/baldur-prod-bench/tests/test_prod_bench_host.c) — portable C11 4K seq/rand I/O, metadata `stat`/`open`/`close`, `posix_spawn` latency, and pipe IPC benchmark (`--quick --json`).

> **Note on `session_host.cpp` (unowned upstream test)**: On Iris VPU 4.0 (`vpu4=true`), omitting `BUF_PARTIAL` on HEVC lowers pre-PSC scratch count from 5 to 4 (matching Linux patch `0255` and AV1's 4-buffer layout). Because `session_host.cpp` is outside Track G's file ownership, its `PeerSm8850` still inherits `expectedReleases = 5` from pre-patch-0255 HEVC; if integrated upstream, update `PeerSm8850` to `expectedReleases = 4` for non-AV1 VPU 4.0 sessions. Existing `geometry_host.cpp`, `direct_host.cpp`, `vt_contract_host.cpp`, `async_queue.cpp`, and `output_volume.cpp` all pass unmodified.

## 3. Instant Rollback / Opt-Out Controls

Every behavioral/performance change in Track G can be reverted immediately without reflashing:

| Subsystem | Boot-Arg / Env / CLI Opt-Out | Effect |
| :--- | :--- | :--- |
| UFS CPU QoS | `native-ufs-qos=0` (boot-arg) | Disables CPU idle-latency QoS holds (`limitUs = 0`, zero lock overhead). |
| UFS CPU QoS tunables | `native-ufs-qos-linger-us=<us>`, `native-ufs-qos-max-hold-us=<us>` | Tune idle linger (`0..100000`) or continuous burst hold cap (`0` = unbounded). |
| UFS timeout reap | `native-ufs-timeout-reap=0` (boot-arg) | Reverts `checkTimeouts()` to immediate recovery without pre-reset doorbell reaping. |
| Audio PCM rounding | `baldur-audio-pcm-round=0` (boot-arg) | Reverts `baldur_output_scale_sample()` to legacy truncating division. |
| Iris VPU 4.0 `BUF_PARTIAL` gating | `baldur-video-av1-buf-opt=0` (boot-arg) | Restores legacy `BUF_PARTIAL` allocation on non-AV1 VPU 4.0 sessions. |
| Video zero-copy optimizations | `baldur-video-zc-opt=0` (boot-arg) | Reverts `Slots::tryHit()` to exact-size-only match and legacy `Slots::reset()` counter clearing. |
| AIR shader cache repair | `BALDUR_COMPAT_SKIP_CACHE=1` (env) | Skips AIR/Metal shader cache directory creation/chmod in `baldur-compat-fix.sh`. |
| Touch menu compat fix | `baldur-compat-fix --revert-touch` (CLI) | Removes `NSMouseEmulationPostsMouseMoved` overrides cleanly. |
| Clipboard bridge adaptive poll / backoff | `--no-adaptive-poll` / `CLIP_BRIDGE_ADAPTIVE_POLL=0`, `--fixed-backoff` / `CLIP_BRIDGE_FIXED_BACKOFF=1` | Reverts `clip_bridge` to fixed 250 ms polling and fixed 2 s reconnect retry. |

## 4. Silicon Verification Steps (Y700 5th Gen / macOS 27)

After building and flashing via `build_and_pack_on_mac.sh` and `flash_track_g_prod_io.zsh` (see [Flashing and Dualboot](FLASHING_AND_DUALBOOT.md)):

1. **Compat & AIR cache check**:
   ```sh
   /opt/baldur/bin/baldur-compat-fix --apply
   /opt/baldur/bin/baldur-compat-fix --status
   ```
   Confirm `tmp-air-v3` and `user-metal` show `writable=yes`, and inspect `Sm8750Video zc-hits` & pen-bridge TCC status.
2. **VideoToolbox HW Decode/Encode/Transfer + Zero-Copy check**:
   ```sh
   /opt/baldur/bin/baldur-vt-verify --quick --json
   /opt/baldur/bin/baldur-vt-verify --width 1920 --height 1080 --frames 30 --json
   ```
   Confirm `"verdict": "PASS"`, `delta.dec_err == 0`, `delta.enc_err == 0`, and check `delta.zc_hits > 0` once decoded frames reuse IOSurface pool buffers.
3. **Productivity I/O & Spawn Micro-Benchmark**:
   ```sh
   /opt/baldur/bin/baldur-prod-bench --quick --json
   /opt/baldur/bin/baldur-prod-bench --fsync --json
   ```
   Compare `rand_4k` p50/p95 latency and `metadata` `stat`/`open+close` rates against `native-ufs-qos=0` A/B runs.
4. **Audio Low-Volume Sanity**:
   Set speaker volume to 6%–15% in macOS Control Center and verify clean quiet voice/music playback without dead-zone crackling; compare against `baldur-audio-pcm-round=0` if needed.
