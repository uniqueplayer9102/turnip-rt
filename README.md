# Radish

Experimental **compute-first** Vulkan driver for Adreno 5xx, targeting on-device
inference. Graphics support exists but is secondary; the GPU budget at run time is
compute.

This branch carries the radish driver work. The inherited turnip-rt ray-tracing
spike is preserved on the [`old/main`](../../tree/old/main) branch.

Driver name as reported by Vulkan:

```
Radish Adreno 506 (experimental compute)
```

## Source layout

The driver lives in Mesa's turnip-rt tree:

```
src/freedreno/radish/
    rd_private.h        shared structures and prototypes
    rd_command.c        command buffer recording
    rd_device.c         device creation, queue, GMEM query
    rd_instance.c       physical device, extensions, DRM node properties
    rd_pipeline.c       ir3 pipeline compilation
    rd_pipeline_cache.cpp  pipeline cache
    rd_graphics.c       render execution: sysmem (bypass), GMEM, tiled depth/stencil
    rd_queue.c          submit sequencing, submit window, GPU transfer dispatch
    rd_memory.c         BO allocation, dmabuf import/export
    rd_image.c          image layout, DRM format modifiers, image transfers
    rd_image.h          image/transfer structures
    rd_resources.c      resource and sampler descriptor emission
    rd_descriptor.c     descriptor sets
    rd_sampling.c       software texture-sampling fallback preparation
    rd_sampling.h       sampling key structures
    rd_nir_resources.c  resource lowering pass
    rd_nir_sampling.c   software sampling lowering pass
    rd_nir_robust.c     bounds-check lowering pass
    rd_transfer.c       buffer copies, fills, updates
    rd_format.c         format translation tables
    rd_format.h         format translation prototypes
    rd_query.c          queries
    rd_event.c          events
    rd_wsi.c            WSI integration
    rd_trace.c          GPU/CPU tracing
    rd_trace.h          trace structures
```

Made-for reference, used throughout:

```
src/gallium/drivers/freedreno/a5xx/    fd5_emit.c, fd5_gmem.c, fd5_program.c
src/freedreno/common/                   fd5_hw.h register defines
src/freedreno/registers/adreno/a5xx.xml register semantics
```

## Extension support and validation limits

The experimental driver advertises `VK_EXT_debug_utils`, `VK_KHR_map_memory2`,
`VK_KHR_shader_non_semantic_info`, `VK_KHR_shader_expect_assume`, and
`VK_EXT_subgroup_size_control`. Debug messenger dispatch is host-tested;
debug-utils labels still require A506 hardware validation. Mapping (including
cache maintenance), vertex storage-image reads, and full-subgroup behavior also
require A506 hardware validation. Vertex storage-image writes/unsupported image
operations are rejected; subgroup size control is compute-only with API size 16.
Placed/reserved mappings (`VK_EXT_map_memory_placed`) are not supported.

Graphics mode advertises `fillModeNonSolid` for line and point polygon
rasterization. Wide lines and large points remain unadvertised. A506 pixel
validation is still required: run
`python3 src/freedreno/tests/radish_polygon_mode_test.py --build /path/to/host-build`
for host state checks, and
`python3 src/freedreno/tests/radish_polygon_mode_probe.py --icd-json /path/to/staged/radish_icd.aarch64.json`
on the device for fill/line/point, winding/culling, primary/secondary recording,
and sysmem/GMEM pixel checks.

Input attachments occupy texture slots 16–19. `TPL1_FS_TEX_COUNT` is an unsigned
32-bit register in `src/freedreno/registers/adreno/a5xx.xml` (offset `0xe750`),
included by `src/freedreno/common/fd5_hw.h`; 20 is representable without truncation.
This register evidence does not establish A506 execution correctness for those
slots: input-attachment rendering still requires hardware validation.
Queue event waits have no host-side timeout: Vulkan permits `vkSetEvent` to
arbitrarily lag its wait. Short condition waits poll for device loss without
applying the five-second GPU watchdog budget to valid host synchronization.

## Building

