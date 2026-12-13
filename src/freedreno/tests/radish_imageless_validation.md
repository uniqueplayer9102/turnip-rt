# Imageless framebuffer validation (AI-assisted implementation)

API advertisement stays **Vulkan 1.1**. `RADISH_IMAGELESS_FRAMEBUFFER=1` opts
into staged `VK_KHR_imageless_framebuffer` extension + `imagelessFramebuffer`
feature advertisement, only when graphics is enabled. Default advertisement
remains off until hardware validation is reviewed. No new Vulkan entrypoints
are required by this extension.

## Wiring audit

* `rd_device.c` assembles driver, WSI, then common device dispatch with common
  entries filling only missing slots. Radish has no framebuffer/render-pass
  creation or legacy render-pass begin/end overrides.
* Common `vk_framebuffer.c` allocates no attachment view array for IMAGELESS;
  its stored-view count must be explicitly zero, even with a custom nonzeroed
  allocator. It ignores `pAttachments` as required.
* Common `vk_render_pass.c` selects `VkRenderPassAttachmentBeginInfo` views,
  initializes per-pass attachment state on every begin, and lowers to dynamic
  rendering. Layout transitions, clears, resolve views, and subpass state use
  those selected views rather than framebuffer create-time views.
* `rd_graphics.c:rd_CmdBeginRendering` copies the selected color/depth/stencil
  views, ops and clear values into each recorded render. No cached framebuffer
  view lookup exists in Radish.
* `rd_command.c:rd_BeginCommandBuffer` gets legacy secondary inheritance formats
  from the render pass (independent of framebuffer views). Continued draws are
  merged into the primary render by `rd_render_execute`; the common
  view-dependent rendering-resume helper is not used by Radish.
* Existing common feature query/enable validation handles the KHR feature
  structure; no custom feature-query alias or device-enable code is needed.

## Host gate

```sh
cd /home/uni/turnip-rt
RADISH_BUILD=/home/uni/turnip-rt/build ./build-support/radish-check.sh
```

`radish-imageless-runtime` links the **real common Vulkan runtime**, not
extracted code. Coverage: poisoned custom allocation, allocation failure,
regular framebuffer stored views, imageless no stored views, distinct begin-time
views, load-op clear lowering, legacy and RenderPass2 begin/end, secondary
inheritance, and a zero-attachment imageless framebuffer with no begin chain.
`radish-imageless-runner` checks that runtime errors, absent/duplicate completion,
and truncated output cannot become passing GPU results.

Host compile/stage (requires host GLSL compiler and Vulkan loader):

```sh
python3 src/freedreno/tests/radish_imageless_probe.py \
  --compile-only \
  --vulkan-library /usr/lib/x86_64-linux-gnu/libvulkan.so.1 \
  --output-directory /home/uni/radish-imageless-stage
```

## Parent-only phone execution

Do not install/replace the phone's live driver. Parent stages the freshly built
musl/aarch64 driver and a JSON with an absolute isolated `library_path` under
`~/radish-agent-a908ffe-validation`. Copy these files to an isolated subdirectory:

* `src/freedreno/tests/radish_imageless_probe.c`
* Host-stage `vert.spv`, `frag.spv`
* Repository `include/vulkan` **and** `include/vk_video` directories beneath
  a staged `include/` (phone has no installed Vulkan headers).

From that isolated probe directory on the phone:

```sh
cc -std=c11 -Wall -Wextra -Werror -O2 -I./include \
  radish_imageless_probe.c -o radish_imageless_probe -lvulkan
# If the loader has no unversioned linker name, substitute its absolute
# libvulkan.so.1 path for -lvulkan. No glslang is needed on the phone.

# Set ICD to the parent's isolated Radish JSON, never the live driver JSON.
ICD="$HOME/radish-agent-a908ffe-validation/radish_icd.aarch64.json"
for gmem in 0 1; do
  env VK_DRIVER_FILES="$ICD" VK_ICD_FILENAMES="$ICD" \
    RADISH_GRAPHICS=1 RADISH_IMAGELESS_FRAMEBUFFER=1 \
    RADISH_GMEM="$gmem" RADISH_GMEM_MIN_DRAWS=1 RADISH_GMEM_HW_BINNING=0 \
    RADISH_GMEM_DISABLE_FILE="$PWD/nonexistent-private-marker" \
    RADISH_GMEM_DAMAGE_TILES=0 RADISH_GMEM_ELIDE_CLEAR_LOAD=0 \
    RADISH_GMEM_STOP=-1 \
    ./radish_imageless_probe vert.spv frag.spv "gmem-$gmem.rgba"
done
cmp gmem-0.rgba gmem-1.rgba
wc -c gmem-0.rgba gmem-1.rgba
```

Use a **fresh, empty staging directory**, so the private marker cannot exist.
Parent should impose an external timeout per process (e.g. 60 seconds), capture
stdout/stderr/exit status, and remove inherited `RADISH_TRACE` and early-stop
settings. Adjust the JSON filename to the actual staged path. A timeout or
device loss is a failure, never an unsupported skip.

With Python available, alternatively run the `.py` runner using
`--shader-directory`, `--include`, `--icd-json`, and `--output-directory`; it
creates a private nonexistent marker and validates completion/byte counts.

Each process must emit four `RADISH_IMAGELESS_PIXELS ... PASS` lines and
`RADISH_IMAGELESS_GPU_READBACK PASS renders=4 images=2 framebuffer=1`.
Each output is 196608 bytes (four tightly packed 128x96 RGBA8 frames).

The probe creates **one framebuffer with NULL pAttachments** before render-pass
begin; supplies views through `VkRenderPassAttachmentBeginInfo`; reuses it with
image sequence 0 -> 1 -> 0 -> 1 (distinct nonaliasing image/memory objects);
changes the clear color when revisiting images; draws indexed/nonindexed
scissored rectangles and an origin anchor; and checks every pixel against a CPU
reference after transfer/readback. Exit 3 with an explicit
`RADISH_IMAGELESS_UNSUPPORTED` line means unavailable extension/feature/device,
not a passing GPU test. Other nonzero exits are failures.

## Limits

Parent validation on 2026-12-12 passed on an Adreno 506 running Nura edge
(aarch64/musl, kernel 7.1.3-msm8953), using a freshly compiled driver staged in
`~/radish-agent-a908ffe-validation/imageless-source` without replacing the live
driver. Both fresh processes (`RADISH_GMEM=0` and `1`) passed four complete
12288-pixel references; all eight renders passed and the two 196608-byte
readbacks were identical. The framebuffer was reused with image sequence
0 -> 1 -> 0 -> 1. GMEM selection was not established by this result.

The host gate also passed all 22 Meson tests. These results are focused
validation, not Vulkan conformance or proof of all attachment configurations.
The standalone probe covers one RGBA8 color attachment, one layer/sample,
inline legacy begin, and compatible distinct-image reuse. It does not establish
coverage of depth/stencil, MSAA resolve, multiview, multiple subpasses, input
attachments, or secondary draw execution on hardware. GMEM=1 may fall back to
sysmem; this probe does not claim proof of GMEM or hardware-binning selection.
Keep default extension/feature advertisement disabled until parent validation
and review justify enabling it.
