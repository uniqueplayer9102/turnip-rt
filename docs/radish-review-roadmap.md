# Radish review and next-step roadmap

This is a maintenance-oriented review of the current Radish tree, not a claim of
Vulkan conformance or a hardware certification. The repository already has a
substantial correctness suite, feature probes, diagnostics, and explicit notes
about experimental paths. The recommendations below prioritize reducing the
risk that an optimization or advertised feature silently regresses correctness.

## Review summary

No specific, reproducible source defect was established by this review. The tree
is broad and hardware-facing, so a static pass cannot substitute for running the
driver on an Adreno 506 device. In particular, experimental GMEM, indirect
drawing, asynchronous submission, and attachment load/store behavior need real
GPU coverage. The existing `radish-load-store-none-audit.md` correctly calls out
important unresolved hardware cases rather than presenting them as proven.

The repository's main strength is its unusually explicit control surface:
experimental paths can generally be disabled, and many are accompanied by
focused host or device probes. Preserve that pattern: keep risky capabilities
opt-in until tested on hardware, expose a deterministic fallback, and keep
correctness tests independent of performance measurements.

## Recommended additions, in priority order

### P0 — repeatable Adreno 506 correctness run

Add a small, documented device smoke suite with a machine-readable result
(JSON or TAP) that records device/driver identity, kernel and firmware versions,
active `RADISH_*` options, test names, and pass/fail. Start with resource upload
and readback, image/buffer copies, synchronization, a basic graphics render,
render-pass transitions, and clean device teardown. Keep performance numbers
out of pass/fail criteria. Run it with conservative defaults first; run each
experimental switch as a separate opt-in job so failures are attributable.

This fills the gap between valuable host-side policy tests and actual A506
execution. Store logs as CI artifacts, not as committed generated files.

### P1 — sentinel-based attachment access tests

Complete the matrix described in `radish-load-store-none-audit.md`: initialize
packed depth/stencil and color attachments with distinct sentinels, exercise
LOAD/NONE and STORE/NONE combinations, then read back and verify only permitted
writes were published. Include empty passes, discarded fragments, failed depth
or stencil tests, zero indirect counts, partial render areas, resolve, feedback,
multiview, and multi-subpass/timestamp-split cases. Run with synchronization
validation and the existing correctness options. Keep uncertain combinations
rejected or on bypass until this evidence exists.

### P1 — CI for host-side safety gates

The repository already has `.github/workflows/radish-host.yml`, which runs the
host gate in ordinary and undefined-behavior-sanitizer configurations. Keep
that workflow green for changes touching Radish or its shared runtime boundary,
and retain its logs as the first debugging artifact. Add a separate
formatting/static-analysis lane only if it can reuse the project's pinned
tooling; avoid heavier local setup with unpinned dependencies.

### P2 — experimental-path fallback matrix

For each `RADISH_*` experiment, test both the enabled path and the forced
fallback against the same correctness fixture. Record the expected eligibility
reason where debug logging exists. This is especially useful for GMEM hardware
binning and native indirect drawing, whose safety depends on conservative
eligibility checks and fallback behavior.

### P2 — simplify option discoverability

`docs/radish-options.md` is the central reference, but its length makes everyday
selection difficult. Add a brief quick-start section grouping settings into
safe defaults, diagnostics, and experimental toggles, linking back to the full
table. Do not duplicate defaults in multiple tables; treat the full table as
the source of truth.

## Validation performed for this review

Attempted `./build-support/radish-check.sh`. It stopped before configuration or
build because `meson` is not installed in this environment (`meson: not found`).
No runtime/device test was possible. Run the gate in a configured Mesa build
environment before treating this documentation change or any subsequent source
change as validated.
