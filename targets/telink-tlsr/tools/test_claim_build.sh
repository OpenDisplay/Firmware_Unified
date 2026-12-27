#!/usr/bin/env bash
# Exercise the wrapper with real TC32 configuration, stopping before compilation.
set -euo pipefail
project="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
export BUILD_DIR
BUILD_DIR="$(mktemp -d)"
trap 'rm -rf "$BUILD_DIR"' EXIT

configure() (
    cmake() {
        if [[ $1 == --build ]]; then
            exit 0
        fi
        command cmake "$@"
    }
    source "$project/build.sh" "$@"
)

check_profile() {
    for target in od_shared od_tlsr; do
        flags="$BUILD_DIR/CMakeFiles/$target.dir/flags.make"
        grep -qw -- "-DOD_CAP_BLE_CLAIM=1" "$flags"
        grep -qw -- "-DOD_CAP_BLE_CLAIM_V2=$1" "$flags" || {
            echo "$target expected OD_CAP_BLE_CLAIM_V2=$1" >&2
            exit 1
        }
    done
}

configure
check_profile 1
configure -DOD_CAP_BLE_CLAIM_V2=OFF
check_profile 0
configure
check_profile 1
configure -DOD_CAP_BLE_CLAIM_V2:BOOL=OFF
check_profile 0
