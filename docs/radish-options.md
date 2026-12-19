# Radish runtime options

All options are read from the environment. Defaults below are the compiled-in
values; a running compositor can also be switched to bypass with a marker file
(see GMEM below).

## Quick start

Start with the compiled-in defaults for ordinary use. For diagnosis, enable
`RADISH_DEBUG_ERRORS=1`; add `RADISH_PROFILE=1` for host-side timing or set
`RADISH_TRACE=/path/to/trace.txt` to record a trace. These diagnostics can add
log volume or overhead.

Treat every option described as **experimental** below as an opt-in experiment,
not a general-purpose performance setting. Change one option at a time, retain
a known-good baseline, and compare output correctness before comparing speed.
For render-path bisection, `RADISH_GMEM=0` forces bypass; for async submission,
leave `RADISH_ASYNC_QUEUE_SYNC=0` unless intentionally testing it. Consult the
full table before enabling other options: many switches have strict eligibility
conditions and are intended for targeted probes, not global configuration.

This guide documents the compiled defaults. It does not imply hardware
validation for every option or every Adreno 506 device/firmware combination.

## Core / debug

| Variable | Default | Effect |
| --- | --- | --- |
| `RADISH_GRAPHICS` | `1` | expose the graphics queue family |
| `RADISH_IMAGELESS_FRAMEBUFFER` | `0` | experimental graphics-only advertisement of `VK_KHR_imageless_framebuffer` and its feature; uses common-runtime begin-time attachment views; Vulkan stays at 1.1. See `src/freedreno/tests/radish_imageless_validation.md` for validation and limitations |
| `RADISH_SCALAR_BLOCK_LAYOUT` | `0` | experimental opt-in advertisement of `VK_EXT_scalar_block_layout`; the host UBO layout test checks SPIR-V offsets, but hardware validation is still required |
| `RADISH_DEBUG` | unset | broader pipeline/debug output |
| `RADISH_DEBUG_ERRORS` | `0` | log validation failures; print GMEM size/base at device creation |
| `RADISH_DEBUG_QUERIES` | `0` | log query activity |
| `RADISH_RENDER_QUERY_DEBUG` | `0` | log per-draw render query counters |
| `RADISH_RESOURCE_DIAGNOSTICS` | `0` | dump resource/sampler/image descriptor words |
| `RADISH_READONLY_BO_TRACKING` | `0` | opt-in submit-time access classification for shader, sampled/storage, attachment, and timing BOs |
| `RADISH_PROFILE` | `0` | per-command CPU/submit timing to stderr |
| `RADISH_GPU_ELAPSED` | unset | `1` + `RADISH_PROFILE=1`: [`rd_gpu_elapsed_prepare`](../src/freedreno/radish/rd_queue.c), [`rd_execute_dispatch`](../src/freedreno/radish/rd_queue.c) |
| `RADISH_GPU_ELAPSED_CALIBRATION` | unset | `mad`, `mad-unroll4`, `copy`, `shared-hot`, `packed-a`: [`rd_execute_dispatch`](../src/freedreno/radish/rd_queue.c) |
| `RADISH_TRACE` | unset | path to write a GPU/CPU trace file |

`RADISH_TRACE` writes a versioned text stream. `Q` records when retired timestamp
slots are resolved. Each `C` record describes one command: `host_start` is an
absolute host timestamp, while `host`, `flush`, `wait`, and `gpu` are durations
in nanoseconds. `gpu_first` and `gpu_last` remain raw GPU ticks for correlation;
`slots` counts submits attributed to the command, and `invalid` counts missing,
zero, or reversed timestamp pairs excluded from `gpu`. Timestamp slots are read
only after their submits retire.

## Render path

