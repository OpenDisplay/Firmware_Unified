#!/usr/bin/env bash
# Build the Realtek Bee target: targets/realtek-bee/build/opendisplay_rtk.bin, the application
# image written to flash at 0x836000.
#
#   REALTEK_SDK_DIR=<RTL8752H SDK root, holding inc/ lib/ src/> \
#   [ARM_GNU_DIR=<Arm GNU toolchain root, holding bin/arm-none-eabi-gcc>] \
#   targets/realtek-bee/build.sh [extra cmake -D options]
#
# Neither the SDK nor the toolchain is vendored. Without ARM_GNU_DIR the toolchain is taken from
# PATH. OD_FW_VERSION / OD_BUILD_ID pass through to CMake like the other targets'.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
: "${REALTEK_SDK_DIR:?set REALTEK_SDK_DIR to the RTL8752H SDK root (holding lib/librtl8752h_sdk.a)}"
BUILD="${BUILD_DIR:-${HERE}/build}"
args=(-DREALTEK_SDK_DIR="${REALTEK_SDK_DIR}")
[ -n "${ARM_GNU_DIR:-}" ] && args+=(-DARM_GNU_DIR="${ARM_GNU_DIR}")
[ -n "${OD_FW_VERSION:-}" ] && args+=(-DOD_FW_VERSION="${OD_FW_VERSION}")
[ -n "${OD_BUILD_ID:-}" ] && args+=(-DOD_BUILD_ID="${OD_BUILD_ID}")
# Apply the production default even in reused builds, then honor explicit -D overrides.
args+=(-UOD_CAP_BLE_CLAIM_V2)
cmake -S "${HERE}" -B "${BUILD}" -G "Unix Makefiles" "${args[@]}" "$@" >/dev/null
cmake --build "${BUILD}" -j"$(getconf _NPROCESSORS_ONLN)"