Radish is a Vulkan driver inside Mesa that talks to the Adreno DRM device
through freedreno's `fd_pipe`/`fd_device` layer. It is selected with the
`radish` vulkan driver:

```sh
meson setup build -Dvulkan-drivers=radish -Dplatforms=wayland
meson compile -C build vulkan_radish radish_icd
```

The resulting library installs as `libvulkan_radish.so` and is selected through
the Vulkan loader's ICD JSON, e.g. `VK_DRIVER_FILES=/path/to/radish_icd.aarch64.json`.
Meson selects the manifest suffix for the target architecture. For an uninstalled
build, point the manifest's `library_path` at the built library before using it.

Radish is in `needs_flex_bison`, so the radish build pulls in flex and bison
like the other Vulkan drivers.

## Runtime options

All options are read from the environment. Defaults below are the compiled-in
values; a running compositor can also be switched to bypass with a marker file
(see GMEM below).

### Core / debug

| Variable | Default | Effect |
| --- | --- | --- |
| `RADISH_GRAPHICS` | `1` | expose the graphics queue family |
| `RADISH_IMAGELESS_FRAMEBUFFER` | `0` | experimental graphics-only advertisement of `VK_KHR_imageless_framebuffer` and its feature; uses common-runtime begin-time attachment views; Vulkan stays at 1.1. See `src/freedreno/tests/radish_imageless_validation.md` for validation and limitations |
| `RADISH_DEBUG` | unset | broader pipeline/debug output |
| `RADISH_DEBUG_ERRORS` | `0` | log validation failures; print GMEM size/base at device creation |
| `RADISH_DEBUG_QUERIES` | `0` | log query activity |
| `RADISH_RENDER_QUERY_DEBUG` | `0` | log per-draw render query counters |
| `RADISH_RESOURCE_DIAGNOSTICS` | `0` | dump resource/sampler/image descriptor words |
| `RADISH_READONLY_BO_TRACKING` | `0` | opt-in submit-time access classification for shader, sampled/storage, attachment, and timing BOs |
| `RADISH_PROFILE` | `0` | per-command CPU/submit timing to stderr |
| `RADISH_GPU_ELAPSED` | unset | `1` + `RADISH_PROFILE=1`: [`rd_gpu_elapsed_prepare`](src/freedreno/radish/rd_queue.c), [`rd_execute_dispatch`](src/freedreno/radish/rd_queue.c) |
| `RADISH_GPU_ELAPSED_CALIBRATION` | unset | `mad`, `mad-unroll4`, `copy`, `shared-hot`, `packed-a`: [`rd_execute_dispatch`](src/freedreno/radish/rd_queue.c) |
| `RADISH_TRACE` | unset | path to write a GPU/CPU trace file |

`RADISH_TRACE` writes a versioned text stream. `Q` records when retired timestamp
slots are resolved. Each `C` record describes one command: `host_start` is an
absolute host timestamp, while `host`, `flush`, `wait`, and `gpu` are durations
in nanoseconds. `gpu_first` and `gpu_last` remain raw GPU ticks for correlation;
`slots` counts submits attributed to the command, and `invalid` counts missing,
zero, or reversed timestamp pairs excluded from `gpu`. Timestamp slots are read
only after their submits retire.

