# Track D — GPU Wave 4B: Adreno 840 PM4, UBWC, CCU, GMEM & Submission Pipelining

- **Target Hardware**: Lenovo Legion Tab Y700 5th Gen (`TB-323FU` / `baldur`, Snapdragon 8 Elite Gen 5 / Adreno 840 Gen8 `0x44050a31`, 18 MiB GMEM)
- **Branch**: `opt/track-d-gpu-pm4` (branched from `origin/pr/117`, Wave 1–3 patches `0024`–`0036`)
- **Patch Series**: `patches/nativemetal/0037`–`0041` (applied sequentially with `patch -F 0 -p1` on top of Wave 1–3 `nm/`)
- **Exclusive NM Ownership**: Strictly limited to 7 files under `cpp/pm4-a740/`:
  - `cpp/pm4-a740/include/pm4_a740/ib_writer.hpp`
  - `cpp/pm4-a740/include/pm4_a740/ubwc_a740.h`
  - `cpp/pm4-a740/src/gmem_a740.cpp`
  - `cpp/pm4-a740/src/sysmem_3d.cpp`
  - `cpp/pm4-a740/src/ib_writer.cpp`
  - `cpp/pm4-a740/src/emitter.cpp`
  - `cpp/pm4-a740/src/ubwc_a740.cpp`

---

## 1. Patch Inventory & Engineering Rationale

### Patch 0037 — [`0037-a840-gmem-fs-state-and-single-tile.patch`](../patches/nativemetal/0037-a840-gmem-fs-state-and-single-tile.patch)
1. **GMEM Binning FS State Flush Fix** (ported from `K1ym/NativeMetal` commit `3dc4744`):
   - Emits `SP_UPDATE_CNTL(NM_PM4_CHIP, .fs_state = true)` (when `!writer.is_a750()`) immediately before disabling fragment shader state (`SP_PS_CNTL_0 = 0`, `SP_PS_CONFIG.enabled = false`, `SP_PS_CONST_CONFIG(constlen=4, enabled=false)`) prior to `VSC_BINNING_START` in `emit_gmem_binning_pass_begin()`.
   - Eliminates stale `SB6_FS_TEX` loads and FS early-preamble leakage from earlier framebuffer-fetch passes on Adreno 840 HW VSC binning passes.
2. **Single-Tile (`<= 18 MiB`) A840 GMEM Retention** (ported from `simonpham` `0120-one-tile-stays-in-tile-memory.patch`):
   - Adreno 840 provides 18 MiB of on-chip GMEM; a render pass fitting into a single tile incurs zero draw-replay amplification.
   - Keeps single-tile A840 passes in GMEM when silicon-measured faster than SYSMEM:
     - Unloaded depth passes (`>= 256x256`, depth & stencil not `LOAD`).
     - Unloaded `<= 4 Bpp` color passes (`>= 512x512`).
     - Unloaded wide (`> 4 Bpp`, e.g., `RGBA16F`) color passes (`>= 512x512`) that enable blending (`scan_pass_blends`).
   - Preserves Wave 2 `0030` zero-draw SYSMEM (`early_draw_count >= 1`), Wave 3 `0035` high-MRT (`>= 5`) persistent LOAD/STORE SYSMEM, and BO-less legacy unit-test defaults (`limits.vsc_bo_va != 0 && limits.vsc_bo_bytes >= NM_A740_VSC_MIN_BO_BYTES`).
   - Bumps `vsc_overhead_dw` base budget from `160` to `176` dwords to cover the added FS-disable sequence.

