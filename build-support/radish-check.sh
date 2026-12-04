#!/bin/sh
# Agent-proofing gate for Radish: build the driver and run every host
# test that caught the 500b6ac breakage. Run this before committing any
# change (especially AI-generated ones). Usage:
#   RADISH_BUILD=/path/to/build ./build-support/radish-check.sh
# Defaults to a sibling build dir (../turnip-rt-build-*) or ./build.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
BUILD=${RADISH_BUILD:-}
if [ -z "$BUILD" ]; then
  for candidate in "$ROOT/build" "$ROOT/../turnip-rt-build-radish.000ecfma"; do
    if [ -f "$candidate/meson-info/meson-info.json" ]; then BUILD=$candidate; break; fi
  done
fi
if [ -z "$BUILD" ]; then
  BUILD="$ROOT/build"
  meson setup "$BUILD" -Dvulkan-drivers=radish -Dplatforms=wayland
fi
echo "== build ($BUILD)"
ninja -C "$BUILD" -j "${RADISH_JOBS:-6}" src/freedreno/radish/libvulkan_radish.so
echo "== correctness unit test"
(cd "$ROOT" && python3 src/freedreno/tests/radish_correctness_unit_test.py --include include)
echo "== polygon mode test"
(cd "$ROOT" && python3 src/freedreno/tests/radish_polygon_mode_test.py --build "$BUILD")
echo "== meson radish suite"
meson test -C "$BUILD" --suite radish --print-errorlogs
echo "RADISH-CHECK PASS"
