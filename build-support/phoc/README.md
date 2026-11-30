# Phoc one-pass SDR experiment

This directory contains an experimental wlroots patch and test tools for Phoc
0.58.0 / wlroots 0.20.2. It is kept separate from the Radish driver because it
changes the compositor, not Mesa.

The default wlroots Vulkan renderer blends into an FP16 attachment and then
runs a second subpass to apply the output color transform. `wlroots-one-pass-sdr.patch`
adds two opt-in environment switches:

| Variable | Effect |
| --- | --- |
| `PHOC_VULKAN_ONE_PASS_SDR=1` | Use the direct sRGB framebuffer when available. One render pass, hardware sRGB conversion. |
| `PHOC_VULKAN_ONE_PASS_RAW=1` | Use a direct non-sRGB framebuffer and leave default gamma-encoded client content unchanged. One render pass, no gamma shader or sRGB framebuffer. |

Explicit color transforms still use the original two-pass path. Both switches
default to off, so an unpatched Phoc behaves normally.

## Build

The patch is against the wlroots subproject inside the Phoc 0.58.0 release
tarball. Apply it to `subprojects/wlroots-0.20.x` and build with the same flags
as Alpine's `phoc` package:

```sh
patch -p1 -d subprojects/wlroots-0.20.x < wlroots-one-pass-sdr.patch
meson setup output --prefix=/usr \
   -Db_lto=true -Dembed-wlroots=enabled -Dtests=false -Dman=false \
   --default-library=static --wrap-mode=nodownload
ninja -C output src/phoc
```

`sdr-color-probe.c` is a small Wayland client that draws a deterministic
gradient and gamma strip. Build it against `wayland-client` and
`xdg-shell-client-protocol.[ch]`. `compare-ppm.py` compares two `grim -t ppm`
captures and reports mean/p95/max absolute differences per channel.

`present-stream.c` commits every frame callback instead of waiting for
presentation feedback before submitting the next frame. It measures actual
vsync intervals and avoids the extra misses caused by feedback-gated probes.
Build it with `presentation-time-client-protocol.[ch]` as well.

## Frame callback timing on the Adreno 506

`phoc-frame-latch.patch` applies to **Phoc 0.58.0 itself**, independently of
the wlroots color patch. With `PHOC_FRAME_LATCH_MS=2`, Phoc sends pending
frame callbacks to visible clients before painting, and gives those clients
one short window to submit updated content for this repaint. Further damage
does not extend the window. Outputs without waiting clients repaint immediately.
The default (`0`) keeps draw-then-callback scheduling. The configured window
is capped at one quarter of a refresh period when the output rate is known.

Apply with `patch -p1 < /path/to/phoc-frame-latch.patch` in the Phoc source tree,
then rebuild `src/phoc`. Set the variable on the staged compositor, not the
client. For a control, start the same binary with `PHOC_FRAME_LATCH_MS=0`.
Use `present-stream` from this tree; its `commit_to_present` line compares
the submitting client's clock with the compositor's presentation timestamp
using the clock ID advertised by `wp_presentation`.

On the phone, a 480×913 nested Vulkan Phoc under the live 60 Hz DRM session
gave the following results (600 commits/run, order 0/2/4/4/2/0 ms, same Radish
ICD and one-pass SDR scene):

| Window | Median commit-to-present, two runs | p95, two runs | Presented |
| --- | --- | --- | --- |
| 0 ms | 47.19 / 46.36 ms | 47.37 / 46.60 ms | 600/600 both |
| 2 ms | 31.10 / 31.23 ms | 31.23 / 31.46 ms | 599/600 both |
| 4 ms | 31.04 / 31.02 ms | 31.26 / 31.18 ms | 599/600 both |

All three color captures were byte-identical. The p95 interval between
presentations was 16.67 ms in every run, but occasional longer intervals
remained. Nested feedback reported `refresh_ns=0`, so its missed-refresh
counter cannot be used. These comparable nested results include the parent
compositor: do not subtract them from a direct-panel measurement to predict
live latency. Next test 0 vs 2 ms in a direct DRM session with real swipes;
this probe does not include touch acquisition or application processing.

## Comparing Radish with GLES2

Use the **same staged Phoc binary, scene, output, and refresh rate** on the A506.
Start a fresh isolated compositor for each row. Set these variables on Phoc,
not on the Wayland test clients. For the Vulkan rows select the same staged
Radish manifest via `VK_DRIVER_FILES`. Keep the one-pass switches fixed for
both Vulkan rows and record their values.

| Renderer | Phoc environment |
| --- | --- |
| GLES2 reference | `WLR_RENDERER=gles2` |
| Radish with full constant uploads | `WLR_RENDERER=vulkan RADISH_GFX_PUSH_RANGES=0` |
| Radish with trimmed constant uploads | `WLR_RENDERER=vulkan RADISH_GFX_PUSH_RANGES=1` |

Confirm the selected renderer in the compositor log. Run `sdr-color-probe` in
the test session, keep its window visible in the same position, and take a
`grim -t ppm` capture for each row. Compare with `compare-ppm.py`; an unexpected
image difference invalidates a speed comparison. With the same scene visible,
run `present-stream` and record `presented`, `p95_ns`, and `missed`. Warm each
renderer first; repeat the three rows in rotating order to reduce thermal bias.
At the refresh cap, compare missed intervals and Phoc CPU time over the same
number of presented frames. A shorter Vulkan submit time alone does not show
that the compositor beats GLES2.

## Validation

On an Adreno 506 with Radish, the raw one-pass output was pixel-identical to
GLES2 in a 1080x2160 headless capture: 0 of 6,998,400 channel values changed.
The sRGB variant differed slightly from both GLES2 and the original Vulkan
output. In 300-frame headless presentation tests, raw mode was around
16.9–17.2 ms mean interval versus 17.1–17.3 ms for the default two-pass path;
GLES2 was around 16.7–16.9 ms. Raw mode also used less CPU time in most runs.

Use the same staged compositor for all A/B runs; do not change the ICD,
compositor build, or display mode mid-run. These are headless results; verify
on the real panel before changing login defaults.
