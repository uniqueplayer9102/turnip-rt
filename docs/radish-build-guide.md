# Radish build and test guide

This is a practical guide for the `uniqueplayer9102/turnip-rt` fork. Radish is
a Vulkan driver inside Mesa; it is selected with the `radish` Vulkan driver and
talks to Adreno via freedreno's `fd_pipe`/`fd_device` layer.

Two builds are useful:

1. A **host build** on Linux (including WSL) for fast compile and unit-test feedback.
2. An **aarch64 build** in the pmbootstrap chroot for anything that runs on the
   Xiaomi Redmi 5 Plus (`vince`, Adreno 506).

Run host commands below from the repository root. The examples use `build/`;
if using a different configured build directory, set `RADISH_BUILD` for the gate
and substitute that directory in the other commands.

## 0. Agent-proofing gate (run before every commit)

```sh
./build-support/radish-check.sh
```

Builds `libvulkan_radish.so`, then runs the correctness unit test (which
also verifies the test stubs still match `rd_private.h`), the polygon-mode
test, and the full `meson test --suite radish`. Do not commit if it fails.
Use `RADISH_BUILD=/path/to/configured-build ./build-support/radish-check.sh`
to select a different build. The GitHub Actions Radish host workflow runs the
same gate in normal and UBSan-instrumented driver builds; it does not provide
A506 hardware coverage.

## Release builds

The **Radish release builds** GitHub Actions workflow can be started manually
from the Actions tab; it uploads x86-64 and aarch64 Linux archives as workflow
artifacts. Pull requests also build and smoke-test both archives without publishing. Publishing a GitHub Release runs the same build and, only after
both architecture jobs pass, attaches archives and SHA-256 files to that
release. It does not create or publish a GitHub Release on its own. Existing
assets with the same names are not overwritten automatically.

Both builds use the debugoptimized configuration so that the host gate retains
assertions, and run on Ubuntu 24.04 using glibc and dynamically linked system
libraries. In particular, the aarch64 artifact is **not** an Android, KGSL,
or postmarketOS/musl build and is not guaranteed to run on a given device.
Neither host testing nor the release workflow validates GPU execution. Each
archive contains a manifest with a library path relative to the manifest, a
license and usage notes. Packaging checks the ELF architecture and creates
deterministic archives for identical inputs; this is not proof of device compatibility. Verify its checksum and test in a private directory;
do not overwrite installed drivers. For Vince's usual pmbootstrap/musl setup,
use the aarch64 build instructions below instead.

## Kernel backend inventory (including Vince 4.19 forks)

Run the read-only inventory on the target before building or staging an ICD:

```sh
python3 build-support/radish-kernel-info.py
```

It reports the kernel release, render-node paths, sysfs driver/module hints,
node permissions, and the presence of `/dev/kgsl-3d0`. It does not open GPU
nodes or issue ioctls. A render node, a kernel version, or a driver name alone
does not prove that the GPU is Adreno 506, that required DRM syncobj operations
work, or that Radish can submit work. The process running Vulkan needs access to
the render node. Check permissions in the same user/session, and avoid changing
permissions or flashing a kernel just to run this inventory.

