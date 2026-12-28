#!/usr/bin/env bash
# Exercise check selection and exit codes without recursively running the host suites.
set -eu
repo="$(cd "$(dirname "$0")/../.." && pwd)"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
# CTest supplies the configured tree. Check the real selection before stubbing tools.
if [[ $# -gt 0 ]]; then
    ctest --test-dir "$1" -N -L '^compiler_independent$' > "$tmp/scripts"
    for test in build_id_script check_modes ble_claim_invalid_option ble_claim_empty_sysbuild_option \
                ble_claim_empty_global_sysbuild_option esp32_store_profile esp32_sdkconfig; do
        grep -q ": $test$" "$tmp/scripts" || { echo "$test must run once"; exit 1; }
    done
fi

mkdir "$tmp/tools"
cp "$repo/tools/check-fuzz.sh" "$tmp/tools/"
# Run only the requested fixture, keeping check()'s pass/fail accounting intact.
run_fixture() {
    local label="$1"; shift
    if [[ "$label" == "${REAL_CHECK:-}" ]]; then
        "$@"
    else
        [[ "$label" != "${FAIL_CHECK:-}" ]]
    fi
}
export -f run_fixture
sed 's/if "\$@" >/if run_fixture "$name" "$@" >/' "$repo/tools/check.sh" > "$tmp/tools/check.sh"
for tool in gcc clang python3 uv; do
    ln -s /bin/true "$tmp/tools/$tool"
done
export PATH="$tmp/tools:$PATH"
unset TC32_DIR TELINK_SDK_DIR OM6626_SDK_DIR FAIL_CHECK REAL_CHECK

expect() {
    local expected=$1 rc=0
    shift
    bash "$tmp/tools/check.sh" "$@" >"$tmp/log" 2>&1 || rc=$?
    if [ "$rc" != "$expected" ]; then
        cat "$tmp/log"
        echo "check.sh $* returned $rc, expected $expected"
        exit 1
    fi
}

expect 2 --fuzz-time 120
grep -q '5 skipped' "$tmp/log"
grep 'PASS' "$tmp/log" > "$tmp/default"
expect 0 --host-only --fuzz-time 120
grep 'PASS' "$tmp/log" | diff "$tmp/default" -
grep -q 'host: telink image checker selftest' "$tmp/log"
grep -q 'host: om6626 ISP flasher selftest' "$tmp/log"
grep -q 'host: om6626 image checker selftest' "$tmp/log"
FAIL_CHECK="host: telink image checker selftest" expect 1 --host-only

# The PIPE rule ignores generated headers but must catch the same symbol in source.
mkdir -p "$tmp/targets/example/build-debug"
echo 'struct PipeWriteState;' > "$tmp/targets/example/build-debug/generated.h"
REAL_CHECK="transfer: no target PIPE machine" expect 0 --host-suite static
cp "$tmp/targets/example/build-debug/generated.h" "$tmp/targets/example/source.h"
REAL_CHECK="transfer: no target PIPE machine" expect 1 --host-suite static
grep -q 'targets/example/source.h:1:struct PipeWriteState' "$tmp/log"
grep -q 'target-local PIPE state machine returned' "$tmp/log"

# The CI jobs must cover every local host check exactly once.
for suite in static gcc clang sanitizers; do
    expect 0 --host-suite "$suite" --fuzz-time 120
    grep 'PASS' "$tmp/log" > "$tmp/$suite"
done
cat "$tmp/static" "$tmp/gcc" "$tmp/clang" "$tmp/sanitizers" | sort | diff <(sort "$tmp/default") -
grep -q 'wire corpus' "$tmp/static"
grep -q 'presets: SOLUM EL029F3WRA hardware profile' "$tmp/static"
grep -q 'capability-off link proof' "$tmp/gcc"
grep -q 'fuzz: pre-auth surface (120s' "$tmp/clang"
grep -q 'ASan + UBSan' "$tmp/sanitizers"
expect 64 --host-suite
expect 64 --host-suite unknown
expect 64 --host-suite gcc --targets
FAIL_CHECK="host suite (clang)" expect 1 --host-suite clang

expect 2 --targets
grep -q '2 skipped' "$tmp/log"
for option in --targets --esp32 --nordic --silabs --telink --om6626; do
    expect 64 --host-only "$option"
    expect 64 "$option" --host-only
done

# Fail early enough that the final 40 lines contain only passing tests and the summary.
mkdir "$tmp/ctest"
{
    echo 'add_test(omitted /bin/false)'
    echo 'set_tests_properties(omitted PROPERTIES SKIP_RETURN_CODE 1)'
    echo 'add_test(early "bash" "-c" "echo early-assertion; seq 1 500; exit 1")'
    for i in {1..30}; do echo "add_test(pass_$i /bin/true)"; done
} > "$tmp/ctest/CTestTestfile.cmake"
(
    REPO="$tmp"
    source <(sed -n '/^PASS=0;/,/^selected()/p' "$repo/tools/check.sh")
    check "host suite (gcc)" ctest --test-dir "$tmp/ctest" --output-on-failure
    [[ "$FAIL" == 1 ]]
) > "$tmp/failure"
if grep -q 'Test .*: omitted' "$tmp/failure"; then exit 1; fi
grep -qx 'early-assertion' "$tmp/failure"
grep -q 'The following tests FAILED:' "$tmp/failure"
[[ $(wc -l < "$tmp/failure") -lt 140 ]]

# Missing PyYAML must still count as a host skip.
ln -sf /bin/false "$tmp/tools/python3"
expect 2 --host-only
grep -q '2 skipped' "$tmp/log"
expect 2 --host-suite static
expect 0 --host-suite gcc

# The split and combined gates both let GCC run the compiler-independent scripts once.
source <(sed -n '/^host_ctest() {/,/^}/p' "$repo/tools/check.sh")
BUILD_ROOT="$tmp/build"
ctest() { echo "$*"; }
for dir in host-gcc host-clang host-asan-gcc; do
    mkdir -p "$BUILD_ROOT/$dir"
    touch "$BUILD_ROOT/$dir/CMakeCache.txt"
    args=$(host_ctest "$BUILD_ROOT/$dir" --no-tests=error)
    case "$dir" in
        host-gcc) [[ "$args" == "--test-dir $BUILD_ROOT/$dir --no-tests=error" ]] ;;
        *) [[ "$args" == "--test-dir $BUILD_ROOT/$dir -LE ^compiler_independent$ --no-tests=error" ]] ;;
    esac
done