### Render path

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
| `RADISH_GFX_CACHE` | `1` | `0`: `cache = VK_NULL_HANDLE` in [`rd_CreateGraphicsPipelines`](src/freedreno/radish/rd_graphics.c); `rd_pipeline_cache_restore` / `rd_pipeline_cache_store` |
| `RADISH_GFX_CACHE_DEBUG` | `0` | `RADISH_GFX_CACHE stage=… enabled=… hit=…`: [`rd_gfx_compile`](src/freedreno/radish/rd_graphics.c) |
| `RADISH_GFX_PUSH_RANGES` | `1` | upload only the push-constant range declared for each vertex or fragment stage; `0` restores full uploads for comparison |
| `RADISH_GFX_CONST_REUSE` | `1` | retain immutable shader constants across consecutive same-pipeline draws; `0` re-uploads them for comparison; dynamic draw constants still refresh |
| `RADISH_QUERY_FREE_RENDER` | `1` | allow the query-free render fast path |
| `RADISH_RENDER_BATCH` | `0` | `1`: combine consecutive query-free color-only renders into one GPU submit when async sync is enabled |
| `RADISH_RENDER_BATCH_DEBUG` | `0` | log batched render groups |
| `RADISH_GMEM_FP16_SUBPASS` | `0` | experimental: run an eligible FP16 → BGRA8 two-subpass render tile by tile and fetch the FP16 input from GMEM |
| `RADISH_LOCAL_READ_PROTOTYPE` | `0` | experimental: with `RADISH_GMEM_FP16_SUBPASS=1`, also allow RGBA8 UNORM consumers and up to 64 producer draws; not extension support |
| `RADISH_NO_COVERAGE_PASS` | `0` | disable the coverage pass used by some query paths |
| `RADISH_ASYNC_DEPTH_STENCIL` | `0` | allow eligible tiled depth/stencil renders into the deferred submit window; `0` completes them synchronously |

### Transfers / copies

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

### Submit / compute batching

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
| `RADISH_WAVESIZE` | unset (`IR3_SINGLE_ONLY`) | `double`: `IR3_DOUBLE_ONLY`; `any`: `IR3_SINGLE_OR_DOUBLE` ([`rd_real_wavesize`](src/freedreno/radish/rd_pipeline.c)) |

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

See the [on-device benchmark matrix](docs/radish-benchmark-matrix.md) for sweeps
and diagnostics-free comparisons.

### Descriptors / sampling / compatibility

| Variable | Default | Effect |
| --- | --- | --- |
| `RADISH_DESCRIPTOR_ARENA` | `1` | arena-allocate draw descriptor snapshots |
| `RADISH_DRAW_DESCRIPTOR_CACHE` | `1` | reuse snapshots for adjacent primary direct draws with unchanged descriptor state; requires the arena. `0` leaves arena allocation enabled |
| `RADISH_LAYOUT_COMPATIBILITY_CACHE` | `1` | cache pipeline-layout compatibility hashes |
| `RADISH_LAYOUT_COMPATIBILITY_DEBUG` | `0` | log layout compatibility computation |
| `RADISH_SW_TEXEL_FETCH` | `0` | force the software texture-sampling fallback |
| `RADISH_GTK_YCBCR_COMPAT` | `0` | relaxed layout compatibility for GTK YCbCr descriptor sets |
| `RADISH_A506_RB_DP2_WORKAROUND` | `1` | A506 RB depth-plane errata workaround |

### On-device hardware-binning regression

`src/freedreno/tests/radish_hw_binning_probe.{c,vert,frag}` and
`radish_hw_binning_test.py` provide a standalone, real Vulkan GPU-readback test.
The runner starts **two fresh processes**, with `RADISH_GMEM_HW_BINNING=0` and
`=1` (environment options are cached). It rejects non-Radish devices and
requires four RGBA8 GMEM layout diagnostics per process, each with more than
two tiles; a sysmem bypass cannot masquerade as GMEM coverage. The runner uses
an isolated, nonexistent bypass-marker path without changing the compositor's
marker or installing/modifying an ICD.

Each process renders four 1024x768 frames: indexed/nonindexed draws crossed
with regular/primitive-heavy workloads. Every frame includes disjoint scissor
rectangles with descriptor state A → B → B (the last B is reused without a
rebind), zero-width and zero-height scissors between visible draws, clear-only
gaps, and a visible 2x2 origin anchor. The indexed draws exercise a nonzero
index-buffer offset, `firstIndex`, and negative `vertexOffset`. The heavy
frames repeat small geometry at the origin, concentrating primitive/VSC
pressure without full-surface overdraw; the stress pixels are not overwritten
by later draws. Every pixel must match an exact CPU RGBA8 reference, and the
four raw readbacks must also be byte-identical between off/on processes.
The runner enables `RADISH_GMEM_HW_BINNING_DEBUG=1` and separately reports
pixel correctness, actual HW-selected renders, observed overflow, and missing
VSC count writes. `--require-hw-binning` and `--require-overflow` fail unmet
coverage (including unsupported/incomplete diagnostics). Old drivers without
these diagnostics can provide only a pixel-only result; HW selection remains
unknown. A missing write (`UINT32_MAX`) is not reported as overflow. Debugging
uses existing probe results and does not change eligibility or GPU work.
Device errors, wrong pixels, timeouts, missing completion, and truncated
readbacks are failures. Explicit missing Radish/format/GMEM availability is
reported as `SKIP/UNSUPPORTED` with exit status 77, not a passing GPU test.

