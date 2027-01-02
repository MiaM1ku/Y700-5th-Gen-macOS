# Baldur NativeMetal (`NMAdrenoMetal.bundle`) Patch Series

This directory carries the Baldur/TB323FU-specific patch overlay applied on top of
`mzakamin-hub/iceland-gpu-userland` (`45cb1b60c3`, patches `0001`–`0214`, including wide colour,
sandboxed shader cache, per-draw CPU reduction, parallel shader compile, and 32-lane virtual
compute SIMD-groups) and `UniXNU/NativeMetal` (`e6fc48081f8c`) + Mesa (`1b7dfc3d56f4`).

## Included Patches

Patches `0002`–`0020` below are ported from [`juniorWee/y700-gen5-macos`](https://github.com/juniorWee/y700-gen5-macos)
(BSD-2-Clause-Patent, with upstream credits preserved in patch headers). `0021` is Baldur-specific and `0022` backports a NativeMetal fix.

| Patch | Purpose |
| --- | --- |
| `0002-lost-fence.patch` | Return `NM_V2_ERR_HANG (-13)` on `kIOReturnAborted` fences dropped during GPU recovery so only the hung command buffer fails |
| `0003-windowserver-texture-pool.patch` | Raise WindowServer owned texture pool to 128 MiB with longer idle TTL (empties immediately under memory pressure; opt-out: `nm-ws-pool=0`) |
| `0004-core-image-kernel-headers.patch` | Forward `MTLCompileOptions.additionalCompilerArguments` and `-I/System/Library/Frameworks/CoreImage.framework/Versions/A/Headers` inside `NMAdrenoMetal` (fixes Preview.app, Photo Booth, and CoreImage filters globally) |
| `0005-opengl-mipmaps.patch` | Return `NO` from `canGenerateMipmapLevels` (matching Apple's driver) to fix macOS 27 `glGenerateMipmap` `abort()` crash |
| `0006-windowserver-triple-buffering.patch` | Enable `CA_FORCE_TRIPLE_BUFFERED_LATENCY` for WindowServer to smooth 165 Hz frame pacing (`notifyutil -s org.baldur.triple 2 -p org.baldur.triple` to toggle) |
| `0007-opengl-depth-once.patch` | Set bit 10 of GLIR vertex plugin options so OpenGL depth `[-1, 1] -> [0, 1]` is converted once instead of twice |
| `0008-hdr-movie-formats.patch` | Support Apple private 2-plane 4:2:0 HDR formats `540` (8-bit) and `543` (10-bit) with Cr/Y/Cb swizzle (from `olivezane/UniXNU-caihong ef9ea1e`, fixes black HDR videos) |
| `0015-wait-for-the-gpu-before-a-surface-is-read.patch` | **`ReadWait.h`** (enabled by default; opt-out: `nm-read=0` or `NATIVE_METAL_DISABLE_READ_WAIT=1`): hooks `-[NMV2CommandBuffer waitUntilScheduled]` to wait for GPU completion on IOSurface-writing command buffers before CPU `IOSurfaceLock` readback — fixes CoreGraphics and Safari 2D Canvas (`toDataURL`) readback corruption. Does **not** cover Electron/Chromium (`QQ`) paths that use `addScheduledHandler:`/`IOSurface` cross-process handoff (use `~/Applications/QQ 兼容启动.app` / `/opt/baldur/bin/baldur-qq` if needed) |
| `0020-read-legacy-stores-and-debug-locations.patch` | Support LLVM `FN_INST_STORE_OLD (24)` typed-pointer stores and skip debug location records `(35)` in `air-to-nir` (`UniXNU/NativeMetal#161`, fixes DaVinci Resolve & legacy Metal shaders) |
| `0021-default-disable-a840-d24s8.patch` | Default `NM_A840_D24S8` to **OFF** on gen8 (matching Apple Silicon; explicit `NM_A840_D24S8=1` opt-in) so sandboxed App Store / Electron helper processes (`QQ Helper (GPU)`) never advertise `Depth24Stencil8` even if they miss `launchctl setenv` |
| `0022-record-slab-hardware-sample-count.patch` | Record the effective hardware sample count on slab-backed linear textures so valid lowered MSAA render passes accept matching stencil attachments. The host regression covers both sides of the 64 KiB slab limit and confirms rejection of a true backing mismatch |
| `0023-fix-bc-tail-mip-copy.patch` | Use the logical mip size for padded 4×4 copies between matching single-block BC1, BC3 or BC7 levels of 2D textures. Preserve all other bounds checks. |
| `0024-air-structured-dag-switch-cfg.patch` | Emit structured `if/else` and `switch` regions (Cooper-Harvey-Kennedy ipdom) for acyclic and reducible supernode DAGs in `air_to_nir.cpp` instead of block duplication or global `pc` loops (opt-out: `NATIVE_METAL_DISABLE_STRUCTURED_CFG=1`). |
| `0025-ir3-speculatable-readonly-ssbo-preamble.patch` | Mark readonly constant-slot (`< 31`) constant-offset `load_ssbo` with `ACCESS_CAN_SPECULATE` for ir3 preamble hoisting when `bindless_safe` is off, and populate unbound reflected buffer slots `< 31` with zero-element null descriptors in compute/graphics pools (opt-out: `NATIVE_METAL_DISABLE_SSBO_PREAMBLE=1`). |
| `0026-oq-scratch-dynamic-capacity-and-fast-lookup.patch` | Dynamically scale occlusion-query scratch BO from 1 MiB (32,768 slots) up to 4 MiB (131,072 slots), replace `O(N^2)` `PassOqState::find_slot` scan with an `O(1)` hash map, widen gen8 `extra_host_dwords()` headroom to 40 dwords, fall back to SYSMEM on GMEM `body_scratch` capacity overflow, and add a 4,622-slot D32S8 TILED6_3 regression test. |
| `0027-layered-render-pass-sysmem-fallback-and-clear.patch` | Reject layered render passes (`renderTargetArrayLength > 1`, `rp->reserved > 1`) from the single-layer GMEM tile planner so they fall back cleanly to SYSMEM (fixes black 3D scene / corrupted 3D LUTs in Wuthering Waves and other UE4/Metal 3D apps), disable W5 G27 generic clear when `layers > 1`, loop A2D color/depth/stencil clears across all slices with bounds checks, and budget extra clear dwords in `emitter.cpp`. |
| `0028-a840-compute-dual-wave-dispatch.patch` | Force `THREAD128` dual-wave dispatch for Adreno 840 (`nm::kPm4Gen8`) compute shaders via `SP_CS_CNTL_0` / `SP_CS_WGE_CNTL` / `SP_CS_WIE_CNTL_1`, keeping `SP_PS_WAVE_CNTL` at `THREAD64` and leaving A7XX unchanged (opt-out: `NATIVE_METAL_DISABLE_A840_CS_DUAL_WAVE=1`). |
| `0029-ir3-compute-uav-ssbo-preamble-and-desc-speculate.patch` | Extend readonly SSBO preamble hoisting across `image_store`/`image_atomic*` and disjoint constant slots (`< 31`) in compute and graphics shaders, mark readonly `load_ssbo`/`load_ubo` feeders `ACCESS_CAN_SPECULATE`, and keep unbound UBO slots zeroed instead of writing `TYPE=BUFFER` into `A6XX_UBO_1_SIZE` (A8XX SMMU fix); add cache-key tags for A/B isolation (opt-out: `NATIVE_METAL_DISABLE_COMPUTE_SSBO_PREAMBLE=1`, also respects `NATIVE_METAL_DISABLE_SSBO_PREAMBLE=1`). |
| `0030-a840-zero-draw-sysmem-tex-pool-and-prof-barriers.patch` | Route A840 1x non-scissored zero-draw persistent passes to `NM_RENDER_MODE_SYSMEM` to avoid GMEM tile setup/resolve/CCU overhead and preserve cross-pass SYSMEM LRZ (opt-out: `NATIVE_METAL_DISABLE_A840_ZERO_DRAW_SYSMEM=1`), reset the SYSMEM profiler barrier counter to fix cumulative count inflation, and raise non-WindowServer owned texture pool limits to 192 MiB / 256 count / 10s TTL (opt-out: `NATIVE_METAL_DISABLE_APP_TEX_POOL_TUNE=1`). |
| `0031-a840-oq-end-barrier-mode-experiment.patch` | Add read-once `NM_A840_OQ_END_MODE=0\|1\|2` switch in A8XX `emit_oq_end()`: `0` (default) emits `WFI + CP_BARRIER(1)`, `1` emits `CP_BARRIER(1)` only, and `2` omits both relying on epilogue `RB_DONE_TS` and `emit_oq_begin(need_wfi=true)` on reuse (default `0`; opt-in `NM_A840_OQ_END_MODE=2`; A7XX unchanged). |
| `0032-ir3-fs-w64-occupancy-retry.patch` | Extend W64 occupancy retry to Adreno 840 fragment shaders: retain post-finalize NIR for loop-free FS, compute register-dependent wave occupancy using Mesa `mergedregs` footprint and FS wave pairing, and retry at W64 when 33–48 vec4 registers fall on the 4-wave cliff; add cache-key isolation (opt-out: `NATIVE_METAL_DISABLE_FS_OCC_RETRY=1`, also disabled by `NATIVE_METAL_DISABLE_AIR_WAVE=1`). |
| `0033-a840-cs-lightweight-barrier-and-uav-dirty.patch` | Add A840 lightweight CS→CS barrier (`WFI + CP_CCHE_INVALIDATE` instead of full barrier) with UAV/UBWC-aware dirty tracking (`NM_DIRTY_IMAGE_WRITE`, per-slot BL/UAV/UBWC state); A7XX, A830 and FastSync-off unchanged (opt-out: `NATIVE_METAL_DISABLE_A840_CS_LIGHT_BARRIER=1`). |
| `0034-a840-lrz-stencil-tag-and-mrt-blend-mask.patch` | Port Mesa Turnip `tu_lrz_track_stencil_tag_state` stencil-tag LRZ carveout and accurate MRT blend/write-mask evaluation (skip unbound/unused MRT slots, exact active RGBA channel mask) for A840 LRZ; A7XX unchanged (opt-out: `NATIVE_METAL_DISABLE_A840_LRZ_STENCIL_TAG=1`). |
| `0035-a840-high-mrt-persistent-sysmem.patch` | Route A840 high-MRT (`>= 5`) persistent `LOAD`/`STORE` passes to SYSMEM instead of GMEM+VSC to avoid per-tile GMEM load/store roundtrips; CLEAR+STORE G-buffer and transient/memoryless passes remain eligible for GMEM+VSC+LRZ; A7XX and A830 unchanged (opt-out: `NATIVE_METAL_DISABLE_A840_HIGH_MRT_SYSMEM=1`). |
| `0036-a840-async-prof-ring-and-oq-end-default.patch` | Add an 8-slot asynchronous timestamp BO ring for Gen8 `NATIVE_METAL_PROFILE_PASSES=1` (per-slot fence tracking and deferred report drain; opt-out: `NATIVE_METAL_SYNC_PROFILE_PASSES=1` restores sync wait), and promote `NM_A840_OQ_END_MODE` default from `0` to `2` after TB323FU silicon validation while keeping explicit `0\|1\|2` override (unrecognized values fall back to `2`; A7XX unchanged). |
| `0037-godot-metal-family-probe.patch` | Let Godot 4.5.1 finish its Metal family probe on Adreno 840 by reporting Apple4 only. Use direct shader bindings by default and keep the device at Tier1. |

### Godot Metal compatibility

Godot 4.5.1 probes from Apple9 down to Apple1 and repeats if every query fails.
Apple4 meets the renderer's minimum requirement. Apple5 through Apple9 keep their
original answers so the workaround does not enable 64-bit image atomics.

The workaround requires both `GodotApplication` and `GodotContentView`. It skips
WindowServer, explicit non-Metal drivers, GL compatibility mode and headless launches.
The first matching Apple4 query sets `GODOT_MTL_DISABLE_ARGUMENT_BUFFERS=1` only
if unset. Child processes can inherit this value. Godot may rebuild incompatible
shader cache entries. Set `NM_V2_DISABLE_GODOT_APPLE4=1` for one process or use
`nm-godot-apple4=0` at boot to disable both the Apple4 answer and the default.

### Mesa IR3 Compiler Patches (`mesa/`)

Applied on top of Mesa `1b7dfc3d56f4` + `nm/patches/0003`–`0009` (MIT, ported from
[`bobsixsixsix-boop/Y700-Gen5-macOS`](https://github.com/bobsixsixsix-boop/Y700-Gen5-macOS)
`tools/baldur-turnipmetal/baldur-turnipmetal.patch`, with upstream credits preserved in headers):

| Patch | Purpose |
| --- | --- |
| `mesa/0024-ir3-look-past-a-fetch-for-the-use-of-its-coordinates.patch` | Look past `META_SPLIT`/`META_COLLECT` and one `is_tex` fetch in `ir3_sched.c` `nearest_use()` — eliminates catastrophic multi-sample blur register spills on Adreno 840 (129-texel blur 2005→1365 instrs & 0 spills; 243-texel blur 60–150 ms→0.23 ms) |
| `mesa/0025-ir3-refine-SY-scheduling-mr47680.patch` | Upstream Mesa MR !47680 (`ir3_sched.c`): skip `__is_false_dep` in `sched_check_src_cond()` and stop delaying `(sy)` consumers once 8 outstanding `(sy)` texture fetches are in flight |
| `mesa/0027-ir3-share-one-iteration-mask-for-independent-shuffles.patch` | Batch up to 4 independent scalar 32-bit divergent `nir_intrinsic_shuffle` ops in `ir3_lower_subgroups.c` into one waterfall loop on Adreno 840 (`0x44050a31`, dynamic-workgroup compute shaders) |

## Reproducible Build

- **GitHub Actions (recommended, free `macos-26` runner)**: trigger `.github/workflows/build-nativemetal.yml` via `workflow_dispatch` and download the `NMAdrenoMetal-bundle` artifact.
- **Local Apple Silicon Mac**: run `bash tools/build-nativemetal.sh`.
