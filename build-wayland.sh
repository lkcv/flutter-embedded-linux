#!/usr/bin/env bash
# Build the dual-renderer Wayland runner (or GLES3-only) for the matching engine.
# Run from any directory, inside the configured Linux build environment.
set -euo pipefail

SOURCE="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
cd "$SOURCE"

if [[ ! -f build/libflutter_engine.so ]]; then
  echo 'Missing build/libflutter_engine.so: provide the matching release Flutter eLinux engine first.' >&2
  exit 1
fi

case "${SONY_RENDERER:-vulkan}" in
  gles3) build_dir=build; use_vulkan=OFF ;;
  vulkan) build_dir=build/vulkan-runner; use_vulkan=ON ;;
  *) echo 'SONY_RENDERER must be gles3 or vulkan.' >&2; exit 1 ;;
esac

cmake -S . -B "$build_dir" \
  -DUSER_PROJECT_PATH=examples/flutter-wayland-client \
  -DFLUTTER_RELEASE=ON \
  -DUSE_GLES3=ON \
  -DUSE_VULKAN="$use_vulkan" \
  -DENABLE_VSYNC=ON \
  -DCMAKE_BUILD_TYPE=Release
cmake --build "$build_dir" --parallel "${JOBS:-$(nproc)}"

printf '\nBuilt %s/%s/flutter-client\n' "$SOURCE" "$build_dir"
