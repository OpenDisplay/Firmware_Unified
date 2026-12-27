#!/usr/bin/env bash
# Exercise build.sh with an existing debug sdkconfig and a stub IDF.
set -euo pipefail
esp="$(cd "$(dirname "$0")/../../targets/esp32-idf" && pwd)"
work="$(mktemp -d "$PWD/sdkconfig.XXXXXX")"
trap 'rm -rf "$work"' EXIT
mkdir -p "$work/targets/esp32-idf"
cd "$work/targets/esp32-idf"
board=s3-n32r8-extuart-debug
mkdir -p boards "build/$board/web"
cp "$esp/build.sh" .
export OD_IDF_VERSION_CHECK=off PATH="$PWD:$PATH"
touch "boards/$board.cmake"
cat > idf.py <<'STUB'
#!/usr/bin/env bash
set -eu
if [[ $1 == --version ]]; then echo test; exit; fi
cd "$2"
[[ ! -e sdkconfig ]]
touch sdkconfig "opendisplay-${2##*/}-merged.bin" "web/opendisplay-${2##*/}-app.bin" \
    "web/opendisplay-${2##*/}-manifest.json"
STUB
# Force build.sh to use the fixture root for release output.
printf '#!/bin/sh\nexit 1\n' > git
chmod +x idf.py git
for input in store_profile.cmake sdkconfig.store_coexistence_32MB; do
    echo 'CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions/default_32MB.csv"' > "build/$board/sdkconfig"
    touch -t 200001010000 "build/$board/sdkconfig"
    touch "$input"
    bash build.sh "$board"
    test -f "$work/release/opendisplay-$board-merged.bin"
    rm "$input"
done