| Variable | Default | Effect |
| --- | --- | --- |
| `RADISH_GMEM` | `1` | use the GMEM tiled path for eligible passes; `0` forces bypass |
| `RADISH_GMEM_MIN_DRAWS` | `4` | minimum draw count for a pass to take GMEM |
| `RADISH_GMEM_HW_BINNING` | `0` | experimental A5xx hardware visibility binning for eligible color-only GMEM passes; lazily allocates VSC buffers, completes binning and checks pipe counts before consuming visibility; unsupported layouts, upload/allocation failures or overflow use normal GMEM replay; disables software tile/draw culling while active |
| `RADISH_GMEM_HW_BINNING_DEBUG` | `0` | log structured per-render HW selection/fallback reasons and existing probe VSC counts, overflow/missing-write masks; no extra GPU synchronization, allocation or readback; no GPU addresses or shader/user contents |
| `RADISH_GMEM_CULL` | `1` | skip draws whose scissor bounds miss a tile |
| `RADISH_GMEM_VIEWPORT_REUSE` | `1` | carry viewport state across tiles (requires cull) |
| `RADISH_GMEM_DUMP` | `0` | print tile layout and cull/viewport counters per GMEM render |
| `RADISH_GMEM_STOP` | `-1` | flush and return after a given stage line; bisection helper |
| `RADISH_GMEM_DISABLE_FILE` | unset | override the bypass marker-file path |
| `RADISH_GFX_CACHE` | `1` | `0`: `cache = VK_NULL_HANDLE` in [`rd_CreateGraphicsPipelines`](../src/freedreno/radish/rd_graphics.c); `rd_pipeline_cache_restore` / `rd_pipeline_cache_store` |
| `RADISH_GFX_CACHE_DEBUG` | `0` | `RADISH_GFX_CACHE stage=… enabled=… hit=…`: [`rd_gfx_compile`](../src/freedreno/radish/rd_graphics.c) |
| `RADISH_GFX_PUSH_RANGES` | `1` | upload only the push-constant range declared for each vertex or fragment stage; `0` restores full uploads for comparison |
| `RADISH_GFX_CONST_REUSE` | `1` | retain immutable shader constants across consecutive same-pipeline draws; `0` re-uploads them for comparison; dynamic draw constants still refresh |
| `RADISH_QUERY_FREE_RENDER` | `1` | allow the query-free render fast path |
| `RADISH_RENDER_BATCH` | `0` | `1`: combine consecutive query-free color-only renders into one GPU submit when async sync is enabled |
| `RADISH_RENDER_BATCH_DEBUG` | `0` | log batched render groups |
| `RADISH_GMEM_FP16_SUBPASS` | `0` | experimental: run an eligible FP16 → BGRA8 two-subpass render tile by tile and fetch the FP16 input from GMEM |
| `RADISH_LOCAL_READ_PROTOTYPE` | `0` | experimental: with `RADISH_GMEM_FP16_SUBPASS=1`, also allow RGBA8 UNORM consumers and up to 64 producer draws; not extension support |
| `RADISH_NO_COVERAGE_PASS` | `0` | disable the coverage pass used by some query paths |
| `RADISH_ASYNC_DEPTH_STENCIL` | `0` | allow eligible tiled depth/stencil renders into the deferred submit window; `0` completes them synchronously |

## Transfers / copies

| Variable | Default | Effect |
| --- | --- | --- |
| `RADISH_GPU_IMAGE_COPY` | `1` | use a compute shader for eligible buffer↔image copies |
| `RADISH_GPU_IMAGE_COPY_SMALL` | `1` | allow GPU copies below the 512 KiB floor in async submits |
| `RADISH_GPU_IMAGE_COPY_BATCH` | `8` | max copies batched into one GPU submit (1–8) |
| `RADISH_GPU_IMAGE_COPY_DEBUG` | `0` | log GPU copy dispatches and batches |
| `RADISH_GPU_BUFFER_TRANSFER` | `1` | use compute for large buffer copies/fills |
| `RADISH_GPU_BUFFER_TRANSFER_DEBUG` | `0` | log GPU buffer transfers |
| `RADISH_CPU_IMAGE_COPY_BULK` | `1` | coalesce contiguous rows in CPU image copies |
| `RADISH_CPU_IMAGE_COPY_DEBUG` | `0` | log CPU image copy call counts |
| `RADISH_CPU_IMAGE_CLEAR_BULK` | `1` | bulk-fill CPU image clears |
| `RADISH_CPU_IMAGE_CLEAR_DEBUG` | `0` | log CPU image clear paths |
| `RADISH_IMAGE_TRANSFER_CACHE_RANGES` | `1` | flush/invalidate only touched cache ranges |
| `RADISH_IMAGE_TRANSFER_CACHE_DEBUG` | `0` | log cache maintenance ranges |