### Patch 0038 — [`0038-a840-unaligned-r2d-buffer-copy.patch`](../patches/nativemetal/0038-a840-unaligned-r2d-buffer-copy.patch)
1. **Gen8 Unaligned R2D Hardware Buffer Copy** (adapted from `simonpham` `0112-buffer-copies-from-any-place.patch`):
   - Accelerates non-overlapping 4-byte-aligned buffer copies `>= 64 B` at arbitrary offsets (including misaligned `src=4 -> dst=12` copies that previously fell back to ~1 GB/s SQE `CP_MEMCPY`/`CP_MEM_TO_MEM`) onto the Gen8 R2D 2D engine using uniform `FMT6_32_UINT` + `TPL1_A2D_BLT_CNTL(.type = A6XX_TEX_IMG_BUFFER)` (`r2d_src_buffer_unaligned`), splitting head / 4 KiB-pitched bulk rows / tail with shared setup across consecutive copies.
   - Safely preserves `CP_MEMCPY`/`CP_MEM_TO_MEM` fallback for `< 64 B`, non-4B-aligned, or overlapping same-buffer copies (with overflow-safe bounds checks).
   - Refines `CP_BLIT` in `a840_pkt7_dirty_domains()` from `NM_DIRTY_ALL` to `NM_DIRTY_CCU_COLOR | NM_DIRTY_BLIT_CACHE | NM_DIRTY_IMAGE_WRITE`, avoiding spurious `CCU_CLEAN_DEPTH` / `CACHE_CLEAN` flushes around R2D blits.
