# Extended imageless attachment validation (AI-generated tests)

These tests do **not** enable default advertisement. Application API remains
Vulkan 1.1, with `VK_KHR_imageless_framebuffer` enabled explicitly. Existing
RGBA8 probe and recorded parent GPU results are unchanged. Parent hardware
validation on 2026-12-12 passed all four extended cases on Adreno 506, Nura edge
(aarch64/musl, kernel 7.1.3-msm8953), using the isolated freshly built driver.
Each case passed eight pixel-checked renders with exact GMEM-off/on readback
matches: 32 extended renders total, no skips or failures. Depth/stencil used
D24_UNORM_S8_UINT; color MSAA used four samples; array-layer and multiview
checked both layers. The staging directory was
`~/radish-agent-a908ffe-validation/imageless-extended.fpJMNG`.
These are focused results, not Vulkan conformance or proof of GMEM selection.

## Cases

Each case creates one NULL-attachment imageless framebuffer, two independent
sets of images/memory/views, then substitutes all attachments at begin in the
sequence **0, 1, 0, 1**. Every tightly packed RGBA8 pixel is checked against an
integer CPU reference, not merely compared with another driver mode.

* `depth-stencil`: query combined depth/stencil format support, preferring
  D24_UNORM_S8_UINT, then D32_SFLOAT_S8_UINT only if supported. Single sample.
  First two passes clear depth=1/stencil=0, draw red in the left half at depth
  0.25 using LESS and stencil REPLACE with distinct per-image reference 1/2.
  Far blue draw at 0.75 with EQUAL stencil must fail on both halves (depth on
  left, stencil on right). Wrong-reference magenta draw at depth 0 must fail.
  On revisiting each image, depth and stencil LOAD from its earlier pass,
  color clears black; far blue must still fail, near green at 0.125 draws only
  the lower-left quarter, and wrong-reference magenta must still fail.
  This observes actual depth testing, stencil writes/comparison and stored
  DS preservation through color readback, **not direct DS-aspect readback**.
* `msaa-resolve`: query RGBA8 four-sample color image support and framebuffer
  sample limits. Substitute both four-sample color and single-sample resolve
  views. Fullscreen triangle plus integer half-width scissors gives all four
  samples identical red/green or black/blue values; the resolved reference is
  therefore exact (no tolerance or edge-sample assumptions). This does not
  measure fractional coverage or per-sample shading.
* `array-layer`: two-layer RGBA8 images, each view exposing one layer, image 0
  at base layer 0 and image 1 at base layer 1. Initialize both layers blue;
  render into the selected layer and read back **both** layers. Selected layer
  must match the scissored reference; unselected layer must remain blue.
  This tests nonzero base-layer substitution and preservation, not layered
  geometry shader output or framebuffer.layers greater than one.
* `multiview`: query feature and max view count, enable multiview only for this
  case; two-layer views, view mask 3 and framebuffer.layers=1. Draw the exact
  scissored reference into both views and read back both. No ViewIndex shader
  dependency: this tests replay to both layers, not distinct per-view colors.

Driver audit: `rd_instance.c` reports framebuffer color/depth/stencil sample
counts 1|4, multiview feature and maxMultiviewViewCount=6. `rd_image.c` applies
format/type/usage-specific sample restrictions and reports maxArrayLayers=256
for 2D images. The probe uses actual image-format queries and feature/limits,
not those constants as assumed support. Only explicit pre-creation capability
rejections exit 3 with `RADISH_IMAGELESS_EXTENDED_UNSUPPORTED case=... reason=...`.
API errors (1), bad arguments/files (2), pixel failures (5), device loss,
signals and timeouts are failures, never skips.

## Host/staging commands

```sh
cd /home/uni/turnip-rt
python3 src/freedreno/tests/radish_imageless_extended.py \
  --compile-only --vulkan-library /usr/lib/x86_64-linux-gnu/libvulkan.so.1 \
  --output-directory /home/uni/radish-imageless-extended-stage
python3 src/freedreno/tests/radish_imageless_extended_runner_test.py
RADISH_BUILD=/home/uni/turnip-rt/build ./build-support/radish-check.sh

STAGE=/home/uni/radish-imageless-extended-stage
cp src/freedreno/tests/radish_imageless_extended.c "$STAGE/"
cp src/freedreno/tests/radish_imageless_extended.py "$STAGE/"
cp src/freedreno/tests/radish_imageless_extended_validation.md "$STAGE/"
mkdir -p "$STAGE/include"
cp -a include/vulkan include/vk_video "$STAGE/include/"
```