## Submit / compute batching

| Variable | Default | Effect |
| --- | --- | --- |
| `RADISH_WSI_FIFO_NO_THROTTLE` | unset | `1`: skip Mesa's legacy frame-callback FIFO throttle on compositors without `wp_fifo_manager_v1` (raises FPS, still presents at VSync) |
| `RADISH_ASYNC_QUEUE_SYNC` | `0` | pass sync-file fences to MSM instead of CPU-waiting each submit |
| `RADISH_ASYNC_QUEUE_SYNC_DEBUG` | `0` | log async submit/skip decisions |
| `RADISH_ASYNC_RENDER_FENCE` | `1` | allow an eligible tail render in an async submit to export its GPU fence; `0` forces the CPU signal fallback |
| `RADISH_FENCE_DEBUG` | `0` | log input-fence and shared-buffer fence state around low-level submits |
| `RADISH_COMPUTE_TAIL_FENCE` | `0` | request a fence fd only on the final batch of an eligible direct compute dispatch at the end of a non-async submit |
| `RADISH_NATIVE_INDIRECT` | `0` | use A5xx native indirect dispatch for eligible short, barrier-free SSBO compute kernels; set `0` to force CPU argument resolution |
| `RADISH_NATIVE_INDIRECT_DEBUG` | `0` | log native/CPU indirect selection and execution result; diagnostics only |
| `RADISH_NATIVE_DRAW_INDIRECT` | `0` | experimental GPU-native indexed/nonindexed indirect drawing for eligible query-free color-only sysmem renders; unsupported renders use CPU resolution |
| `RADISH_DRAW_INDIRECT_DEBUG` | `0` | log native/CPU indirect draw selection; diagnostics only |
| `RADISH_SUBMIT_TIMING` | `0` | print per-render host execution time, depth/stencil presence, async selection, and result |
| `RADISH_WAIT_TIMING` | `0` | print detailed submit-window wait timings and low-level/Vulkan submit IDs |
| `RADISH_SUBMIT_DIAG` | `0` | per-submit CPU summary: async selection, fence outcomes, command time, and submit/wait costs |
| `RADISH_SUBMIT_DIAG_EVERY` | `1` | log only every Nth submit when `RADISH_SUBMIT_DIAG` is on |
| `RADISH_PENDING_KERNEL_WAIT` | `1` | where supported, sleep in the kernel until a binary fence is installed, without waiting for GPU completion; `0` uses the legacy fallback |
| `RADISH_PENDING_BLOCKING_WAIT` | `0` | legacy fallback only: yield while checking for binary-fence publication instead of sleeping 1 ms between checks |
| `RADISH_BATCH_CHUNKS` | `1` | max compute chunks per submit; `2`/`4`/`8` batch multiple chunks, while eligible dispatches still defer at `1` when async sync is enabled |
| `RADISH_WINDOW_WAIT_OLDEST` | `1` | drain only the oldest submit-window slot instead of the whole window |
| `RADISH_GROUPS` | `0` | plain workgroup batching override |
| `RADISH_SHARED_GROUPS` | `1` | shared-memory workgroup batching |
| `RADISH_BARRIER_GROUPS` | `0` | barrier workgroup batching override |
| `RADISH_TILED_BATCH_CHUNKS` | `1` | tiled compute chunks per submit |
| `RADISH_TILED_GROUPS_X` | `1` | tiled workgroup X factor (`2` enables x2 tiling) |
| `RADISH_WAVESIZE` | unset (`IR3_SINGLE_ONLY`) | `double`: `IR3_DOUBLE_ONLY`; `any`: `IR3_SINGLE_OR_DOUBLE` ([`rd_real_wavesize`](../src/freedreno/radish/rd_pipeline.c)) |