Radish currently enumerates **DRM** devices and accepts the `msm` DRM driver;
its backend does not use `/dev/kgsl-3d0`. A KGSL-only Android kernel therefore
needs a separate backend, not a kernel-version check or a KGSL device symlink.
Some Vince 4.19 trees include both DRM MSM and KGSL source directories (for
example [imren0x/msm-4.19 at 62b3324](https://github.com/imren0x/msm-4.19/tree/62b3324dfa9536cff7519b50d70d7c3aa9e2d16c/drivers/gpu));
source presence does not establish which driver is configured or bound on a
specific device. Radish rejects a physical device when its probed sync type
cannot provide the binary fence/semaphore operations required by the runtime;
it does not emulate missing syncobj support. No compatibility with that fork is
asserted. If reporting an issue, include the inventory output, exact kernel source revision/configuration,
ICD build, and the device-side probe results. Review output before sharing it.

## 1. Host build (Linux)

Prerequisites: `meson`, `ninja`, `cc`/`c++`, `bison`, `flex`, Python 3, and the
usual Mesa build dependencies. Radish is in `needs_flex_bison`, so flex and
bison are pulled in like the other Vulkan drivers.

Minimal configuration, matching the README:

```sh
meson setup build -Dvulkan-drivers=radish -Dplatforms=wayland
meson compile -C build vulkan_radish radish_icd
```

Build only the driver in the already configured tree:

```sh
ninja -C build -j 6 \
      src/freedreno/radish/libvulkan_radish.so
```

The ICD JSON is a separate target. Both the library and the JSON are needed at
runtime; the JSON's `library_path` must point at the library you intend to use.

## 2. Host tests

Two layers exist:

```sh
python3 src/freedreno/tests/radish_correctness_unit_test.py --include include
python3 src/freedreno/tests/radish_storage_format_audit.py
meson test -C build --suite radish --print-errorlogs
```

The storage-format audit needs no compiler or GPU: it checks the public storage
predicate against the NIR allowlist and verifies color-attachment, blend, and
vertex declarations against RB/VFMT entries using `vk_format.c` and YAML aliases.
It also compares all 203 copied A5xx table entries field-for-field with Gallium
and verifies that the 22-entry native storage subset matches between NIR lowering
and descriptor format selection.

`radish_correctness_unit_test.py` extracts static helpers from driver sources
into temporary headers, compiles them with `cc`/`c++` under `-Wall -Wextra
-Werror`, and runs the resulting binary. Its `extract()` helper matches a
limited set of return types written on their own line; if you add a new helper
with a different return type, extend that regex. When you add a helper that
should be tested, add it to the extraction list rather than copying code into
the test file.

The Radish suite also runs the FP16 layout, GMEM clear/damage, multi-draw and
NIR subword-access regression tests. None of these host tests needs a GPU.
Additional extracted-helper coverage includes indirect-draw argument layouts,
query result sizing and overflow, mapped ranges, image-transfer bounds, texture
mapping ranges, and format feature bits. Behavioral regressions also cover all
six built-in border-color entries, patterned/coalesced CPU image clears,
sync-file wait merging and error cleanup, delayed host-event signaling, cached
GEM wrapper-failure cleanup, descriptor-array slot resolution and stale-cache
rejection, checked resource/vertex offsets, VFMT validation, uniform/storage
buffer range limits, workgroup depth limits, recording/execution transfer usage
and source/destination memory/BO validation, including destination-BO failure
and exact-fit source/destination binding offsets, with harness guards for both,
zero-sized copy/fill handling,
type-specific null-data/alignment/size checks, with buffer and memory bounds
enlarged together so the 64 KiB update limit is not masked, and zero-count
indexed no-ops. Newer cases cover unaligned mapping offsets and coherent-range
validation, DMA-BUF ownership/failure cleanup, shifted robust-buffer offsets,
invalid trace timestamps, precise-query feature gating, cached native resource
layouts/linkage/register/instruction bounds, immediate-constant padding, and
zero-work dispatch limit validation.
These checks complement, but do not replace, GPU readback and CTS testing.

On Nura, do not run this compiler harness or the sanitizers. Limit phone-side
work to source extraction/AST checks, `git diff --check`, and the no-build
storage-format audit; a PC agent must compile and execute the C/C++ tests.
Use `python3 src/freedreno/tests/radish_correctness_unit_test.py --source-only`
for the complete source assertion and mock-generation pass. It returns before
all compiler/test-binary invocations and retains its temporary files for review.

Focused sanitizer checks run actual event-hoisting, query-result, mapping, sync-type, external-buffer,
sampler creation, cache-metadata, attachment-`NONE`, resource-preflight, and
storage-descriptor helpers:

```sh
python3 src/freedreno/tests/radish_sanitizer_test.py
python3 src/freedreno/tests/radish_validator_property_test.py
```

These use ASan/UBSan with recovery disabled and fail on sanitizer diagnostics,
including leak reports. They are host helper checks, not GPU synchronization
proof or a sanitizer build of the entire driver. Validator properties use an
independent reference model and a reproducible seed rather than source strings.
The enablement test loads the built ICD for host-visible API behavior; its
explicit device mode is required for feature, mapping and shader execution
coverage. A host pass does not imply A506 execution coverage.

```sh
python3 src/freedreno/tests/radish_enablement_test.py --icd /path/to/libvulkan_radish.so
python3 src/freedreno/tests/radish_enablement_test.py --compile-only --output-directory /tmp/enablement-shaders
python3 src/freedreno/tests/radish_enablement_test.py --device --icd-json /path/to/staged/icd.json --shader-directory /path/to/enablement-shaders
```

Device mode checks feature advertisement/enabling, unsupported-feature rejection,
legacy and map/unmap2 unaligned offsets, sentinel preservation, external-buffer
capabilities, ignored sampler fields, push-constant stage masks, memory-priority hints, private-data slot
round trips, subgroup membership/election/full-subgroup execution and
expect/assume with nonsemantic instructions. Cold and imported-cache
pipelines must produce the same guarded readbacks; importing cache data does not
by itself prove an internal cache hit. The earlier 18 small dispatch cases passed on
vince/A506; newly added API checks still need a device run. The property runner covers descriptor coverage/type and subgroup
validation, not complete descriptor-update rollover semantics or cache parsing.

## 3. aarch64 build (pmbootstrap chroot)

The phone build is driven by an APKBUILD, not by the host Meson options.
The absolute paths in this section are examples from one pmbootstrap setup;
adjust them to your checkout and chroot before running the commands.

APKBUILD location:

```
/home/uni/.local/var/pmbootstrap/cache_git/pmaports/temp/mesa-radish/APKBUILD
```

Its `build()` uses:

```
-Dvulkan-drivers=radish -Dgallium-drivers= -Dplatforms=wayland,x11
-Degl=disabled -Dgles1=disabled -Dgles2=disabled -Dopengl=false
-Dglx=disabled -Dglvnd=disabled -Dllvm=disabled -Dvalgrind=disabled
-Dlibunwind=disabled -Dlmsensors=disabled -Dbuildtype=release
```

`makedepends` must include the X11 development packages when `x11` is enabled:
`libx11-dev`, `libxcb-dev`, `xcb-util-dev`, `libxshmfence-dev`, `libxrandr-dev`.
The Mesa Meson files map `x11` to the XCB dependencies and compile
`wsi_common_x11.c` automatically; no extra repo Meson edit is needed.

Chroot source tree:

```
/home/uni/.local/var/pmbootstrap/chroot_buildroot_aarch64/home/pmos/build/src/mesa-radish-27.0.0/
```

Sync the working tree into the chroot (never overwrite its `build/` directory):

```sh
sudo rsync -a --exclude=build/ --exclude=.git/ --exclude=subprojects/packagecache/ \
  /home/uni/turnip-rt/ \
  /home/uni/.local/var/pmbootstrap/chroot_buildroot_aarch64/home/pmos/build/src/mesa-radish-27.0.0/
```

From `/home/uni/pmbootstrap`:

```sh
python3 pmbootstrap.py chroot -b aarch64 --output=stdout -- \
  apk add libx11-dev libxcb-dev xcb-util-dev libxshmfence-dev libxrandr-dev

python3 pmbootstrap.py chroot -b aarch64 --output=stdout -- \
  sh -c 'cd /home/pmos/build/src/mesa-radish-27.0.0 && \
         meson setup --reconfigure build -Dplatforms=wayland,x11 && \
         ninja -C build src/freedreno/radish/libvulkan_radish.so'
```

Resulting library:

```
/home/uni/.local/var/pmbootstrap/chroot_buildroot_aarch64/home/pmos/build/src/mesa-radish-27.0.0/build/src/freedreno/radish/libvulkan_radish.so
```

Verify the expected WSI entrypoints are present before deploying:

```sh
aarch64-linux-gnu-strings <library> | grep -E 'vkCreateXcbSurfaceKHR|vkCreateXlibSurfaceKHR|VK_KHR_xcb_surface'
```

## 4. Deploying to the phone safely

Never overwrite `/usr/lib/libvulkan_radish.so` (the installed driver) without
explicit approval. Stage builds in a new directory instead:

```
/home/user/radish-<tag>/libvulkan_radish.so
/home/user/radish-<tag>/radish_icd.aarch64.json
```

The ICD JSON must have `library_path` pointing at that staged `.so`. Select it
per process with:

```sh
VK_ICD_FILENAMES=/home/user/radish-<tag>/radish_icd.aarch64.json \
VK_DRIVER_FILES=/home/user/radish-<tag>/radish_icd.aarch64.json <app>
```

Or change `/home/user/.phoshdebug` for the whole session — but that requires a
logout/restart, so ask first. Always make a backup and an undo script before
editing it; existing examples are `.phoshdebug.bak-*`, `undo-batch8.sh`,
`undo-syncfix.sh`, and `undo-final.sh` in `/home/user/`.

Useful phone-side checks:

```sh
vulkaninfo --summary
vkcube --wsi xcb --c 30
DISPLAY=:0 xset q
```

`vkcube --wsi wayland` and GTK4 apps with `GSK_RENDERER=vulkan` exercise the
Wayland path; `--wsi xcb` with `DISPLAY=:0` exercises Xwayland.

## 5. Diagnostics knobs

All are environment variables read at startup:

| Variable | Effect |
| --- | --- |
| `RADISH_SUBMIT_DIAG=1` | per-submit CPU line: async selection, waits, signals, marker/fence outcomes, drain waits by reason, emit/kernel/wait timings |
| `RADISH_SUBMIT_DIAG_EVERY=N` | log only every Nth submit |
| `RADISH_WAIT_TIMING=1` | detailed drain timing lines |
| `RADISH_ASYNC_QUEUE_SYNC_DEBUG=1` | log async skip/submit decisions |
| `RADISH_GPU_IMAGE_COPY_DEBUG=1` | log GPU copy dispatches |
| `RADISH_BATCH_CHUNKS=8` | batch multiple compute chunks; eligible compute now defers at any value when async sync is enabled |

`RADISH_PROFILE` and `RADISH_TRACE` disable the async path, so do not use them
for baseline frame-time comparisons.

## 6. Rules for commits

- Commit messages developed with AI must carry the trailer `Generated-by: LLM`
  (or `Assisted-by: LLM` when only assisting).
- Do not contribute to GitLab or any Mesa repository; this fork only.
- Commit only the changes you intentionally made. When another agent has
  uncommitted source edits, leave them alone unless you are asked to review and
  include them.
