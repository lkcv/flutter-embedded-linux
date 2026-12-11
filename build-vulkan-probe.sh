#!/usr/bin/env bash
# Build the independent Vulkan WSI/device probe, not the GLES runner.
set -euo pipefail
SOURCE="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
BUILD="${VULKAN_PROBE_BUILD_DIR:-$SOURCE/build/vulkan-probe}"
cmake -S "$SOURCE/tools/vulkan-probe" -B "$BUILD" -DCMAKE_BUILD_TYPE=Release
cmake --build "$BUILD" --parallel "${JOBS:-$(nproc)}"
printf '\nBuilt %s/elinux-vulkan-probe\n' "$BUILD"
