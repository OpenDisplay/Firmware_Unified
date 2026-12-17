#!/usr/bin/env bash
# From the firmware root, pass the directory containing the three sibling repos.
# Needs Git, CMake, OpenSSL, Python 3.13 via uv, and Node with Web Crypto.
set -euo pipefail
# Each archive must resolve against its own repository, even from a Git hook.
git_vars=$(git rev-parse --local-env-vars)
for var in $git_vars; do unset "$var"; done
git_dir=$(git rev-parse --absolute-git-dir)
root=$PWD
siblings=$(realpath "${1:-..}")
mkdir -p build
out=$(mktemp -d "$root/build/r13.XXXXXX")
echo "Evidence in $out"
export TMPDIR="$out" UV_CACHE_DIR="${UV_CACHE_DIR:-$root/build/uv-cache}"
unset PYTHONOPTIMIZE
export PYTHONNOUSERSITE=1
umask 077
protocol=6fbe1622d6912540008802805ba16dad07a3adc3
python=7919df3f3a8dc910cc21654754db155961be37c1
website=a0033ca8ca59e82cb7360645f0a6b03db517597b
oldsite=080ae8557e527f72b3215164b61406185d6f3a82
draft=98278041ff7ecb4afcef71d68eb18d6943b29eaa
historical=2ffdad3a2cacbe905866abcacda4900e001ebee4

extract() {
    local repo=$1 rev=$2 name=$3
    shift 3
    mkdir "$out/$name"
    echo "$name $rev" >>"$out/revisions"
    git -C "$repo" archive "$rev" "$@" | tar -x -C "$out/$name"
}
extract "$root" "$(git rev-parse HEAD)" current
cmp "$0" "$out/current/tests/r13/run.sh"
extract "$root" "$draft" draft
root="$out/current"
cd "$root"
extract "$siblings/opendisplay-protocol" "$protocol" protocol tests/ble_claim_{vectors,credentials}.json
extract "$siblings/py-opendisplay" "$python" python src tests/fixtures pyproject.toml uv.lock
extract "$siblings/py-opendisplay" "$historical" historical src pyproject.toml uv.lock
extract "$siblings/opendisplay.org" "$oldsite" oldsite httpdocs/js
extract "$siblings/opendisplay.org" "$website" website httpdocs/js tests/fixtures

(
    cd "$out"
    cmp "$root/tests/host/fixtures/ble_claim_vectors.json" protocol/tests/ble_claim_vectors.json
    for fixture in ble_claim_vectors.json ble_claim_credentials.json; do
        for host in python website; do
            cmp "protocol/tests/$fixture" "$host/tests/fixtures/$fixture"
        done
    done
    sha256sum protocol/tests/*.json {website,python}/tests/fixtures/ble_claim*.json
    find {historical,python}/src {oldsite,website}/httpdocs/js -type f -print0 | sort -z | xargs -0 sha256sum
    sha256sum {historical,python}/uv.lock
) >"$out/hashes"
sha256sum tests/host/fixtures/ble_claim_vectors.json tests/r13/{CMakeLists.txt,browser.cjs,peer.c,python_peer.py,run.sh} >>"$out/hashes"
for host in python historical; do
    uv sync --project "$out/$host" --python 3.13 --frozen --no-dev --no-install-project
done
for fw in draft current; do
    cmake -S tests/r13 -B "$out/$fw-build" -DFIRMWARE="$out/$fw" \
        -DR13_GIT_DIR="$git_dir" -DR13_GIT_VARS="${git_vars//$'\n'/;}"
    cmake --build "$out/$fw-build" --target od_sec2_test -j4
    (cd "$out" && sha256sum "$fw-build/host/od_sec2_test") >>"$out/hashes"
done

test_case() {
    local host=$1 fw=$2 scenario=$3 seed=${4:-}
    local binary="$out/$fw-build/host/od_sec2_test"
    local name="$host-$fw-$scenario${seed:+-from-$seed}"
    echo "Running $name"
    mkdir "$out/$name"
    (
        cd "$out/$name"
        if [[ -n $seed ]]; then cp "$out/$seed"/{keys.json,device} .; fi
        if [[ $host == website || $host == oldsite ]]; then
            timeout 30 node "$root/tests/r13/browser.cjs" "$out/$host" "$binary" "$scenario" "$fw"
        else
            export PYTHONPATH="$out/$host/src"
            if [[ $scenario == recover ]]; then
                timeout 30 "$out/$host/.venv/bin/python" "$root/tests/r13/python_peer.py" "$binary" migrate
            fi
            timeout 30 "$out/$host/.venv/bin/python" "$root/tests/r13/python_peer.py" "$binary" "$scenario"
        fi
        if [[ $scenario == saved || $scenario == split ]]; then cmp "$out/$seed/device" device; fi
    ) >"$out/$name/exchanges" 2>&1
    echo "$name PASS" >>"$out/matrix"
}

test_case historical draft seed
test_case oldsite draft seed
test_case historical draft receipt
for fw in draft current; do
    test_case python "$fw" recover historical-draft-receipt
    test_case oldsite "$fw" incompatible
    test_case oldsite "$fw" split oldsite-draft-seed
    for host in historical python oldsite website; do
        seed=historical-draft-seed
        if [[ $host == oldsite || $host == website ]]; then seed=oldsite-draft-seed; fi
        test_case "$host" "$fw" saved "$seed"
        test_case "$host" "$fw" locked "$seed"
    done
done
for n in 1 2 3 4; do
    test_case python current "claim$n"
    test_case website current "$n"
done
test_case historical current incompatible
test_case python draft incompatible
test_case website draft incompatible
test_case historical current split historical-draft-seed
test_case python current boundaries
for n in 1 2 3; do test_case python current "staging$n"; done
for fault in early late read-error repair-error; do test_case python current "$fault"; done
test_case python current recover python-current-read-error
test_case python current wire
test_case website current unsubscribed
test_case website current loss
test_case python current finish
test_case python current recover python-current-finish
for loss in frozen-finish frozen-read-error; do
    test_case python current "$loss"
    test_case python current exhaust "python-current-$loss"
    test_case python current restart "python-current-exhaust-from-python-current-$loss"
done
wc -l "$out/matrix"
