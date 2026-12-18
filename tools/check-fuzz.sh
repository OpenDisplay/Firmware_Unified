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
    local dir="$BUILD_ROOT/fuzz" cpus limit="${OD_CHECK_FUZZ_JOBS-6}"
    local t corpus run pid rc interrupted=0 monitor=0 next=0 first=0
    local -a pids=() failures=()
    case "$limit" in
        [1-6]) ;;
        *) echo "OD_CHECK_FUZZ_JOBS must be an integer from 1 through 6"; return 1 ;;
    esac
    cpus=$(nproc) || return 1
    if (( cpus < limit )); then
        limit=$cpus
    fi
    cmake -S tests/host -B "$dir" -DCMAKE_C_COMPILER=clang >/dev/null \
        && cmake --build "$dir" -j"$cpus" || return 1
    # Verify all targets before launching any jobs.
    for t in "${FUZZ_TARGETS[@]}"; do
        if [ ! -x "$dir/fuzz/od_fuzz_$t" ]; then
            echo "od_fuzz_$t was not built -- the pre-auth surface is UNFUZZED"
            return 1
        fi
    done
    run=$(mktemp -d "$dir/run.XXXXXX") || return 1
    for t in "${FUZZ_TARGETS[@]}"; do
        mkdir -p "$run/$t" "$dir/new-corpus/$t" || return 1
    done

    # Give each background job its own process group so cancellation reaches its children.
    # Record the signal and clean up after the launch has saved the PID.
    [[ $- == *m* ]] && monitor=1
    trap 'interrupted=129' HUP
    trap 'interrupted=130' INT
    trap 'interrupted=143' TERM
    while (( next < ${#FUZZ_TARGETS[@]} && !interrupted )); do
        set -m
        while (( next - first < limit && next < ${#FUZZ_TARGETS[@]} && !interrupted )); do
            t=${FUZZ_TARGETS[next]}
            corpus="$t"
            if [[ "$t" == config_drive_candidates ]]; then
                corpus=config_drive
            fi
            (
                cd "$run/$t" || exit 1
                export UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1
                exec "$dir/fuzz/od_fuzz_$t" -max_total_time="$FUZZ_TIME" -runs=2000000 \
                    -print_final_stats=1 "$dir/new-corpus/$t" "$REPO/tests/fuzz/corpus/$corpus"
            ) >"$run/$t/output.log" 2>&1 &
            pids[next]=$!
            next=$((next + 1))
        done
        # The process groups persist with monitor mode off. Keep it off while waiting by PID.
        set +m
        while (( first < next && !interrupted )); do
            t=${FUZZ_TARGETS[first]}
            rc=0
            # A stopped job still owns its slot and must remain available for cancellation.
            wait -f "${pids[first]}" || rc=$?
            if (( interrupted )); then
                break
            fi
            unset 'pids[first]'
            echo "--- $t (${FUZZ_TIME}s)"
            cat "$run/$t/output.log"
            if (( rc == 0 )); then
                echo "    new inputs (not committed): $(find "$dir/new-corpus/$t" -type f | wc -l)"
            else
                failures+=("$t exited $rc ($run/$t/output.log)")
            fi
            first=$((first + 1))
        done
    done
    if (( interrupted )); then
        for pid in "${pids[@]}"; do
            kill -KILL -- "-$pid" 2>/dev/null || true
        done
        for pid in "${pids[@]}"; do
            wait -f "$pid" 2>/dev/null || true
        done
    fi
    if (( monitor )); then
        set -m
    fi
    trap - HUP INT TERM
    if (( interrupted )); then
        echo "fuzz jobs interrupted (logs under $run)"
        exit "$interrupted"
    fi
    if (( ${#failures[@]} )); then
        printf '%s\n' "${failures[@]}"
        return 1
    fi
}