`RADISH_SUBMIT_DIAG` reports `cmd_wall_ns` for the command loop and `cmd_host_ns`
for the same loop minus the measured submit and wait calls. The latter includes
command preparation, CPU-side commands, and any waits internal to them that are
not measured separately. `submit_ready_ns` includes flushing each low-level
submit until the kernel result and any requested output fence fd are ready;
`wait_export_ns` and `wait_export_result` cover exporting and merging input
wait fences. `out_fence_export_failures` counts missing requested output fds.
`completion_wait_ns` includes full-window drain waits (also shown by reason)
but not `oldest_wait_ns`, which only covers waiting for a single window slot.
Low-level submits issued for Vulkan submit `id` have counters in
`(seq_before, seq]`. Enable `RADISH_WAIT_TIMING=1` alongside diagnostics to see
the current low-level counter as `id` and the Vulkan submit as `vk_id` on
detailed wait lines.

`RADISH_COMPUTE_TAIL_FENCE` requires `RADISH_BATCH_CHUNKS=8`, a softpin device,
and importable signal syncs. It does not apply while profiling or tracing. If
the final batch's fence cannot be used, the driver waits and signals on the CPU.

A5xx native indirect dispatch is opt-in (`RADISH_NATIVE_INDIRECT=1`) for short, non-looping,
single-wave-size SSBO kernels accepted by the bounded submit window. Set
`RADISH_NATIVE_INDIRECT=0` to force CPU argument resolution. Shared memory,
barriers, atomics/coherent accesses, sampling, private memory and active queries
retain the CPU-resolved chunk path. Profiling and tracing also retain that path.
Dispatch dimensions and `gl_NumWorkGroups` are read on the GPU; only the three
argument words are copied into padded driver-parameter storage. This conservative
eligibility gate avoids bypassing CPU workgroup chunking for complex kernels. No
extension advertisement changes.

Host packet/eligibility checks:
`python3 src/freedreno/tests/radish_indirect_packet_test.py --build /path/to/host-build`.
On the A506, select a staged ICD and run
`python3 src/freedreno/tests/radish_indirect_test.py --glslc 'glslangValidator -V'`.
The probe compares native off/on and async off/on, GPU-produced 3D grids,
zero dimensions, repeated submissions, nonzero binding/argument offsets,
final-12-byte arguments, sentinels and barrier-kernel fallback. It enables selection
diagnostics and requires the barrier-free cases to run natively when requested.
GPU readback checks execution correctness; host packet checks alone do not validate hardware.

The focused probe passed on vince/A506 with native off/on crossed with async
off/on: 96 checked indirect dispatches, including 24 confirmed native selections,
with no new kernel messages. This covers the probe's small grids and zero
dimensions, not arbitrary workloads or performance. On a phone without a GLSL
compiler, use `--shader-directory` with host-compiled `producer.spv`, `consumer.spv`
and `barrier.spv`.

See the [on-device benchmark matrix](radish-benchmark-matrix.md) for sweeps
and diagnostics-free comparisons.

## Descriptors / sampling / compatibility

| Variable | Default | Effect |
| --- | --- | --- |
| `RADISH_DESCRIPTOR_ARENA` | `1` | arena-allocate draw descriptor snapshots |
| `RADISH_DRAW_DESCRIPTOR_CACHE` | `1` | reuse snapshots for adjacent primary direct draws with unchanged descriptor state; requires the arena. `0` leaves arena allocation enabled |
| `RADISH_LAYOUT_COMPATIBILITY_CACHE` | `1` | cache pipeline-layout compatibility hashes |
| `RADISH_LAYOUT_COMPATIBILITY_DEBUG` | `0` | log layout compatibility computation |
| `RADISH_SW_TEXEL_FETCH` | `0` | force the software texture-sampling fallback |
| `RADISH_GTK_YCBCR_COMPAT` | `0` | relaxed layout compatibility for GTK YCbCr descriptor sets |
| `RADISH_A506_RB_DP2_WORKAROUND` | `1` | A506 RB depth-plane errata workaround |