2. **Emitter-Side False `BLIT -> BLIT` Barrier Elision (`EmitterCopyRun`)**:
   - Tracks up to 64 consecutive Gen8 R2D buffer copies in a run and elides redundant planner-inserted `NM_CMD_BARRIER(src=NM_STAGE_BLIT, dst=NM_STAGE_BLIT, hints=0)` between provably disjoint ranges (after settling prior writers with one leading barrier before copy #0).
   - Breaks the run immediately on any RAW/WAR/WAW byte-range overlap, non-BLIT stage barrier, non-zero resource hint, or run limit (> 64 copies).

### Patch 0039 — [`0039-a840-alias-rt-and-ccu-barrier-split.patch`](../patches/nativemetal/0039-a840-alias-rt-and-ccu-barrier-split.patch)
1. **A840 `alias_rt` Support**:
   - Enables `SP_PS_OUTPUT_CONST_CNTL` (`0xaa02`) and `SP_PS_OUTPUT_CONST_MASK` (`0xaa03`) emission on Gen8 (`CHIP >= A7XX`, matching Mesa Turnip `tu_shader.cc:2882-2888`), replacing the prior `#if !NM_PM4_GEN8` skip.
2. **Independent CCU Color / Depth Dirty & Flush Split + Consecutive SYSMEM Elision**:
   - Splits `barrier_ccu_color_flushed_` / `barrier_ccu_depth_flushed_` and `barrier_ccu_color_invalidated_` / `barrier_ccu_depth_invalidated_`, plus per-pass `a840_pass_writes_color_` / `a840_pass_writes_depth_`, so color-only SYSMEM passes do not emit `CCU_CLEAN_DEPTH` and depth-only passes do not emit `CCU_CLEAN_COLOR`.
   - Marks `LRZ_Q_CACHE_INVALIDATE`, `LRZ_CACHE_INVALIDATE`, and `LRZ_FLUSH_INVALIDATE` as non-dirtying under split tracking (preventing per-pass `LRZ_Q_CACHE_INVALIDATE` from poisoning both CCU domains with `NM_DIRTY_ALL`).
   - Tracks `a8xx_ccu_vpc_mode_` (`-1=unknown`, `0=SYSMEM`, `1=GMEM`) in `emit_a8xx_ccu_vpc()` and elides redundant `CP_WAIT_FOR_IDLE` + `RB_CCU_CACHE_CNTL` + 9 VPC register re-emissions across consecutive SYSMEM passes sharing layout.
3. **Buffer-Only vs Image Compute Barrier Refinement** (aligned with `UniXNU` PR `#196` `feecfd2`, without requiring Rust-layer edits):
   - Explicitly ignores `NM_RES_BUFFER` in `cs_cmd_writes_image()` and records `record_a840_cs_uav_kind()` on Gen8 so tracked buffer-only compute writes clear stale heap-buffer `hints=1u` and take the lightweight `WFI + CP_CCHE_INVALIDATE` fast path, while real `NM_RES_TEXTURE_2D` UBWC/image writes preserve full `CACHE_CLEAN + CACHE_INVALIDATE7`.
4. **A740 Linear Depth Rejection Diagnostic Fix**:
   - Restores `NM_EMIT_FAIL(NM_EMIT_ERR_UNSUPPORTED_FEATURE)` on linear depth rejection in `sysmem_3d.cpp` so `nm_pm4_a740_take_last_failure()` reports the exact failure site.

### Patch 0040 — [`0040-a840-ubwc-d32fs8-and-multilayer.patch`](../patches/nativemetal/0040-a840-ubwc-d32fs8-and-multilayer.patch)
1. **Gen8 `NM_FMT_DEPTH32_FLOAT_STENCIL8` Split-Plane UBWC 4.0 Layout**:
   - Adds C11/C++20 ABI helpers `nm_a840_ubwc_d32fs8_enabled()`, `nm_chip_ubwc_d32fs8_allowed(chip_id)`, `nm_a740_compute_ubwc4_layout_for_chip()`, `nm_a740_validate_ubwc4_surface_for_chip()`, and `nm_a740_compute_d32s8_stencil_plane_ubwc()`.
   - Strictly gated on Gen8 chip IDs (`(chip_id >> 24) == 0x44`, including Adreno 840 `0x44050a31`); legacy `nm_a740_compute_ubwc4_layout()` and Gen7 chips (`0x43xxxxxx`) continue to reject `D32FS8` UBWC unconditionally.
   - Enforces `tile_all = true` (zero linear mipmap fallback) for `D32FS8` and appends the 4 KiB-aligned separate `TILE6_3` S8 plane(s) cleanly after all layers of the UBWC4 D32F flag + pixel planes across `1..2048` layers.
2. **Multi-Layer / 2D-Array / Cubemap & Overflow Hardening**:
   - Adds `nm_a740_ubwc4_slice_offsets()` matching Mesa `fd6_layout.c` (`layer_first = true`).
   - Hardens validation (`mips > 1 && samples > 1`, impossible mip counts, `layers > 2048`, 32/64-bit arithmetic overflow checks) and validates hardware bitfield bounds before packing `A6XX_RB_DEPTH_FLAG_BUFFER_PITCH` so oversized dimensions return clean error codes instead of hitting debug asserts.

### Patch 0041 — [`0041-a840-concurrent-binning-optin-and-early-preamble.patch`](../patches/nativemetal/0041-a840-concurrent-binning-optin-and-early-preamble.patch)
1. **Opt-In A840 BV+BR Hardware Concurrent Binning (`NM_A840_CONCURRENT_BIN=1`, default `0` OFF)**:
   - Default `0` (unset or `=0`) emits **100% byte-identical** PM4 streams to pre-0041 (`CP_SET_THREAD_BR | CONCURRENT_BIN_DISABLE`), ensuring zero regression risk for default boots and clean silicon A/B benchmarking.
   - When opted in on Adreno 840 with a valid VSC BO (`>= NM_A740_VSC_MIN_BO_BYTES`), executes Mesa Turnip `tu_cmd_buffer.cc` A8XX BV/BR concurrent binning:
     - `CP_BV_BR_COUNT_OPS(PIPE_SET_BR_OFFSET, br_offset)` (`2` for double-buffered `>= 2 * NM_A740_VSC_MIN_BO_BYTES` with slot ping-pong; `1` for single-slot 8 MiB VSC BO), on-chip barrier slot 4 initialization (`POLL_ON_CHIP`), and `CP_SET_THREAD_BR` without `CONCURRENT_BIN_DISABLE`.
     - Turnip-exact `emit_a840_bv_wait_for_br()` rendezvous (`CP_WAIT_REG_MEM(POLL_ON_CHIP)` on BV — avoiding the SQE `CP_WAIT_TIMESTAMP`-on-BV preemption deadlock).
     - `CP_SET_THREAD_BOTH` for shared GMEM preamble + LRZ base setup -> `CP_SET_THREAD_BV` + `PIPE_BV_WAIT_FOR_BR` + deferred BV-only `LRZ_CLEAR` -> binning IB2 -> `CP_SET_DRAW_STATE(disable_all_groups)` draw-state isolation -> `INC_BV_COUNT` + `CP_SET_MARKER(RM7_BIN_VISIBILITY_END)` -> `CP_SET_THREAD_BR` + `PIPE_BR_WAIT_FOR_BV` + BR VSC `CP_SET_PSEUDO_REG` reload + BR `LRZ_CACHE_INVALIDATE` -> tile loop -> `INC_BR_COUNT` -> clean `CP_SET_THREAD_BR | CONCURRENT_BIN_DISABLE` rendezvous at segment close.
2. **Hardened A840 Compute `early_preamble` Emission (`NM_A840_CS_EARLY_PREAMBLE`)**:
   - Validates `shader_va != 0 && instrlen > 0` across both `emit_command_batch()` and `IbWriter::emit_compute_pipeline_state()` (covering IB1 continuation restores) before setting `SP_CS_CNTL_0.EARLYPREAMBLE`.
   - Safe default (`1`) passes through shader reflection `NM_CS_REFLECT_EARLY_PREAMBLE` (fully compatible with both Track F enabled and disabled); `NM_A840_CS_EARLY_PREAMBLE=0` forces bit 23 off for instant rollback without affecting A740.

---

## 2. Runtime Environment Controls & Instant Rollback

Every Track D feature has a dedicated process-scoped toggle (read once per process):

| Patch | Environment Variable | Default | Rollback / Toggle Effect |
|---|---|---|---|
| `0037` | `NM_A840_GMEM_FS_STATE_FIX` | `1` (ON) | `=0` disables pre-`VSC_BINNING_START` `SP_UPDATE_CNTL(.fs_state)` + FS disable |
| `0037` | `NM_A840_SINGLE_TILE_GMEM` (or `NM_A840_ONE_TILE`) | `1` (ON) | `=0` reverts single-tile (`<= 18 MiB`) A840 GMEM retention to SYSMEM |
| `0038` | `NM_A840_R2D_UNALIGNED_COPY` | `1` (ON) | `=0` restores legacy `CP_MEMCPY`/`CP_MEM_TO_MEM` for unaligned copies & disables copy-run barrier elision |
| `0039` | `NM_A840_ALIAS_RT` | `1` (ON) | `=0` forces `SP_PS_OUTPUT_CONST_CNTL/MASK` to zero on Gen8 |
| `0039` | `NM_A840_CCU_SPLIT_BARRIER` | `1` (ON) | `=0` restores combined color+depth CCU flushes & per-pass SYSMEM CCU/VPC re-emit |
| `0040` | `NM_A840_UBWC_D32FS8` | `1` (ON) | `=0` rejects `D32FS8` UBWC 4.0 layout on Gen8 |
| `0041` | `NM_A840_CONCURRENT_BIN` | `0` (**OFF**) | `=1` opts in to A840 BV+BR hardware concurrent binning for silicon A/B validation |
| `0041` | `NM_A840_CS_EARLY_PREAMBLE` | `1` (ON) | `=0` forces `SP_CS_CNTL_0.EARLYPREAMBLE = 0` on A840 |

---

## 3. Linux Host Verification Results

All checks executed locally with `g++ 15.2.0` (`-std=c++20 -O2 -Wall -Wextra -Wno-missing-field-initializers -Werror -fsanitize=address,undefined`) and `gcc -std=c11 -Wall -Wextra -Werror`:

1. **Zero-fuzz sequential patch apply**: `patch --batch -F 0 -p1` of `0037`..`0041` onto pristine `src/nm_base` produces **0 bytes diff** vs working `nm/` tree, modifying exclusively the 7 owned `cpp/pm4-a740/` files.
2. **Track D host test suite ([`tools/tests/test_track_d_pm4_host.cpp`](../tools/tests/test_track_d_pm4_host.cpp))**: **20 / 20 forked test groups PASSED** (exit `0`, 0 ASan/UBSan findings), covering all 5 patches, byte-exact R2D copy rectangle coverage, false-barrier elision vs RAW/WAR/WAW hazards, `alias_rt`, split CCU color/depth flushes, buffer-only CS sync, `D32FS8` UBWC + multi-layer/cubemap layout math, concurrent binning default-OFF byte-identity + opt-in single/double-slot ping-pong + LRZ sync, and `early_preamble` hardening.
3. **Existing A8xx regression suite (`a8xx_perf_rules_test`)**: **60 / 60 modes PASSED** (exit `0`, 0 ASan/UBSan findings).
4. **Gen7 `pm4_a740_test`**: Compiles & links cleanly under `-Werror -fsanitize=address,undefined`. Note: Patch `0039` fixes a pre-existing failure at `pm4_a740_test.cpp:773` (`sysmem_3d.cpp` linear-depth failure recording); one unrelated pre-existing baseline mismatch remains at `pm4_a740_test.cpp:2245` between untouched `descriptors_a740.cpp` (accepts `mip_levels=3` when `NM_A840_UBWC_MIP` defaults ON) and untouched `pm4_a740_test.cpp` (neither file is owned by Track D).
5. **Repository contract, memory map & lint checks**:
   - `python3 tools/check-board-contract.py` -> **PASS** (exit `0`)
   - `python3 firmware/baldur/validate_memory_map.py` -> **PASS** (exit `0`)
   - `bash tools/check-repo.sh --quick` -> **PASS 7/7** (exit `0`)
6. **PR conflict avoidance**: Verified **0 overlapping files** across all 84 file paths tracked in `ecosystem/pr_files_map.txt`.

---

## 4. macOS Build, Packaging & Silicon A/B Verification

Export the self-contained Track D package using [`scripts/pack-track_d_gpu_pm4.sh`](../scripts/pack-track_d_gpu_pm4.sh):

```bash
bash scripts/pack-track_d_gpu_pm4.sh
```

This generates `/srv/build/users/shp/y700-master-opt/dist/track_d_gpu_pm4/` containing:
- `patches/0037`..`0041`: zero-fuzz `nm/` patch stack.
- `build_and_pack_on_mac.sh`: macOS arm64e build + `rust-pac-rewrite.py` (`0 x30 left`) + 4 KiB ad-hoc `codesign --pagesize 4096` + surgical ESP `kernel.macho.gpuaddon` & `kernel.macho.trustcache` injection (preserving local `IDENTITY.BIN`) + `flash_track_d_gpu_pm4.zsh` generator enforcing locked BL, `tries=1`, and full `macos_esp` SHA-256 readback.
- `tests/verify_track_d_silicon.sh`: on-device `TB-323FU` verification running the Metal test suite, unaligned buffer copy A/B benchmark (`NM_A840_R2D_UNALIGNED_COPY=0/1`), and opt-in concurrent binning A/B test (`NM_A840_CONCURRENT_BIN=0/1`).
- `manifest.json`, `REPORT.md`, `track_d_gpu_pm4-bundle.tar.gz`, and `SHA256SUMS.txt`.

Follow [FLASHING_AND_DUALBOOT.md](FLASHING_AND_DUALBOOT.md) for all on-device flashing procedures (never modify protected AVB partitions, never run `fastboot flash`/`fastboot boot`, and only reboot after `baldur-arm-once.sh --update-esp-stdin` outputs `ARMED_OK` and full readback SHA-256 matches).
