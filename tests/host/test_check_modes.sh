#!/usr/bin/env bash
# Exercise check selection and exit codes without recursively running the host suites.
set -eu
repo="$(cd "$(dirname "$0")/../.." && pwd)"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/tools"
cp "$repo/tools/check-fuzz.sh" "$tmp/tools/"
# Stub the command inside check(), keeping its pass/fail accounting intact.
sed 's/if "\$@" >/if [ "$name" != "${FAIL_CHECK:-}" ] >/' "$repo/tools/check.sh" > "$tmp/tools/check.sh"
for tool in gcc clang python3 uv; do
    ln -s /bin/true "$tmp/tools/$tool"
done
export PATH="$tmp/tools:$PATH"
unset TC32_DIR TELINK_SDK_DIR OM6626_SDK_DIR FAIL_CHECK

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

# The CI jobs must cover every local host check exactly once.
for suite in static gcc clang sanitizers; do
    expect 0 --host-suite "$suite" --fuzz-time 120
    grep 'PASS' "$tmp/log" > "$tmp/$suite"
done
cat "$tmp/static" "$tmp/gcc" "$tmp/clang" "$tmp/sanitizers" | sort | diff <(sort "$tmp/default") -
grep -q 'wire corpus' "$tmp/static"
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

# Missing PyYAML must still count as a host skip.
ln -sf /bin/false "$tmp/tools/python3"
expect 2 --host-only
grep -q '1 skipped' "$tmp/log"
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
