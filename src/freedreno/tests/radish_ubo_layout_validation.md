# Experimental uniform-buffer standard layout validation

AI-generated implementation and tests. Vulkan API remains 1.1.

## Scope and rationale

`RADISH_UNIFORM_BUFFER_STANDARD_LAYOUT=1` enables advertisement of
`VK_KHR_uniform_buffer_standard_layout` and `uniformBufferStandardLayout`.
Both remain off by default pending Adreno validation. No scalar-block-layout
feature, API-version increase, or other feature advertisement is added.
Compute is always available; graphics, when enabled, uses the same existing
buffer lowering. The option does not change shader layout or memory accesses.

SPIR-V carries `Offset`, `ArrayStride`, `MatrixStride`, and row/column-major
layout decorations. Both graphics and compute lower UBO/SSBO variables using
NIR's explicit 32-bit index/byte-offset addressing. Radish then replaces UBO
loads with SSBO loads. `rd_nir_ubo.c` extracts that exact conversion into a
shared testable helper: byte-offset and buffer-index SSA, component/bit sizes,
access flags and alignment metadata are unchanged. No new packing rule or
hardware-specific workaround was needed. Descriptor buffer offsets and dynamic
UBO offsets remain handled by the existing descriptor path.

## Host evidence

The Meson `radish-ubo-layout` test compiles the actual GLSL fixture twice for
Vulkan 1.1, translates SPIR-V to NIR, resolves explicit memory IO, checks all
30 expected byte offsets, applies the production helper through NIR's safe
intrinsic pass, and checks the surviving SSBO loads/alignment. It then compiles
the shader using the real Adreno 506 IR3 backend and requires a generated binary.
A separate dynamic-offset vector-load case checks preservation of offset SSA,
access flags, alignment and component size.

Covered layouts: scalar arrays (std430 stride 4 vs std140 stride 16), vec2
arrays (8 vs 16), nested struct arrays (24 vs 64), and column/row-major mat2
(matrix stride 8 vs 16). This does not claim exhaustive layout conformance or
GPU execution.

The original host-test segfault was diagnosed with GDB at `nir_instr_prev`:
`nir_def_replace` had removed the original instruction. The corrected test
inspects before lowering, mutates through `nir_shader_intrinsics_pass`, then
inspects surviving instructions without using removed pointers.

## GPU probe — pending

`radish_ubo_layout_probe.c` is a real Vulkan compute/readback probe. It requires
a Radish device, the extension and feature, requests the feature at device
creation, and executes std140/std430 shaders with ordinary and dynamic UBO
descriptors. Each case uses nonzero allocation binding and descriptor offsets;
dynamic cases add a separate aligned dynamic offset. Host data is packed using
an independent CPU oracle, all 30 output words are checked against expected
bits, and two output guard words must remain unchanged. Matrix data uses normal
finite float bits. Whole-allocation cache flush/invalidation handles noncoherent
memory, and a fence plus compute-to-host barrier orders readback.

The runner reports exit 77 only for explicit availability failures. Wrong
results, missing/duplicate completion, wrong driver, device errors and timeouts
are failures, never skips. The host runner contracts make no Vulkan calls.

Host compile/staging (all outputs stay within the repo):

```sh
python3 src/freedreno/tests/radish_ubo_layout_probe.py --compile-only \
  --output-directory build/ubo-layout-stage \
  --vulkan-library /usr/lib/x86_64-linux-gnu/libvulkan.so.1
python3 src/freedreno/tests/radish_ubo_layout_runner_test.py
RADISH_BUILD=/home/uni/turnip-rt/build ./build-support/radish-check.sh
```

Parent-controlled phone validation, after staging a target-built driver, probe
sources (including `radish_ubo_layout_oracle.h`), and both SPIR-V files:

```sh
python3 radish_ubo_layout_probe.py --icd-json /path/to/staged/radish_icd.json \
  --shader-directory /path/to/staged/shaders --output-directory /path/to/results
```

The runner sets the experimental option in the fresh probe process. Success
requires four `RADISH_UBO_READBACK PASS` records and
`RADISH_UBO_GPU_READBACK PASS cases=4`. No phone connection or GPU execution was
performed during this implementation. Graphics-stage GPU readback, broader
layouts, and CTS remain additional validation before enabling by default.
