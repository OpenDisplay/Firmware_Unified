#!/usr/bin/env bash
# Build the OnMicro OM6626 target: targets/onmicro-om6626/build/opendisplay_om6626.bin
#
#   OM6626_SDK_DIR=<FreeInk sdk/ at 8c6818d> [ARM_GCC_DIR=<toolchain root>] \
#   targets/onmicro-om6626/build.sh [extra cmake -D options]
#
# Neither the SDK nor the toolchain is vendored (README.md says where they come from).
# OD_FW_VERSION / OD_BUILD_ID pass through to CMake like the other targets'.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
: "${OM6626_SDK_DIR:?set OM6626_SDK_DIR to the FreeInk sdk/ directory at 8c6818d}"
BUILD="${BUILD_DIR:-${HERE}/build}"
args=(-DOM6626_SDK_DIR="${OM6626_SDK_DIR}")
[ -n "${ARM_GCC_DIR:-}" ] && args+=(-DARM_GCC_DIR="${ARM_GCC_DIR}")
[ -n "${OD_FW_VERSION:-}" ] && args+=(-DOD_FW_VERSION="${OD_FW_VERSION}")
[ -n "${OD_BUILD_ID:-}" ] && args+=(-DOD_BUILD_ID="${OD_BUILD_ID}")
cmake -S "${HERE}" -B "${BUILD}" -G "Unix Makefiles" "${args[@]}" "$@" >/dev/null
cmake --build "${BUILD}" -j"$(getconf _NPROCESSORS_ONLN)"