Host compile/staging (requires a C compiler, Vulkan headers/loader and a GLSL
compiler; repository headers are included automatically):

```sh
python3 src/freedreno/tests/radish_hw_binning_test.py \
  --compile-only --glslc "glslangValidator -V" \
  --output-directory /tmp/radish-hw-binning-stage
python3 src/freedreno/tests/radish_hw_binning_runner_test.py
```

If only a versioned loader is installed, use
`--vulkan-library /usr/lib/x86_64-linux-gnu/libvulkan.so.1` instead of the default
`-lvulkan`. `--include`, `--cc`, and `--vulkan-library` can select target headers,
compiler, and loader. Copy the staged `vert.spv` and `frag.spv` to the phone,
then compile the probe with the phone's C compiler and run against the staged
Radish ICD (whose `library_path` must point to the built Radish library):

```sh
python3 src/freedreno/tests/radish_hw_binning_test.py \
  --shader-directory /path/to/radish-hw-binning-stage \
  --icd-json /path/to/staged/radish_icd.aarch64.json \
  --output-directory /tmp/radish-hw-binning-results \
  --stress-primitives 262144 --timeout 180
```

The retained `hw-0.rgba` and `hw-1.rgba` files each contain four consecutive,
tightly packed 1024x768 RGBA8 frames. Increasing `--stress-primitives` (even,
2–2000000) increases primitive pressure; it may also exceed device watchdog
budgets. Do not treat a timeout/device loss as an unsupported result.

**Validation limits:** pixel equality alone does not establish HW selection or
overflow coverage. Version-1 debug diagnostics prove selection only when
`selected=1`; active-pipe counts at the capacity limit prove overflow, whereas
poisoned counts indicate missing writes. Missing/partial diagnostics remain an
incomplete pixel-only result, and unmet required coverage is a failure. This
probe and its GPU-free runner contracts are host-validated; these diagnostics
have not yet been exercised on Adreno by this change. Neither this hardware test
nor its compile step is added to `radish-check.sh` or the Meson host gate.
The new test code was AI-generated.

### GMEM eligibility and the bypass marker

GMEM is the default for passes it accepts. A running compositor can fall back
to bypass without a restart by creating a marker file:

```sh
touch ~/.local/radish/gmem_disabled   # bypass path
rm ~/.local/radish/gmem_disabled      # GMEM path
```

`gmem_disabled` wins over the environment default, so it also reverts a
process started without `RADISH_GMEM=0`. The path can be overridden with
`RADISH_GMEM_DISABLE_FILE`.

A pass takes the GMEM path only when it has a single color attachment at one
sample, no depth/stencil, no queries, no barriers, no input
attachments, a single layer, no multiview, and at least `RADISH_GMEM_MIN_DRAWS`
draws. Indirect draws are CPU-resolved on the GMEM path, like sysmem;
everything else keeps using bypass. Within a GMEM render, program and
linkage state is cached across consecutive draws with the same pipeline; any
draw that emits program state is pinned so tile culling cannot skip it.

`RADISH_GMEM_FP16_SUBPASS=1` is a separate A506 prototype for a single-sample
FP16 color subpass followed by a BGRA8 subpass with a framebuffer-local input
dependency. It removes the sysmem input fetch between subpasses, but still
stores the FP16 image when later `LOAD` operations need it. Use
`RADISH_GMEM_DUMP=1` to see `RADISH_GMEM_FP16_SUBPASS` tile and store counts.
See the [on-device pixel tests](docs/radish-benchmark-matrix.md) before enabling it.