Host compiler uses C11, `-Wall -Wextra -Werror -O2`; host glslang generates
`extended.vert.spv` and `extended.frag.spv`. `radish-imageless-runtime` links the
real Vulkan runtime and now additionally verifies color resolve mode/view,
depth CLEAR/stencil LOAD/store lowering and multiview view mask 3 with all
three views substituted repeatedly (including nonzero base array layer).
The runner contract tests cover all four case markers/sizes, failure-vs-skip,
missing/duplicate/wrong-case completion and truncated/oversized output.

## Parent-only isolated phone execution

Copy staged source, Python runner, precompiled shaders and include directories
into a **new isolated** directory under `~/radish-agent-a908ffe-validation`.
Do not copy the host x86_64 binary as a phone executable. No phone glslang or
system changes are needed. The parent's JSON must point to the fresh driver:

`~/radish-agent-a908ffe-validation/imageless-source/build/src/freedreno/radish/libvulkan_radish.so`

Use an absolute library_path in the JSON, not a literal tilde. With Python:

```sh
# Run from the newly staged directory; adjust the JSON filename as necessary.
python3 radish_imageless_extended.py \
  --include ./include --shader-directory . --output-directory ./results \
  --vulkan-library /usr/lib/libvulkan.so.1 \
  --icd-json "$HOME/radish-agent-a908ffe-validation/radish_icd.aarch64.json" \
  --timeout 60
```

Adjust `/usr/lib/libvulkan.so.1` to the existing versioned loader path. Runner
compiles on the phone, runs each case in fresh GMEM=0/1 processes with private
nonexistent disable marker, clears inherited TRACE/STOP, validates markers and
sizes, and compares exact readbacks. Use repeated `--case` to limit execution.
Any requested unsupported case yields aggregate exit 77 (incomplete, not PASS),
while supported cases continue to run. Any failure terminates with nonzero exit.

Without Python, compile and run each case with an external timeout:

```sh
cc -std=c11 -Wall -Wextra -Werror -O2 -I./include \
  radish_imageless_extended.c -o radish_imageless_extended /usr/lib/libvulkan.so.1
ICD="$HOME/radish-agent-a908ffe-validation/radish_icd.aarch64.json"
# Keep this directory private/new so private-disabled does not exist.
for case in depth-stencil msaa-resolve array-layer multiview; do
  for gmem in 0 1; do
    timeout 60 env -u RADISH_TRACE -u RADISH_GMEM_STOP \
      VK_DRIVER_FILES="$ICD" VK_ICD_FILENAMES="$ICD" \
      RADISH_GRAPHICS=1 RADISH_IMAGELESS_FRAMEBUFFER=1 \
      RADISH_GMEM="$gmem" RADISH_GMEM_MIN_DRAWS=1 RADISH_GMEM_HW_BINNING=0 \
      RADISH_GMEM_DISABLE_FILE="$PWD/private-disabled" \
      RADISH_GMEM_DAMAGE_TILES=0 RADISH_GMEM_ELIDE_CLEAR_LOAD=0 \
      ./radish_imageless_extended "$case" extended.vert.spv extended.frag.spv \
        "$case-gmem-$gmem.rgba" >"$case-gmem-$gmem.stdout" 2>"$case-gmem-$gmem.stderr"
    result=$?
    printf '%s GMEM=%s exit=%s\n' "$case" "$gmem" "$result"
    # Inspect/capture status and logs; do not reinterpret failures as unsupported.
  done
  cmp "$case-gmem-0.rgba" "$case-gmem-1.rgba"
done
```

Per successful process expect exactly four
`RADISH_IMAGELESS_EXTENDED_PIXELS case=... trial=... image=... layers=... checked=... PASS`
lines, plus one `RADISH_IMAGELESS_EXTENDED_GPU_READBACK case=... PASS renders=4 images=2 framebuffer=1`.
Depth/stencil and MSAA output sizes are **196608 bytes**; array/multiview sizes
are **393216 bytes**. A passing pair establishes eight checked renders per
case. `RADISH_GMEM=1` may fall back; no GMEM-selection or hardware-binning claim
is made. These focused tests do not establish Vulkan conformance, multiple
subpasses, input attachments, DS resolve or secondary draw execution coverage.
