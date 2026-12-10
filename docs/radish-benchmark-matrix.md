# Radish on-device benchmark matrix

Keep the driver build, workload/input, compositor, refresh rate, and power and
thermal conditions fixed. Warm up consistently, repeat each row, record the
exact environment, and check the output against the baseline. Use a fresh
process for each row; restart the compositor too when changing its driver options.

| Sweep | Settings |
| --- | --- |
| Compute batching | `RADISH_BATCH_CHUNKS=1/2/4/8`, with async sync and tail fences off initially. |
| Queue sync | Repeat the batching rows with `RADISH_ASYNC_QUEUE_SYNC=1`. On a workload with pending binary fences, compare `RADISH_PENDING_KERNEL_WAIT=1` against `=0`. With `=0`, `RADISH_PENDING_BLOCKING_WAIT=0/1` selects the legacy sleep/yield fallback. Include CPU time as well as frame intervals. |
| Tail fence | Compare `RADISH_COMPUTE_TAIL_FENCE=0/1` with `RADISH_BATCH_CHUNKS=8` and async sync off, using an eligible final direct dispatch and an importable signal sync. |
| Wave size | Compare `RADISH_WAVESIZE` unset, `double`, and `any`. |
| Workgroups per chunk | Sweep `RADISH_SHARED_GROUPS` (default `1`, eligible barrier kernels), `RADISH_GROUPS` (default `0`, plain kernels), and `RADISH_BARRIER_GROUPS` (default `0`, barrier kernels) one at a time. The barrier override takes precedence over the shared setting. |
| Draw snapshots | Compare `RADISH_DRAW_DESCRIPTOR_CACHE=0/1` with `RADISH_DESCRIPTOR_ARENA=1` on a graphics workload. |
| Graphics push constants | Compare `RADISH_GFX_PUSH_RANGES=0/1` using the pixel and submit-time probe below. |
| Tile-local FP16 input | After the pixel test below passes, compare `RADISH_GMEM_FP16_SUBPASS=0/1` with `RADISH_RENDER_BATCH=1` in an isolated Phoc session, then on the real panel. |

**FP16 correctness on the A506:** with the staged Radish ICD selected in
`VK_DRIVER_FILES`, run:

```sh
python3 src/freedreno/tests/radish_fp16_render_test.py --include include --gmem-subpasses
```

Use `--vulkan-library=-l:libvulkan.so.1` if only the versioned loader is
installed. The probe compares sysmem and GMEM pixels across partial updates,
verifies that the FP16 attachment can skip stores when allowed, and checks
that a nonlocal dependency stays on the regular path. Do not enable the
prototype in the login session if a test fails or the kernel reports a GPU fault.

**Graphics push constants on the A506:** select the staged ICD with
`VK_DRIVER_FILES`, then run from the repository root:

```sh
python3 src/freedreno/tests/radish_multi_draw_probe.py --include include --push-ranges
```

This runs both settings in fresh processes. Check that `DEVICE` names Radish.
Each run checks all 16,384 pixels of a grid recorded first in a primary and then
in a secondary command buffer. Vertex and fragment push values change between
draws at byte offsets 252 and 20, respectively. `PUSH_SUBMIT` times 127 ordinary
draws per frame from queue submit through completion, excluding recording and
readback (4 warmups, 24 timed frames). Repeat with `RADISH_GMEM=0` to isolate
the direct path. To compare actual presentation with GLES2, use the
[same-scene Phoc procedure](../build-support/phoc/README.md#comparing-radish-with-gles2).

**Record:** wall-clock time to completion, latency to the first usable result
from the same start point, Vulkan and low-level submit counts, compute chunk
counts, drain counts and time by reason, GPU elapsed time where measured, and
p95/p99 intervals between actual presentations (not frame submission times).
Record workload failures, device loss/timeouts, and kernel GPU faults or resets
even when timing data is incomplete.

**Discovery runs:** start with `RADISH_SUBMIT_DIAG=1` (log every submit) and add
`RADISH_WAIT_TIMING=1` for individual wait/drain lines. Use the submit IDs and
`seq - seq_before` to distinguish Vulkan from low-level submits. Use
`RADISH_ASYNC_QUEUE_SYNC_DEBUG=1` or `RADISH_RESOURCE_DIAGNOSTICS=1` only to
investigate path selection or deferred-window occupancy. In a separate compute
run, `RADISH_PROFILE=1` reports dispatched chunks; add `RADISH_GPU_ELAPSED=1`
for GPU elapsed samples on supported dispatches and keep only `valid=1` samples.
`RADISH_RENDER_GPU_TIMING=1` is available for render GPU timing. Profiling and
`RADISH_TRACE` change submit behavior; do not use them to time async or tail-fence
comparisons. Mark diagnostic-only or unavailable measurements as such.

**Final run:** rerun the baseline and selected rows from a clean environment
with only the workload and tuning options set. Leave all driver diagnostics
off: no profiling, GPU timing/calibration, tracing, submit/wait timing, submit
diagnostics, debug, resource dumps, or GMEM dumps. Use application wall-clock
and presentation timestamps for the final comparison; keep the discovery
logs separate.

## A506 feature validation checklist

A host suite pass does not establish GPU behavior. For each device run, record
commit, kernel, firmware, device, ICD path, enabled options, test command and
result, including skips and GPU faults. Run with validation layers where available.
Keep experimental paths disabled in production until their relevant tests pass.

- Run the `radish_enablement_test.py --device` procedure in the build guide for
  mapping (including an unaligned map offset), full subgroups and compute
  readbacks. Exercise non-coherent cached images separately; the probe's buffer
  uses an eligible host-visible memory type and does not validate cached buffers.
- Run `radish_polygon_mode_probe.py` for line and point pixels in primary and
  secondary command buffers, on both sysmem and GMEM paths (README has the command).
- Run the FP16 subpass and push-constant probes above and test input attachments
  in all advertised slots 16–19. The existing FP16 probe alone does not cover
  every input slot or format.
- Run Vulkan CTS robust-buffer-access and synchronization cases, plus shader
  readback tests for vertex storage images. Track results by case; host-side
  compiler tests do not prove out-of-bounds GPU behavior.
- Before enabling cached buffers, add read/write/flush/invalidate round trips
  and CPU/GPU synchronization tests using the cached memory type, including
  suballocations and non-coherent atom boundaries. Until then buffers remain
  restricted to the coherent type.