`RADISH_LOCAL_READ_PROTOTYPE=1` additionally permits an FP16 RGBA producer to
feed an RGBA8 UNORM consumer (as well as BGRA8 UNORM), and raises the producer
limit from 16 to 64 recorded draws, including load-op clears. Each active tile
replays the complete producer stream so cached program state cannot be culled
away; state-changing draws receive idle waits. The input descriptor remains
strictly FP16 RGBA with identity swizzle; other producer formats, sRGB/integer
outputs, arrays, nonzero input indices/output locations, and multiple consumer
draws are not supported. The existing two-subpass framebuffer-local dependency,
single-layer/single-sample, no depth/stencil, no barriers/queries/indirect draws,
no shader side effects or target feedback, and linear-view restrictions remain.
Unsupported patterns fall back to sysmem. This flag requires
`RADISH_GMEM_FP16_SUBPASS=1`; neither default behavior nor extension advertisement
changes. It does not implement dynamic-rendering local-read remapping or
suspend/resume, and `VK_KHR_dynamic_rendering_local_read` remains unadvertised.
Adreno 506 hardware pixel validation is still required for the new cases.

## Supported extensions

Names below omit the `VK_` prefix. Instance extensions:

```
EXT_debug_utils                  KHR_surface
KHR_get_surface_capabilities2    KHR_surface_maintenance1
EXT_surface_maintenance1         EXT_headless_surface
KHR_get_physical_device_properties2  KHR_device_group_creation
KHR_external_memory_capabilities KHR_external_fence_capabilities
KHR_external_semaphore_capabilities
```

`KHR_wayland_surface`, `KHR_xcb_surface`, and `KHR_xlib_surface` are advertised
only when their platform support is compiled in. Device extensions:

```
KHR_swapchain                     KHR_incremental_present
KHR_device_group                  KHR_descriptor_update_template
KHR_maintenance1                  KHR_maintenance3
KHR_sampler_ycbcr_conversion      KHR_bind_memory2
KHR_get_memory_requirements2      KHR_external_memory
KHR_external_memory_fd            KHR_external_semaphore
KHR_external_semaphore_fd         EXT_external_memory_dma_buf
EXT_queue_family_foreign          KHR_synchronization2
KHR_image_format_list             EXT_image_drm_format_modifier
EXT_physical_device_drm           KHR_storage_buffer_storage_class
KHR_16bit_storage                 KHR_8bit_storage
KHR_shader_float16_int8           KHR_relaxed_block_layout
KHR_sampler_mirror_clamp_to_edge  EXT_host_query_reset
KHR_copy_commands2               KHR_push_descriptor
KHR_map_memory2                  KHR_shader_non_semantic_info
KHR_shader_expect_assume         EXT_subgroup_size_control
KHR_swapchain_maintenance1       EXT_swapchain_maintenance1
KHR_calibrated_timestamps        GOOGLE_display_timing
EXT_multi_draw                   EXT_private_data
EXT_memory_priority
```

`EXT_memory_priority` accepts allocation hints, but all priorities currently
have the same effect; it does not change kernel eviction or residency policy.

`KHR_external_semaphore[_fd]` is only advertised when the render node supports
sync file import and export. `KHR_timeline_semaphore` is advertised when the
render node's syncobj support includes the required timeline features.
`KHR_present_id` and `KHR_present_wait` require both graphics and timeline
support. `EXT_multi_draw` is graphics-only; swapchain, swapchain maintenance,
incremental present, and display timing extensions are disabled in compute-only
mode. Queue event waits do not expire while the device remains healthy; an
actual device loss interrupts their short condition-wait polling cycles.

