#!/usr/bin/env bash
# Fuzz stage sourced by tools/check.sh.

# MIGRATION.md Gate 1 requires fuzz coverage for anything reachable pre-authentication. Clang
# only: -fsanitize=fuzzer is a Clang feature and gcc has no libFuzzer. The corpora under
# tests/fuzz/corpus/ are committed, so each run starts from the coverage the last one found.
# They are READ-ONLY here: libFuzzer writes new coverage into its FIRST corpus directory, so
# that is a scratch directory under build/, and the committed corpus comes second. Promote
# worthwhile inputs deliberately, e.g.
#   od_fuzz_<t> -merge=1 tests/fuzz/corpus/<t> build/check/fuzz/new-corpus/<t>
#
# A crash writes its input to a crash-<sha1> file in the target's run directory. Commit it to the
# corpus AND pin it as a numbered case in the corresponding ordinary host test.
FUZZ_TARGETS=(sec2_frames pipe_start pipe_data config_drive config_drive_candidates cfg_policy)

fuzz_all() {
    local bin_dir="$1" dir="$BUILD_ROOT/fuzz" cpus limit="${OD_CHECK_FUZZ_JOBS-6}"
    local t pid rc=0 interrupted=0
    case "$limit" in
        [1-6]) ;;
        *) echo "OD_CHECK_FUZZ_JOBS must be an integer from 1 through 6"; return 1 ;;
    esac
    cpus=$(nproc) || return 1
    if (( cpus < limit )); then
        limit=$cpus
    fi
    if [ -z "$bin_dir" ]; then
        echo "Clang host build failed -- refusing to run stale fuzz binaries"
        return 1
    fi
    mkdir -p "$dir" || return 1
    # Verify all targets before launching any jobs.
    for t in "${FUZZ_TARGETS[@]}"; do
        if [ ! -x "$bin_dir/od_fuzz_$t" ]; then
            echo "od_fuzz_$t was not built -- the pre-auth surface is UNFUZZED"
            return 1
        fi
    done
    # Forward cancellation even when only the check.sh process receives the signal.
    trap 'interrupted=129' HUP
    trap 'interrupted=130' INT
    trap 'interrupted=143' TERM
    python3 "$(dirname "${BASH_SOURCE[0]}")/check_fuzz_jobs.py" "$dir" "$bin_dir" "$FUZZ_TIME" "$limit" "${FUZZ_TARGETS[@]}" &
    pid=$!
    if (( !interrupted )); then
        wait "$pid" || rc=$?
    fi
    if (( interrupted )); then
        kill -TERM "$pid" 2>/dev/null || true
        wait "$pid" 2>/dev/null || true
        exit "$interrupted"
    fi
    trap - HUP INT TERM
    return "$rc"
}
