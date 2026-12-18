# Radish

Experimental **compute-first** Vulkan driver for Adreno 5xx, built for on-device
inference. Graphics is supported too, but it gets whatever is left over after
compute.

- Target: Adreno 506 (MSM8953) on the Xiaomi Redmi 5 Plus (`vince`)
- Vulkan name: `Radish Adreno 506 (experimental compute)`
- Lives in Mesa's turnip-rt tree; the old ray-tracing spike is on
  [`old/main`](../tree/old/main)

## Layout

`src/freedreno/radish/` holds the driver. The pieces that matter most:

| File | Role |
| --- | --- |
| `rd_queue.c` | submits, submit window, GPU transfer dispatch |
| `rd_graphics.c` | render execution: sysmem, GMEM, tiled depth/stencil |
| `rd_image.c` | image layout, DRM modifiers, image transfers |
| `rd_resources.c` | resource + sampler descriptor emission, image constants |
| `rd_pipeline.c` | ir3 pipeline compilation (compute) |
| `rd_command.c` | command buffer recording |
| `rd_nir_resources.c` | resource lowering pass |
| `rd_nir_sampling.c` | software sampling lowering |
| `rd_memory.c` | BO allocation, dmabuf import/export |
| `rd_event.c`, `rd_query.c`, `rd_wsi.c`, `rd_trace.c` | events, queries, WSI, tracing |
| `rd_format.c/.h`, `rd_descriptor.c`, `rd_sampling.c/.h`, `rd_nir_robust.c`, `rd_transfer.c` | helpers |

Reference sources (not part of radish):

```
src/gallium/drivers/freedreno/a5xx/     fd5_emit.c, fd5_gmem.c, fd5_program.c
src/freedreno/common/                   fd5_hw.h register defines
src/freedreno/registers/adreno/a5xx.xml register semantics
```

## Validation status

Several things pass host tests and still need an Adreno 506 run: debug-utils
labels, mapping and its cache maintenance, vertex storage-image reads, subgroup
behavior, and input-attachment rendering. Input attachments use texture slots
16-19, and `TPL1_FS_TEX_COUNT` is a full 32-bit register, so 20 fits.

Things that get rejected: vertex storage-image writes, coherent/volatile/atomic
access on them, `VK_EXT_map_memory_placed`, wide lines and large points.
Subgroup size control only works on compute, with API size 16.

Polygon modes (graphics only, `fillModeNonSolid`):

```sh
python3 src/freedreno/tests/radish_polygon_mode_test.py --build /path/to/host-build
python3 src/freedreno/tests/radish_polygon_mode_probe.py \
  --icd-json /path/to/staged/radish_icd.aarch64.json   # on device
```

Queue event waits have no host-side timeout. Vulkan lets `vkSetEvent` happen
at any later time, so the condition waits only poll for device loss and do not
count against the 5-second GPU watchdog.

## Building

Radish is a Vulkan driver inside Mesa, talking to the Adreno DRM device through
freedreno's `fd_pipe`/`fd_device` layer.

```sh
meson setup build -Dvulkan-drivers=radish -Dplatforms=wayland
meson compile -C build vulkan_radish radish_icd
```

This builds `libvulkan_radish.so` plus an ICD manifest
(`radish_icd.<arch>.json`). Point the loader at it:

```sh
VK_DRIVER_FILES=/path/to/radish_icd.aarch64.json
```

For an uninstalled build, edit the manifest's `library_path` to the built
library. The build pulls in flex and bison (`needs_flex_bison` in meson), same
as the other Vulkan drivers.

## Runtime options

All `RADISH_*` environment variables, their defaults, and diagnostics notes are
in [docs/radish-options.md](docs/radish-options.md). See the
[on-device benchmark matrix](docs/radish-benchmark-matrix.md) for sweeps and
diagnostics-free comparisons.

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
- Vertex storage-image reads are supported for non-coherent 1D/2D/3D/cube and
  arrayed views through the ISAM texture path, with `imageSize()` fed by the
  vertex image-dimension constants. Writes, atomics, coherent/volatile access and
  unsupported shader stages remain rejected; vertex IBO state and the extra
  coordinate/descriptor cases are not yet validated.
- Sampled array and cube-array images whose layer pitch will not fit the
  native texture descriptor are rejected at image creation if the format is
  compressed. Uncompressed ones are created now; compute reads them through the
  software texel-fetch fallback, while graphics still rejects the draw. The
  pitch limit itself still applies to anything that has to match the
  descriptor, so `RADISH_SW_TEXEL_FETCH` is not a way around it.

## Related repository

Docs, CTS ledgers and tablet scripts live separately in
[jethac/radish](https://github.com/jethac/radish).