For YCbCr conversion, put the sampler in `pImmutableSamplers` on a combined
image sampler binding and use an image view with the same conversion state.
Vulkan requires the conversion to be fixed at pipeline creation
([VUID 02738](https://docs.vulkan.org/refpages/latest/refpages/source/VkWriteDescriptorSet.html#VUID-VkWriteDescriptorSet-descriptorType-02738)).
Radish logs an error and invalidates the affected descriptor on an
incompatible write or copy.

Radish supports 8- and 16-bit UNORM YCbCr with two or three planes for 4:2:0
and 4:2:2, and three planes for 4:4:4. It does not support padded 10/12-bit
formats, single-plane packed 4:2:2, or `VK_EXT_ycbcr_2plane_444_formats`.

Push constants go to 256 bytes (Vulkan's minimum is 128), sized through
`RD_MAX_PUSH_CONSTANTS_SIZE`.

## Hardware

Validated on the Adreno 506 (MSM8953) of the Xiaomi Redmi 5 Plus (`vince`),
driving a 1080x2160 DSI panel under Phoc/Phosh. Other Adreno 5xx parts are not
currently supported: device selection accepts only GPU ID 506.

A5xx caps that shape the render path:

| Property | Value |
| --- | --- |
| GMEM size | 0x22000 |
| GMEM base | 0x100000 |
| tile_align_w | 64 |
| tile_align_h | 32 |
| tile_max_w | 1024 |
| `RD_IMAGE_MAX_2D_SIZE` | 8192 |
| `RD_IMAGE_MAX_LEVELS` | 14 |
| `RD_MAX_SHARED_SIZE` | 16384 |
| `RD_MAX_WORKGROUP_INVOCATIONS` | 256 |

## GMEM vs sysmem, measured

Both paths were timed by submitting a clear plus stacked triangle draws to a
1080x2160 RGBA8 attachment and waiting on each submit, so the figure is
per-submit GPU work rather than one-shot pipeline compile time. Adreno 506,
17x4 tiles, 64x544 bins:

| Workload | sysmem | GMEM | Delta |
| --- | --- | --- | --- |
| clear + store only | 4.0 ms | 5.3 ms | GMEM slower |
| 512 triangles/submit | 419.7, 430.0, 418.2 ms | 354.6, 355.8, 355.8 ms | GMEM 15.5% faster |
| 1024 triangles/submit | 855.5 ms | 705.7 ms | GMEM 17.5% faster |

Readback pixels matched byte for byte between the two paths, and no GPU faults
were logged across any run.

The clear-only case being slower is expected: with nothing to amortise them,
the per-tile restore and store blits cost more than they save. The win shows
up as soon as there are real draws, which is why GMEM is the default for the
passes it accepts. These figures predate the draw-count threshold, viewport
reuse, and program cache; re-measure before quoting them for current builds.

## Known limitations

Some operations are rejected rather than executed with incorrect ordering or
unsupported hardware state:

- Event waits inside a render are supported when each event's last local state
  change is a set before that render in the same command buffer. These waits
  execute before the entire aggregated render (a conservative dependency), and
  their barriers still apply to the next recorded draw. Inherited-render waits,
  signals from other command buffers, and waits following an in-render event
  state change remain rejected: hoisting could otherwise precede the signal.
  In-render timestamps are supported on the synchronous path:
  `rd_execute_render` splits the aggregated render at each timestamp,
  restoring/storing attachments between parts so the recorded position is
  preserved. Timestamp renders are excluded from async deferred execution
  (`can_defer` / async-sync window), so they drain for CPU ordering instead
  of being hoisted.
- Vertex storage-image reads support ordinary, non-array 2D images via the
  texture path, and `imageSize()` queries those images through the vertex
  image-dimension constants. Writes/atomics, coherent or volatile reads, other
  dimensions, and unsupported shader stages remain rejected; vertex IBO state and the
  additional texture coordinate/descriptor cases are not yet validated.
- Sampled array and cube-array images whose layer pitch cannot be encoded by
  the native texture descriptor are rejected at image creation.
  `RADISH_SW_TEXEL_FETCH` changes dispatch lowering only for images already
  accepted by creation/import validation; it does not relax that pitch check.

## Related repository

Docs, CTS ledgers and tablet scripts live separately in
[jethac/radish](https://github.com/jethac/radish).
